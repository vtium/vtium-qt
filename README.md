# VTium for Qt

A small Linux terminal that opens your shell in a Qt 6 window. It exercises the [Rust terminal engine](https://github.com/vtium/vtium/blob/69a7185739f95068ae05b376f4fd23d1d69f4c68/docs/api/getting-started.md) from a separate project. You can run it on a desktop without installing vtium on a virtual console.

## Run

Install a current Rust toolchain, a C++17 compiler, pkg-config, and the Qt 6.7 or newer Widgets development files. Build and run as your regular user.

```sh
cargo run --locked --release
```

The window starts your interactive `$SHELL`, with `/bin/sh` as the fallback. Try these commands, resize the window, and repeat the first command.

```sh
stty size
printf '\033[38;2;60;211;172mHello from VTium\033[0m\n'
exit
```

The first build downloads a pinned vtium revision and its Git submodules. The application uses only two crates from that repository, `vtium-term` and `vtium-parse`. The pin selects a development revision while the library interfaces are taking shape.

## Check the host

```sh
cargo test --locked
QT_QPA_PLATFORM=offscreen cargo run --locked --release -- --self-test
```

The self-test needs Qt's offscreen platform plugin, `/bin/sh`, `stty`, and `dd`. It sends Qt key events to a real shell in a private pseudoterminal (PTY). The shell asks for a terminal status report and reads the reply. The test checks the new size of 91 columns by 27 rows, samples a background color in the painted window, and exits the shell.

## Where the work happens

- [The Qt widget](src/window.cpp) owns the PTY, child process, keyboard events, and painting. It queues partial writes in order and closes the PTY when the window closes.
- [The Rust adapter](src/main.rs) passes bytes to the engine, drains replies, and asks the engine to encode keys. It copies resolved colors, text, widths, and cursor position into a snapshot that lives through painting.
- [CXX](https://cxx.rs/) generates a private in-process bridge at build time. The application needs no installed shared library or stable C interface.

This is an embedding test. Qt paints the grid with a system monospace font. The widget supports basic editing keys and colors and omits scrollback, mouse input, selection, clipboard access, inline images, and advanced text effects. The engine runs with the application's permissions. The Linux console's device routing, renderer, and sandboxed session processes stay outside this host.

Tested on Linux x86-64 with Qt 6.12.1 and Rust 1.100.1. See [LICENSE](LICENSE) for the MIT license.
