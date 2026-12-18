# logview changelog

Open huge log files instantly, filter them, follow them as they grow.
Build with `cmake -S . -B build -G Ninja && cmake --build build -j4`; test with `ctest --test-dir build`.

## 1. Viewer, filter, follow
mmap + worker thread that indexes lines (memchr) and filters them (substring, ignore case, POSIX ERE).
Only visible rows are drawn. Follows appends; truncation restarts the index. ERROR/WARN colouring,
double-click copies a line. 1.1 GB / 15M lines: indexed in 0.2 s, plain filter 0.3 s, regex 1.3 s.
Test: `logdoc_test`.
