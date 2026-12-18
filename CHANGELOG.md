# logview changelog

Open huge log files instantly, filter them, follow them as they grow.
Build with `cmake -S . -B build -G Ninja && cmake --build build -j4`; test with `ctest --test-dir build`.

## 1. Viewer, filter, follow
mmap + worker thread that indexes lines (memchr) and filters them (substring, ignore case, POSIX ERE).
Only visible rows are drawn. Follows appends; truncation restarts the index. ERROR/WARN colouring,
double-click copies a line. 1.1 GB / 15M lines: indexed in 0.2 s, plain filter 0.3 s, regex 1.3 s.
Test: `logdoc_test`.

## 2. MIT license, README

## 3. Minimap, highlights, jumps
Minimap of warnings / errors / matches by density; click or drag to jump. Matches highlighted in
the line; "Matches only" or context view (double-click a match). F3 next match, Ctrl+E next error
(skips quiet 1024-line blocks), Ctrl+G go to line, Ctrl+C copy, drag-and-drop to open, optional
FILTER argument. Fixed: a part-scrolled top row drew above the list border. Error/warning counting
runs after indexing, so lines are ready as fast as before (1.1 GB: 0.3 s). `LOGVIEW_SCREENSHOT=out.ppm`
saves the window for the README. Test: `logdoc_test` (levels, blocks, match lookup, positions).
