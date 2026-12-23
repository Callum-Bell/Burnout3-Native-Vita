// async_file.h -- a log file written by a thread of its own, so the thread that logs never waits on the storage (the flip log
// and perf log, written synchronously on the render thread, stalled it behind other card traffic). write() appends under a
// lock, flush() asks the writer thread to write what is there; only the writer thread calls fwrite / fflush. The same bytes
// in the same order.
// Header only, standard C++. close() (and the destructor) writes the rest and joins; an AsyncFile never closed loses at most
// what came after its last flush() when the process ends.
#ifndef B3LIVE_ASYNC_FILE_H
#define B3LIVE_ASYNC_FILE_H

#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

namespace b3live {

class AsyncFile {
public:
    // nullptr when the file cannot be opened
    static AsyncFile* open(const char* path, const char* mode = "w") {
        std::FILE* f = std::fopen(path, mode);
        return f ? new AsyncFile(f) : nullptr;
    }
    ~AsyncFile() { close(); }
    AsyncFile(const AsyncFile&) = delete;
    AsyncFile& operator=(const AsyncFile&) = delete;

    void write(const char* p, std::size_t n) {
        if (n == 0) return;
        bool wake;
        {
            std::lock_guard<std::mutex> l(mu_);
            if (closed_) return;
            buf_.append(p, n);
            wake = buf_.size() >= kChunk;
        }
        if (wake) cv_.notify_one();
    }
    void write(const std::string& s) { write(s.data(), s.size()); }
    void printf(const char* fmt, ...) {
        char small[512];
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(small, sizeof small, fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if (std::size_t(n) < sizeof small) {
            write(small, std::size_t(n));
            return;
        }
        std::string big(std::size_t(n) + 1, '\0');
        va_start(ap, fmt);
        std::vsnprintf(&big[0], big.size(), fmt, ap);
        va_end(ap);
        big.resize(std::size_t(n));
        write(big);
    }
    // the writer writes (and flushes) what is there now; the caller does not wait
    void flush() {
        {
            std::lock_guard<std::mutex> l(mu_);
            flush_ = true;
        }
        cv_.notify_one();
    }
    // the rest written, the file closed, the writer joined (the caller waits)
    void close() {
        {
            std::lock_guard<std::mutex> l(mu_);
            if (closed_) return;
            closed_ = true;
        }
        cv_.notify_one();
        if (th_.joinable()) th_.join();
        std::fclose(f_);
    }

private:
    static constexpr std::size_t kChunk = 64 * 1024;
    explicit AsyncFile(std::FILE* f) : f_(f), th_([this] { loop(); }) {}
    void loop() {
        std::string mine;
        for (;;) {
            bool stop, fl;
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [this] { return closed_ || flush_ || buf_.size() >= kChunk; });
                mine.swap(buf_);
                stop = closed_;
                fl = flush_ || stop;
                flush_ = false;
            }
            if (!mine.empty()) std::fwrite(mine.data(), 1, mine.size(), f_);
            if (fl) std::fflush(f_);
            mine.clear();
            if (stop) return;
        }
    }
    std::FILE* f_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::string buf_;
    bool flush_ = false, closed_ = false;
    std::thread th_;   // (last: started once the members above exist)
};

}  // namespace b3live

#endif
