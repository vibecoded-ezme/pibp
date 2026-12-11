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
};

struct EncodeOptions
{
    int level{ 6 };
    size_t threads{ 0 };
    size_t chunkSize{ 128U * 1024U };
    size_t cutoff{ 128U * 1024U };
    // 0..4 select a fixed filter, 5 selects the adaptive MinSum heuristic,
    // 6 runs a sample-based strategy search, 7..10 select Entropy, Bigrams,
    // BigEnt, or Brute.
    int filter{ 6 };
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
