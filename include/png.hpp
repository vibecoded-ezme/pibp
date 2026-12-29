#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "common.hpp"

namespace pibp
{
struct Chunk
{
    std::array<char, 4> type{};
    pibp::Vector<uint8_t> data;
};

struct AnimationFrame
{
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint32_t x{ 0 };
    uint32_t y{ 0 };
    uint16_t delayNum{ 0 };
    uint16_t delayDen{ 0 };
    uint8_t disposeOp{ 0 };
    uint8_t blendOp{ 0 };
    // True for the frame carried by the default image (IDAT).  Its pixels
    // stay in Image::raw instead of being duplicated here.
    bool defaultImage{ false };
    // Unfiltered frame rectangle, rowBytes * height bytes.
    RawBuffer raw;
};

struct Image
{
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    uint8_t bitDepth{ 8 };
    uint8_t colorType{ 6 };
    uint8_t compression{ 0 };
    uint8_t filterMethod{ 0 };
    uint8_t interlace{ 0 };
    uint8_t channels{ 4 };
    size_t rowBytes{ 0 };
    // True when an Adam7 input was converted to a non-interlaced raster.
    bool deinterlaced{ false };
    // APNG animation control, if present.  Animation frames are decoded and
    // re-encoded like the default image; their fcTL metadata is preserved.
    bool animated{ false };
    uint32_t animationFrames{ 0 };
    uint32_t animationPlays{ 0 };
    // Number of independent chunks decoded from piBP metadata, or 0 when the
    // image was decoded as an ordinary PNG stream.
    size_t pibpChunks{ 0 };
    // Frames in acTL order.  The first entry is the default-image frame when
    // its fcTL appears before IDAT.
    pibp::Vector<AnimationFrame> frames;
    // Unfiltered pixel rows, rowBytes * height bytes.
    RawBuffer raw;
    // Ancillary chunks before the first IDAT and after the last IDAT.
    pibp::Vector<Chunk> before;
    pibp::Vector<Chunk> after;
};

enum class ChunkMode
{
    Default,
    StripSafe,
    StripAll,
    Strip,
    Keep
};

struct ReadOptions
{
    size_t threads{ 0 };
    ChunkMode chunkMode{ ChunkMode::Default };
    // Optional chunk names for ChunkMode::Strip and ChunkMode::Keep.
    pibp::Vector<std::array<char, 4>> chunkList;
};

// Row-filter strategies, numbered like oxipng's -f/--filters option so the
// same numbers can be used with either tool.
enum FilterMode : int
{
    FILTER_NONE = 0,
    FILTER_SUB = 1,
    FILTER_UP = 2,
    FILTER_AVERAGE = 3,
    FILTER_PAETH = 4,
    FILTER_MIN_SUM = 5,
    FILTER_ENTROPY = 6,
    FILTER_BIGRAMS = 7,
    FILTER_BIGENT = 8,
    FILTER_BRUTE = 9,
    // pibp-only per-row selectors.  They still emit standard PNG filter bytes
    // 0..4; only the rule that picks the row filter differs.
    FILTER_RUN_LENGTH = 10,
    FILTER_CONDITIONAL_ENTROPY = 11,
    FILTER_LZ77 = 12,
    FILTER_LZ77_ENTROPY = 13,
    // pibp-only: sample-based search over the six fast strategies.
    FILTER_AUTO = 14
};

struct EncodeOptions
{
    int level{ 6 };
    size_t threads{ 0 };
    size_t chunkSize{ 128ULL * 1024U };
    size_t cutoff{ 128ULL * 1024U };
    // Strategy used when `filters` is empty.  May be FILTER_AUTO.
    int filter{ FILTER_AUTO };
    // Concrete candidate strategies from pibp_set_filter_list().  When more
    // than one is given, each is encoded and the smallest output wins.
    pibp::Vector<int> filters;
    // Emit an Adam7-interlaced PNG.  This is a testing aid: the output is a
    // single stream without independent chunks or piBP metadata.
    bool interlace{ false };
    // Emit the private piBP metadata chunk when non-interlaced output has
    // multiple independent compressed groups.  This does not affect chunking
    // or compression.
    bool pibpOutput{ true };
};

struct EncodeStats
{
    size_t outputBytes{ 0 };
    size_t chunks{ 0 };
    int filterMode{ 0 };
    size_t filterCandidates{ 0 };
};

// Incremental byte input source for streaming callback decoders.  read()
// returns 0 for EOF; errors are reported by throwing an internal_error (the
// callback adapter preserves the application's pibp_error and diagnostic).
class StreamInput
{
public:
    virtual ~StreamInput() = default;
    virtual size_t read(uint8_t* buffer, size_t capacity) = 0;
};

// Incremental byte output sink for streaming callback encoders.  write() is
// called serially on the encoding thread; it must consume all `size` bytes or
// throw an internal_error.
class ByteSink
{
public:
    virtual ~ByteSink() = default;
    virtual void write(const uint8_t* data, size_t size) = 0;
};

Image read_png(const fs::path& path, const ReadOptions& options = {});
Image read_png_memory(const uint8_t* data,
                      size_t size,
                      const ReadOptions& options = {});
Image read_png_stream(StreamInput& input, const ReadOptions& options = {});
EncodeStats write_png(const fs::path& path, const Image& image, const EncodeOptions& options);
EncodeStats write_png_memory(const Image& image,
                             const EncodeOptions& options,
                             pibp::ByteVector& output);
EncodeStats write_png_stream(const Image& image,
                             const EncodeOptions& options,
                             ByteSink& sink);

// Convert an 8-bit truecolor image and its APNG frames to an indexed PNG when
// the whole image uses at most 256 distinct RGBA colors.  The conversion is
// lossless and uses the smallest palette bit depth that fits the color count.
// Returns true when the image was converted.
bool reduce_to_palette(Image& image);

}  // namespace pibp
