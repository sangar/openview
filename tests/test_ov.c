#include <stdio.h>
#include <string.h>

#include "mc/core/base.h"
#include "mc/platform/platform.h"

#include "ports.c"
#include "cli.c"
#include "watcher.c"
#include "tui.c"

static const char LISTEN_FLAG[] = "--listen";

typedef struct Test {
    Arena *arena;
    unsigned checks;
    unsigned failures;
} Test;

static void check(Test *test, bool ok, const char *what)
{
    test->checks++;
    if (!ok) {
        test->failures++;
        fprintf(stderr, "FAIL %s\n", what);
    }
}

static StringList args_of(Arena *arena, const char *line)
{
    return str_fields(arena, S(line));
}

static void options_parse_reads_each_command(Test *test)
{
    Arena *a = test->arena;
    Options options;
    check(test, options_parse(args_of(a, ""), &options, nullptr) == ERR_OK && options.command == COMMAND_SCREEN,
          "no arguments is the screen");
    check(test, options_parse(args_of(a, ":3000"), &options, nullptr) == ERR_OK && options.command == COMMAND_PORT &&
                    options.port == 3000,
          ":3000 asks who holds port 3000");
    check(test, options_parse(args_of(a, "kill -9 -g :80"), &options, nullptr) == ERR_OK &&
                    options.command == COMMAND_KILL && options.kill_hard && options.kill_group && options.port == 80,
          "kill with flags and a port");
    check(test, options_parse(args_of(a, "kill 1234"), &options, nullptr) == ERR_OK && options.pid == 1234,
          "kill a pid");
    check(test, options_parse(args_of(a, "wait :5432 --closed --timeout 30s"), &options, nullptr) == ERR_OK &&
                    options.wait_closed && options.timeout_ns == 30 * (int64_t)NS_PER_SECOND,
          "wait for a port to close");
    check(test, options_parse(args_of(a, "ports -u --json"), &options, nullptr) == ERR_OK && options.udp && options.json,
          "ports with UDP as JSON");
    const char *const wrong[] = { "kill", ":70000", "wait 1234", "free :80", "ports --bogus", "bogus", "kill 0" };
    for (size_t i = 0; i < countof(wrong); i++) {
        check(test, options_parse(args_of(a, wrong[i]), &options, nullptr) == ERR_INVALID_ARGUMENT, wrong[i]);
    }
}

static void docker_parse_reads_published_ports(Test *test)
{
    String text = S("web\t0.0.0.0:8080->80/tcp, [::]:8080->80/tcp, 443/tcp\n"
                    "db\t127.0.0.1:5432->5432/tcp\n"
                    "dns\t0.0.0.0:8000-8001->8000-8001/udp\n"
                    "quiet\t\n");
    ContainerPorts ports = docker_parse(test->arena, text);
    check(test, ports.count == 5, "two web addresses, db, and two dns ports; unpublished ports left out");
    check(test, str_equal(container_of(&ports, SOCKET_TCP, S("0.0.0.0"), 8080), S("web")), "web on IPv4");
    check(test, str_equal(container_of(&ports, SOCKET_TCP, S("::"), 8080), S("web")), "web on IPv6");
    check(test, container_of(&ports, SOCKET_TCP, S("127.0.0.1"), 8080).len == 0, "not another process on loopback");
    check(test, str_equal(container_of(&ports, SOCKET_UDP, S("0.0.0.0"), 8001), S("dns")), "a port in a range");
    check(test, container_of(&ports, SOCKET_TCP, S("0.0.0.0"), 8001).len == 0, "UDP is not TCP");
}

static void addresses_tell_loopback_from_exposed(Test *test)
{
    check(test, !host_is_exposed(S("127.0.0.1")) && !host_is_exposed(S("::1")), "loopback stays on this machine");
    check(test, host_is_exposed(S("0.0.0.0")) && host_is_exposed(S("::")) && host_is_exposed(S("192.168.1.5")),
          "every interface or a LAN address is reachable");
    check(test, str_equal(address_text(test->arena, S("::"), 80), S("[::]:80")), "IPv6 in brackets");
    check(test, str_equal(address_text(test->arena, S("127.0.0.1"), 80), S("127.0.0.1:80")), "IPv4 as it is");
}

static void filters_match_any_column_ignoring_case(Test *test)
{
    Arena *a = test->arena;
    Listener listener = {
        .host = S("0.0.0.0"), .port = 3000, .pid = 42, .name = S("Bjørn-Server"), .user = S("Åse"),
    };
    check(test, listener_matches(a, &listener, unicode_lower(a, S("BJØRN"))), "a process name, any case");
    check(test, listener_matches(a, &listener, S("åse")), "a user with å");
    check(test, listener_matches(a, &listener, S(":3000")), "the port");
    check(test, !listener_matches(a, &listener, S("postgres")), "something else");
}

static int port_of_address(String address)
{
    size_t colon;
    int port = 0;
    return str_find_last_char(address, ':', &colon) && parse_port(str_slice(address, colon + 1, address.len), &port)
               ? port
               : 0;
}

static void listeners_collect_finds_our_listener(Test *test)
{
    Arena *a = test->arena;
    Err err = { 0 };
    int listener_fd;
    String address;
    check(test, net_listen(S("127.0.0.1:0"), &listener_fd, &err) == ERR_OK, "listen");
    check(test, net_local_address(a, listener_fd, &address, &err) == ERR_OK, "name the listener");
    int port = port_of_address(address);
    int client;
    int accepted;
    check(test, net_connect(S("127.0.0.1"), str_format(a, "%d", port), 1000, &client, &err) == ERR_OK, "connect");
    check(test, net_accept(listener_fd, 1000, &accepted), "accept");

    Listeners listeners;
    check(test, listeners_collect(a, false, &(ContainerPorts) { 0 }, &listeners, &err) == ERR_OK, "collect");
    Listeners ours = listeners_on_port(a, listeners, port);
    check(test, ours.count == 1, "our listener, once");
    if (ours.count == 1) {
        const Listener *listener = &ours.items[0];
        check(test, listener->pid == process_id() && str_equal(listener->name, S("test_ov")), "held by this test");
        check(test, !listener->exposed && listener->connections == 1, "on loopback, with one connection");
        check(test, str_equal(listener->user, user_name(a, process_user_id())), "as us");
    }
    Options who = { .command = COMMAND_PORT, .port = port };
    check(test, run_command(a, &who) == 0, "ov :port finds who holds it");
    Options wait = { .command = COMMAND_WAIT, .port = port, .timeout_ns = 100 * (int64_t)NS_PER_MILLISECOND };
    check(test, run_wait(a, &wait) == 0, "an open port is already open");
    net_close(client);
    net_close(accepted);
    net_close(listener_fd);
    wait.wait_closed = true;
    check(test, run_wait(a, &wait) == 0, "a closed port is already closed");
    wait.wait_closed = false;
    check(test, run_wait(a, &wait) == 1, "waiting for a closed port to open times out");
    check(test, run_command(a, &who) == 1, "ov :port on a free port");
}

static void kill_and_free_do_what_they_say(Test *test)
{
    Arena *a = test->arena;
    const char *const argv[] = { "sleep", "30" };
    int pid;
    check(test, process_spawn_detached(a, strlist_of(a, countof(argv), argv), S(""), &pid, nullptr) == ERR_OK,
          "start a sleep");
    Options kill = { .command = COMMAND_KILL, .pid = pid };
    check(test, run_command(a, &kill) == 0, "kill it");
    int64_t deadline = clock_monotonic_ns() + 5 * (int64_t)NS_PER_SECOND;
    while (process_alive(pid) && clock_monotonic_ns() < deadline) {
        clock_sleep_ms(10);
    }
    check(test, !process_alive(pid), "it is gone");
    check(test, run_command(a, &kill) == 1, "a gone process cannot be killed");
    Listener init = { .pid = 1, .group_id = 1, .name = S("init") };
    check(test, signal_listener(a, &init, SIGNAL_STOP, false, nullptr) == ERR_INVALID_ARGUMENT, "never pid 1");
    check(test, signal_listener(a, &init, SIGNAL_STOP, true, nullptr) == ERR_INVALID_ARGUMENT, "never group 1");
    Options free_port = { .command = COMMAND_FREE };
    check(test, run_command(a, &free_port) == 0, "a free port");
}

// Shown is the screen view on a screen, with what the tests say it watched.
typedef struct Shown {
    Arena *arena;
    View *view;
    Screen *screen;
} Shown;

static void draw(Shown *shown, int width, int height)
{
    if (width != screen_width(shown->screen) || height != screen_height(shown->screen)) {
        screen_resize(shown->screen, width, height);
    }
    view_draw(shown->screen, shown->view);
}

static Shown show(Arena *arena)
{
    Shown shown = { arena, view_create(arena, COLOR_DEPTH_16, false), screen_create(COLOR_DEPTH_16) };
    draw(&shown, 80, 24);
    return shown;
}

static void hide(Shown *shown)
{
    view_destroy(shown->view);
    screen_destroy(shown->screen);
}

// give gives the view what the watcher reads when count listeners are there, and draws.
static void give(Shown *shown, size_t count, const Listener *listeners)
{
    Update *update = update_create(UPDATE_LISTENERS);
    update->listeners = (Listeners) { arena_push(update->arena, count * sizeof *listeners), count };
    memcpy(update->listeners.items, listeners, count * sizeof *listeners);
    show_update(shown->view, update);
    view_draw(shown->screen, shown->view);
}

// press gives the view what a terminal sends for keys, and draws.
static void press(Shown *shown, const char *keys)
{
    String bytes = S(keys);
    while (bytes.len > 0) {
        Event event;
        size_t used;
        input_decode(bytes, true, &event, &used);
        bytes = str_slice(bytes, used, bytes.len);
        view_handle(shown->view, &event);
    }
    view_draw(shown->screen, shown->view);
}

// picture is the screen's characters, each row ended by a newline without the
// spaces before it.
static String picture(Shown *shown)
{
    StringBuilder out = str_builder_create(shown->arena, 4096);
    for (int y = 0; y < screen_height(shown->screen); y++) {
        StringBuilder row = str_builder_create(shown->arena, 256);
        for (int x = 0; x < screen_width(shown->screen); x++) {
            char bytes[UTF8_MAX_BYTES];
            str_builder_append(&row, screen_cell_text(shown->screen, screen_cell(shown->screen, x, y), bytes));
        }
        String line = str_builder_finish(&row);
        while (line.len > 0 && line.data[line.len - 1] == ' ') {
            line.len--;
        }
        str_builder_append(&out, line);
        str_builder_append_char(&out, '\n');
    }
    return str_builder_finish(&out);
}

static bool shows(Shown *shown, const char *text)
{
    return str_contains(picture(shown), S(text));
}

static bool draws(Shown *shown, const char *expected)
{
    String drawn = picture(shown);
    if (!str_equal(drawn, S(expected))) {
        fprintf(stderr, "drawn:\n%.*s", (int)drawn.len, drawn.data);
        return false;
    }
    return true;
}

static const char LISTENERS_PICTURE[] =
    "┏┫ ports ┣━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┫ 1/4 ┣━┓\n"
    "┃   port↑ proto  address             pid process           user          conns ┃\n"
    "┃>     80 tcp    0.0.0.0:80            - ?                 root              0 ┃\n"
    "┃    3000 tcp    127.0.0.1:3000       42 Bjørn-Server      Åse               2 ┃\n"
    "┃    3000 tcp    [::1]:3000           42 Bjørn-Server      Åse               0 ┃\n"
    "┃    5432 tcp    127.0.0.1:5432        7 postgres          postgres          0 ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┃                                                                              ┃\n"
    "┗━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┛\n"
    " ↑↓ move  enter inspect  q quit  x stop  X kill  / filter  ? help\n";

static const char SMALL_PICTURE[] =
    "┏┫ ports ┣━━━━━━━━━━━━━━━━━━━━━┫ 4/4 ┣━┓\n"
    "┃   port↑ address         process      ┃\n"
    "┃      80 0.0.0.0:80      ?            ┃\n"
    "┃    3000 127.0.0.1:3000  Bjørn-Server ┃\n"
    "┃    3000 [::1]:3000      Bjørn-Server ┃\n"
    "┃>   5432 127.0.0.1:5432  postgres     ┃\n"
    "┃                                      ┃\n"
    "┃                                      ┃\n"
    "┗━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━┛\n"
    " x stop  X kill  / filter  ? help\n";

// LISTENERS_HELD are four listeners: one ov cannot read, one process on two
// addresses, and another. fill_listeners puts them in listeners.
enum { LISTENERS_HELD = 4 };

static void fill_listeners(Listener listeners[LISTENERS_HELD])
{
    listeners[0] = (Listener) { .host = S("0.0.0.0"), .port = 80, .user = S("root"), .exposed = true };
    listeners[1] = (Listener) { .host = S("127.0.0.1"), .port = 3000, .pid = 42, .group_id = 42,
                                .name = S("Bjørn-Server"), .user = S("Åse"), .connections = 2 };
    listeners[2] = listeners[1];
    listeners[2].host = S("::1");
    listeners[2].connections = 0;
    listeners[3] = (Listener) { .host = S("127.0.0.1"), .port = 5432, .pid = 7, .group_id = 7, .name = S("postgres"),
                                .user = S("postgres") };
}

static void view_draws_listeners(Test *test)
{
    Shown shown = show(test->arena);
    check(test, shows(&shown, "Reading the ports…"), "the view says what it reads before it has come");
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give(&shown, LISTENERS_HELD, listeners);
    check(test, draws(&shown, LISTENERS_PICTURE), "the listeners at 80x24");
    press(&shown, "G");
    draw(&shown, 40, 10);
    check(test, draws(&shown, SMALL_PICTURE), "at the smallest size columns give way");
    draw(&shown, 39, 10);
    check(test, shows(&shown, "Terminal too small: need 40×10"), "a smaller terminal says what is needed");
    draw(&shown, 40, 10);
    check(test, draws(&shown, SMALL_PICTURE), "the view comes back when there is room again");

    listeners[3].name = S("\x1b[2Jred\xff");
    give(&shown, LISTENERS_HELD, listeners);
    draw(&shown, 80, 24);
    check(test, shows(&shown, "\uFFFD[2Jred\uFFFD"), "control characters in a name are shown, not acted on");
    give(&shown, 0, listeners);
    check(test, shows(&shown, "Nothing"), "an empty list says so");
    hide(&shown);
}

static void selection_stays_on_its_listener(Test *test)
{
    Shown shown = show(test->arena);
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give(&shown, LISTENERS_HELD, listeners);
    press(&shown, "jj");
    give(&shown, LISTENERS_HELD, listeners);
    check(test, shows(&shown, "┫ 3/4 ┣"), "the second address of a process stays selected");
    give(&shown, LISTENERS_HELD - 1, listeners + 1);
    check(test, shows(&shown, "┫ 2/3 ┣") && shows(&shown, "┃>   3000 tcp    [::1]:3000"),
          "also when a listener above it goes away");
    press(&shown, "R");
    check(test, shows(&shown, "port↓") && shows(&shown, "┃>   3000 tcp    [::1]:3000"), "and when the order turns round");
    press(&shown, "\x1b[C");
    check(test, shows(&shown, "proto↑"), "right sorts by the next column");
    hide(&shown);
}

static void view_filters(Test *test)
{
    Shown shown = show(test->arena);
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give(&shown, LISTENERS_HELD, listeners);
    press(&shown, "/BJØq");
    check(test, shows(&shown, " Filter: BJØq█") && shows(&shown, "No ports match “BJØq”. Esc clears the filter."),
          "q is typed, and a filter nothing matches says so");
    press(&shown, "\x7f");
    check(test, shows(&shown, "┤ 1/2 ├") && shows(&shown, "│>   3000 tcp    127.0.0.1:3000"),
          "a filter keeps what matches, whatever the case, and selects the first");
    press(&shown, "\x1b[B\r");
    check(test, shows(&shown, "┫ ports · “BJØ” ┣") && shows(&shown, "┫ 2/2 ┣"),
          "down moves while filtering, and enter keeps the filter");
    press(&shown, "/\x15pg\x17\x1b[200~post\ngres\x1b[201~");
    check(test, shows(&shown, " Filter: post gres█"), "readline's keys edit, and a pasted newline does not end it");
    press(&shown, "\x1b");
    check(test, shows(&shown, "/4 ┣") && shows(&shown, "? help"), "escape clears the filter");
    hide(&shown);
}

// give_containers gives the view what docker ps prints, and draws.
static void give_containers(Shown *shown, const char *printed)
{
    Update *update = update_create(UPDATE_CONTAINERS);
    update->containers = docker_parse(update->arena, str_copy(update->arena, S(printed)));
    show_update(shown->view, update);
    view_draw(shown->screen, shown->view);
}

static void view_names_containers(Test *test)
{
    Shown shown = show(test->arena);
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give_containers(&shown, "blå-db\t127.0.0.1:5432->5432/tcp\n");
    give(&shown, LISTENERS_HELD, listeners);
    draw(&shown, 100, 24);
    check(test, shows(&shown, "container") && shows(&shown, "blå-db"), "a container read before the listeners is named");
    give_containers(&shown, "rød-db\t127.0.0.1:5432->5432/tcp\n");
    check(test, shows(&shown, "rød-db") && !shows(&shown, "blå-db"), "a new container takes over its port");
    give_containers(&shown, "");
    check(test, !shows(&shown, "container"), "the column goes away with the last container");
    hide(&shown);
}

static void view_answers_the_mouse(Test *test)
{
    Shown shown = show(test->arena);
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give(&shown, LISTENERS_HELD, listeners);
    press(&shown, "\x1b[<0;10;6M");
    check(test, shows(&shown, "┃>   5432"), "a click selects the row");
    press(&shown, "\x1b[<0;44;2M");
    check(test, shows(&shown, "process↑"), "a click on a title sorts by it");
    press(&shown, "\x1b[<0;44;2M");
    check(test, shows(&shown, "process↓") && shows(&shown, "┃>   5432"), "and again turns the order round");
    hide(&shown);
}

static void view_asks_before_it_signals(Test *test)
{
    Shown shown = show(test->arena);
    Listener listeners[LISTENERS_HELD];
    fill_listeners(listeners);
    give(&shown, LISTENERS_HELD, listeners);
    press(&shown, "x");
    check(test, shows(&shown, "error: ov cannot read the process on port 80; try sudo ov"),
          "a process ov cannot read is not asked about");
    press(&shown, "jx");
    check(test, shows(&shown, "Send SIGTERM to Bjørn-Server (42) on port 3000? [y/N]") &&
                    shows(&shown, "g signals its whole process group") && !shows(&shown, "error:"),
          "the question names the target, and the error is gone");
    press(&shown, "\r");
    check(test, !shows(&shown, "Send SIGTERM"), "enter is no");
    press(&shown, "X");
    check(test, shows(&shown, "Send SIGKILL to Bjørn-Server (42)") && !shows(&shown, "process group"), "X asks to kill");
    Element list = shown.view->list;
    char long_name[200];
    memset(long_name, 'n', sizeof long_name);
    listeners[1].name = (String) { long_name, sizeof long_name };
    press(&shown, "q");
    give(&shown, LISTENERS_HELD, listeners);
    press(&shown, "X");
    check(test, strlen(shown.view->target.name) < sizeof shown.view->target.name &&
                    element_equal(list, shown.view->list) && shown.view->signal == SIGNAL_KILL,
          "a long name is cut to what a target holds");
    press(&shown, "q?");
    check(test, shows(&shown, "┫ keys ┣") && shows(&shown, "reverse the sort"), "q is no, and ? lists the keys");
    press(&shown, "q");
    check(test, !shows(&shown, "┫ keys ┣") && shown.view->ending == END_NONE, "q closes the keys");
    press(&shown, "q");
    check(test, shown.view->ending == END_QUIT, "q quits");
    press(&shown, "\x03");
    check(test, shown.view->ending == END_INTERRUPTED, "ctrl-c interrupts");
    hide(&shown);
}

static void ignore_ready(void *context)
{
}

// watch_until shows what the watcher reads until the screen shows text.
static bool watch_until(Shown *shown, const char *text)
{
    int64_t deadline = clock_monotonic_ns() + 10 * (int64_t)NS_PER_SECOND;
    while (!shows(shown, text) && clock_monotonic_ns() < deadline) {
        const Update *update = watcher_take(shown->view->watcher, 100);
        if (update != nullptr) {
            show_update(shown->view, update);
            view_draw(shown->screen, shown->view);
        }
    }
    return shows(shown, text);
}

// view_inspects_and_stops_a_process works on a listener of its own: this
// program, run again to listen.
static void view_inspects_and_stops_a_process(Test *test)
{
    Arena *a = test->arena;
    String program;
    int pid;
    check(test, process_executable_path(a, &program, nullptr) == ERR_OK, "find this program");
    const char *const argv[] = { str_cstr(a, program), LISTEN_FLAG };
    check(test, process_spawn_detached(a, strlist_of(a, countof(argv), argv), S(""), &pid, nullptr) == ERR_OK,
          "start a listener");

    Shown shown = show(a);
    check(test, watcher_start(shown.view->watched, ignore_ready, nullptr, &shown.view->watcher, nullptr) == ERR_OK,
          "start the watcher");
    const char *pid_text = str_cstr(a, str_format(a, " %d ", pid));
    check(test, watch_until(&shown, "┃>"), "the watcher reads the listeners");
    press(&shown, str_cstr(a, str_format(a, "/%d\r", pid)));
    check(test, watch_until(&shown, pid_text) && watch_until(&shown, "┫ 1/1 ┣"), "the listener is among them");

    press(&shown, "\r");
    check(test, shows(&shown, "Reading process"), "enter opens the process pane at once");
    check(test, watch_until(&shown, LISTEN_FLAG) && shows(&shown, "│ directory  "), "with its command line and directory");
    press(&shown, "\t");
    check(test, shows(&shown, "┏┫ test_ov · ") && shows(&shown, "tab ports"), "tab moves to the pane");
    press(&shown, "\x1b");
    check(test, !shows(&shown, "command") && shows(&shown, "┫ 1/1 ┣"), "escape closes it");

    press(&shown, "x");
    Target target = shown.view->target;
    press(&shown, "y");
    check(test, watch_until(&shown, "sent SIGTERM to test_ov"), "y stops it, and says so");
    check(test, watch_until(&shown, "No ports match"), "its row goes away");
    watcher_request(shown.view->watcher, (Request) { .kind = REQUEST_SIGNAL, .target = target, .signal = SIGNAL_STOP });
    check(test, watch_until(&shown, "nothing sent"), "a process that no longer holds its port is not signalled");
    int64_t stopping = clock_monotonic_ns();
    watcher_stop(shown.view->watcher);
    check(test, clock_monotonic_ns() - stopping < NS_PER_SECOND, "the watcher stops without waiting for Docker");
    hide(&shown);
}

// listen_until_killed is this program run with LISTEN_FLAG.
static int listen_until_killed(void)
{
    int fd;
    if (net_listen(S("127.0.0.1:0"), &fd, nullptr) != ERR_OK) {
        return 1;
    }
    clock_sleep_ms(60 * 1000);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && str_equal(S(argv[1]), S(LISTEN_FLAG))) {
        return listen_until_killed();
    }
    void (*const tests[])(Test *) = {
        options_parse_reads_each_command,    docker_parse_reads_published_ports,
        addresses_tell_loopback_from_exposed, filters_match_any_column_ignoring_case,
        listeners_collect_finds_our_listener, kill_and_free_do_what_they_say,
        view_draws_listeners,                selection_stays_on_its_listener,
        view_filters,                        view_names_containers,
        view_answers_the_mouse,              view_asks_before_it_signals,
        view_inspects_and_stops_a_process,
    };
    Test test = { 0 };
    for (size_t i = 0; i < countof(tests); i++) {
        test.arena = arena_create(0);
        tests[i](&test);
        arena_destroy(test.arena);
    }
    printf("%s, %u checks\n", test.failures == 0 ? "all tests passed" : "tests failed", test.checks);
    return test.failures == 0 ? 0 : 1;
}
