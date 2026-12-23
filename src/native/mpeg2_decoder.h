// mpeg2_decoder.h -- a native MPEG-2 video decoder for the game's movies: the replacement for the emulated IPU
// (src/native/ipu_model.h) and the retail libmpeg on top of it, so movies need no PS2 hardware model.
#ifndef B3NATIVE_MPEG2_DECODER_H
#define B3NATIVE_MPEG2_DECODER_H

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "b3host/movie_image.h"    // the linear image's type
#include "b3host/movie_strips.h"   // the strips made on first use

namespace b3native {

struct Mpeg2Picture {
    int width = 0, height = 0;         // the coded size (macroblock multiples) and the display size below
    int display_w = 0, display_h = 0;
    int type = 0;                      // 1 I, 2 P, 3 B
    int temporal_reference = 0;
    std::uint64_t decode_index = 0;    // the order it was decoded in
    std::vector<std::uint8_t> y, cb, cr;   // planes: y width x height, cb / cr (width / 2) x (height / 2)
    // the picture already converted into sceMpegGetPicture's RGB32 strips (mpeg2_strips below, every macroblock of the
    // display size) by the decode-ahead worker (Mpeg2Decoder::set_ahead); null: not converted.
    std::shared_ptr<const std::vector<std::uint8_t>> strips;
    // the same picture as one linear RGBA image (16 mbw x 16 mbh, rows of 64 mbw bytes, PS2 alpha 0x80 -> 0xFF: the
    // feed's movie_pixels16 of each strip row, src/b3replay/hud.cpp)
    b3host::MovieImagePtr linear;
    // B3NATIVE_MPEG_NOSTRIPS, b3host/movie_strips.h: the worker made the linear image only; the strips (strips null)
    // made on first use from the decoder's kept planes (null: none)
    b3host::MovieStripsSourcePtr strips_src;
};

// sceMpegGetPicture's RGB32 output of a picture (platform_movie.cpp): n macroblocks (column-major: strip c of 16 pixels
// the full height, macroblock k = c x rows + r), 16 rows of 64 bytes each
void mpeg2_strips(const std::uint8_t* y, const std::uint8_t* cb, const std::uint8_t* cr, int width, int dw, int dh,
                  std::uint32_t n, std::uint8_t* out);

class Mpeg2Decoder {
public:
    Mpeg2Decoder();
    ~Mpeg2Decoder();
    void feed(const std::uint8_t* data, std::size_t n);
    void finish();                     // no more data: the last picture and the held reference come out
    bool next_picture(Mpeg2Picture& out);
    void reset();                      // a new stream (a looping movie restarts here)
    bool ended() const;                // the sequence_end_code was decoded (its last picture is out)
    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    std::uint64_t pictures_decoded() const { return decoded_; }

    // decode ahead on a worker thread. The stream's bytes are handed over as they are put (put(), ahead of feed())
    struct AheadStats {
        std::uint64_t taken = 0, in_place = 0, waits = 0, mismatch = 0, off = 0;
        double wait_ms = 0, wait_max_ms = 0;
        std::string why;   // the last reason the worker was not used
        // the worker's own time: pictures decoded, ms decoding / converting into strips in all; the buffers its pools
        // reused / made (B3NATIVE_MPEG_FE5)
        std::uint64_t w_pictures = 0, w_pooled = 0, w_fresh = 0;
        double w_decode_ms = 0, w_strips_ms = 0;
        std::uint64_t s_pictures = 0, s_reads = 0;
        double s_decode_ms = 0, s_coef_ms = 0, s_idct_ms = 0, s_pred_ms = 0, s_store_ms = 0;
        // B3NATIVE_MPEG_STAGES=N (N >= 2): the sampling period, the clock reads' own cost (ms in all; the stages are
        // scaled by N with one read's cost taken out of each interval)
        std::uint64_t s_period = 0;
        double s_clock_ms = 0;
        // pictures the worker decoded with the reconstruction thread (B3NATIVE_MPEG_SPLIT): their decode (wall), the
        // parse thread's waits in it (ring full, the drain), the reconstruction thread's busy time
        std::uint64_t w_split = 0, w_edge = 0, w_linear = 0;
        double w_split_decode_ms = 0, w_split_wait_ms = 0, w_split_recon_ms = 0, w_split_strips_ms = 0;
        // B3NATIVE_MOVIE_ZEROCOPY: linear images in the platform's GPU-mapped blocks; their data cache cleans (ms)
        std::uint64_t w_mapped = 0;
        double w_clean_ms = 0;
        // B3NATIVE_MOVIE_FILL: side fills made by the worker; their blur passes (ms; the box sums are in the strips)
        std::uint64_t w_fill = 0;
        double w_fill_ms = 0;
        // B3NATIVE_MPEG_PIPE: pictures converted (strips, linear image, side fill, clean) and handed over by the
        // pipeline thread while the worker decodes the next
        std::uint64_t w_pipe = 0, w_fill_regs = 0;
        double w_pipe_wait_ms = 0, w_gate_ms = 0, w_pipe_strips_ms = 0;
        // the worker's waits for input bytes (every byte put already taken: the feed is behind) and their ms
        std::uint64_t w_input_waits = 0, w_cpu_pictures = 0;
        double w_input_wait_ms = 0, w_cpu_decode_ms = 0, w_cpu_strips_ms = 0, w_cpu_wall_decode_ms = 0, w_cpu_wall_strips_ms = 0;
        // B3NATIVE_MPEG_BPAR: B pictures decoded and converted on the B helper thread while the worker decodes the next
        // pictures (their decode and conversion ms there), B pictures the worker decoded itself (the helper busy)
        std::uint64_t w_bpar = 0, w_bpar_self = 0, w_bpar_held_max = 0;
        double w_bpar_decode_ms = 0, w_bpar_conv_ms = 0;
        // B3NATIVE_MPEG_STAGES_CPU=1: Pipe::convert's parts in the converting thread's CPU ms, [0] the pipeline
        // thread's pictures, [1] the B helper's
        std::uint64_t w_cv_pictures[2] = {};
        double w_cv_cpu_ms[2][5] = {};
        double w_cv_wall_ms[2] = {};
        double w_bpar_cpu_decode_ms = 0;
    };
    void set_ahead(int lead, bool planes, int nostrips = 0);
    void put(const std::uint8_t* data, std::size_t n);   // the stream's next bytes (put before they are fed)
    void drop_unfed();                                   // the bytes put and not yet fed will not be fed (a ring reset)
    AheadStats ahead_stats() const;
    static void set_worker_init(void (*fn)());           // run first on each worker thread (the Vita: its core)
    // the reconstruction thread's (B3NATIVE_MPEG_SPLIT): init first on the thread, tick before each batch of work (the
    // Vita: its core and priority, FE-4's front-end placement)
    static void set_split_init(void (*init)(), void (*tick)());
    // B3NATIVE_JOIN_BOOST: called by the parse thread around each wait for the reconstruction thread (the ring full,
    // the drain): 1 before, 0 after (the Vita: the reconstruction thread at the waiter's priority meanwhile)
    static void set_split_boost(void (*boost)(int on));
    // B3NATIVE_MPEG_PIPE: the pipeline thread's (the conversion of each picture the worker decoded): init first on the
    // thread, tick before each picture (the Vita: its cores and priority)
    static void set_pipe_init(void (*init)(), void (*tick)());
    // B3NATIVE_MPEG_BPAR: the B helper thread's init, first on the thread (the Vita: its cores and priority)
    static void set_bpar_init(void (*init)());
    // this decoder's work cut to a level, cumulative (0 the parse, 1 + the IDCT, 2 + the prediction, 3 everything: the
    // default).
    void set_bench_stage(int stage);

    // YCbCr -> RGBA32 (display size) as the IPU's CSC to RGB32 [C manual 8.6.1, mpeg_dsp.h csc_pixel]: the same
    // fixed-point terms and rounding
    static void to_rgba(const Mpeg2Picture& p, std::vector<std::uint8_t>& rgba, int th0 = 0, int th1 = 0);

private:
    friend int mpeg2_selftest(unsigned seed, int iters);
    friend void mpeg2_prewarm_work();   // AUDIO D1 (Impl's MC2 / PLD first-use inits)
    struct Impl;
    struct Ahead;
    struct Split;
    struct Pipe;
    struct BPar;
    std::unique_ptr<Ahead> ahead_;   // (declared first: destroyed after m_, stopped in the destructor)
    std::unique_ptr<Impl> m_;
    std::string error_;
    std::uint64_t decoded_ = 0;
};

// the decoder's fast paths (prediction, reconstruction; NEON on ARM) against its original per-pixel code on random
// blocks; the number of differing blocks (0 = the same bytes). Run by the Vita bench.
int mpeg2_selftest(unsigned seed, int iters);

// B3NATIVE_MPEG_PREWARM, default 0: nothing: the decoder's first-use self-checks and table builds
void mpeg2_prewarm_start();
void mpeg2_prewarm_work();

// B3NATIVE_MPEG_BENCH, src/native/platform_movie.cpp: the decoder's cost by stage on the calling thread.
std::size_t mpeg2_bench_cut(const std::uint8_t* es, std::size_t bytes, int pictures);
// `es` (a cut as above) decoded `passes` times, each pass at six cumulative levels, every level a new decoder fed in 64
// KB pieces as the game's ring feeds
//   parse (the coefficients decoded; no IDCT, prediction or store), +IDCT, +MC (the prediction), +store (the whole
//   decode: the planes), +strips (strips_range into sceMpegGetPicture's RGB32 strips), +linear (the strips and the
//   linear image in the same pass, as the worker converts)
void mpeg2_bench(const std::uint8_t* es, std::size_t bytes, int passes, const char* what);

}  // namespace b3native

#endif
