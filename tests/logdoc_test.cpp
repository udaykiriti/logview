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
    wait_for(d, [&] { return d.line_count() == 4 && d.indexed_bytes() == d.file_bytes(); });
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
    wait_for(d, [&] { return d.line_count() == 1 && d.indexed_bytes() == d.file_bytes(); });
    {
        auto l = d.lock();
        assert(d.line(0) == "new");
    }

    // Per-block level and match counts, and looking matches up by line.
    append(p, "x ERROR boom\nWARN: slow\nok\nFATAL\n");
    wait_for(d, [&] { return d.line_count() == 5 && d.blocks().size() == 1 && d.blocks()[0].errors + d.blocks()[0].warnings == 3; });
    {
        auto l = d.lock();
        assert(d.blocks()[0].errors == 2 && d.blocks()[0].warnings == 1);
    }
    d.set_filter({"o", false, false});
    wait_for(d, [&] { return d.filtered_lines() == 5; });
    {
        auto l = d.lock();
        assert(d.blocks()[0].matches == 3);  // boom, slow, ok
        assert(d.match_row_from(0) == 0 && d.match_row_from(2) == 1 && d.match_row_from(4) == 3);
        assert(!d.is_match(0) && d.is_match(3) && !d.is_match(4));
    }

    // Rotation by rename: the old file is moved away and a new one created at the path.
    assert(!d.rotated());
    const fs::path old = p.string() + ".1";
    fs::rename(p, old);
    std::ofstream(p, std::ios::binary) << "fresh\n";
    for (int i = 0; i < 500 && !d.rotated(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(d.rotated());
    assert(d.open(p.string()).empty() && !d.rotated());
    wait_for(d, [&] { return d.indexed_bytes() == 6; });
    {
        auto l = d.lock();
        assert(d.line_count() == 1 && d.line(0) == "fresh");
    }
    fs::remove(old);

    // Go to time: binary search over timestamps, skipping lines without one.
    std::ofstream(p, std::ios::binary | std::ios::trunc)
        << "2026-12-18 10:00:00 start\n2026-12-18T10:05:30.500 a\n  at stack.trace()\n2026-12-18 10:10:00 b\n"
           "2026-12-19 09:00:00 next day\n";
    assert(d.open(p.string()).empty());
    wait_for(d, [&] { return d.indexed_bytes() > 0 && d.indexed_bytes() == d.file_bytes(); });
    {
        auto l = d.lock();
        assert(d.line_count() == 5);
        const auto ctx = parse_stamp(d.line(0));
        assert(ctx && ctx->has_date);
        assert(find_time(d, *parse_user_time("10:05", ctx)) == 1u);
        assert(find_time(d, *parse_user_time("10:05:31", ctx)) == 3u);  // the trace belongs to a, before it
        assert(find_time(d, *parse_user_time("10:10:00", ctx)) == 3u);
        assert(find_time(d, *parse_user_time("23:00", ctx)) == 4u);     // next day is after
        assert(find_time(d, *parse_user_time("2026-12-19 09:30", ctx)) == std::nullopt);
        assert(find_time(d, *parse_user_time("2026-12-01 00:00", ctx)) == 0u);
        assert(!parse_user_time("soon", ctx));
    }

    d.close();
    fs::remove(p);

    // Timestamp formats.
    auto key = [](const char* s) { return parse_stamp(s)->key(); };
    assert(parse_stamp("Dec 18 13:31:54 host sshd[1]: ok")->has_date);
    assert(key("Dec  8 13:00:00 x") < key("Dec 18 01:00:00 x"));
    assert(key("2026/12/18 13:00:00") == key("2026-12-18T13:00:00"));
    assert(!parse_stamp("[13:31] chat")->has_date && parse_stamp("[13:31] chat")->sec == 13 * 3600 + 31 * 60);
    assert(parse_stamp("2026-12-18 13:00:00,250 x")->sec == 13 * 3600 + 0.25);
    assert(!parse_stamp("id=123:45 no time") && !parse_stamp("no stamp here"));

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
