// a Spu2Mixer proxy that records every call the IOP executor makes, with its arguments and results, to a file
// (B3_SPU_REC=<file>, platform_rwa.cpp).
#ifndef B3_AUDIO_SPU2_MIXER_REC_H
#define B3_AUDIO_SPU2_MIXER_REC_H

#include "spu2_mixer.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

namespace b3audio {

enum class RecOp : uint8_t {
    Param, Addr, Switch, CoreAttr, Effect, Trans,   // writes: a = the value / address / transfer address, b = n
    GetParam, GetAddr, GetSwitch,                   // reads: a = the result
    Run,                                            // t = the target, a = the time returned (low 32 bits)
    ReadOutput,                                     // a = frames returned
    SramRead,                                       // a = address, b = n
    RunHi,                                          // after Run: t = the full time returned
};

#pragma pack(push, 1)
struct RecHead {
    uint8_t op;
    uint64_t t;
    uint16_t entry;
    uint32_t a, b;
};
#pragma pack(pop)
static_assert(sizeof(RecHead) == 19, "RecHead packed");

class Spu2MixerRec final : public Spu2Mixer {
public:
    Spu2MixerRec(std::unique_ptr<Spu2Mixer> inner, std::FILE* f) : in_(std::move(inner)), f_(f) {}
    ~Spu2MixerRec() override {
        if (f_) std::fclose(f_);
    }
    Spu2Mixer& inner() { return *in_; }

    void set_param(uint64_t t, uint16_t e, uint16_t v) override { rec(RecOp::Param, t, e, v, 0); in_->set_param(t, e, v); }
    void set_addr(uint64_t t, uint16_t e, uint32_t a) override { rec(RecOp::Addr, t, e, a, 0); in_->set_addr(t, e, a); }
    void set_switch(uint64_t t, uint16_t e, uint32_t v) override { rec(RecOp::Switch, t, e, v, 0); in_->set_switch(t, e, v); }
    void set_core_attr(uint64_t t, uint16_t e, uint16_t v) override { rec(RecOp::CoreAttr, t, e, v, 0); in_->set_core_attr(t, e, v); }
    void set_effect_attr(uint64_t t, int core, const Spu2EffectAttr& x) override {
        rec(RecOp::Effect, t, 0, static_cast<uint32_t>(core), 0);
        int32_t w[4] = {x.core, x.mode, static_cast<int32_t>(static_cast<uint16_t>(x.depth_l)) | static_cast<int32_t>(x.depth_r) << 16, x.delay};
        std::fwrite(w, 4, 4, f_);
        std::fwrite(&x.feedback, 4, 1, f_);
        in_->set_effect_attr(t, core, x);
    }
    void voice_trans(uint64_t t, int ch, uint32_t spu, const uint8_t* src, uint32_t n) override {
        rec(RecOp::Trans, t, static_cast<uint16_t>(ch | (src ? 0 : 0x100)), spu, n);
        if (src && n) std::fwrite(src, 1, n, f_);
        in_->voice_trans(t, ch, spu, src, n);
    }
    uint16_t get_param(uint64_t t, uint16_t e) override { const uint16_t r = in_->get_param(t, e); rec(RecOp::GetParam, t, e, r, 0); return r; }
    uint32_t get_addr(uint64_t t, uint16_t e) override { const uint32_t r = in_->get_addr(t, e); rec(RecOp::GetAddr, t, e, r, 0); return r; }
    uint32_t get_switch(uint64_t t, uint16_t e) override { const uint32_t r = in_->get_switch(t, e); rec(RecOp::GetSwitch, t, e, r, 0); return r; }
    const uint8_t* sound_ram() const override { return in_->sound_ram(); }
    void note_sram_read(uint32_t spu, uint32_t n) override { rec(RecOp::SramRead, 0, 0, spu, n); in_->note_sram_read(spu, n); }
    uint64_t run(uint64_t t, uint32_t* irq) override {
        const uint64_t r = in_->run(t, irq);
        rec(RecOp::Run, t, 0, static_cast<uint32_t>(r), *irq);
        rec(RecOp::RunHi, r, 0, 0, 0);
        return r;
    }
    size_t read_output(int16_t* lr, size_t max_frames) override {
        const size_t n = in_->read_output(lr, max_frames);
        rec(RecOp::ReadOutput, 0, 0, static_cast<uint32_t>(n), 0);
        std::fflush(f_);   // once a VBlank or so: the file is whole up to here if the run ends abruptly
        return n;
    }

private:
    void rec(RecOp op, uint64_t t, uint16_t e, uint32_t a, uint32_t b) {
        RecHead h{static_cast<uint8_t>(op), t, e, a, b};
        std::fwrite(&h, sizeof h, 1, f_);
    }
    std::unique_ptr<Spu2Mixer> in_;
    std::FILE* f_;
};

}  // namespace b3audio

#endif
