<h1 align="center">logview</h1>

<p align="center"><b>Open huge log files instantly.</b><br>
Filter them with text or regex, and follow them as they grow.</p>

<p align="center">
  <img alt="C++20" src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white">
  <img alt="Linux" src="https://img.shields.io/badge/platform-Linux-FCC624?logo=linux&logoColor=black">
  <img alt="Dear ImGui" src="https://img.shields.io/badge/GUI-Dear%20ImGui-7B3FA0">
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-blue"></a>
</p>

<p align="center"><img src="docs/screenshot.png" alt="logview filtering a 2 million line log for timeouts; the minimap shows two bursts" width="100%"></p>

## Features

- **Instant open**: the file is memory-mapped, not read. Lines are indexed in the background and
  only the rows on screen are drawn, so a multi-GB file scrolls as smoothly as a small one.
- **Filter**: plain text, ignore case, or POSIX extended regex. Matching runs in the background,
  results appear as they are found, and each match is highlighted in the line.
- **Matches only, or in context**: show only matching lines, or every line with matches marked.
  Double-click a match to see it in context.
- **Minimap**: the whole file at a glance, with warnings, errors and matches drawn by density, so
  bursts stand out. Click or drag it to jump.
- **Jump**: F3 to the next match, Ctrl+E to the next error, Ctrl+G to any line. Instant on
  multi-GB files.
- **Go to time**: Ctrl+T, type `13:31` (that time on the day you are looking at) or
  `2026-12-18 13:31`. A binary search over timestamps, so it is instant too. Understands ISO 8601,
  `YYYY/MM/DD`, syslog (`Dec 18 13:31:54`) and time-only logs; stack-trace lines belong to the line above.
- **Follow**: new lines appear as the file grows (like `tail -F`). Scroll up to stop, press End to
  resume. When the log is rotated (renamed, or truncated), logview moves on to the new file.
- ERROR / FATAL / CRIT lines in red, WARN in yellow. Drop a file on the window to open it.

On a 1.1 GB, 15 million line log: lines ready in 0.3 s, plain-text filter under 1 s, regex 1.3 s.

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
./build/logview /var/log/app.log timeout   # start with a filter
```

| Key | Action |
|---|---|
| Ctrl+F | Focus the filter |
| F3 / Shift+F3 | Next / previous match |
| Ctrl+E / Ctrl+Shift+E | Next / previous error |
| Ctrl+G | Go to line |
| Ctrl+T | Go to time |
| Click, Ctrl+C | Select a line, copy it |
| Double-click a match | Show it in context |
| End | Follow the end of the file |

## Limits

- Lines are drawn up to their first 4 KiB; up to 64 matches per line are highlighted.
- Go to time assumes the log is in time order.
- Rotation by truncate (`copytruncate`) is handled, but a read racing the truncate can crash.

## License

[MIT](LICENSE)
