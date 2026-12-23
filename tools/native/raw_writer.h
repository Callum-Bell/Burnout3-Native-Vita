// raw_writer.h -- AUD-3: B3NATIVE_AUDIO_RAW's file written by a thread of its own.
#ifndef B3NATIVE_RAW_WRITER_H
#define B3NATIVE_RAW_WRITER_H

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace b3native {

class RawWriter {
public:
    explicit RawWriter(std::FILE* f) : f_(f) {
        if (!f_) return;
        int mb = 2;
        if (const char* e = std::getenv("B3NATIVE_AUDIO_RAW_MB"); e && *e) mb = std::clamp(std::atoi(e), 1, 16);
        const std::size_t want = std::size_t(mb) * (1024 * 1024 / kChunk);
        for (std::size_t i = 0; i < want; ++i) {
            if (unsigned char* p = static_cast<unsigned char*>(std::malloc(kChunk))) chunks_.push_back(p);
            else break;
        }
        mb_ = mb;
        if (chunks_.size() < 2) {   // (no room for even two chunks: no file rather than a stalled game)
            for (unsigned char* p : chunks_) std::free(p);
            chunks_.clear();
            std::fprintf(stderr, "audio raw (B3NATIVE_AUDIO_RAW_MB %d): no memory for its chunks: the file is NOT written\n", mb);
            std::fclose(f_);
            f_ = nullptr;
            return;
        }
        for (std::size_t i = 1; i < chunks_.size(); ++i) free_.push_back(i);
        fill_ = 0;
        th_ = std::thread([this] { loop(); });
    }
    ~RawWriter() {
        if (!f_) return;
        {
            std::lock_guard<std::mutex> l(mu_);
            if (fill_n_ > 0) full_.push_back(Full{fill_, fill_n_});
            fill_n_ = 0;
            stop_ = true;
        }
        cv_.notify_all();
        th_.join();
        std::fclose(f_);
        if (dropped_)
            std::fprintf(stderr, "audio raw (B3NATIVE_AUDIO_RAW_MB %d): %llu bytes written in %llu chunks, %llu waits (%llu ms), %llu bytes DROPPED "
                                 "(the file is incomplete: do not compare it), most chunks waiting %zu of %zu\n",
                         mb_, (unsigned long long)written_, (unsigned long long)writes_, (unsigned long long)waits_, (unsigned long long)wait_ms_,
                         (unsigned long long)dropped_, peak_, chunks_.size());
        else
            std::fprintf(stderr, "audio raw (B3NATIVE_AUDIO_RAW_MB %d): %llu bytes written in %llu chunks, %llu waits (%llu ms), none dropped, most "
                                 "chunks waiting %zu of %zu\n",
                         mb_, (unsigned long long)written_, (unsigned long long)writes_, (unsigned long long)waits_, (unsigned long long)wait_ms_,
                         peak_, chunks_.size());
        for (unsigned char* p : chunks_) std::free(p);
    }
    RawWriter(const RawWriter&) = delete;
    RawWriter& operator=(const RawWriter&) = delete;
    bool on() const { return f_ != nullptr; }
    // the caller's frames (s16 stereo) appended; waits (bounded) only when every chunk is waiting for the writer
    void add(const std::int16_t* lr, std::size_t frames) {
        if (!f_ || frames == 0) return;
        const auto* p = reinterpret_cast<const unsigned char*>(lr);
        std::size_t bytes = frames * 4;
        std::unique_lock<std::mutex> l(mu_);
        if (dropping_) {   // (the file is incomplete already: nothing more appended, the game not held again)
            dropped_ += bytes;
            return;
        }
        while (bytes > 0) {
            if (fill_n_ == kChunk) {   // the filling chunk is full: to the writer, a free one taken
                full_.push_back(Full{fill_, fill_n_});
                peak_ = std::max(peak_, full_.size());
                fill_n_ = 0;
                cv_.notify_one();
                int slices = 0;
                if (free_.empty()) {
                    ++waits_;
                    while (free_.empty() && slices < kWaitSlices) {
                        room_.wait_for(l, std::chrono::milliseconds(100));   // (a spurious or clock-jumped wake: one slice counted)
                        ++slices;
                    }
                    wait_ms_ += std::uint64_t(slices) * 100u;
                }
                if (free_.empty()) {   // the writer is stuck: drop rather than hold the game
                    dropping_ = true;
                    dropped_ += bytes;
                    return;
                }
                fill_ = free_.front();
                free_.pop_front();
            }
            const std::size_t n = std::min(bytes, kChunk - fill_n_);
            std::memcpy(chunks_[fill_] + fill_n_, p, n);
            fill_n_ += n;
            p += n;
            bytes -= n;
        }
    }

private:
    static constexpr std::size_t kChunk = 256 * 1024;   // a write of ~1.4 s of sound
    static constexpr int kWaitSlices = 20;              // the game thread's most wait for a free chunk: 20 x 100 ms
    struct Full { std::size_t idx, n; };
    void loop() {
        for (;;) {
            Full job{};
            {
                std::unique_lock<std::mutex> l(mu_);
                cv_.wait(l, [this] { return stop_ || !full_.empty(); });
                if (full_.empty()) return;   // (stop_ and nothing left)
                job = full_.front();
                full_.pop_front();
            }
            const std::size_t w = std::fwrite(chunks_[job.idx], 1, job.n, f_);
            {
                std::lock_guard<std::mutex> l(mu_);
                written_ += w;
                ++writes_;
                free_.push_back(job.idx);
            }
            room_.notify_all();
        }
    }
    std::FILE* f_ = nullptr;
    int mb_ = 0;
    std::vector<unsigned char*> chunks_;   // (fixed after the constructor)
    std::deque<std::size_t> free_;
    std::deque<Full> full_;
    std::size_t fill_ = 0, fill_n_ = 0, peak_ = 0;
    std::uint64_t written_ = 0, writes_ = 0, waits_ = 0, wait_ms_ = 0, dropped_ = 0;
    bool dropping_ = false;
    std::mutex mu_;
    std::condition_variable cv_, room_;
    bool stop_ = false;
    std::thread th_;
};

}  // namespace b3native

#endif
