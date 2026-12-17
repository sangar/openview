#include <assert.h>
#include <limits.h>
#include <stdarg.h>

#include "mc/term/ansi.h"
#include "mc/term/spinner.h"
#include "mc/text/utf8.h"
#include "tui/canvas.h"
#include "tui/element.h"
#include "tui/hints.h"
#include "tui/input.h"
#include "tui/list.h"
#include "tui/session.h"
#include "tui/text.h"

// The screen view: the listeners in a list that stays up to date, the process
// of one of them in a pane above it on enter, and a line of keys, notices or
// the filter below.

enum {
    MIN_WIDTH = 40,
    MIN_HEIGHT = 10,
    WIDE_WIDTH = 72, // what the hints need to show in full
    HELP_WIDTH = 70,
    INSPECT_MIN_ROWS = 8,
    LIST_MIN_ROWS = 5,
    LIST_MARGIN = 2,
    MARKER_WIDTH = 2,
    PROCESS_MIN_WIDTH = 8,
    FILTER_BYTES = 128,
    NOTICE_MS = 3000,
    GLYPH_CURSOR = 0x2588, // █
};

// Ink is a colour and its attributes. The view is drawn at COLOR_DEPTH_16,
// where these are exactly the terminal's own colours, so the user's theme
// picks their shades.
typedef struct Ink {
    Rgb color;
    uint8_t attrs;
} Ink;

static const Ink PLAIN = { .attrs = ATTR_DEFAULT_FG };
static const Ink STRONG = { .attrs = ATTR_DEFAULT_FG | ATTR_BOLD };
static const Ink MUTED = { .attrs = ATTR_DEFAULT_FG | ATTR_DIM };
static const Ink RED = { .color = { 205, 0, 0 }, .attrs = ATTR_BOLD };
static const Ink GREEN = { .color = { 0, 205, 0 } };
static const Ink YELLOW = { .color = { 205, 205, 0 } };
static const Ink MAGENTA = { .color = { 205, 0, 205 } };
static const Ink CYAN = { .color = { 0, 205, 205 } };
static const Rgb BLACK = { 0, 0, 0 };
static const Rgb WHITE = { 229, 229, 229 };

typedef enum SortKey {
    SORT_PORT,
    SORT_PROTOCOL,
    SORT_ADDRESS,
    SORT_PID,
    SORT_PROCESS,
    SORT_USER,
    SORT_CONNECTIONS,
    SORT_CONTAINER,
    SORT_COUNT,
} SortKey;

typedef struct Column {
    const char *title;
    int width; // at most, for the address; 0 takes the width the others leave
    bool right;
} Column;

static const Column COLUMNS[SORT_COUNT] = {
    [SORT_PORT] = { "port", 7, true },
    [SORT_PROTOCOL] = { "proto", 7, false },
    [SORT_ADDRESS] = { "address", 24, false },
    [SORT_PID] = { "pid", 8, true },
    [SORT_PROCESS] = { "process", 0, false },
    [SORT_USER] = { "user", 12, false },
    [SORT_CONNECTIONS] = { "conns", 8, true },
    [SORT_CONTAINER] = { "container", 18, false },
};

// Columns is where each column is in a row; a hidden one has no width.
typedef struct Columns {
    int x[SORT_COUNT];
    int width[SORT_COUNT];
} Columns;

// Label is text an element borrows, kept here until it is replaced.
typedef struct Label {
    Arena *arena;
    String text;
} Label;

typedef struct Detail {
    String label;
    String text;
    Ink ink;
} Detail;

// Details are labelled texts below each other, wrapped in width columns.
typedef struct Details {
    Detail *items;
    size_t count;
    size_t capacity;
    Ink label_ink;
    int label_width;
    int width;
} Details;

typedef enum Ending { END_NONE, END_QUIT, END_INTERRUPTED } Ending;

typedef struct View {
    Arena *scratch;
    Tui *ui;
    Watcher *watcher;
    Ending ending;

    // data holds listeners, rows and inspection, and is replaced by each
    // update; nullptr before the first. rows are the listeners the filter keeps.
    Arena *data;
    Listeners listeners;
    size_t *rows;
    size_t row_count;
    Inspection inspection;
    Arena *docker;
    ContainerPorts containers;
    bool shows_containers;
    int address_width;

    Watched watched;
    SortKey sort;
    bool reverse;
    TuiText filter;
    Target target;
    Signal signal;

    Element list;
    Element inspect;
    Element inspect_details;
    Element hints;
    Element notice;
    Element filter_box;
    Element help;
    Element help_details;
    Element confirm;

    Details process;
    Details keys; // what help shows, one of the two below
    Details list_keys;
    Details inspect_keys;
    const TuiHint *list_hints;
    const TuiHint *inspecting_hints;
    const TuiHint *inspect_hints;
    const TuiHint *hints_shown;
    Label list_title;
    Label list_info;
    Label inspect_title;
    Label question;
    Label notice_text;
    bool notice_is_error;
    int64_t notice_until_ms;
} View;

// ---- text ----

// printable is text with each control character and malformed byte shown as �,
// so that what a process calls itself cannot style or clear the screen.
static String printable(Arena *arena, String text)
{
    StringBuilder shown = str_builder_create(arena, text.len + 1);
    for (size_t at = 0; at < text.len;) {
        size_t start = at;
        uint32_t codepoint;
        utf8_decode(text, &at, &codepoint);
        bool control = codepoint < 0x20 || (codepoint >= 0x7f && codepoint < 0xa0) || codepoint == 0xfffd;
        str_builder_append(&shown, control ? S("\uFFFD") : str_slice(text, start, at));
    }
    return str_builder_finish(&shown);
}

// fit cuts text to columns, ending in an ellipsis when it does not fit.
static String fit(Arena *arena, String text, int columns)
{
    if (unicode_width(text) <= (size_t)columns) {
        return text;
    }
    return str_concat(arena, ansi_truncate(text, (size_t)columns - 1), S("…"));
}

static void label_replace(Label *label, String text)
{
    arena_reset(label->arena);
    label->text = str_copy(label->arena, text);
}

// border_label puts text on the border of element with set, one of
// element_set_title and element_set_info, which would compare a new text with
// the old one they borrowed.
static void border_label(Label *label, Element element, void (*set)(Element element, String text, TuiColor color),
                         String text)
{
    if (!str_equal(label->text, text)) {
        set(element, (String) { 0 }, (TuiColor) { 0 });
        label_replace(label, text);
        set(element, label->text, (TuiColor) { 0 });
    }
}

[[gnu::format(printf, 3, 4)]] static void show_notice(View *view, bool is_error, const char *format, ...)
{
    ArenaMark mark = arena_mark(view->scratch);
    va_list args;
    va_start(args, format);
    label_replace(&view->notice_text, printable(view->scratch, str_format_va(view->scratch, format, args)));
    va_end(args);
    view->notice_is_error = is_error;
    view->notice_until_ms = is_error ? INT64_MAX : tui_now_ms(view->ui) + NOTICE_MS;
    element_invalidate(view->notice, WORK_PAINT);
    arena_release(mark);
}

static void clear_notice(View *view)
{
    label_replace(&view->notice_text, (String) { 0 });
    view->notice_until_ms = INT64_MAX;
}

static bool has_focus(const View *view, Element element)
{
    return element_equal(tui_focused(view->ui), element);
}

static void focus(Element element)
{
    Error focused = element_focus(element, nullptr);
    assert(focused == ERR_OK);
}

static void present(Element element)
{
    Error presented = tui_present(element, nullptr);
    assert(presented == ERR_OK);
}

static bool is_char(const Event *event, uint32_t codepoint)
{
    return event->key == KEY_CHAR && !event->ctrl && !event->alt && event->codepoint == codepoint;
}

static bool is_ctrl(const Event *event, uint32_t codepoint)
{
    return event->key == KEY_CHAR && event->ctrl && event->codepoint == codepoint;
}

// ---- rows ----

static int compare_numbers(int64_t a, int64_t b)
{
    return (a > b) - (a < b);
}

static int compare_by(SortKey key, const Listener *a, const Listener *b)
{
    switch (key) {
    case SORT_PORT:
        return compare_numbers(a->port, b->port);
    case SORT_PROTOCOL:
        return compare_numbers(a->protocol, b->protocol);
    case SORT_ADDRESS:
        return str_compare(a->host, b->host);
    case SORT_PID:
        return compare_numbers(a->pid, b->pid);
    case SORT_PROCESS:
        return unicode_compare_norwegian_ignore_case(a->name, b->name);
    case SORT_USER:
        return unicode_compare_norwegian_ignore_case(a->user, b->user);
    case SORT_CONNECTIONS:
        return compare_numbers((int64_t)a->connections, (int64_t)b->connections);
    case SORT_CONTAINER:
        return unicode_compare_norwegian_ignore_case(a->container, b->container);
    case SORT_COUNT:
        break;
    }
    return 0;
}

static int compare_rows(const void *context, const void *a, const void *b)
{
    const View *view = context;
    const Listener *left = &view->listeners.items[*(const size_t *)a];
    const Listener *right = &view->listeners.items[*(const size_t *)b];
    int order = compare_by(view->sort, left, right);
    if (order == 0) {
        order = compare_listeners(nullptr, left, right);
    }
    return view->reverse ? -order : order;
}

static bool is_same_listener(const Listener *a, const Listener *b)
{
    return a->pid == b->pid && a->port == b->port && a->protocol == b->protocol && str_equal(a->host, b->host);
}

static const Listener *selected(const View *view)
{
    return view->row_count > 0 ? &view->listeners.items[view->rows[tui_list_selected(view->list)]] : nullptr;
}

// arrange_rows filters and sorts the rows, and reports whether keep, which
// may be nullptr, is still shown and so stays selected.
static bool arrange_rows(View *view, const Listener *keep)
{
    ArenaMark mark = arena_mark(view->scratch);
    String filter = unicode_lower(view->scratch, unicode_nfc(view->scratch, tui_text_string(&view->filter)));
    view->row_count = 0;
    for (size_t i = 0; i < view->listeners.count; i++) {
        if (listener_matches(view->scratch, &view->listeners.items[i], filter)) {
            view->rows[view->row_count++] = i;
        }
    }
    sort_stable(view->scratch, view->rows, view->row_count, sizeof *view->rows, compare_rows, view);
    arena_release(mark);
    tui_list_set_count(view->list, view->row_count);
    element_invalidate(view->list, WORK_PAINT);
    for (size_t i = 0; keep != nullptr && i < view->row_count; i++) {
        if (is_same_listener(&view->listeners.items[view->rows[i]], keep)) {
            tui_list_select(view->list, i);
            return true;
        }
    }
    return false;
}

static void sort_by(View *view, SortKey key, bool reverse)
{
    view->sort = key;
    view->reverse = reverse;
    arrange_rows(view, selected(view));
}

// ---- the list ----

static int sum_of(const int widths[SORT_COUNT])
{
    int sum = 0;
    for (int key = 0; key < SORT_COUNT; key++) {
        sum += widths[key];
    }
    return sum;
}

// columns_in places the columns in a row of width, the process column taking
// what the others leave. The container column shows only when a listener has
// a container; it and others give way on narrow screens.
static Columns columns_in(const View *view, int width)
{
    Columns columns;
    for (int key = 0; key < SORT_COUNT; key++) {
        columns.width[key] = COLUMNS[key].width;
    }
    columns.width[SORT_ADDRESS] = view->address_width;
    columns.width[SORT_CONTAINER] = view->shows_containers ? COLUMNS[SORT_CONTAINER].width : 0;
    int room = width - MARKER_WIDTH;
    static const SortKey GIVE_WAY[] = { SORT_CONTAINER, SORT_USER, SORT_CONNECTIONS, SORT_PROTOCOL, SORT_PID };
    for (size_t i = 0; i < countof(GIVE_WAY) && room - sum_of(columns.width) < PROCESS_MIN_WIDTH; i++) {
        columns.width[GIVE_WAY[i]] = 0;
    }
    columns.width[SORT_PROCESS] = room - sum_of(columns.width);
    int x = MARKER_WIDTH;
    for (int key = 0; key < SORT_COUNT; key++) {
        columns.x[key] = x;
        x += columns.width[key];
    }
    return columns;
}

static void draw_cell(Canvas *canvas, Arena *scratch, const Columns *columns, int key, String text, Ink ink)
{
    int room = columns->width[key] - 1;
    if (room < 1) {
        return;
    }
    String shown = fit(scratch, text, room);
    int indent = COLUMNS[key].right ? room - (int)unicode_width(shown) : 0;
    canvas_text(canvas, columns->x[key] + indent, 0, shown, ink.color, ink.attrs);
}

static void paint_header(Canvas *canvas, const void *state)
{
    const View *view = state;
    Columns columns = columns_in(view, canvas_size(canvas).width);
    ArenaMark mark = arena_mark(view->scratch);
    for (int key = 0; key < SORT_COUNT; key++) {
        bool sorted = (SortKey)key == view->sort;
        const char *arrow = !sorted ? "" : view->reverse ? "↓" : "↑";
        draw_cell(canvas, view->scratch, &columns, key, str_format(view->scratch, "%s%s", COLUMNS[key].title, arrow),
                  sorted ? STRONG : MUTED);
    }
    arena_release(mark);
}

// paint_row paints a listener, over a bar while it is selected in the focused list.
static void paint_row(Canvas *canvas, size_t row, bool is_selected, const void *state)
{
    const View *view = state;
    const Listener *listener = &view->listeners.items[view->rows[row]];
    int width = canvas_size(canvas).width;
    Columns columns = columns_in(view, width);
    ArenaMark mark = arena_mark(view->scratch);
    Arena *arena = view->scratch;
    const struct {
        String text;
        Ink ink;
    } cells[SORT_COUNT] = {
        [SORT_PORT] = { str_format(arena, "%d", listener->port), STRONG },
        [SORT_PROTOCOL] = { S(protocol_name(listener->protocol)), MUTED },
        [SORT_ADDRESS] = { address_text(arena, listener->host, listener->port), listener->exposed ? YELLOW : CYAN },
        [SORT_PID] = { listener->pid == 0 ? S("-") : str_format(arena, "%d", listener->pid), MUTED },
        [SORT_PROCESS] = { printable(arena, process_text(listener)), listener->pid == 0 ? MUTED : STRONG },
        [SORT_USER] = { listener->user, MUTED },
        [SORT_CONNECTIONS] = { str_format(arena, "%zu", listener->connections),
                               listener->connections > 0 ? GREEN : MUTED },
        [SORT_CONTAINER] = { listener->container, MAGENTA },
    };
    bool barred = is_selected && has_focus(view, view->list);
    if (barred) {
        screen_paint(canvas_screen(canvas), (Rect) { 0, 0, width, 1 }, WHITE);
    }
    if (is_selected) {
        canvas_text(canvas, 0, 0, S(">"), BLACK, barred ? ATTR_BOLD : STRONG.attrs);
    }
    for (int key = 0; key < SORT_COUNT; key++) {
        Ink ink = barred ? (Ink) { BLACK, cells[key].ink.attrs & ATTR_BOLD } : cells[key].ink;
        draw_cell(canvas, arena, &columns, key, cells[key].text, ink);
    }
    arena_release(mark);
}

// paint_empty says why the list is empty.
static void paint_empty(Canvas *canvas, const void *state)
{
    const View *view = state;
    if (view->row_count > 0) {
        return;
    }
    ArenaMark mark = arena_mark(view->scratch);
    String filter = tui_text_string(&view->filter);
    String reason;
    if (view->data == nullptr) {
        int64_t now_ms = tui_now_ms(view->ui);
        canvas_animate_at(canvas, now_ms + SPINNER_DOTS.interval_ms);
        reason = str_concat(view->scratch, spinner_frame(SPINNER_DOTS, now_ms), S(" Reading the ports…"));
    } else if (filter.len > 0) {
        reason = str_format(view->scratch, "No ports match “%.*s”. Esc clears the filter.", (int)filter.len, filter.data);
    } else if (process_user_id() == 0) {
        reason = S("Nothing is listening.");
    } else {
        reason = S("Nothing ov can read is listening. sudo ov shows every process.");
    }
    TuiSize size = canvas_size(canvas);
    screen_wrapped(canvas_screen(canvas), (Rect) { MARKER_WIDTH, 2, size.width - 2 * MARKER_WIDTH, size.height - 2 }, 0,
                   reason, (TextStyle) { .attrs = PLAIN.attrs });
    arena_release(mark);
}

// header_event sorts by the column whose title is clicked, or turns its order round.
static bool header_event(Element self, const Event *event, void *state)
{
    View *view = state;
    if (event->key != KEY_MOUSE || event->mouse != MOUSE_PRESS || event->mouse_button != 0) {
        return false;
    }
    Columns columns = columns_in(view, element_bounds(self).width);
    for (int key = 0; key < SORT_COUNT; key++) {
        if (event->x >= columns.x[key] && event->x < columns.x[key] + columns.width[key]) {
            sort_by(view, (SortKey)key, (SortKey)key == view->sort && !view->reverse);
        }
    }
    return true;
}

static void sort_step(View *view, int step)
{
    Columns columns = columns_in(view, element_bounds(view->list).width - 2);
    int key = (int)view->sort;
    do {
        key = (key + step + SORT_COUNT) % SORT_COUNT;
    } while (columns.width[key] == 0);
    sort_by(view, (SortKey)key, false);
}

// ---- details ----

static int text_columns(const Details *details)
{
    int columns = details->width - details->label_width - 2;
    return columns > 1 ? columns : 1;
}

static TuiSize measure_details(const void *state)
{
    const Details *details = state;
    int rows = 0;
    for (size_t i = 0; i < details->count; i++) {
        rows += wrapped_rows(details->items[i].text, text_columns(details));
    }
    return (TuiSize) { 0, rows };
}

static void paint_details(Canvas *canvas, const void *state)
{
    const Details *details = state;
    int y = 0;
    for (size_t i = 0; i < details->count; i++) {
        const Detail *detail = &details->items[i];
        canvas_text(canvas, 1, y, detail->label, details->label_ink.color, details->label_ink.attrs);
        Rect rect = { 1 + details->label_width, y, text_columns(details), canvas_size(canvas).height - y };
        y += screen_wrapped(canvas_screen(canvas), rect, 0, detail->text,
                            (TextStyle) { .fg = detail->ink.color, .attrs = detail->ink.attrs });
    }
}

static void set_details_width(Element element, Details *details, int width)
{
    if (details->width != width) {
        details->width = width;
        element_invalidate(element, WORK_LAYOUT);
    }
}

// scroll_event scrolls a pane of details by the keys that move the list.
static bool scroll_event(Element self, const Event *event)
{
    int rows = element_bounds(self).height - 2;
    int page = rows > 1 ? rows - 1 : 1;
    int half = rows > 1 ? rows / 2 : 1;
    int at = element_scroll(self);
    if (event->key == KEY_UP || is_char(event, 'k')) {
        at -= 1;
    } else if (event->key == KEY_DOWN || is_char(event, 'j')) {
        at += 1;
    } else if (event->key == KEY_PAGE_UP) {
        at -= page;
    } else if (event->key == KEY_PAGE_DOWN) {
        at += page;
    } else if (is_ctrl(event, 'u')) {
        at -= half;
    } else if (is_ctrl(event, 'd')) {
        at += half;
    } else if (event->key == KEY_HOME || is_char(event, 'g')) {
        at = 0;
    } else if (event->key == KEY_END || is_char(event, 'G')) {
        at = INT_MAX;
    } else {
        return false;
    }
    element_set_scroll(self, at);
    return true;
}

// ---- the process ----

static void add_detail(View *view, const char *label, String text, Ink ink)
{
    if (text.len == 0) {
        return;
    }
    Details *details = &view->process;
    details->items = arena_grow(view->data, details->items, &details->capacity, details->count, sizeof *details->items);
    details->items[details->count++] = (Detail) { S(label), printable(view->data, text), ink };
}

static void describe_found(View *view, const Inspection *inspection)
{
    Arena *arena = view->data;
    const ProcessInfo *info = &inspection->info;
    StringList ports = { 0 };
    for (size_t i = 0; i < view->listeners.count; i++) {
        const Listener *listener = &view->listeners.items[i];
        if (listener->pid == info->pid) {
            strlist_push(arena, &ports, address_text(arena, listener->host, listener->port));
        }
    }
    String command = str_join(arena, info->arguments, S(" "));
    add_detail(view, "command", command.len > 0 ? command : info->name, STRONG);
    add_detail(view, "directory", info->working_directory, PLAIN);
    add_detail(view, "process",
               str_format(arena, "pid %d · parent %d · group %d · user %.*s", info->pid, info->parent_pid,
                          info->group_id, (int)inspection->user.len, inspection->user.data),
               PLAIN);
    add_detail(view, "ports", str_join(arena, ports, S("  ")), CYAN);
    add_detail(view, "files", str_format(arena, "%zu open", inspection->files.count), PLAIN);
    for (size_t i = 0; i < inspection->files.count; i++) {
        add_detail(view, "", inspection->files.items[i], MUTED);
    }
}

// describe_inspected fills the process pane from the last update, which may be
// of the process it showed before.
static void describe_inspected(View *view)
{
    Details *details = &view->process;
    details->items = nullptr;
    details->count = 0;
    details->capacity = 0;
    int pid = view->watched.inspect_pid;
    if (pid == 0) {
        return;
    }
    const Inspection *inspection = &view->inspection;
    String name = S("process");
    if (inspection->pid != pid) {
        add_detail(view, "", str_format(view->data, "Reading process %d…", pid), PLAIN);
    } else if (!inspection->found) {
        add_detail(view, "", str_format(view->data, "Process %d has exited.", pid), PLAIN);
    } else {
        name = printable(view->data, inspection->info.name);
        describe_found(view, inspection);
    }
    border_label(&view->inspect_title, view->inspect, element_set_title,
                 str_format(view->data, "%.*s · %d", (int)name.len, name.data, pid));
    element_invalidate(view->inspect_details, WORK_LAYOUT);
}

static void watch(View *view)
{
    if (view->watcher != nullptr) {
        watcher_watch(view->watcher, view->watched);
    }
}

static void close_inspect(View *view)
{
    focus(view->list);
    element_set_hidden(view->inspect, true);
    view->watched.inspect_pid = 0;
    watch(view);
}

// readable_selected is the selected listener when its process can be read,
// or nullptr after saying that it cannot.
static const Listener *readable_selected(View *view)
{
    const Listener *listener = selected(view);
    if (listener != nullptr && listener->pid == 0) {
        show_notice(view, true, "ov cannot read the process on port %d; try sudo ov", listener->port);
        return nullptr;
    }
    return listener;
}

static void toggle_inspect(Element list, size_t row, void *state)
{
    View *view = state;
    const Listener *listener = readable_selected(view);
    if (listener == nullptr) {
        return;
    }
    if (listener->pid == view->watched.inspect_pid) {
        close_inspect(view);
        return;
    }
    view->watched.inspect_pid = listener->pid;
    element_set_hidden(view->inspect, false);
    element_set_scroll(view->inspect, 0);
    describe_inspected(view);
    watch(view);
}

static bool inspect_event(Element self, const Event *event, void *state)
{
    return scroll_event(self, event);
}

// ---- what the watcher read ----

static void find_containers(View *view)
{
    name_containers(view->listeners, &view->containers);
    view->shows_containers = false;
    for (size_t i = 0; i < view->listeners.count; i++) {
        view->shows_containers = view->shows_containers || view->listeners.items[i].container.len > 0;
    }
    if (!view->shows_containers && view->sort == SORT_CONTAINER) {
        view->sort = SORT_PORT;
    }
}

// fit_addresses makes the address column as wide as its longest address and
// a gap of two, up to its width in COLUMNS.
static void fit_addresses(View *view)
{
    size_t widest = strlen(COLUMNS[SORT_ADDRESS].title);
    for (size_t i = 0; i < view->listeners.count; i++) {
        const Listener *listener = &view->listeners.items[i];
        ArenaMark mark = arena_mark(view->scratch);
        widest = max_size(widest, address_text(view->scratch, listener->host, listener->port).len);
        arena_release(mark);
    }
    view->address_width = (int)min_size(widest + 2, (size_t)COLUMNS[SORT_ADDRESS].width);
}

static void show_listeners(View *view, const Update *update)
{
    const Listener *keep = selected(view);
    Arena *previous = view->data;
    view->data = update->arena;
    view->listeners = update->listeners;
    view->inspection = update->inspection;
    view->rows = arena_push(view->data, arena_size_mul(view->listeners.count + 1, sizeof *view->rows));
    find_containers(view);
    fit_addresses(view);
    arrange_rows(view, keep);
    describe_inspected(view);
    arena_destroy(previous);
}

static void show_containers(View *view, const Update *update)
{
    Arena *previous = view->docker;
    view->docker = update->arena;
    view->containers = update->containers;
    find_containers(view);
    arrange_rows(view, selected(view));
    arena_destroy(previous);
}

static void show_update(View *view, const Update *update)
{
    switch (update->kind) {
    case UPDATE_LISTENERS:
        show_listeners(view, update);
        return;
    case UPDATE_CONTAINERS:
        show_containers(view, update);
        return;
    case UPDATE_SIGNALLED:
    case UPDATE_FAILURE:
        show_notice(view, update->kind == UPDATE_FAILURE, "%.*s", (int)update->text.len, update->text.data);
        arena_destroy(update->arena);
        return;
    }
}

// ---- dialogs ----

static bool help_event(Element self, const Event *event, void *state)
{
    if (event->key == KEY_ESCAPE || event->key == KEY_ENTER || is_char(event, 'q') || is_char(event, '?')) {
        tui_dismiss(self.owner);
        return true;
    }
    return scroll_event(self, event);
}

// show_help lists the keys of the focused pane.
static void show_help(View *view)
{
    view->keys = has_focus(view, view->inspect) ? view->inspect_keys : view->list_keys;
    element_set_scroll(view->help, 0);
    element_invalidate(view->help_details, WORK_LAYOUT);
    present(view->help);
}

static void ask(View *view, Signal signal)
{
    const Listener *listener = readable_selected(view);
    if (listener == nullptr) {
        return;
    }
    view->signal = signal;
    view->target = (Target) { .pid = listener->pid, .group_id = listener->group_id, .port = listener->port };
    size_t len = min_size(listener->name.len, sizeof view->target.name - 1);
    memcpy(view->target.name, listener->name.data, len);
    ArenaMark mark = arena_mark(view->scratch);
    String name = printable(view->scratch, S(view->target.name));
    label_replace(&view->question,
                  str_format(view->scratch, "Send %s to %.*s (%d) on port %d? [y/N]", signal_name(signal), (int)name.len,
                             name.data, listener->pid, listener->port));
    arena_release(mark);
    present(view->confirm);
}

static void send_confirmed(View *view, bool group)
{
    tui_dismiss(view->ui);
    if (view->watcher != nullptr) {
        watcher_request(view->watcher, (Request) { .kind = REQUEST_SIGNAL, .target = view->target,
                                                   .signal = view->signal, .group = group });
    }
}

static bool confirm_event(Element self, const Event *event, void *state)
{
    View *view = state;
    if (is_char(event, 'y') || is_char(event, 'Y')) {
        send_confirmed(view, false);
        return true;
    }
    if (view->signal == SIGNAL_STOP && is_char(event, 'g')) {
        send_confirmed(view, true);
        return true;
    }
    if (event->key == KEY_ESCAPE || event->key == KEY_ENTER || is_char(event, 'n') || is_char(event, 'N') ||
        is_char(event, 'q')) {
        tui_dismiss(view->ui);
        return true;
    }
    return false;
}

static int question_rows(const View *view, int columns)
{
    return wrapped_rows(view->question.text, columns) + (view->signal == SIGNAL_STOP ? 1 : 0);
}

static void paint_confirm(Canvas *canvas, const void *state)
{
    const View *view = state;
    TuiSize size = canvas_size(canvas);
    int rows = screen_wrapped(canvas_screen(canvas), (Rect) { 1, 0, size.width - 2, size.height }, 0,
                              view->question.text, (TextStyle) { .attrs = STRONG.attrs });
    if (view->signal == SIGNAL_STOP) {
        canvas_text(canvas, 1, rows, S("g signals its whole process group"), PLAIN.color, PLAIN.attrs);
    }
}

// ---- the filter ----

// paint_filter draws the row of text the cursor is on. The cursor is a block
// after the text or an underline on a character, so that it shows without colour.
static void paint_filter(Canvas *canvas, const void *state)
{
    const View *view = state;
    ArenaMark mark = arena_mark(view->scratch);
    int x = canvas_text(canvas, 0, 0, S("Filter: "), STRONG.color, STRONG.attrs);
    String text = tui_text_string(&view->filter);
    TuiTextLayout layout = tui_text_layout(view->scratch, text, view->filter.cursor, canvas_size(canvas).width - x - 1);
    TuiTextRow row = layout.rows[layout.cursor_row];
    canvas_text(canvas, x, 0, str_slice(text, row.start, row.end), PLAIN.color, PLAIN.attrs);
    x += layout.cursor_column;
    Cell *cursor = screen_cell(canvas_screen(canvas), x, 0);
    if (cursor != nullptr && cursor->glyph != ' ') {
        cursor->attrs |= ATTR_UNDERLINE;
    } else {
        canvas_glyph(canvas, x, 0, GLYPH_CURSOR, PLAIN.color, PLAIN.attrs);
    }
    arena_release(mark);
}

static void show_filter(View *view, bool shown)
{
    element_set_hidden(view->filter_box, !shown);
    focus(shown ? view->filter_box : view->list);
}

static void clear_filter(View *view)
{
    tui_text_clear(&view->filter);
    arrange_rows(view, selected(view));
}

static bool edit_filter(TuiText *filter, const Event *event)
{
    if (event->key == KEY_PASTE) {
        (void)tui_text_paste(filter, input_paste_text(event->raw), false);
        return true;
    }
    if (is_ctrl(event, 'u')) {
        tui_text_delete(filter, 0, filter->cursor);
        return true;
    }
    return tui_text_key(filter, event) != TUI_TEXT_IGNORED;
}

static bool filter_event(Element self, const Event *event, void *state)
{
    View *view = state;
    if (event->key == KEY_ESCAPE) {
        clear_filter(view);
    }
    if (event->key == KEY_ESCAPE || event->key == KEY_ENTER || event->key == KEY_TAB || event->key == KEY_BACKTAB) {
        show_filter(view, false);
        return true;
    }
    if (event->key == KEY_UP || event->key == KEY_DOWN) {
        return tui_list_move(view->list, event->key == KEY_UP ? TUI_LIST_UP : TUI_LIST_DOWN);
    }
    if (!edit_filter(&view->filter, event)) {
        return false;
    }
    if (!arrange_rows(view, selected(view))) {
        tui_list_select(view->list, 0);
    }
    element_invalidate(self, WORK_PAINT);
    return true;
}

// ---- keys ----

static const char *const LIST_KEYS[][2] = {
    { "↑ ↓  j k", "move" },
    { "g G  home end", "first, last" },
    { "pgup pgdn", "page; ctrl-u ctrl-d half a page" },
    { "enter", "inspect the process, again to close it" },
    { "tab  shift-tab", "next, previous pane" },
    { "x", "send SIGTERM, after asking; g there signals the group" },
    { "X", "send SIGKILL, after asking" },
    { "/", "filter by any column" },
    { "← →", "sort by another column" },
    { "R", "reverse the sort" },
    { "u", "show UDP too" },
    { "esc", "close the process, then clear the filter" },
    { "click, wheel", "select; a column title sorts, the selected row inspects" },
    { "ctrl-z", "suspend" },
    { "q  ctrl-c", "quit" },
};

static const char *const INSPECT_KEYS[][2] = {
    { "↑ ↓  j k", "scroll" },
    { "g G  home end", "top, bottom" },
    { "pgup pgdn", "page; ctrl-u ctrl-d half a page" },
    { "tab  shift-tab", "back to the ports" },
    { "esc", "close the process" },
    { "ctrl-z", "suspend" },
    { "q  ctrl-c", "quit" },
};

// The hints of each pane. A narrow screen leaves out the first NARROW_SKIPS.
enum { NARROW_SKIPS = 3 };

static const char *const LIST_HINTS[][2] = {
    { "↑↓", "move" }, { "enter", "inspect" }, { "q", "quit" }, { "x", "stop" },
    { "X", "kill" },  { "/", "filter" },      { "?", "help" },
};
static const char *const INSPECTING_HINTS[][2] = {
    { "↑↓", "move" },  { "enter", "inspect" }, { "tab", "pane" }, { "x", "stop" },
    { "/", "filter" }, { "esc", "close" },     { "?", "help" },
};
static const char *const INSPECT_HINTS[][2] = {
    { "↑↓", "scroll" }, { "pgdn", "page" }, { "g G", "ends" }, { "tab", "ports" },
    { "esc", "close" }, { "q", "quit" },    { "?", "help" },
};
enum { HINT_COUNT = countof(LIST_HINTS) };
static_assert(countof(INSPECTING_HINTS) == HINT_COUNT && countof(INSPECT_HINTS) == HINT_COUNT);

static const TuiHint *hints_of(Arena *arena, const char *const (*pairs)[2])
{
    TuiHint *hints = arena_push(arena, HINT_COUNT * sizeof *hints);
    for (size_t i = 0; i < HINT_COUNT; i++) {
        hints[i] = (TuiHint) { S(pairs[i][0]), S(pairs[i][1]) };
    }
    return hints;
}

static Details keys_of(Arena *arena, const char *const (*pairs)[2], size_t count)
{
    Detail *items = arena_push(arena, arena_size_mul(count, sizeof *items));
    for (size_t i = 0; i < count; i++) {
        items[i] = (Detail) { S(pairs[i][0]), S(pairs[i][1]), PLAIN };
    }
    return (Details) { .items = items, .count = count, .label_ink = STRONG, .label_width = 16 };
}

static void half_page(View *view, int direction)
{
    size_t half = (size_t)element_bounds(view->list).height / 2;
    size_t at = tui_list_selected(view->list);
    tui_list_select(view->list, direction > 0 ? at + half : at > half ? at - half : 0);
}

static bool list_key(View *view, const Event *event)
{
    if (is_ctrl(event, 'u') || is_ctrl(event, 'd')) {
        half_page(view, is_ctrl(event, 'u') ? -1 : 1);
    } else if (event->key == KEY_LEFT || event->key == KEY_RIGHT) {
        sort_step(view, event->key == KEY_LEFT ? -1 : 1);
    } else if (is_char(event, 'R')) {
        sort_by(view, view->sort, !view->reverse);
    } else if (is_char(event, 'u')) {
        view->watched.include_udp = !view->watched.include_udp;
        watch(view);
    } else if (is_char(event, 'x')) {
        ask(view, SIGNAL_STOP);
    } else if (is_char(event, 'X')) {
        ask(view, SIGNAL_KILL);
    } else if (is_char(event, '/')) {
        show_filter(view, true);
    } else {
        return false;
    }
    return true;
}

// workspace_event takes the keys the focused pane left.
static bool workspace_event(Element self, const Event *event, void *state)
{
    View *view = state;
    if (has_focus(view, view->list) && list_key(view, event)) {
        return true;
    }
    if (event->key == KEY_ESCAPE) {
        if (view->watched.inspect_pid != 0) {
            close_inspect(view);
        } else {
            clear_filter(view);
        }
    } else if (is_char(event, '?')) {
        show_help(view);
    } else if (is_char(event, 'q')) {
        view->ending = END_QUIT;
    } else {
        return false;
    }
    return true;
}

// view_handle applies one event and returns whether it was taken. An error
// stays until a key is pressed.
static bool view_handle(View *view, const Event *event)
{
    if (view->notice_is_error && event->key != KEY_UNKNOWN) {
        clear_notice(view);
    }
    if (is_ctrl(event, 'c')) {
        view->ending = END_INTERRUPTED;
        return true;
    }
    return tui_dispatch(view->ui, view->scratch, event);
}

// ---- drawing ----

static void paint_notice(Canvas *canvas, const void *state)
{
    const View *view = state;
    ArenaMark mark = arena_mark(view->scratch);
    int x = view->notice_is_error ? canvas_text(canvas, 0, 0, S("error: "), RED.color, RED.attrs) : 0;
    canvas_text(canvas, x, 0, fit(view->scratch, view->notice_text.text, canvas_size(canvas).width - x), PLAIN.color,
                PLAIN.attrs);
    arena_release(mark);
}

static int min_int(int a, int b)
{
    return a < b ? a : b;
}

static void place_dialog(Element dialog, int columns, int rows, TuiSize screen)
{
    int width = columns + 2;
    int height = min_int(rows + 2, screen.height - 2);
    element_set_frame(dialog, (Rect) { (screen.width - width) / 2, (screen.height - height) / 2, width, height });
}

static void place(View *view, TuiSize screen)
{
    int body = screen.height - 1;
    int top = 0;
    if (view->watched.inspect_pid != 0) {
        int wanted = screen.height * 2 / 5;
        top = min_int(wanted > INSPECT_MIN_ROWS ? wanted : INSPECT_MIN_ROWS, body - LIST_MIN_ROWS);
    }
    element_set_frame(view->inspect, (Rect) { 0, 0, screen.width, top });
    element_set_frame(view->list, (Rect) { 0, top, screen.width, body - top });
    const Element footer[] = { view->hints, view->notice, view->filter_box };
    for (size_t i = 0; i < countof(footer); i++) {
        element_set_frame(footer[i], (Rect) { 1, body, screen.width - 2, 1 });
    }
    set_details_width(view->inspect_details, &view->process, screen.width - 2);

    int most = screen.width - 4;
    int help_columns = min_int(HELP_WIDTH, most);
    set_details_width(view->help_details, &view->keys, help_columns);
    place_dialog(view->help, help_columns, measure_details(&view->keys).height, screen);
    int question_columns = min_int((int)unicode_width(view->question.text) + 2, most);
    place_dialog(view->confirm, question_columns, question_rows(view, question_columns - 2), screen);
}

static void arrange_footer(View *view, int width)
{
    bool filtering = !element_hidden(view->filter_box);
    bool noticing = view->notice_text.text.len > 0;
    element_set_hidden(view->notice, filtering || !noticing);
    element_set_hidden(view->hints, filtering || noticing || element_is_live(tui_presented(view->ui)));
    const TuiHint *hints = has_focus(view, view->inspect)     ? view->inspect_hints
                           : view->watched.inspect_pid != 0 ? view->inspecting_hints
                                                              : view->list_hints;
    size_t skips = width < WIDE_WIDTH ? NARROW_SKIPS : 0;
    if (view->hints_shown != hints + skips) {
        view->hints_shown = hints + skips;
        tui_hints_set(view->hints, view->hints_shown, HINT_COUNT - skips);
    }
}

// label_list puts on the list's border what it lists and where the selection is.
static void label_list(View *view)
{
    ArenaMark mark = arena_mark(view->scratch);
    String filter = fit(view->scratch, tui_text_string(&view->filter), MIN_WIDTH / 4);
    String title = view->watched.include_udp ? S("ports · tcp+udp") : S("ports");
    if (filter.len > 0) {
        title = str_format(view->scratch, "%.*s · “%.*s”", (int)title.len, title.data, (int)filter.len, filter.data);
    }
    String info = { 0 };
    if (view->row_count > 0) {
        info = str_format(view->scratch, "%zu/%zu", tui_list_selected(view->list) + 1, view->row_count);
    }
    border_label(&view->list_title, view->list, element_set_title, title);
    border_label(&view->list_info, view->list, element_set_info, info);
    arena_release(mark);
}

static void draw_too_small(Screen *screen, TuiSize size)
{
    char text[64];
    snprintf(text, sizeof text, "Terminal too small: need %d×%d, have %d×%d", MIN_WIDTH, MIN_HEIGHT, size.width,
             size.height);
    Rect all = { 0, 0, size.width, size.height };
    screen_paint_default(screen, all, BLACK);
    screen_wrapped(screen, all, 0, S(text), (TextStyle) { .attrs = PLAIN.attrs });
}

// view_draw brings screen up to date.
static void view_draw(Screen *screen, void *context)
{
    View *view = context;
    TuiSize size = { screen_width(screen), screen_height(screen) };
    if (size.width < MIN_WIDTH || size.height < MIN_HEIGHT) {
        draw_too_small(screen, size);
        element_invalidate(tui_root(view->ui), WORK_PAINT);
        return;
    }
    place(view, size);
    arrange_footer(view, size.width);
    label_list(view);
    tui_frame(view->ui, view->scratch, screen);
}

// ---- the tree ----

static void add(Element parent, Element child)
{
    Error added = element_add(parent, child, nullptr);
    assert(added == ERR_OK);
}

static Element attach(Element parent, ElementSpec spec)
{
    Element element = element_create(parent.owner, spec);
    add(parent, element);
    return element;
}

static Element attach_details(Element parent, Details *details)
{
    return attach(parent, (ElementSpec) { .height = tui_fit(), .state = details,
                                          .ops = { .measure = measure_details, .paint = paint_details } });
}

static void attach_list(View *view, Element workspace)
{
    view->list = tui_list_create(view->ui, (ElementSpec) { .border = BORDER_ROUNDED },
                                 (TuiListSpec) { .paint_row = paint_row, .paint_header = paint_header,
                                                 .activate = toggle_inspect, .state = view, .margin = LIST_MARGIN,
                                                 .plain = true });
    add(workspace, view->list);
    attach(view->list, (ElementSpec) { .position = TUI_ABSOLUTE, .pass_through = true, .state = view,
                                       .ops = { .paint = paint_empty } });
    attach(view->list, (ElementSpec) { .position = TUI_ABSOLUTE, .height = tui_cells(1), .state = view,
                                       .ops = { .event = header_event } });
}

static void attach_dialogs(View *view)
{
    Element root = tui_root(view->ui);
    view->help = attach(root, (ElementSpec) { .border = BORDER_ROUNDED, .title = S("keys"), .info = S("esc close"),
                                              .opaque = true, .focusable = true, .scroller = true, .hidden = true,
                                              .ops = { .event = help_event }, .state = view });
    view->help_details = attach_details(view->help, &view->keys);
    view->confirm = attach(root, (ElementSpec) { .border = BORDER_ROUNDED, .title = S("signal"), .opaque = true,
                                                 .focusable = true, .hidden = true, .state = view,
                                                 .ops = { .paint = paint_confirm, .event = confirm_event } });
}

// view_create makes the view in arena, without a watcher. It is drawn in the
// terminal's own colours, or in none at COLOR_DEPTH_NONE.
static View *view_create(Arena *arena, ColorDepth depth, bool include_udp)
{
    View *view = arena_push(arena, sizeof *view);
    *view = (View) {
        .scratch = arena_create(0),
        .ui = tui_create(arena, depth == COLOR_DEPTH_NONE ? COLOR_DEPTH_NONE : COLOR_DEPTH_16),
        .watched = { .include_udp = include_udp },
        .filter = { .bytes = arena_push(arena, FILTER_BYTES), .capacity = FILTER_BYTES },
        .process = { .label_ink = MUTED, .label_width = 11 },
        .list_keys = keys_of(arena, LIST_KEYS, countof(LIST_KEYS)),
        .inspect_keys = keys_of(arena, INSPECT_KEYS, countof(INSPECT_KEYS)),
        .list_hints = hints_of(arena, LIST_HINTS),
        .inspecting_hints = hints_of(arena, INSPECTING_HINTS),
        .inspect_hints = hints_of(arena, INSPECT_HINTS),
        .notice_until_ms = INT64_MAX,
        .address_width = COLUMNS[SORT_ADDRESS].width,
    };
    memset(view->filter.bytes, 0, FILTER_BYTES);
    Label *labels[] = { &view->list_title, &view->list_info, &view->inspect_title, &view->question, &view->notice_text };
    for (size_t i = 0; i < countof(labels); i++) {
        labels[i]->arena = arena_create(0);
    }
    Element workspace = attach(tui_root(view->ui), (ElementSpec) { .ops = { .event = workspace_event }, .state = view });
    view->inspect = attach(workspace, (ElementSpec) { .border = BORDER_ROUNDED, .info = S("esc close"),
                                                      .focusable = true, .scroller = true, .hidden = true,
                                                      .ops = { .event = inspect_event }, .state = view });
    view->inspect_details = attach_details(view->inspect, &view->process);
    attach_list(view, workspace);
    view->hints = tui_hints_create(view->ui, (ElementSpec) { 0 }, nullptr, 0);
    add(workspace, view->hints);
    view->notice = attach(workspace, (ElementSpec) { .hidden = true, .ops = { .paint = paint_notice }, .state = view });
    view->filter_box = attach(workspace, (ElementSpec) { .hidden = true, .focusable = true, .state = view,
                                                         .ops = { .paint = paint_filter, .event = filter_event } });
    attach_dialogs(view);
    return view;
}

static void view_destroy(View *view)
{
    Arena *const arenas[] = { view->list_title.arena, view->list_info.arena,   view->inspect_title.arena,
                              view->question.arena,   view->notice_text.arena, view->data,
                              view->docker,           view->scratch };
    for (size_t i = 0; i < countof(arenas); i++) {
        arena_destroy(arenas[i]);
    }
}

// ---- run ----

static bool take_event(TuiSession *session, const Event *event, void *context)
{
    View *view = context;
    bool taken = view_handle(view, event);
    if (view->ending != END_NONE) {
        tui_session_quit(session);
    }
    return taken;
}

[[nodiscard]] static Error tick(TuiSession *session, void *context, Err *err)
{
    View *view = context;
    const Update *update;
    while ((update = watcher_take(view->watcher, 0)) != nullptr) {
        show_update(view, update);
    }
    if (tui_now_ms(view->ui) >= view->notice_until_ms) {
        clear_notice(view);
    }
    if (view->notice_until_ms != INT64_MAX) {
        tui_session_wake_at(session, view->notice_until_ms);
    }
    return ERR_OK;
}

static void wake(void *context)
{
    tui_session_wake(context);
}

// tui_run shows the screen view until the user quits. interrupted is whether a
// Ctrl-C or a signal ended it rather than q.
[[nodiscard]] Error tui_run(bool include_udp, bool *interrupted, Err *err)
{
    Arena *arena = arena_create(0);
    TuiSession *session;
    Error error = tui_session_open(arena, (TuiSessionModes) { .mouse = true, .paste = true }, &session, err);
    if (error != ERR_OK) {
        arena_destroy(arena);
        return error;
    }
    View *view = view_create(arena, tui_session_depth(session), include_udp);
    error = watcher_start(view->watched, wake, session, &view->watcher, err);
    if (error == ERR_OK) {
        error = tui_session_run(
            session, view->ui,
            (TuiSessionLoop) { .event = take_event, .tick = tick, .draw = view_draw, .context = view }, err);
        watcher_stop(view->watcher);
    }
    tui_session_close(session);
    *interrupted = view->ending != END_QUIT;
    view_destroy(view);
    arena_destroy(arena);
    return error;
}
