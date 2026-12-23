    // ==== Uploads that write the bytes already there (B3VITA_GXM_SAMEUP=<n>, default 0) ====
    // Included inside GxmDevice (b3gfx_gxm.cpp). Hooks: update_buf's / update_texture's in-place branches, update_texture_ref /
    // update_texture_yuv / update_buf's new allocation (a kept copy dropped), clear_resources, the 300-frame block (su_line).
    // The render pipe's in-place uploads go to CDRAM through the CPU's uncached path; an update equal to what the buffer /
    // texture already holds changes nothing the GPU reads.
    //   1  such an update is skipped. Exact: a DYNBUF copy stays as in a frame with no update, the write serial is not bumped,
    //      a texture's alpha / block bounds and record version stay what the same texels gave.
    //   2  the census: counted, never skipped.
    //   3  the check: as 2, and each update 1 would skip is compared with the memory it would leave alone ("differ" must be 0).
    // Kept: a cached copy of each in-place update of at most B3VITA_GXM_SAMEUP_KB (256) KB, under B3VITA_GXM_SAMEUP_MB (3) MB in
    // all; dropped by any other write and by clear_resources. The GPU never writes textures or buffers.
    const int su_mode_ = [] { const char* e = std::getenv("B3VITA_GXM_SAMEUP"); return e && *e ? std::clamp(std::atoi(e), 0, 3) : 0; }();
    const std::size_t su_max_ = std::size_t(std::max(1, [] { const char* e = std::getenv("B3VITA_GXM_SAMEUP_KB"); return e && *e ? std::atoi(e) : 256; }())) << 10;
    const std::size_t su_budget_ = std::size_t(std::max(1, [] { const char* e = std::getenv("B3VITA_GXM_SAMEUP_MB"); return e && *e ? std::atoi(e) : 3; }())) << 20;
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> su_keep_;
    std::size_t su_total_ = 0;
    struct SuCount { std::uint64_t n = 0, bytes = 0, eq = 0, eq_bytes = 0, ns = 0; };
    SuCount su_[2];   // 0 buffers, 1 textures
    std::uint64_t su_frames0_ = 0, su_checked_ = 0, su_bad_ = 0;
    static std::uint32_t su_key(bool tex, std::uint32_t id) { return (tex ? 0x80000000u : 0u) | (id & 0x7FFFFFFFu); }
    void su_drop(bool tex, std::uint32_t id) {
        if (!su_mode_) return;
        const auto it = su_keep_.find(su_key(tex, id));
        if (it == su_keep_.end()) return;
        su_total_ -= std::min(su_total_, it->second.size());
        su_keep_.erase(it);
    }
    void su_clear() {
        su_keep_.clear();
        su_total_ = 0;
    }
    // =3: the memory an equal update would leave alone, against the kept bytes (true: the same)
    bool su_mem_same(bool tex, std::uint32_t id, const std::vector<std::uint8_t>& k) {
        if (!tex) {
            if (id >= buffers_.size() || !buffers_[id].mem || buffers_[id].cap < k.size()) return false;
            return std::memcmp(buffers_[id].mem, k.data(), k.size()) == 0;
        }
        if (id >= textures_.size()) return false;
        const Tex& t = textures_[id];
        if (!t.mem || t.swz || t.pal || t.ref) return true;   // (not comparable as linear rows: counted as checked)
        const std::size_t row = std::size_t(t.w) * 4;
        if (k.size() != row * std::size_t(t.h)) return false;
        for (int y = 0; y < t.h; ++y)
            if (std::memcmp(t.mem + std::size_t(y) * t.stride * 4, k.data() + std::size_t(y) * row, row) != 0) return false;
        return true;
    }
    // an in-place update of `bytes` from `data`: true = skip the write (=1 and the bytes equal what the memory holds)
    bool su_same(bool tex, std::uint32_t id, const void* data, std::size_t bytes) {
        SuCount& c = su_[tex ? 1 : 0];
        ++c.n;
        c.bytes += bytes;
        const std::uint32_t key = su_key(tex, id);
        auto it = su_keep_.find(key);
        if (it != su_keep_.end() && it->second.size() == bytes && (bytes == 0 || std::memcmp(it->second.data(), data, bytes) == 0)) {
            ++c.eq;
            c.eq_bytes += bytes;
            if (su_mode_ == 3) {
                ++su_checked_;
                if (!su_mem_same(tex, id, it->second)) {
                    if (++su_bad_ <= 4)
                        std::printf("[b3gfx] RC-2 SAMEUP check frame %llu: %s %u (%zu bytes): the memory DIFFERS from the kept bytes\n",
                                    (unsigned long long)frames_, tex ? "texture" : "buffer", unsigned(id), bytes);
                }
            }
            return su_mode_ == 1;
        }
        const std::size_t had = it != su_keep_.end() ? it->second.size() : 0;
        if (bytes && bytes <= su_max_ && su_total_ - std::min(su_total_, had) + bytes <= su_budget_) {
            if (it == su_keep_.end()) it = su_keep_.emplace(key, std::vector<std::uint8_t>()).first;
            const std::uint8_t* p = static_cast<const std::uint8_t*>(data);
            it->second.assign(p, p + bytes);
            su_total_ = su_total_ - std::min(su_total_, had) + bytes;
        } else if (it != su_keep_.end()) {
            su_total_ -= std::min(su_total_, had);
            su_keep_.erase(it);
        }
        return false;
    }
    void su_line() {
        if (!su_mode_) return;
        const double n = double(std::max<std::uint64_t>(1, frames_ - su_frames0_));
        std::printf("[b3gfx] RC-2 uploads (B3VITA_GXM_SAMEUP %d) a frame: buffers %.1f (%.1f KB), equal %.1f (%.1f KB); textures %.1f (%.1f KB), "
                    "equal %.1f (%.1f KB); the in-place writes %.3f ms a frame (buffers %.3f, textures %.3f; the compare included); kept %zu copies "
                    "(%.0f KB); check %llu compared, %llu differ\n",
                    su_mode_, double(su_[0].n) / n, double(su_[0].bytes) / n / 1024.0, double(su_[0].eq) / n, double(su_[0].eq_bytes) / n / 1024.0,
                    double(su_[1].n) / n, double(su_[1].bytes) / n / 1024.0, double(su_[1].eq) / n, double(su_[1].eq_bytes) / n / 1024.0,
                    double(su_[0].ns + su_[1].ns) / n / 1e6, double(su_[0].ns) / n / 1e6, double(su_[1].ns) / n / 1e6, su_keep_.size(),
                    double(su_total_) / 1024.0, (unsigned long long)su_checked_, (unsigned long long)su_bad_);
        su_[0] = SuCount{};
        su_[1] = SuCount{};
        su_frames0_ = frames_;
    }
