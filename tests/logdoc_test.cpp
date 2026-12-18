#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "logdoc.hpp"

namespace fs = std::filesystem;

// Waits for the worker to reach a state, failing after 5 s.
template <class F> void wait_for(LogDoc& d, F ok) {
    for (int i = 0; i < 500; ++i) {
        {
            auto l = d.lock();
            if (ok()) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(!"timed out");
}

void append(const fs::path& p, const char* s) { std::ofstream(p, std::ios::app | std::ios::binary) << s; }

std::vector<std::size_t> matches(LogDoc& d) {
    auto l = d.lock();
    std::vector<std::size_t> v;
    for (std::size_t r = 0; r < d.match_count(); ++r) v.push_back(d.match(r));
    return v;
}

int main() {
    const fs::path p = fs::temp_directory_path() / ("logdoc_test_" + std::to_string(getpid()) + ".log");
    std::ofstream(p, std::ios::binary) << "";

    LogDoc d({}, 3);  // tiny chunks: lines cross chunk boundaries
    assert(d.open(p.string()).empty());
    wait_for(d, [&] { return d.line_count() == 0 && d.file_bytes() == 0; });

    append(p, "a\nbb\r\nccc");
    wait_for(d, [&] { return d.line_count() == 3 && d.indexed_bytes() == 9; });
    {
        auto l = d.lock();
        assert(d.line(0) == "a" && d.line(1) == "bb" && d.line(2) == "ccc");
    }

    // The unfinished last line grows, then is finished; a trailing newline adds no empty line.
    append(p, "c\nd\n");
    wait_for(d, [&] { return d.line_count() == 4; });
    {
        auto l = d.lock();
        assert(d.line(2) == "cccc" && d.line(3) == "d");
    }

    d.set_filter({"c", false, false});
    wait_for(d, [&] { return d.filtered_lines() == 4; });
    assert((matches(d) == std::vector<std::size_t>{2}));

    d.set_filter({"C", false, true});
    wait_for(d, [&] { return d.filtered_lines() == 4; });
    assert((matches(d) == std::vector<std::size_t>{2}));

    d.set_filter({"C", false, false});
    wait_for(d, [&] { return d.filtered_lines() == 4; });
    assert(matches(d).empty());

    d.set_filter({"^(a|d)$", true, false});
    wait_for(d, [&] { return d.filtered_lines() == 4; });
    assert((matches(d) == std::vector<std::size_t>{0, 3}));

    d.set_filter({"(", true, false});
    wait_for(d, [&] { return !d.filter_error().empty(); });
    assert(matches(d).empty());

    // An unfinished matching last line shows at once, and stays once finished.
    d.set_filter({"zz", false, false});
    append(p, "zzz");
    wait_for(d, [&] { return d.match_count() == 1; });
    assert((matches(d) == std::vector<std::size_t>{4}));
    append(p, "\nyy\n");
    wait_for(d, [&] { return d.filtered_lines() == 6; });
    assert((matches(d) == std::vector<std::size_t>{4}));

    d.set_filter({});
    wait_for(d, [&] { return !d.filtering(); });

    // Truncated (log rotation by copytruncate): start over.
    fs::resize_file(p, 0);
    append(p, "new\n");
    wait_for(d, [&] { return d.line_count() == 1; });
    {
        auto l = d.lock();
        assert(d.line(0) == "new");
    }

    // Per-block level and match counts, and looking matches up by line.
    append(p, "x ERROR boom\nWARN: slow\nok\nFATAL\n");
    wait_for(d, [&] { return d.line_count() == 5; });
    {
        auto l = d.lock();
        assert(d.blocks().size() == 1 && d.blocks()[0].errors == 2 && d.blocks()[0].warnings == 1);
    }
    d.set_filter({"o", false, false});
    wait_for(d, [&] { return d.filtered_lines() == 5; });
    {
        auto l = d.lock();
        assert(d.blocks()[0].matches == 3);  // boom, slow, ok
        assert(d.match_row_from(0) == 0 && d.match_row_from(2) == 1 && d.match_row_from(4) == 3);
        assert(!d.is_match(0) && d.is_match(3) && !d.is_match(4));
    }

    d.close();
    fs::remove(p);

    assert(line_level("2026 [ERROR] x") == 2 && line_level("WARN then CRIT") == 2 && line_level("[WARN]") == 1);
    assert(line_level("error, warning") == 0 && line_level(std::string(300, ' ') + "ERROR") == 0);

    // Match positions for highlighting.
    Matcher m;
    assert(m.set({"ab", false, false}, true).empty());
    assert((m.find("xxabyab", 0) == std::pair<std::size_t, std::size_t>{2, 2}));
    assert((m.find("xxabyab", 3) == std::pair<std::size_t, std::size_t>{5, 2}));
    assert(m.find("xxabyab", 6).first == std::string_view::npos);
    m.set({"AB", false, true}, true);
    assert(m.find("xxabyab", 0).first == 2);
    m.set({"[0-9]+ms", true, false}, true);
    assert((m.find("took 120ms, then 7ms", 0) == std::pair<std::size_t, std::size_t>{5, 5}));
    assert((m.find("took 120ms, then 7ms", 10) == std::pair<std::size_t, std::size_t>{17, 3}));
    LogDoc missing;
    assert(!missing.open("/nonexistent/x.log").empty());
    assert(!missing.open("/tmp").empty());  // a directory
    std::puts("logdoc_test: ok");
}
