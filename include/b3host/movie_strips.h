// movie_strips.h -- a movie picture's sceMpegGetPicture RGB32 strips made on first use instead of by the decode-ahead worker.
// B3NATIVE_MPEG_NOSTRIPS (platform_movie.cpp nostrips_mode, mpeg2_decoder.cpp Pipe::convert): =1 the worker converts a picture
// into its linear image (and the side fill's sums) only, without the 900 KB of strips; the picture carries a source holding
// the decoder's frame (its planes: never written again while held) and makes the strips with the same strips_range on first
// use (at a LAZYGUEST fence or when a reader needs the bytes). The bytes are the worker's by construction.
// =2 the check: the worker also makes the strips the old way and compares; every rebuild is compared with them. Only under
// B3NATIVE_MOVIE_LAZYGUEST's preconditions. Header-only and host-free.
#ifndef B3HOST_MOVIE_STRIPS_H
#define B3HOST_MOVIE_STRIPS_H

#include <cstdint>
#include <memory>
#include <vector>

namespace b3host {

class MovieStripsSource {
public:
    virtual ~MovieStripsSource() = default;
    // the strips' length (macroblocks of the display size x 1024)
    virtual std::uint32_t bytes() const = 0;
    // the strips: made once (thread-safe; about 8 ms on the Vita), then the same buffer (never written again)
    virtual std::shared_ptr<const std::vector<std::uint8_t>> get() const = 0;
    // made already (get() returns at once)
    virtual bool made() const = 0;
};
using MovieStripsSourcePtr = std::shared_ptr<const MovieStripsSource>;

}  // namespace b3host

#endif
