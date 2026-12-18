<h1 align="center">logview</h1>

<p align="center"><b>Open huge log files instantly.</b><br>
Filter them with text or regex, and follow them as they grow.</p>

<p align="center">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white">
  <img alt="Linux" src="https://img.shields.io/badge/platform-Linux-FCC624?logo=linux&logoColor=black">
  <img alt="Dear ImGui" src="https://img.shields.io/badge/GUI-Dear%20ImGui-7B3FA0">
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-blue"></a>
</p>

<p align="center"><img src="docs/screenshot.png" alt="logview following a 2 million line log" width="100%"></p>

## Features

- **Instant open**: the file is memory-mapped, not read. Lines are indexed in the background and
  only the rows on screen are drawn, so a multi-GB file scrolls as smoothly as a small one.
- **Filter**: plain text, ignore case, or POSIX extended regex. Matching runs in the background and
  results appear as they are found.
- **Follow**: new lines appear as the file grows (like `tail -f`). Scroll up to stop, press End to
  resume. A truncated file is re-read from the start.
- ERROR / FATAL / CRIT lines in red, WARN in yellow. Double-click a line to copy it.

On a 1.1 GB, 15 million line log: indexed in 0.2 s, plain-text filter 0.3 s, regex 1.3 s.

## Build

Needs CMake 3.20+, a C++20 compiler and OpenGL; GLFW and Dear ImGui are fetched by CMake.
Wayland is always supported; X11 too when its development headers are installed.

```sh
cmake -S . -B build -G Ninja
cmake --build build -j4
ctest --test-dir build
```

## Usage

```sh
./build/logview /var/log/app.log
```

| Key | Action |
|---|---|
| Ctrl+F | Focus the filter |
| End | Follow the end of the file |
| Double-click | Copy a line |

## Limits

- Lines are drawn up to their first 4 KiB.
- Log rotation by rename keeps showing the old file; reopen to see the new one.
- Rotation by truncate (`copytruncate`) is handled, but a read racing the truncate can crash.

## License

[MIT](LICENSE)
