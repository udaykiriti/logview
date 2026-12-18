// A log file mapped into memory, its line index and its filter results, kept up to date by one worker
// thread. The GUI takes lock() and reads; only the worker writes.
#pragma once
#include <algorithm>
#include <cctype>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <regex.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct FilterSpec {
    std::string text;
    bool regex = false;
    bool icase = false;
};

// Matches one line. POSIX ERE with REG_STARTEND: no copy per line, and much faster than std::regex.
class Matcher {
public:
    Matcher() = default;
    Matcher(const Matcher&) = delete;
    Matcher& operator=(const Matcher&) = delete;
    ~Matcher() { reset(); }

    // Returns an error message, empty on success. positions: find() is needed, not only match().
    std::string set(const FilterSpec& s, bool positions = false) {
        reset();
        spec_ = s;
        if (!s.regex || s.text.empty()) return {};
        const int rc = regcomp(&re_, s.text.c_str(), REG_EXTENDED | (positions ? 0 : REG_NOSUB) | (s.icase ? REG_ICASE : 0));
        if (rc != 0) {
            char msg[256];
            regerror(rc, &re_, msg, sizeof msg);
            return msg;
        }
        compiled_ = true;
        return {};
    }

    bool active() const { return !spec_.text.empty(); }

    bool match(std::string_view line) const {
        const std::string& t = spec_.text;
        if (t.empty()) return true;
        if (spec_.regex) {
            if (!compiled_) return false;
            regmatch_t m{0, static_cast<regoff_t>(line.size())};
            return regexec(&re_, line.data(), 1, &m, REG_STARTEND) == 0;
        }
        if (!spec_.icase) return memmem(line.data(), line.size(), t.data(), t.size()) != nullptr;
        auto eq = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
        return std::search(line.begin(), line.end(), t.begin(), t.end(), eq) != line.end();
    }

    // First match at or after `from`: {offset, length}, or {npos, 0}. Needs set(..., true) for regex.
    std::pair<std::size_t, std::size_t> find(std::string_view line, std::size_t from) const {
        constexpr std::pair<std::size_t, std::size_t> none{std::string_view::npos, 0};
        const std::string& t = spec_.text;
        if (t.empty() || from > line.size()) return none;
        if (spec_.regex) {
            if (!compiled_) return none;
            regmatch_t m{static_cast<regoff_t>(from), static_cast<regoff_t>(line.size())};
            if (regexec(&re_, line.data(), 1, &m, REG_STARTEND) != 0) return none;
            return {static_cast<std::size_t>(m.rm_so), static_cast<std::size_t>(m.rm_eo - m.rm_so)};
        }
        if (!spec_.icase) {
            const void* p = memmem(line.data() + from, line.size() - from, t.data(), t.size());
            return p ? std::pair{static_cast<std::size_t>(static_cast<const char*>(p) - line.data()), t.size()} : none;
        }
        auto eq = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
        const auto it = std::search(line.begin() + from, line.end(), t.begin(), t.end(), eq);
        return it == line.end() ? none : std::pair{static_cast<std::size_t>(it - line.begin()), t.size()};
    }

private:
    void reset() {
        if (compiled_) regfree(&re_);
        compiled_ = false;
    }
    FilterSpec spec_;
    regex_t re_{};
    bool compiled_ = false;
};

// 2 = error (ERROR, FATAL, CRIT), 1 = warning (WARN), 0 = other. Looks at the first 200 bytes only.
inline int line_level(std::string_view s) {
    s = s.substr(0, 200);
    int level = 0;
    for (std::size_t i = 0; i + 4 <= s.size(); ++i) {
        // Most bytes start none of the words: one predictable branch instead of a switch per byte.
        if (s[i] != 'E' && s[i] != 'F' && s[i] != 'C' && s[i] != 'W') continue;
        switch (s[i]) {
            case 'E': if (s.compare(i, 5, "ERROR") == 0) return 2; break;
            case 'F': if (s.compare(i, 5, "FATAL") == 0) return 2; break;
            case 'C': if (s.compare(i, 4, "CRIT") == 0) return 2; break;
            case 'W': if (s.compare(i, 4, "WARN") == 0) level = 1; break;
        }
    }
    return level;
}

class LogDoc {
public:
    static constexpr std::size_t kBlock = 1024;  // lines per minimap block
    struct Block {
        std::uint32_t errors = 0, warnings = 0, matches = 0;
    };

    // on_change runs on the worker thread after new lines or matches are published.
    explicit LogDoc(std::function<void()> on_change = {}, std::size_t chunk = 64u << 20)
        : on_change_(std::move(on_change)), chunk_(chunk) {}
    LogDoc(const LogDoc&) = delete;
    LogDoc& operator=(const LogDoc&) = delete;
    ~LogDoc() { close(); }

    // Returns an error message, empty on success.
    std::string open(const std::string& path) {
        close();
        fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) return path + ": " + std::strerror(errno);
        struct stat st;
        if (fstat(fd_, &st) != 0 || !S_ISREG(st.st_mode)) {
            close();
            return path + ": not a regular file";
        }
        // Reserve address space past the end so the file can grow without remapping while the GUI reads.
        // shortcut: a file that grows past size + 64 GiB stops at that point; remap if that ever matters.
        map_len_ = static_cast<std::size_t>(st.st_size) + (std::size_t{1} << 36);
        void* p = mmap(nullptr, map_len_, PROT_READ, MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) {
            const std::string err = path + ": mmap: " + std::strerror(errno);
            close();
            return err;
        }
        data_ = static_cast<const char*>(p);
        path_ = path;
        dev_ = st.st_dev;
        ino_ = st.st_ino;
        rotated_ = false;
        quit_ = false;
        worker_ = std::thread([this] { run(); });
        return {};
    }

    void close() {
        if (worker_.joinable()) {
            {
                std::lock_guard l(m_);
                quit_ = true;
            }
            cv_.notify_all();
            worker_.join();
        }
        if (data_) munmap(const_cast<char*>(data_), map_len_);
        if (fd_ >= 0) ::close(fd_);
        data_ = nullptr;
        fd_ = -1;
        starts_ = {0};
        end_ = size_ = 0;
        blocks_.clear();
        classified_ = 0;
        clear_matches();
        filter_err_.clear();
    }

    void set_filter(FilterSpec s) {
        {
            std::lock_guard l(m_);
            spec_ = std::move(s);
            ++gen_;
            // Drop the old filter's results now, so nobody sees them as the new filter's.
            filtering_ = !spec_.text.empty();
            clear_matches();
            filter_err_.clear();
        }
        cv_.notify_all();
    }

    std::unique_lock<std::mutex> lock() { return std::unique_lock(m_); }

    // Everything below needs lock().
    std::size_t line_count() const { return starts_.size() - 1 + (starts_.back() < end_); }
    std::string_view line(std::size_t i) const {
        const std::uint64_t b = starts_[i];
        std::uint64_t e = i + 1 < starts_.size() ? starts_[i + 1] - 1 : end_;
        if (e > b && data_[e - 1] == '\r') --e;
        return {data_ + b, static_cast<std::size_t>(e - b)};
    }
    bool filtering() const { return filtering_; }
    std::size_t match_count() const { return matches_.size() + tail_match_; }
    std::size_t match(std::size_t r) const { return r < matches_.size() ? matches_[r] : starts_.size() - 1; }
    // Lines the filter has checked, out of line_count().
    std::size_t filtered_lines() const { return filtered_upto_; }
    const std::string& filter_error() const { return filter_err_; }
    // First row of the match list whose line is >= line; match_count() if none.
    std::size_t match_row_from(std::size_t line) const {
        const std::size_t r = std::lower_bound(matches_.begin(), matches_.end(), line) - matches_.begin();
        return r < matches_.size() || (tail_match_ && starts_.size() - 1 >= line) ? r : match_count();
    }
    bool is_match(std::size_t line) const {
        const std::size_t r = match_row_from(line);
        return r < match_count() && match(r) == line;
    }
    // Error/warning/match counts per kBlock complete lines, for the minimap and error jumps.
    const std::vector<Block>& blocks() const { return blocks_; }
    std::uint64_t indexed_bytes() const { return end_; }
    // A different file now sits at the opened path (rotated by rename); reopen to follow it. No lock needed.
    bool rotated() const { return rotated_; }
    std::uint64_t file_bytes() const { return size_; }

private:
    void run() {
        Matcher matcher;
        std::uint64_t gen_seen = ~std::uint64_t{0};
        std::vector<std::uint64_t> batch;
        std::vector<std::uint64_t> found;
        std::vector<std::uint8_t> levels;
        std::unique_lock l(m_);
        while (!quit_) {
            bool changed = false;
            if (gen_ != gen_seen) {
                gen_seen = gen_;
                filter_err_ = matcher.set(spec_);
                filtering_ = matcher.active();
                clear_matches();
                changed = true;
            }
            const std::uint64_t indexed = end_;  // only this thread writes it, so reading it unlocked below is safe
            l.unlock();

            struct stat st;
            const std::uint64_t size = fstat(fd_, &st) == 0 ? static_cast<std::uint64_t>(st.st_size) : indexed;
            // shortcut: a truncate (copytruncate log rotation) races with the GUI reading the old tail and can
            // SIGBUS; catch SIGBUS if that shows up. Rename-style rotation keeps following the old file.
            if (size < indexed) {
                l.lock();
                starts_ = {0};
                end_ = 0;
                blocks_.clear();
                classified_ = 0;
                clear_matches();
                size_ = size;
                l.unlock();
                if (on_change_) on_change_();
                l.lock();
                continue;
            }
            if (size > indexed) {
                const std::uint64_t to = std::min<std::uint64_t>(size, indexed + chunk_);
                batch.clear();
                for (const char *p = data_ + indexed, *e = data_ + to; (p = static_cast<const char*>(std::memchr(p, '\n', e - p))); ++p)
                    batch.push_back(p - data_ + 1);
                l.lock();
                starts_.insert(starts_.end(), batch.begin(), batch.end());
                if (starts_.size() > 1) blocks_.resize((starts_.size() - 2) / kBlock + 1);
                end_ = to;
                size_ = size;
                l.unlock();
                changed = true;
            }

            // Count errors and warnings after indexing, so lines show up first.
            const std::size_t complete_now = starts_.size() - 1;
            if (classified_ < complete_now) {
                const std::size_t from = classified_, to = std::min(complete_now, from + 200'000);
                levels.clear();
                for (std::size_t i = from; i < to; ++i) levels.push_back(static_cast<std::uint8_t>(line_level(line(i))));
                l.lock();
                for (std::size_t k = 0; k < levels.size(); ++k) {
                    if (levels[k] == 2) ++blocks_[(from + k) / kBlock].errors;
                    if (levels[k] == 1) ++blocks_[(from + k) / kBlock].warnings;
                }
                classified_ = to;
                l.unlock();
                changed = true;
            }

            // Filter complete lines in slices, so a new filter or a quit is noticed quickly.
            const std::size_t complete = starts_.size() - 1;
            if (matcher.active() && filtered_upto_ < complete) {
                const std::size_t from = filtered_upto_, to = std::min(complete, from + 200'000);
                found.clear();
                for (std::size_t i = from; i < to; ++i)
                    if (matcher.match(line(i))) found.push_back(i);
                l.lock();
                if (gen_ == gen_seen) {  // otherwise these are for a filter nobody shows any more
                    matches_.insert(matches_.end(), found.begin(), found.end());
                    for (const std::uint64_t i : found) ++blocks_[i / kBlock].matches;
                    filtered_upto_ = to;
                }
                l.unlock();
                changed = true;
            }
            // The last line has no newline yet: check it now, and again once it is complete.
            const bool caught_up = end_ == size && classified_ == complete && (!matcher.active() || filtered_upto_ == complete);
            const bool tail = caught_up && matcher.active() && starts_.back() < end_ && matcher.match(line(complete));

            l.lock();
            if (gen_ == gen_seen && tail != tail_match_) {
                tail_match_ = tail;
                changed = true;
            }
            if (changed && on_change_) {
                l.unlock();
                on_change_();
                l.lock();
            }
            // Rotation by rename: once the old file is read to the end, a new file at the path means
            // the log moved on (like tail -F). The GUI reopens; checked only when idle.
            if (caught_up && !rotated_) {
                struct stat now;
                if (::stat(path_.c_str(), &now) == 0 && (now.st_dev != dev_ || now.st_ino != ino_)) {
                    rotated_ = true;
                    l.unlock();
                    if (on_change_) on_change_();
                    l.lock();
                }
            }
            if (caught_up && gen_ == gen_seen && !quit_) cv_.wait_for(l, std::chrono::milliseconds(200));
        }
    }

    // Needs the lock.
    void clear_matches() {
        matches_.clear();
        tail_match_ = false;
        filtered_upto_ = 0;
        for (Block& b : blocks_) b.matches = 0;
    }

    std::function<void()> on_change_;
    std::size_t chunk_;
    int fd_ = -1;
    const char* data_ = nullptr;
    std::size_t map_len_ = 0;
    std::string path_;
    dev_t dev_ = 0;
    ino_t ino_ = 0;
    std::atomic<bool> rotated_{false};
    std::thread worker_;

    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false;
    FilterSpec spec_;
    std::uint64_t gen_ = 0;
    std::vector<std::uint64_t> starts_{0};  // start offset of every line; one past the last newline at the end
    std::uint64_t end_ = 0;                 // bytes indexed so far
    std::uint64_t size_ = 0;                // file size last seen
    bool filtering_ = false;
    std::vector<std::uint64_t> matches_;    // matching complete lines, in order
    std::vector<Block> blocks_;
    std::size_t classified_ = 0;            // lines counted into blocks_
    bool tail_match_ = false;               // the unfinished last line matches
    std::size_t filtered_upto_ = 0;
    std::string filter_err_;
};

// A log timestamp as one comparable number: day * 86400 + seconds. Day is 0 when the line has no
// date; a syslog date ("Dec 18") has year 0, which compares fine within one file.
struct Stamp {
    bool has_date = false;
    std::int64_t day = 0;
    double sec = 0;
    double key() const { return static_cast<double>(day) * 86400 + sec; }
};

namespace stamp_detail {
inline bool dig(char c) { return c >= '0' && c <= '9'; }
inline int num(std::string_view s, std::size_t i, std::size_t n) {
    int v = 0;
    for (std::size_t k = 0; k < n; ++k) v = v * 10 + (s[i + k] - '0');
    return v;
}
inline std::int64_t day_of(int y, int m, int d) { return (static_cast<std::int64_t>(y) * 12 + (m - 1)) * 31 + (d - 1); }
}  // namespace stamp_detail

// Finds "HH:MM[:SS[.fff]]" in the first 64 bytes, with "YYYY-MM-DD[T ]", "YYYY/MM/DD " or syslog's
// "Mon DD " just before it when present.
inline std::optional<Stamp> parse_stamp(std::string_view s) {
    using namespace stamp_detail;
    s = s.substr(0, 64);
    for (std::size_t t = 0; t + 5 <= s.size(); ++t) {
        if (!(dig(s[t]) && dig(s[t + 1]) && s[t + 2] == ':' && dig(s[t + 3]) && dig(s[t + 4]))) continue;
        if (t > 0 && dig(s[t - 1])) continue;  // part of a longer number
        Stamp st;
        st.sec = num(s, t, 2) * 3600.0 + num(s, t + 3, 2) * 60.0;
        if (t + 8 <= s.size() && s[t + 5] == ':' && dig(s[t + 6]) && dig(s[t + 7])) {
            st.sec += num(s, t + 6, 2);
            std::size_t f = t + 8;
            if (f < s.size() && (s[f] == '.' || s[f] == ',')) {
                double scale = 0.1;
                for (++f; f < s.size() && dig(s[f]); ++f, scale /= 10) st.sec += (s[f] - '0') * scale;
            }
        }
        if (t >= 11 && (s[t - 1] == 'T' || s[t - 1] == ' ')) {
            const std::size_t d = t - 11;
            if (dig(s[d]) && dig(s[d + 1]) && dig(s[d + 2]) && dig(s[d + 3]) && (s[d + 4] == '-' || s[d + 4] == '/') &&
                dig(s[d + 5]) && dig(s[d + 6]) && s[d + 7] == s[d + 4] && dig(s[d + 8]) && dig(s[d + 9])) {
                st.has_date = true;
                st.day = day_of(num(s, d, 4), num(s, d + 5, 2), num(s, d + 8, 2));
                return st;
            }
        }
        if (t >= 7 && s[t - 1] == ' ') {  // "Dec 18 " or "Dec  8 "
            static constexpr std::string_view months = "JanFebMarAprMayJunJulAugSepOctNovDec";
            const std::size_t m = months.find(s.substr(t - 7, 3));
            const char d1 = s[t - 3], d2 = s[t - 2];
            if (m != months.npos && m % 3 == 0 && s[t - 4] == ' ' && (d1 == ' ' || dig(d1)) && dig(d2)) {
                st.has_date = true;
                st.day = day_of(0, static_cast<int>(m / 3) + 1, (d1 == ' ' ? 0 : (d1 - '0') * 10) + (d2 - '0'));
            }
        }
        return st;
    }
    return std::nullopt;
}

// First line whose timestamp is >= target, by binary search: the log is assumed to be in time order.
// Lines without a timestamp (stack traces) belong to the stamped line before them. Needs doc.lock().
inline std::optional<std::size_t> find_time(const LogDoc& doc, const Stamp& target) {
    const std::size_t n = doc.line_count();
    auto stamp_at = [&](std::size_t i) -> std::optional<double> {
        for (std::size_t k = i + 1; k-- > 0 && k + 1000 > i;)
            if (const auto st = parse_stamp(doc.line(k))) {
                Stamp s = *st;
                if (!s.has_date) s.day = target.has_date ? target.day : 0;  // a log with times only
                return s.key();
            }
        return std::nullopt;  // nothing stamped before: counts as earliest
    };
    std::size_t lo = 0, hi = n;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const auto k = stamp_at(mid);
        if (!k || *k < target.key()) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= n) return std::nullopt;
    return lo;
}

// Reads what the user typed: "HH:MM[:SS]" or "YYYY-MM-DD HH:MM[:SS]". A time alone takes its date
// from `context` (the selected line), so "13:31" means 13:31 on the day being looked at.
inline std::optional<Stamp> parse_user_time(std::string_view in, std::optional<Stamp> context) {
    auto st = parse_stamp(in);
    if (!st) return std::nullopt;
    if (!st->has_date && context && context->has_date) {
        st->has_date = true;
        st->day = context->day;
    }
    return st;
}
