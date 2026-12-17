# ov

![ov inspecting a node process above a list of nginx, node, postgres and redis-server listeners](docs/screenshot.png)

Shows who is listening on which port and lets you stop it.

```text
ov [-u]                                  screen view: ports, live
ov :3000                                 who holds port 3000; exits 1 if free
ov ports [-u] [--json]                   list listeners
ov kill [-9] [-g] <pid|:port>            SIGTERM, or SIGKILL with -9; -g signals the process group
ov wait :5432 [--closed] [--timeout 30s] wait until the port opens or closes
ov free                                  print an unused port

-u, --udp   include UDP sockets
```

In the screen view: `↑`/`↓` or `j`/`k` select, `g`/`G` jump to the first and
last, `enter` inspects the process, `tab` moves between it and the list, `x`
and `X` send SIGTERM and SIGKILL after asking (`g` in the SIGTERM question
signals the process group), `/` filters, `←`/`→` and `R` sort, `u` shows UDP,
`?` lists every key, `q` quits with 0 and Ctrl-C with 130. The keys match
initctl's. It needs a terminal of at least 40×10.
Addresses reachable from the network are yellow, loopback cyan, in the
terminal's own colours. Ports that Docker containers publish show the
container's name.

Ports owned by other users need root to map to a process: `sudo ov`.

## Profile

```text
Language:   C23
Compilers:  clang >= 18 (primary), gcc >= 14
Targets:    linux-x86_64, linux-aarch64, macos-aarch64
            windows-x86_64 excluded: libmc does not support Windows yet
Level:      Modern C Level 2
Build:      tools/build.c (./nob build|test|check|cross|ci|install|uninstall)
Deps:       libtui, pinned in deps.lock, and the libmc it pins;
            zig for cross builds, pinned in mise.toml
```

## Build

```bash
cc tools/build.c -o nob
./nob ci
./nob install    # ~/.local/bin/ov, PREFIX and DESTDIR honoured
```
