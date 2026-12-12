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
    std::vector<uint8_t> data;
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
    // APNG animation control, if present.  Animation chunks are preserved.
    bool animated{ false };
    uint32_t animationFrames{ 0 };
    // Unfiltered pixel rows, rowBytes * height bytes.
    std::vector<uint8_t> raw;
    // Ancillary chunks before the first IDAT and after the last IDAT.
    std::vector<Chunk> before;
    std::vector<Chunk> after;
};

struct ReadOptions
{
    size_t threads{ 0 };
    bool verbose{ false };
    // Preserve the standard unsafe-to-copy color chunks whose meaning does
    // not depend on the compressed byte stream.
    bool keepSafe{ false };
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
    size_t chunkSize{ 128U * 1024U };
    size_t cutoff{ 128U * 1024U };
    // Strategy used when `filters` is empty.
    int filter{ FILTER_AUTO };
    // Candidate strategies.  When more than one is given, each is encoded and
    // the smallest output wins.  FILTER_AUTO entries are resolved first.
    std::vector<int> filters;
    bool verbose{ false };
};

struct EncodeStats
{
    size_t outputBytes{ 0 };
    size_t inputBytes{ 0 };
    size_t chunks{ 0 };
    size_t compressedBytes{ 0 };
};

Image read_png(const fs::path& path, const ReadOptions& options = {});
EncodeStats write_png(const fs::path& path, const Image& image, const EncodeOptions& options);

}  // namespace pibp
