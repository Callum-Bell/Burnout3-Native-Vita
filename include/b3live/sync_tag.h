#pragma once
// The render pipe's synced device calls by caller (B3NATIVE_RENDER_PIPE_SYNC_TAG=1, default 0). The loop thread carries a tag
// (a string literal: the phase it is in) that the parts below set while they run; PipeDevice::sync counts each synced call
// under (call, tag) with its wait for the submitter, and the RES-P line gets " synced by caller: <call>@<tag> <n> (<wait>
// ms) ..." (most frequent first; past 24 rows: "others"). Tags: live.cpp "feed drain", "scene update", "frame_at", "HUD",
// "HUD ahead"; view.cpp draw_list's parts ("dl head" .. "dl after"); no tag: "loop". A SyncTag on the stack sets and restores
// it. Off: one cached flag load where a tag would be set.
#include <cstdlib>

namespace b3live {

inline bool sync_tag_on() {
    static const bool on = [] {
        const char* e = std::getenv("B3NATIVE_RENDER_PIPE_SYNC_TAG");
        return e && *e == '1';
    }();
    return on;
}
// the calling thread's tag (nullptr: none; the loop thread is the only one that sets it)
inline const char*& sync_tag() {
    static thread_local const char* tag = nullptr;
    return tag;
}
// the tag for a scope: set at the start, the one before put back at the end (nothing when the switch is off)
struct SyncTag {
    const char* prev = nullptr;
    bool on = false;
    explicit SyncTag(const char* t) : on(sync_tag_on()) {
        if (!on) return;
        prev = sync_tag();
        sync_tag() = t;
    }
    ~SyncTag() {
        if (on) sync_tag() = prev;
    }
    SyncTag(const SyncTag&) = delete;
    SyncTag& operator=(const SyncTag&) = delete;
};

}  // namespace b3live
