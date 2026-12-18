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

## 4. Follow rotated logs, go to time
Rotation by rename is followed like `tail -F`: once the old file is read to the end, a new file at
the path is opened, with a notice. Ctrl+T jumps to a time by binary search over timestamps (ISO 8601,
`YYYY/MM/DD`, syslog, time only; a time alone means that time on the day being viewed; unstamped
lines such as stack traces belong to the line above). Tests: rotation, timestamp formats, time search.
Fixed flaky test waits that passed before a 3-byte-chunk file was fully read.
