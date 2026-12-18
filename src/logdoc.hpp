// A log file mapped into memory, its line index and its filter results, kept up to date by one worker
// thread. The GUI takes lock() and reads; only the worker writes.
#pragma once
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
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

    // Returns an error message, empty on success.
    std::string set(const FilterSpec& s) {
        reset();
        spec_ = s;
        if (!s.regex || s.text.empty()) return {};
        const int rc = regcomp(&re_, s.text.c_str(), REG_EXTENDED | REG_NOSUB | (s.icase ? REG_ICASE : 0));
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

private:
    void reset() {
        if (compiled_) regfree(&re_);
        compiled_ = false;
    }
    FilterSpec spec_;
    regex_t re_{};
    bool compiled_ = false;
};

class LogDoc {
public:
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
        matches_.clear();
        tail_match_ = false;
        filter_err_.clear();
    }

    void set_filter(FilterSpec s) {
        {
            std::lock_guard l(m_);
            spec_ = std::move(s);
            ++gen_;
            // Drop the old filter's results now, so nobody sees them as the new filter's.
            filtering_ = !spec_.text.empty();
            matches_.clear();
            tail_match_ = false;
            filtered_upto_ = 0;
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
    std::uint64_t indexed_bytes() const { return end_; }
    std::uint64_t file_bytes() const { return size_; }

private:
    void run() {
        Matcher matcher;
        std::uint64_t gen_seen = ~std::uint64_t{0};
        std::vector<std::uint64_t> batch;
        std::vector<std::uint64_t> found;
        std::unique_lock l(m_);
        while (!quit_) {
            bool changed = false;
            if (gen_ != gen_seen) {
                gen_seen = gen_;
                filter_err_ = matcher.set(spec_);
                filtering_ = matcher.active();
                matches_.clear();
                tail_match_ = false;
                filtered_upto_ = 0;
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
                matches_.clear();
                tail_match_ = false;
                filtered_upto_ = 0;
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
                end_ = to;
                size_ = size;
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
                    filtered_upto_ = to;
                }
                l.unlock();
                changed = true;
            }
            // The last line has no newline yet: check it now, and again once it is complete.
            const bool caught_up = end_ == size && (!matcher.active() || filtered_upto_ == complete);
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
            if (caught_up && gen_ == gen_seen && !quit_) cv_.wait_for(l, std::chrono::milliseconds(200));
        }
    }

    std::function<void()> on_change_;
    std::size_t chunk_;
    int fd_ = -1;
    const char* data_ = nullptr;
    std::size_t map_len_ = 0;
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
    bool tail_match_ = false;               // the unfinished last line matches
    std::size_t filtered_upto_ = 0;
    std::string filter_err_;
};
