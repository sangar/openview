// Self-bootstrapping build program. Bootstrap once with:
//     cc tools/build.c -o nob
// Afterwards ./nob rebuilds itself when this file changes. ./nob --help lists the commands.
//
// Every build fetches what deps.lock pins into deps/ when it does not match,
// and the libmc libtui's own deps.lock pins into deps/libtui/deps/. It builds
// libmc there with its own build program, compiles libtui's sources against it,
// and then ov, whose code is one translation unit.
//
// stderr gets the steps and a summary, stdout only what hash prints. Exit codes:
// 0 success, 1 a failed step, 2 a usage error, 130 after Ctrl-C.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum { MAX_ARGS = 256, MAX_FILES = 128, PATH_MAX_LEN = 1024, FINGERPRINT_LEN = 8192, LOCK_HASH_LEN = 72 };

static const char USAGE[] = "usage: ./nob [command] [--verbose] [--no-color]\n";
static const char HELP[] = "\n"
                           "Build ov with $CC, or cc when it is unset.\n"
                           "\n"
                           "commands:\n"
                           "  build        optimised binary: ./ov (default)\n"
                           "  test         build and run the tests, with AddressSanitizer and UBSan\n"
                           "  check        modern-c contract check, then the tests\n"
                           "  cross        optimised binary per target with zig: out/<target>/release/ov\n"
                           "  ci           check, build, then cross\n"
                           "  install      ./ov, as $DESTDIR$PREFIX/bin/ov\n"
                           "  uninstall    remove what install placed\n"
                           "  clean        remove out/ and ./ov\n"
                           "  hash DIR     print the deps.lock hash of DIR\n"
                           "\n"
                           "flags:\n"
                           "  --verbose    print each command and its output as it runs\n"
                           "  --no-color   no colour, as with NO_COLOR; FORCE_COLOR turns it on\n"
                           "  -h, --help   print this help\n"
                           "\n"
                           "PREFIX defaults to ~/.local.\n"
                           "\n"
                           "examples:\n"
                           "  ./nob test\n"
                           "  CC=clang-18 ./nob build --verbose\n"
                           "  PREFIX=/usr/local ./nob install\n";

typedef struct {
    const char *items[MAX_ARGS];
    size_t count;
} Command;

typedef struct {
    char items[MAX_FILES][PATH_MAX_LEN];
    size_t count;
} FileList;

typedef struct {
    const char *name;
    const char *zig_target;
} Target;

// Linux binaries link against glibc 2.39, as libmc's cross builds do: its
// objects compiled for that glibc need it at link time.
static const Target TARGETS[] = {
    { "linux-x86_64", "x86_64-linux-gnu.2.39" },
    { "linux-aarch64", "aarch64-linux-gnu.2.39" },
    { "macos-aarch64", "aarch64-macos" },
};
enum { TARGET_COUNT = sizeof TARGETS / sizeof *TARGETS };

static const char *const WARNING_FLAGS[] = {
    "-std=c23", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-Wvla",
    "-Wstrict-prototypes", "-Wimplicit-fallthrough", "-Wno-unused-parameter",
};
// A sanitizer finding stops the tests rather than scrolling past.
static const char *const DEBUG_FLAGS[] = { "-g", "-O0", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                                           "-fno-omit-frame-pointer" };
// zig cc turns assert off when it optimises; -U turns it back on, since release builds keep it.
static const char *const RELEASE_FLAGS[] = { "-g", "-O2", "-UNDEBUG" };
static const char *const INCLUDE_FLAGS[] = { "-Isrc", "-Ideps/libtui/include", "-Ideps/libtui/deps/libmc/include" };
static const char *const LIBMC_DIR = "deps/libtui/deps/libmc";
static const char *const PROGRAM = "ov";
static const char *const TESTS = "out/test_ov";

typedef struct {
    bool release;
    const Target *target; // NULL for the host
    char out_dir[PATH_MAX_LEN];
    char obj_dir[PATH_MAX_LEN];
    char libmc[PATH_MAX_LEN];
    char libtui[PATH_MAX_LEN];
    char binary[PATH_MAX_LEN];
    char install_dir[PATH_MAX_LEN];
    char installed[PATH_MAX_LEN];
} Build;

// ---- reporting ----

enum { MAX_STEPS = 32, NOTE_LEN = 256, VALUE_LEN = 32, VALUE_WIDTH = 10, COMMAND_TEXT_LEN = 32768 };

#define RED "\x1b[31m"
#define GREEN "\x1b[32m"
#define CYAN "\x1b[36m"
#define DIM "\x1b[2m"
#define RESET "\x1b[0m"

typedef struct Report Report;

// StepFunction does a step's work and returns NULL, or returns why there was none to do.
typedef const char *(*StepFunction)(Report *report, const Build *build);

typedef struct {
    char label[PATH_MAX_LEN];
    StepFunction run;
    const Build *build;
} Step;

struct Report {
    const char *program;
    const char *command;
    bool verbose;
    bool live; // the running and pending steps redraw in place
    bool color;
    bool unicode;
    double started;
    Step steps[MAX_STEPS];
    size_t step_count;
    size_t current;
    size_t skipped;
    double step_started;
    size_t progress; // of total, when the step counts what it does
    size_t total;
    char note[NOTE_LEN]; // what the step found, shown after its time
};

typedef enum { STATE_PENDING, STATE_RUNNING, STATE_DONE, STATE_FAILED, STATE_SKIPPED } State;

typedef struct {
    const char *unicode;
    const char *ascii;
    const char *color;
} Mark;

static const Mark MARKS[] = {
    [STATE_PENDING] = { "·", "[    ]", DIM },
    [STATE_RUNNING] = { NULL, "[ .. ]", CYAN }, // SPINNER in Unicode
    [STATE_DONE] = { "✓", "[ ok ]", GREEN },
    [STATE_FAILED] = { "✗", "[fail]", RED },
    [STATE_SKIPPED] = { "-", "[skip]", DIM },
};
static const char *const SPINNER[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };

// die reports a limit of this program, which no step can recover from.
[[noreturn]] static void die(const char *message)
{
    fprintf(stderr, "\nerror: %s\n", message);
    exit(1);
}

static double now_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static bool env_set(const char *name)
{
    const char *value = getenv(name);
    return value != NULL && value[0] != '\0';
}

static bool locale_is_utf8(void)
{
    const char *name = env_set("LC_ALL") ? "LC_ALL" : env_set("LC_CTYPE") ? "LC_CTYPE" : "LANG";
    const char *locale = getenv(name);
    return locale != NULL && (strstr(locale, "UTF-8") != NULL || strstr(locale, "utf8") != NULL);
}

static void detect_terminal(Report *report, bool no_color)
{
    const char *term = getenv("TERM");
    bool rich = isatty(STDERR_FILENO) && term != NULL && strcmp(term, "dumb") != 0 && !env_set("CI");
    const char *force = getenv("FORCE_COLOR");
    bool forced = force != NULL && strcmp(force, "0") != 0 && strcmp(force, "false") != 0;
    report->live = rich && !report->verbose;
    report->color = !no_color && (force != NULL ? forced : rich && !env_set("NO_COLOR"));
    report->unicode = locale_is_utf8();
}

static struct winsize terminal_size(void)
{
    struct winsize size = { 0 };
    ioctl(STDERR_FILENO, TIOCGWINSZ, &size);
    if (size.ws_col == 0 && env_set("COLUMNS")) {
        size.ws_col = (unsigned short)atoi(getenv("COLUMNS"));
    }
    size.ws_col = size.ws_col == 0 ? 80 : size.ws_col;
    size.ws_row = size.ws_row == 0 ? 24 : size.ws_row;
    return size;
}

static const char *paint(const Report *report, const char *color)
{
    return report->color ? color : "";
}

[[gnu::format(printf, 4, 5)]] static void add_step(Report *report, const Build *build, StepFunction run,
                                                   const char *format, ...)
{
    if (report->step_count == MAX_STEPS) {
        die("too many steps; raise MAX_STEPS in tools/build.c");
    }
    Step *step = &report->steps[report->step_count++];
    step->run = run;
    step->build = build;
    va_list args;
    va_start(args, format);
    vsnprintf(step->label, sizeof step->label, format, args);
    va_end(args);
}

// label_width is the widest label's, or what leaves room for the mark, the value and an empty last column.
static int label_width(const Report *report)
{
    int widest = 0;
    for (size_t i = 0; i < report->step_count; i++) {
        int len = (int)strlen(report->steps[i].label);
        widest = len > widest ? len : widest;
    }
    int mark_width = report->unicode ? 1 : 6;
    int room = terminal_size().ws_col - mark_width - VALUE_WIDTH - 3;
    room = room < 1 ? 1 : room;
    return widest < room ? widest : room;
}

static double step_seconds(const Report *report)
{
    return now_seconds() - report->step_started;
}

// print_step prints a step without ending the line. A label is cut to fit only while its line redraws.
static void print_step(const Report *report, const Step *step, State state, const char *value)
{
    const char *mark = !report->unicode         ? MARKS[state].ascii
                       : state == STATE_RUNNING ? SPINNER[(size_t)(step_seconds(report) * 10) % 10]
                                                : MARKS[state].unicode;
    const char *color = paint(report, MARKS[state].color);
    const char *dim = paint(report, DIM);
    const char *reset = paint(report, RESET);
    if (!report->live) {
        fprintf(stderr, "%s%s%s %s %s(%s)%s", color, mark, reset, step->label, dim, value, reset);
        return;
    }
    int width = label_width(report);
    int shown = (int)strlen(step->label);
    if ((state == STATE_RUNNING || state == STATE_PENDING) && shown > width) {
        shown = width;
        while (shown > 0 && ((unsigned char)step->label[shown] & 0xC0) == 0x80) {
            shown--;
        }
    }
    fprintf(stderr, "%s%s%s %-*.*s %s%*s%s", color, mark, reset, width, shown, step->label, dim, VALUE_WIDTH, value,
            reset);
}

static void draw_running(const Report *report)
{
    const Step *step = &report->steps[report->current];
    char value[VALUE_LEN];
    if (report->total > 0) {
        snprintf(value, sizeof value, "%zu/%zu", report->progress, report->total);
    } else {
        snprintf(value, sizeof value, "%.1fs", step_seconds(report));
    }
    if (report->live) {
        fputs("\r\x1b[2K", stderr);
        print_step(report, step, STATE_RUNNING, value);
    } else {
        fprintf(stderr, "  %s %s\n", step->label, value);
    }
}

// draw_live draws the running step with the pending ones that fit below it, and
// leaves the cursor on the running one. The top row stays free: clearing from
// there makes tmux keep every frame in its scrollback.
static void draw_live(const Report *report)
{
    if (!report->live) {
        return;
    }
    size_t pending = report->step_count - report->current - 1;
    size_t rows = terminal_size().ws_row;
    size_t room = rows > 2 ? rows - 2 : 0;
    size_t below = pending < room ? pending : room;
    for (size_t i = 1; i <= below; i++) {
        fputc('\n', stderr);
        print_step(report, &report->steps[report->current + i], STATE_PENDING, "");
    }
    if (below > 0) {
        fprintf(stderr, "\x1b[%zuA", below);
    }
    draw_running(report);
}

static void clear_live(const Report *report)
{
    if (report->live) {
        fputs("\r\x1b[J", stderr);
    }
}

static void end_step(const Report *report, State state, const char *skip_reason)
{
    char seconds[VALUE_LEN];
    snprintf(seconds, sizeof seconds, "%.1fs", step_seconds(report));
    clear_live(report);
    print_step(report, &report->steps[report->current], state, skip_reason != NULL ? skip_reason : seconds);
    if (report->note[0] != '\0') {
        fprintf(stderr, " %s%s%s", paint(report, DIM), report->note, paint(report, RESET));
    }
    fputc('\n', stderr);
}

static void skip_steps_from(const Report *report, size_t first)
{
    for (size_t i = first; i < report->step_count; i++) {
        print_step(report, &report->steps[i], STATE_SKIPPED, "skipped");
        fputc('\n', stderr);
    }
}

static void copy_to_stderr(FILE *file)
{
    rewind(file);
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, file)) > 0) {
        fwrite(chunk, 1, n, stderr);
    }
}

// fail ends the run in the current step: output, when it is not NULL, then the error and the summary.
[[noreturn, gnu::format(printf, 3, 4)]] static void fail(const Report *report, FILE *output, const char *format, ...)
{
    end_step(report, STATE_FAILED, NULL);
    skip_steps_from(report, report->current + 1);
    if (output != NULL) {
        copy_to_stderr(output);
    }
    fprintf(stderr, "%serror:%s ", paint(report, RED), paint(report, RESET));
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fprintf(stderr, "\n%s%s failed%s: %zu done, 1 failed, %zu skipped in %.1fs\n", paint(report, RED), report->command,
            paint(report, RESET), report->current - report->skipped,
            report->skipped + report->step_count - report->current - 1, now_seconds() - report->started);
    exit(1);
}

[[noreturn]] static void cancel(const Report *report, int signal_number)
{
    clear_live(report);
    skip_steps_from(report, report->current);
    fprintf(stderr, "Cancelled after %zu of %zu steps\n", report->current, report->step_count);
    exit(128 + signal_number);
}

// ---- running steps ----

static sigset_t awaited_signals(void)
{
    static const int SIGNALS[] = { SIGCHLD, SIGALRM, SIGINT, SIGTERM, SIGHUP };
    sigset_t signals;
    sigemptyset(&signals);
    for (size_t i = 0; i < sizeof SIGNALS / sizeof *SIGNALS; i++) {
        sigaddset(&signals, SIGNALS[i]);
    }
    return signals;
}

static void ignore_signal(int signal_number)
{
    (void)signal_number;
}

static void set_redraw_interval(struct timeval interval)
{
    struct itimerval timer = { .it_interval = interval, .it_value = interval };
    setitimer(ITIMER_REAL, &timer, NULL);
}

// run_steps blocks the signals wait_for takes one at a time, so none needs a
// handler that does work. SIGCHLD still needs one: macOS drops it otherwise.
// SIGALRM redraws the running step, or shows every 30 s that a plain run is alive.
static void run_steps(Report *report)
{
    sigset_t signals = awaited_signals();
    signal(SIGCHLD, ignore_signal);
    signal(SIGALRM, ignore_signal);
    sigprocmask(SIG_BLOCK, &signals, NULL);
    set_redraw_interval(report->live ? (struct timeval){ .tv_usec = 100000 } : (struct timeval){ .tv_sec = 30 });

    for (report->current = 0; report->current < report->step_count; report->current++) {
        const Step *step = &report->steps[report->current];
        report->step_started = now_seconds();
        report->progress = 0;
        report->total = 0;
        report->note[0] = '\0';
        draw_live(report);
        const char *skip_reason = step->run(report, step->build);
        report->skipped += skip_reason != NULL;
        end_step(report, skip_reason != NULL ? STATE_SKIPPED : STATE_DONE, skip_reason);
    }

    set_redraw_interval((struct timeval){ 0 });
    sigprocmask(SIG_UNBLOCK, &signals, NULL);
}

static void command_push(Command *command, const char *item)
{
    if (command->count + 1 >= MAX_ARGS) {
        die("too many arguments; raise MAX_ARGS in tools/build.c");
    }
    command->items[command->count++] = item;
    command->items[command->count] = NULL;
}

static void command_push_many(Command *command, const char *const *items, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        command_push(command, items[i]);
    }
}

static void command_text(const Command *command, char *out, size_t size)
{
    size_t at = 0;
    out[0] = '\0';
    for (size_t i = 0; i < command->count && at < size; i++) {
        const char *quote = strchr(command->items[i], ' ') != NULL ? "'" : "";
        int n = snprintf(out + at, size - at, "%s%s%s%s", i == 0 ? "" : " ", quote, command->items[i], quote);
        at += n > 0 ? (size_t)n : 0;
    }
}

// spawn starts command in a process group of its own, so that stopping it
// stops what it started. It returns 0 or an errno value.
static int spawn(const Command *command, int output, pid_t *pid)
{
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, output, STDERR_FILENO);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attributes, &none);
    posix_spawnattr_setpgroup(&attributes, 0);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);
    int error = posix_spawnp(pid, command->items[0], &actions, &attributes, (char *const *)command->items, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}

// wait_for returns the exit status of pid and redraws while it runs. A signal
// to stop goes on to pid and cancels the run once pid ends; a second one kills pid.
static int wait_for(const Report *report, pid_t pid)
{
    sigset_t signals = awaited_signals();
    int stop_signal = 0;
    int status = 0;
    while (waitpid(pid, &status, WNOHANG) != pid) {
        int received = 0;
        sigwait(&signals, &received);
        if (received == SIGALRM) {
            draw_running(report);
        } else if (received == SIGINT || received == SIGTERM || received == SIGHUP) {
            if (stop_signal != 0) {
                kill(-pid, SIGKILL);
                cancel(report, stop_signal);
            }
            stop_signal = received;
            kill(-pid, received);
        }
    }
    if (stop_signal != 0) {
        cancel(report, stop_signal);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void read_last_line(FILE *file, char line[NOTE_LEN])
{
    rewind(file);
    while (fgets(line, NOTE_LEN, file) != NULL) {
    }
    line[strcspn(line, "\n")] = '\0';
}

static void show_warnings(const Report *report, FILE *output)
{
    fseek(output, 0, SEEK_END);
    if (ftell(output) > 0) {
        clear_live(report);
        copy_to_stderr(output);
        draw_live(report);
    }
}

// run_command runs command and fails the step when it fails. With --verbose its
// output shows as it comes. Otherwise it is held back until the command ends:
// last_line takes the last line of a command that always prints, and what a
// command without one prints on success is a warning to show.
static void run_command(const Report *report, const Command *command, char last_line[NOTE_LEN])
{
    char text[COMMAND_TEXT_LEN];
    command_text(command, text, sizeof text);
    FILE *output = report->verbose ? NULL : tmpfile();
    if (report->verbose) {
        fprintf(stderr, "%s%s%s\n", paint(report, DIM), text, paint(report, RESET));
    } else if (output == NULL) {
        fail(report, NULL, "cannot create a temporary file: %s. Set TMPDIR to a writable directory.", strerror(errno));
    } else {
        fcntl(fileno(output), F_SETFD, FD_CLOEXEC);
    }
    pid_t pid;
    int error = spawn(command, output != NULL ? fileno(output) : STDERR_FILENO, &pid);
    if (error != 0) {
        fail(report, NULL, "cannot run %s: %s. Install it or add it to PATH.", command->items[0], strerror(error));
    }
    int status = wait_for(report, pid);
    if (status != 0) {
        fail(report, output, "%s exited with status %d: %s\nFix what it reports, then run ./nob %s again.",
             command->items[0], status, text, report->command);
    }
    if (output == NULL) {
        return;
    }
    if (last_line != NULL) {
        read_last_line(output, last_line);
    } else {
        show_warnings(report, output);
    }
    fclose(output);
}

// ---- files ----

static time_t mtime_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_mtime : 0;
}

static void mkdir_p(const char *path)
{
    char buffer[PATH_MAX_LEN];
    snprintf(buffer, sizeof buffer, "%s", path);
    for (char *p = buffer + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buffer, 0755);
            *p = '/';
        }
    }
    mkdir(buffer, 0755);
}

static void list_files(FileList *list, const char *directory, const char *extension)
{
    DIR *dir = opendir(directory);
    if (dir == NULL) {
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t name_len = strlen(entry->d_name);
        size_t ext_len = strlen(extension);
        if (name_len <= ext_len || strcmp(entry->d_name + name_len - ext_len, extension) != 0) {
            continue;
        }
        if (list->count >= MAX_FILES) {
            die("too many files in a directory; raise MAX_FILES in tools/build.c");
        }
        snprintf(list->items[list->count++], PATH_MAX_LEN, "%s/%s", directory, entry->d_name);
    }
    closedir(dir);
}

static time_t newest_of(const FileList *files)
{
    time_t newest = 0;
    for (size_t i = 0; i < files->count; i++) {
        time_t t = mtime_of(files->items[i]);
        newest = t > newest ? t : newest;
    }
    return newest;
}

// ---- dependencies ----

static const char *const UP_TO_DATE = "up to date";

// deps.lock pins each dependency by the `modern-c hash` of its directory:
// SHA-256 over each file's relative path, a NUL, the hex SHA-256 of its
// content and a newline, in byte order of path, skipping .DS_Store and, at the
// top, .git and what the dependency's own build creates, deps/, out/ and nob.
// This copy of SHA-256 is libmc's, since this program builds libmc and cannot
// link it.

enum { SHA256_LEN = 32, SHA256_BLOCK_LEN = 64, SHA256_HEX_LEN = 2 * SHA256_LEN };

typedef struct {
    uint32_t state[8];
    uint64_t length;
    uint8_t buffer[SHA256_BLOCK_LEN];
    size_t buffered;
} Sha256;

static const uint32_t SHA256_ROUND_CONSTANTS[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotate_right(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256_transform(Sha256 *hash, const uint8_t block[SHA256_BLOCK_LEN])
{
    uint32_t w[64];
    for (size_t i = 0; i < 16; i++) {
        w[i] = (uint32_t)block[i * 4] << 24 | (uint32_t)block[i * 4 + 1] << 16 | (uint32_t)block[i * 4 + 2] << 8 |
               block[i * 4 + 3];
    }
    for (size_t i = 16; i < 64; i++) {
        uint32_t s0 = rotate_right(w[i - 15], 7) ^ rotate_right(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotate_right(w[i - 2], 17) ^ rotate_right(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t v[8];
    memcpy(v, hash->state, sizeof v);
    for (size_t i = 0; i < 64; i++) {
        uint32_t s1 = rotate_right(v[4], 6) ^ rotate_right(v[4], 11) ^ rotate_right(v[4], 25);
        uint32_t choice = (v[4] & v[5]) ^ (~v[4] & v[6]);
        uint32_t t1 = v[7] + s1 + choice + SHA256_ROUND_CONSTANTS[i] + w[i];
        uint32_t s0 = rotate_right(v[0], 2) ^ rotate_right(v[0], 13) ^ rotate_right(v[0], 22);
        uint32_t majority = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
        memmove(v + 1, v, 7 * sizeof *v);
        v[4] += t1;
        v[0] = t1 + s0 + majority;
    }
    for (size_t i = 0; i < 8; i++) {
        hash->state[i] += v[i];
    }
}

static void sha256_init(Sha256 *hash)
{
    static const uint32_t initial[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    memcpy(hash->state, initial, sizeof initial);
    hash->length = 0;
    hash->buffered = 0;
}

static void sha256_update(Sha256 *hash, const void *data, size_t len)
{
    const uint8_t *bytes = data;
    hash->length += len;
    while (len > 0) {
        size_t take = SHA256_BLOCK_LEN - hash->buffered < len ? SHA256_BLOCK_LEN - hash->buffered : len;
        memcpy(hash->buffer + hash->buffered, bytes, take);
        hash->buffered += take;
        bytes += take;
        len -= take;
        if (hash->buffered == SHA256_BLOCK_LEN) {
            sha256_transform(hash, hash->buffer);
            hash->buffered = 0;
        }
    }
}

static void sha256_final_hex(Sha256 *hash, char hex[SHA256_HEX_LEN + 1])
{
    uint64_t bits = hash->length * 8;
    uint8_t padding[SHA256_BLOCK_LEN + 8] = { 0x80 };
    size_t pad_len = hash->buffered < 56 ? 56 - hash->buffered : SHA256_BLOCK_LEN + 56 - hash->buffered;
    for (size_t i = 0; i < 8; i++) {
        padding[pad_len + i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha256_update(hash, padding, pad_len + 8);
    for (size_t i = 0; i < 8; i++) {
        snprintf(hex + i * 8, 9, "%08x", hash->state[i]);
    }
}

static bool hash_file(const char *path, char hex[SHA256_HEX_LEN + 1])
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    Sha256 hash;
    sha256_init(&hash);
    uint8_t chunk[16384];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, file)) > 0) {
        sha256_update(&hash, chunk, n);
    }
    fclose(file);
    sha256_final_hex(&hash, hex);
    return true;
}

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} PathList;

static void path_list_add(PathList *list, const char *path)
{
    if (list->count == list->capacity) {
        list->capacity = list->capacity == 0 ? 256 : list->capacity * 2;
        list->items = realloc(list->items, list->capacity * sizeof *list->items);
    }
    if (list->items == NULL || (list->items[list->count] = strdup(path)) == NULL) {
        die("out of memory");
    }
    list->count++;
}

static void list_tree(PathList *list, const char *root, const char *relative)
{
    static const char *const SKIPPED_AT_TOP[] = { ".git", "deps", "out", "nob" };
    char directory[PATH_MAX_LEN];
    snprintf(directory, sizeof directory, "%s/%s", root, relative);
    DIR *dir = opendir(directory);
    struct dirent *entry;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        bool skipped = strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".DS_Store") == 0;
        for (size_t i = 0; relative[0] == '\0' && i < sizeof SKIPPED_AT_TOP / sizeof *SKIPPED_AT_TOP; i++) {
            skipped = skipped || strcmp(name, SKIPPED_AT_TOP[i]) == 0;
        }
        if (skipped) {
            continue;
        }
        char child[PATH_MAX_LEN];
        snprintf(child, sizeof child, "%s%s%s", relative, relative[0] == '\0' ? "" : "/", name);
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", root, child);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            list_tree(list, root, child);
        } else if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            path_list_add(list, child);
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
}

static int compare_paths(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// tree_hash stores the deps.lock hash of root; a missing root hashes as an empty one.
static void tree_hash(const char *root, char out[LOCK_HASH_LEN])
{
    PathList files = { 0 };
    list_tree(&files, root, "");
    qsort(files.items, files.count, sizeof *files.items, compare_paths);
    Sha256 hash;
    sha256_init(&hash);
    for (size_t i = 0; i < files.count; i++) {
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", root, files.items[i]);
        char file_hex[SHA256_HEX_LEN + 1] = { 0 };
        hash_file(path, file_hex);
        sha256_update(&hash, files.items[i], strlen(files.items[i]) + 1);
        sha256_update(&hash, file_hex, SHA256_HEX_LEN);
        sha256_update(&hash, "\n", 1);
        free(files.items[i]);
    }
    free(files.items);
    char hex[SHA256_HEX_LEN + 1];
    sha256_final_hex(&hash, hex);
    snprintf(out, LOCK_HASH_LEN, "sha256:%s", hex);
}

typedef struct {
    char name[128];
    char version[128];
    char url[PATH_MAX_LEN];
    char hash[LOCK_HASH_LEN];
} Locked;

// read_lock reads the line of name in the deps.lock at path.
static Locked read_lock(const Report *report, const char *path, const char *name)
{
    FILE *lock = fopen(path, "r");
    char line[2 * PATH_MAX_LEN];
    Locked locked = { 0 };
    while (lock != NULL && fgets(line, sizeof line, lock) != NULL) {
        if (line[0] != '#' && sscanf(line, "%127s %127s %1023s %71s", locked.name, locked.version, locked.url,
                                     locked.hash) == 4 &&
            strcmp(locked.name, name) == 0) {
            fclose(lock);
            return locked;
        }
    }
    if (lock != NULL) {
        fclose(lock);
    }
    fail(report, NULL, "%s needs a line for %s: <name> <version> <url> sha256:<hash>", path, name);
}

static void remove_tree(const Report *report, const char *path)
{
    Command command = { 0 };
    command_push(&command, "rm");
    command_push(&command, "-rf");
    command_push(&command, path);
    run_command(report, &command, NULL);
}

// only_entry stores the path of the one entry of directory, or fails.
static void only_entry(const Report *report, const char *directory, char *out)
{
    DIR *dir = opendir(directory);
    struct dirent *entry;
    size_t count = 0;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] != '.') {
            snprintf(out, PATH_MAX_LEN, "%s/%s", directory, entry->d_name);
            count++;
        }
    }
    if (dir != NULL) {
        closedir(dir);
    }
    if (count != 1) {
        fail(report, NULL, "the archive unpacked in %s must hold one top-level directory", directory);
    }
}

// fetch_dependency makes <parent>/<name> match the line of name in the
// deps.lock at lock, downloading the archive when it does not.
static const char *fetch_dependency(const Report *report, const char *lock, const char *name, const char *parent)
{
    Locked locked = read_lock(report, lock, name);
    char directory[PATH_MAX_LEN];
    snprintf(directory, sizeof directory, "%s/%s", parent, name);
    char actual[LOCK_HASH_LEN];
    tree_hash(directory, actual);
    if (strcmp(actual, locked.hash) == 0) {
        return UP_TO_DATE;
    }
    char staging[PATH_MAX_LEN];
    char archive_path[PATH_MAX_LEN];
    snprintf(staging, sizeof staging, "out/fetch/%s", name);
    snprintf(archive_path, sizeof archive_path, "out/fetch/%s.tar.gz", name);
    remove_tree(report, staging);
    mkdir_p(staging);
    Command download = { 0 };
    command_push(&download, "curl");
    command_push(&download, "-fsSL");
    command_push(&download, "-o");
    command_push(&download, archive_path);
    command_push(&download, locked.url);
    run_command(report, &download, NULL);
    Command unpack = { 0 };
    command_push(&unpack, "tar");
    command_push(&unpack, "-xzf");
    command_push(&unpack, archive_path);
    command_push(&unpack, "-C");
    command_push(&unpack, staging);
    run_command(report, &unpack, NULL);
    char unpacked[PATH_MAX_LEN];
    only_entry(report, staging, unpacked);
    tree_hash(unpacked, actual);
    if (strcmp(actual, locked.hash) != 0) {
        fail(report, NULL, "%s holds %s,\nbut %s says %s. Correct that line if the archive is the right one.",
             locked.url, actual, lock, locked.hash);
    }
    mkdir_p(parent);
    remove_tree(report, directory);
    if (rename(unpacked, directory) != 0) {
        fail(report, NULL, "cannot move %s to %s: %s", unpacked, directory, strerror(errno));
    }
    remove_tree(report, "out/fetch");
    return NULL;
}

static const char *fetch_libtui(Report *report, const Build *build)
{
    return fetch_dependency(report, "deps.lock", "libtui", "deps");
}

// fetch_libmc fetches the libmc libtui's own deps.lock pins: a program links
// one libmc, the one libtui is built for.
static const char *fetch_libmc(Report *report, const Build *build)
{
    return fetch_dependency(report, "deps/libtui/deps.lock", "libmc", "deps/libtui/deps");
}

// ---- building ----

// host_compiler is $CC when set, so one checkout can build with clang and gcc.
static const char *host_compiler(void)
{
    return env_set("CC") ? getenv("CC") : "cc";
}

static void push_compiler(Command *command, const Build *build)
{
    if (build->target != NULL) {
        command_push(command, "zig");
        command_push(command, "cc");
        command_push(command, "-target");
        command_push(command, build->target->zig_target);
    } else {
        command_push(command, host_compiler());
    }
}

static void object_path(char *out, const char *obj_dir, const char *source)
{
    char flat[PATH_MAX_LEN];
    snprintf(flat, sizeof flat, "%s", source);
    for (char *p = flat; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '_';
        }
    }
    flat[strlen(flat) - 2] = '\0';
    snprintf(out, PATH_MAX_LEN, "%s/%s.o", obj_dir, flat);
}

// push_compile_command pushes what shapes the output besides its input: not
// the files, nor the colour of the diagnostics.
static void push_compile_command(Command *command, const Build *build)
{
    push_compiler(command, build);
    command_push_many(command, WARNING_FLAGS, sizeof WARNING_FLAGS / sizeof *WARNING_FLAGS);
    if (build->release) {
        command_push_many(command, RELEASE_FLAGS, sizeof RELEASE_FLAGS / sizeof *RELEASE_FLAGS);
    } else {
        command_push_many(command, DEBUG_FLAGS, sizeof DEBUG_FLAGS / sizeof *DEBUG_FLAGS);
    }
    command_push_many(command, INCLUDE_FLAGS, sizeof INCLUDE_FLAGS / sizeof *INCLUDE_FLAGS);
}

static void push_diagnostics_color(const Report *report, Command *command)
{
    if (report->color) {
        command_push(command, "-fdiagnostics-color=always");
    }
}

static bool file_holds(const char *path, const char *text)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return false;
    }
    size_t len = strlen(text);
    size_t at = 0;
    bool same = true;
    int c;
    while (same && (c = fgetc(file)) != EOF) {
        same = at < len && (char)c == text[at++];
    }
    fclose(file);
    return same && at == len;
}

static void write_text(const Report *report, const char *path, const char *text)
{
    FILE *file = fopen(path, "w");
    if (file == NULL || fputs(text, file) < 0 || fclose(file) != 0) {
        fail(report, NULL, "cannot write %s: %s", path, strerror(errno));
    }
}

// fingerprint describes what shapes the dependencies' objects: the compiler's
// version, the compile commands and deps.lock.
static void fingerprint(const Build *build, char *out, size_t size)
{
    Command command = { 0 };
    push_compiler(&command, build);
    command_push(&command, "--version");
    command_push(&command, "2>/dev/null");
    char version_command[FINGERPRINT_LEN];
    command_text(&command, version_command, sizeof version_command);
    char version[FINGERPRINT_LEN / 4] = "";
    FILE *pipe = popen(version_command, "r");
    if (pipe != NULL) {
        version[fread(version, 1, sizeof version - 1, pipe)] = '\0';
        pclose(pipe);
    }
    Command commands = { 0 };
    push_compile_command(&commands, build);
    char flags[FINGERPRINT_LEN / 4];
    command_text(&commands, flags, sizeof flags);
    char lock[FINGERPRINT_LEN / 4] = "";
    FILE *file = fopen("deps.lock", "r");
    if (file != NULL) {
        lock[fread(lock, 1, sizeof lock - 1, file)] = '\0';
        fclose(file);
    }
    snprintf(out, size, "%s%s\n%s", version, flags, lock);
}

// discard_stale_objects removes the objects when the fingerprint changed since they were built.
static void discard_stale_objects(const Report *report, const Build *build)
{
    char current[FINGERPRINT_LEN];
    fingerprint(build, current, sizeof current);
    char path[PATH_MAX_LEN];
    snprintf(path, sizeof path, "%s/fingerprint", build->out_dir);
    if (file_holds(path, current)) {
        return;
    }
    remove_tree(report, build->obj_dir);
    mkdir_p(build->obj_dir);
    write_text(report, path, current);
}

// build_libmc runs libmc's own build program in LIBMC_DIR, which fetches
// libmc's dependencies and builds its library incrementally: with sanitizers
// for debug builds, and for every target at once for cross builds.
static const char *build_libmc(Report *report, const Build *build)
{
    char script[PATH_MAX_LEN];
    snprintf(script, sizeof script, "cd %s && { test -x nob || cc tools/build.c -o nob; } && ./nob %s", LIBMC_DIR,
             build->target != NULL ? "cross" : build->release ? "release" : "build");
    Command command = { 0 };
    command_push(&command, "sh");
    command_push(&command, "-c");
    command_push(&command, script);
    char ignored[NOTE_LEN];
    run_command(report, &command, ignored);
    return NULL;
}

// compile reports whether source had changed since object was built.
static bool compile(const Report *report, Command command, const char *source, const char *object)
{
    if (mtime_of(object) > mtime_of(source)) {
        return false;
    }
    push_diagnostics_color(report, &command);
    command_push(&command, "-c");
    command_push(&command, source);
    command_push(&command, "-o");
    command_push(&command, object);
    run_command(report, &command, NULL);
    return true;
}

static void archive(const Report *report, const Build *build, const FileList *objects)
{
    remove(build->libtui);
    Command command = { 0 };
    if (build->target != NULL) {
        command_push(&command, "zig");
    }
    command_push(&command, "ar");
    command_push(&command, "rcs");
    command_push(&command, build->libtui);
    for (size_t i = 0; i < objects->count; i++) {
        command_push(&command, objects->items[i]);
    }
    run_command(report, &command, NULL);
}

static const char *compile_libtui(Report *report, const Build *build)
{
    mkdir_p(build->obj_dir);
    discard_stale_objects(report, build);
    Command command = { 0 };
    push_compile_command(&command, build);
    FileList sources = { 0 };
    list_files(&sources, "deps/libtui/src", ".c");
    FileList objects = { 0 };
    report->total = sources.count;
    for (size_t i = 0; i < sources.count; i++) {
        char *object = objects.items[objects.count++];
        object_path(object, build->obj_dir, sources.items[i]);
        compile(report, command, sources.items[i], object);
        report->progress++;
    }
    if (mtime_of(build->libtui) >= newest_of(&objects)) {
        return UP_TO_DATE;
    }
    archive(report, build, &objects);
    return NULL;
}

// compile_unit compiles source, which includes the rest of the program, and
// links it as binary, every time: nothing tracks which headers it includes.
static void compile_unit(const Report *report, const Build *build, const char *source, const char *binary)
{
    Command command = { 0 };
    push_compile_command(&command, build);
    push_diagnostics_color(report, &command);
    command_push(&command, source);
    command_push(&command, build->libtui);
    command_push(&command, build->libmc);
    command_push(&command, "-lpthread");
    command_push(&command, "-lm");
    command_push(&command, "-o");
    command_push(&command, binary);
    run_command(report, &command, NULL);
}

static const char *compile_program(Report *report, const Build *build)
{
    compile_unit(report, build, "src/main.c", build->binary);
    return NULL;
}

static const char *compile_tests(Report *report, const Build *build)
{
    compile_unit(report, build, "tests/test_ov.c", TESTS);
    return NULL;
}

// ---- commands ----

static const char *run_tests(Report *report, const Build *build)
{
    Command command = { 0 };
    command_push(&command, TESTS);
    run_command(report, &command, report->note);
    return NULL;
}

static const char *check_contract(Report *report, const Build *build)
{
    const char *home = getenv("HOME");
    char checker[PATH_MAX_LEN];
    snprintf(checker, sizeof checker, "%s/.agents/tools/modern-c/modern-c", home == NULL ? "" : home);
    Command command = { 0 };
    command_push(&command, "ruby");
    command_push(&command, checker);
    command_push(&command, "check");
    command_push(&command, ".");
    run_command(report, &command, report->note);
    return NULL;
}

static const char *install_program(Report *report, const Build *build)
{
    Command make_dir = { 0 };
    command_push(&make_dir, "install");
    command_push(&make_dir, "-d");
    command_push(&make_dir, build->install_dir);
    run_command(report, &make_dir, NULL);
    Command copy = { 0 };
    command_push(&copy, "install");
    command_push(&copy, "-m");
    command_push(&copy, "755");
    command_push(&copy, PROGRAM);
    command_push(&copy, build->installed);
    run_command(report, &copy, NULL);
    return NULL;
}

static const char *uninstall_program(Report *report, const Build *build)
{
    if (access(build->installed, F_OK) != 0) {
        return "not there";
    }
    Command command = { 0 };
    command_push(&command, "rm");
    command_push(&command, "-f");
    command_push(&command, build->installed);
    run_command(report, &command, NULL);
    return NULL;
}

static const char *remove_output(Report *report, const Build *build)
{
    remove_tree(report, "out");
    remove_tree(report, PROGRAM);
    return NULL;
}

static const char *rebuild_self(Report *report, const Build *build)
{
    Command command = { 0 };
    command_push(&command, "cc");
    command_push(&command, "tools/build.c");
    command_push(&command, "-o");
    command_push(&command, report->program);
    run_command(report, &command, NULL);
    return NULL;
}

static void rebuild_self_if_needed(Report *report, char **argv)
{
    if (mtime_of("tools/build.c") <= mtime_of(report->program)) {
        return;
    }
    add_step(report, NULL, rebuild_self, "Rebuild nob");
    run_steps(report);
    execv(report->program, argv);
    fprintf(stderr, "%serror:%s cannot restart %s: %s. Run it again.\n", paint(report, RED), paint(report, RESET),
            report->program, strerror(errno));
    exit(1);
}

static void configure(Build *build, bool release, const Target *target)
{
    build->release = release;
    build->target = target;
    const char *flavor = release ? "release" : "debug";
    char variant[64];
    snprintf(variant, sizeof variant, "%s%s%s", target != NULL ? target->name : "", target != NULL ? "/" : "", flavor);
    snprintf(build->out_dir, sizeof build->out_dir, "out/%s", variant);
    snprintf(build->obj_dir, sizeof build->obj_dir, "out/%s/obj", variant);
    snprintf(build->libmc, sizeof build->libmc, "%s/out/%s/libmc.a", LIBMC_DIR, variant);
    snprintf(build->libtui, sizeof build->libtui, "out/%s/libtui.a", variant);
    if (target == NULL) {
        snprintf(build->binary, sizeof build->binary, "%s", PROGRAM);
    } else {
        snprintf(build->binary, sizeof build->binary, "out/%s/%s", variant, PROGRAM);
    }
}

// locate_install sets $DESTDIR$PREFIX/bin and the binary's path in it.
// PREFIX defaults to ~/.local; DESTDIR stages the install for packaging.
static void locate_install(const Report *report, Build *build)
{
    if (!env_set("PREFIX") && !env_set("HOME")) {
        fprintf(stderr, "%serror:%s set PREFIX or HOME to %s\n", paint(report, RED), paint(report, RESET),
                report->command);
        exit(2);
    }
    const char *destdir = env_set("DESTDIR") ? getenv("DESTDIR") : "";
    const char *prefix = env_set("PREFIX") ? getenv("PREFIX") : getenv("HOME");
    snprintf(build->install_dir, PATH_MAX_LEN, "%s%s%s/bin", destdir, prefix, env_set("PREFIX") ? "" : "/.local");
    snprintf(build->installed, PATH_MAX_LEN, "%s/%s", build->install_dir, PROGRAM);
}

static void plan_fetch(Report *report)
{
    add_step(report, NULL, fetch_libtui, "Fetch libtui");
    add_step(report, NULL, fetch_libmc, "Fetch libmc");
}

static void plan_program(Report *report, const Build *release)
{
    add_step(report, release, build_libmc, "Build libmc");
    add_step(report, release, compile_libtui, "Compile libtui");
    add_step(report, release, compile_program, "Compile %s", PROGRAM);
}

static void plan_tests(Report *report, const Build *debug)
{
    add_step(report, debug, build_libmc, "Build libmc with sanitizers");
    add_step(report, debug, compile_libtui, "Compile libtui with sanitizers");
    add_step(report, debug, compile_tests, "Compile tests");
    add_step(report, debug, run_tests, "Run tests");
}

static void plan_cross(Report *report, Build cross[TARGET_COUNT])
{
    add_step(report, &cross[0], build_libmc, "Build libmc for every target");
    for (size_t i = 0; i < TARGET_COUNT; i++) {
        add_step(report, &cross[i], compile_libtui, "Compile libtui for %s", TARGETS[i].name);
        add_step(report, &cross[i], compile_program, "Compile %s for %s", PROGRAM, TARGETS[i].name);
    }
}

typedef struct {
    Build debug;
    Build release;
    Build cross[TARGET_COUNT];
} Builds;

// plan adds the steps of the command, or none when there is no such command.
static void plan(Report *report, Builds *builds)
{
    const char *command = report->command;
    Build *release = &builds->release;
    configure(&builds->debug, false, NULL);
    configure(release, true, NULL);
    for (size_t i = 0; i < TARGET_COUNT; i++) {
        configure(&builds->cross[i], true, &TARGETS[i]);
    }

    if (strcmp(command, "clean") == 0) {
        add_step(report, release, remove_output, "Remove out/ and %s", PROGRAM);
    } else if (strcmp(command, "uninstall") == 0) {
        locate_install(report, release);
        add_step(report, release, uninstall_program, "Remove %s", release->installed);
    } else if (strcmp(command, "build") == 0) {
        plan_fetch(report);
        plan_program(report, release);
    } else if (strcmp(command, "install") == 0) {
        locate_install(report, release);
        plan_fetch(report);
        plan_program(report, release);
        add_step(report, release, install_program, "Install %s", release->installed);
    } else if (strcmp(command, "test") == 0) {
        plan_fetch(report);
        plan_tests(report, &builds->debug);
    } else if (strcmp(command, "cross") == 0) {
        plan_fetch(report);
        plan_cross(report, builds->cross);
    } else if (strcmp(command, "check") == 0 || strcmp(command, "ci") == 0) {
        plan_fetch(report);
        add_step(report, NULL, check_contract, "Check modern-c contract"); // it compares deps/ with deps.lock
        plan_tests(report, &builds->debug);
        if (strcmp(command, "ci") == 0) {
            plan_program(report, release);
            plan_cross(report, builds->cross);
        }
    }
}

[[noreturn]] static void usage_error(const Report *report, const char *problem, const char *argument)
{
    fprintf(stderr, "%serror:%s %s '%s'. Run ./nob --help for the commands.\n%s", paint(report, RED),
            paint(report, RESET), problem, argument, USAGE);
    exit(2);
}

static bool has_flag(int argc, char **argv, const char *flag)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], flag) == 0) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    Report report = { .program = argv[0], .command = "build", .started = now_seconds() };
    report.verbose = has_flag(argc, argv, "--verbose");
    detect_terminal(&report, has_flag(argc, argv, "--no-color"));
    rebuild_self_if_needed(&report, argv);

    if (has_flag(argc, argv, "-h") || has_flag(argc, argv, "--help")) {
        printf("%s%s", USAGE, HELP);
        return 0;
    }
    const char *operands[2] = { NULL, NULL };
    size_t count = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "--no-color") == 0) {
            continue;
        }
        if (argv[i][0] == '-') {
            usage_error(&report, "unknown flag", argv[i]);
        }
        if (count == 2) {
            usage_error(&report, "unexpected argument", argv[i]);
        }
        operands[count++] = argv[i];
    }
    report.command = count > 0 ? operands[0] : report.command;

    if (strcmp(report.command, "hash") == 0) {
        if (operands[1] == NULL) {
            usage_error(&report, "a directory must follow", "hash");
        }
        char hash[LOCK_HASH_LEN];
        tree_hash(operands[1], hash);
        printf("%s\n", hash);
        return 0;
    }

    Builds builds = { 0 };
    plan(&report, &builds);
    if (report.step_count == 0) {
        usage_error(&report, "unknown command", report.command);
    }
    if (operands[1] != NULL) {
        usage_error(&report, "unexpected argument", operands[1]);
    }
    run_steps(&report);
    fprintf(stderr, "%s%s succeeded%s: %zu done, %zu skipped in %.1fs\n", paint(&report, GREEN), report.command,
            paint(&report, RESET), report.step_count - report.skipped, report.skipped, now_seconds() - report.started);
    return 0;
}
