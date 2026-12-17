#include "mc/concurrency/cancel.h"
#include "mc/concurrency/queue.h"

// The watcher reads what the screen view shows on threads of its own, so that
// neither a slow read nor Docker holds up a key: one reads the listeners every
// second and sends signals, the other asks Docker every five.

enum { REFRESH_MS = 1000, DOCKER_REFRESH_MS = 5000, KILL_REFRESH_MS = 300, TARGET_NAME_BYTES = 64 };

// Target is the listener a signal is for, copied so that a refresh while the
// question is open cannot change it.
typedef struct Target {
    int pid;
    int group_id;
    int port;
    char name[TARGET_NAME_BYTES];
} Target;

// Watched is what to read every second: the listeners, and the process
// inspect_pid unless it is 0.
typedef struct Watched {
    bool include_udp;
    int inspect_pid;
} Watched;

typedef enum RequestKind { REQUEST_WATCH, REQUEST_SIGNAL } RequestKind;

typedef struct Request {
    Arena *arena;
    RequestKind kind;
    Watched watched;
    Target target;
    Signal signal;
    bool group;
} Request;

typedef struct Inspection {
    int pid;
    bool found;
    ProcessInfo info;
    String user;
    StringList files;
} Inspection;

typedef enum UpdateKind { UPDATE_LISTENERS, UPDATE_CONTAINERS, UPDATE_SIGNALLED, UPDATE_FAILURE } UpdateKind;

// Update is one thing the watcher did. Whoever takes it owns arena, which
// holds all of it. UPDATE_LISTENERS has listeners, not yet named after
// containers, and inspection; UPDATE_CONTAINERS has containers; the others
// have text.
typedef struct Update {
    Arena *arena;
    UpdateKind kind;
    Listeners listeners;
    Inspection inspection;
    ContainerPorts containers;
    String text;
} Update;

typedef struct Watcher {
    Arena *arena;
    Queue *requests;
    Queue *updates;
    Cancel cancel;
    void (*ready)(void *context);
    void *context;
    Thread listeners_thread;
    Thread containers_thread;
} Watcher;

static Update *update_create(UpdateKind kind)
{
    Arena *arena = arena_create(0);
    Update *update = arena_push(arena, sizeof *update);
    *update = (Update) { .arena = arena, .kind = kind };
    return update;
}

static void send_update(Watcher *watcher, Update *update)
{
    if (!queue_push(watcher->updates, update)) {
        arena_destroy(update->arena);
        return;
    }
    watcher->ready(watcher->context);
}

static Inspection inspect_process(Arena *arena, int pid)
{
    Inspection inspection = { .pid = pid };
    inspection.found = process_info(arena, pid, &inspection.info, nullptr) == ERR_OK &&
                       process_open_files(arena, pid, &inspection.files, nullptr) == ERR_OK;
    if (inspection.found) {
        inspection.user = user_name(arena, inspection.info.user_id);
    }
    return inspection;
}

static void read_listeners(Watcher *watcher, Watched watched)
{
    Update *update = update_create(UPDATE_LISTENERS);
    Err err = { 0 };
    if (listeners_collect(update->arena, watched.include_udp, &(ContainerPorts) { 0 }, &update->listeners, &err) !=
        ERR_OK) {
        update->kind = UPDATE_FAILURE;
        update->text = str_copy(update->arena, S(err.msg));
    } else if (watched.inspect_pid != 0) {
        update->inspection = inspect_process(update->arena, watched.inspect_pid);
    }
    send_update(watcher, update);
}

static bool still_listening(Listeners listeners, const Target *target)
{
    for (size_t i = 0; i < listeners.count; i++) {
        const Listener *listener = &listeners.items[i];
        if (listener->pid == target->pid && listener->port == target->port &&
            listener->group_id == target->group_id && str_starts_with(listener->name, S(target->name))) {
            return true;
        }
    }
    return false;
}

// signal_target signals target only while it still holds its port, so that a
// question left open while the process exits cannot signal a reused pid.
[[nodiscard]] static Error signal_target(Arena *arena, const Request *request, String *said, Err *err)
{
    const Target *target = &request->target;
    Listeners listeners;
    Error error = listeners_collect(arena, true, &(ContainerPorts) { 0 }, &listeners, err);
    if (error != ERR_OK) {
        return error;
    }
    if (!still_listening(listeners, target)) {
        return err_set(err, ERR_NOT_FOUND, "%s (%d) no longer holds port %d; nothing sent", target->name, target->pid,
                       target->port);
    }
    Listener listener = { .pid = target->pid, .group_id = target->group_id, .name = S(target->name) };
    error = signal_listener(arena, &listener, request->signal, request->group, err);
    if (error == ERR_OK) {
        *said = signalled_text(arena, &listener, request->signal, request->group);
    }
    return error;
}

static void send_signal(Watcher *watcher, const Request *request)
{
    Update *update = update_create(UPDATE_SIGNALLED);
    Err err = { 0 };
    if (signal_target(update->arena, request, &update->text, &err) != ERR_OK) {
        update->kind = UPDATE_FAILURE;
        update->text = str_copy(update->arena, S(err.msg));
    }
    send_update(watcher, update);
}

static void *watch_listeners(void *argument)
{
    Watcher *watcher = argument;
    Watched watched = { 0 };
    int64_t wait_ms = 0;
    for (;;) {
        void *item = nullptr;
        bool asked = queue_pop_timeout(watcher->requests, wait_ms, &item);
        const Request *request = item;
        if (cancel_requested(&watcher->cancel)) {
            if (asked) {
                arena_destroy(request->arena);
            }
            return nullptr;
        }
        if (!asked) {
            read_listeners(watcher, watched);
            wait_ms = REFRESH_MS;
            continue;
        }
        if (request->kind == REQUEST_SIGNAL) {
            send_signal(watcher, request);
            wait_ms = KILL_REFRESH_MS;
        } else {
            watched = request->watched;
            wait_ms = 0;
        }
        arena_destroy(request->arena);
    }
}

static void *watch_containers(void *argument)
{
    Watcher *watcher = argument;
    do {
        Update *update = update_create(UPDATE_CONTAINERS);
        update->containers = docker_ports(update->arena, &watcher->cancel);
        send_update(watcher, update);
    } while (cancel_sleep(&watcher->cancel, DOCKER_REFRESH_MS));
    return nullptr;
}

static void watcher_request(Watcher *watcher, Request wanted)
{
    Arena *arena = arena_create(0);
    Request *request = arena_push(arena, sizeof *request);
    *request = wanted;
    request->arena = arena;
    if (!queue_push(watcher->requests, request)) {
        arena_destroy(arena);
    }
}

static void watcher_watch(Watcher *watcher, Watched watched)
{
    watcher_request(watcher, (Request) { .kind = REQUEST_WATCH, .watched = watched });
}

// watcher_take waits up to timeout_ms for the next update, or returns nullptr.
static Update *watcher_take(Watcher *watcher, int64_t timeout_ms)
{
    void *item;
    return queue_pop_timeout(watcher->updates, timeout_ms, &item) ? item : nullptr;
}

static void free_watcher(Watcher *watcher)
{
    const Update *update;
    while ((update = watcher_take(watcher, 0)) != nullptr) {
        arena_destroy(update->arena);
    }
    queue_destroy(watcher->requests);
    queue_destroy(watcher->updates);
    cancel_destroy(&watcher->cancel);
    arena_destroy(watcher->arena);
}

static void stop_threads(Watcher *watcher)
{
    cancel_request(&watcher->cancel);
    queue_close(watcher->requests);
}

// watcher_stop gives up what the threads are doing and waits for them.
static void watcher_stop(Watcher *watcher)
{
    stop_threads(watcher);
    thread_join(&watcher->listeners_thread);
    thread_join(&watcher->containers_thread);
    free_watcher(watcher);
}

// watcher_start starts the threads. ready, called on them with context, says
// that an update can be taken.
[[nodiscard]] static Error watcher_start(Watched watched, void (*ready)(void *context), void *context,
                                         Watcher **started, Err *err)
{
    Arena *arena = arena_create(0);
    Watcher *watcher = arena_push(arena, sizeof *watcher);
    *watcher = (Watcher) { .arena = arena, .requests = queue_create(), .updates = queue_create(), .ready = ready,
                           .context = context };
    cancel_init(&watcher->cancel);
    watcher_watch(watcher, watched);
    Error error = thread_start(&watcher->listeners_thread, watch_listeners, watcher, err);
    if (error != ERR_OK) {
        free_watcher(watcher);
        return error;
    }
    error = thread_start(&watcher->containers_thread, watch_containers, watcher, err);
    if (error != ERR_OK) {
        stop_threads(watcher);
        thread_join(&watcher->listeners_thread);
        free_watcher(watcher);
        return error;
    }
    *started = watcher;
    return ERR_OK;
}
