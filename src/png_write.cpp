#include "png.hpp"
#include "codec.hpp"
#include "filter.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <zlib.h>

#ifndef _WIN32
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#endif

namespace pibp
{
namespace
{
constexpr size_t MAX_CHUNK = MAX_BLOCK_BYTES;
// Split compressed APNG frame data so each fdAT chunk stays below the
// ancillary chunk limits used by older readers.
constexpr size_t MAX_FDAT_CHUNK = 8ULL * 1024U * 1024U;
// One compressed wave is held at a time; bound its input size so a very
// large -b does not allocate a full image's worth of filtered buffers.
constexpr size_t MAX_WAVE_BYTES = 128ULL * 1024U * 1024U;
std::atomic<uint64_t> TEMP_COUNTER{ 0 };
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

struct CompressedGroup
{
    std::vector<uint8_t> data;
    uint32_t adler{ 0 };
    size_t uncompressedSize{ 0 };
};

struct PibpEntry
{
    uint64_t offset{ 0 };
    uint32_t compressedSize{ 0 };
    uint32_t uncompressedSize{ 0 };
};

struct ChunkPart
{
    const uint8_t* data{ nullptr };
    size_t size{ 0 };
};

void
write_chunk_parts(FILE* out,
                  const char type[4],
                  std::initializer_list<ChunkPart> parts)
{
    size_t total = 0;
    for (const ChunkPart& part : parts) {
        if (part.size > MAX_PNG_CHUNK_BYTES - total) {
            throw std::runtime_error("PNG chunk is too large");
        }
        total += part.size;
    }
    uint8_t header[8];
    store_be32(header, static_cast<uint32_t>(total));
    std::memcpy(header + 4, type, 4);
    write_all(out, header, sizeof(header));
    uint32_t crc = crc32_bytes(0, type, 4);
    for (const ChunkPart& part : parts) {
        if (part.size == 0) {
            continue;
        }
        write_all(out, part.data, part.size);
        crc = crc32_bytes(crc, part.data, part.size);
    }
    uint8_t trailer[4];
    store_be32(trailer, crc);
    write_all(out, trailer, sizeof(trailer));
}

void
write_chunk(FILE* out, const char type[4], const uint8_t* data, size_t size)
{
    write_chunk_parts(out, type, { { data, size } });
}

void
write_chunk(FILE* out, const char type[4], const std::vector<uint8_t>& data)
{
    write_chunk(out, type, data.data(), data.size());
}

uint8_t
zlib_header(int level)
{
    // CMF: deflate, 32 KiB window.  FLEVEL is advisory; FCHECK makes the
    // two-byte header a multiple of 31.
    const uint8_t cmf = 0x78;
    const uint8_t flevel = level <= 1 ? 0 : (level <= 5 ? 1 : (level == 6 ? 2 : 3));
    uint16_t header = static_cast<uint16_t>(cmf) << 8U;
    header |= static_cast<uint16_t>(flevel) << 6U;
    header |= static_cast<uint16_t>((31U - (header % 31U)) % 31U);
    return static_cast<uint8_t>(header & 0xFFU);
}

std::vector<RowGroup>
make_groups(const Image& image, size_t chunkSize, size_t cutoff)
{
    const size_t stride = image.rowBytes + 1;
    const uint64_t total = static_cast<uint64_t>(stride) * image.height;
    std::vector<RowGroup> groups;

    if (total <= cutoff) {
        groups.push_back(RowGroup{ 0, image.height, static_cast<size_t>(total) });
        return groups;
    }

    uint32_t row = 0;
    while (row < image.height) {
        size_t bytes = 0;
        uint32_t count = 0;
        while (static_cast<uint64_t>(row) + count < image.height) {
            if (count != 0 && bytes + stride > chunkSize) {
                break;
            }
            bytes += stride;
            ++count;
        }
        // A single row cannot be split across independent chunks.  Every
        // multi-row group stays under chunkSize, so only the one-row case may
        // exceed MAX_CHUNK, up to one raw row (bounded by MAX_FILTERED_BYTES).
        if (bytes > MAX_FILTERED_BYTES) {
            throw std::runtime_error("PNG row group is too large");
        }
        if (bytes > MAX_CHUNK && count > 1) {
            throw std::runtime_error("PNG row group is too large");
        }
        groups.push_back(RowGroup{ row, count, bytes });
        row += count;
    }

    // Avoid a tiny final chunk that pays a sync-flush and IDAT overhead.
    if (groups.size() > 1
        && groups.back().filteredSize < GROUP_MERGE_SLACK) {
        RowGroup& last = groups[groups.size() - 2];
        last.rows += groups.back().rows;
        last.filteredSize += groups.back().filteredSize;
        groups.pop_back();
    }
    return groups;
}

// Feed one filtered segment to an already-initialized deflate stream and
// append the compressed bytes to `output`.  `used` is the number of valid
// bytes in `output`; it is updated in place.  Z_NO_FLUSH segments do not force
// a block boundary, so the result matches compressing the concatenation.
void
compress_stream(z_stream& zs,
                const uint8_t* data,
                size_t size,
                int flush,
                std::vector<uint8_t>& output,
                size_t& used)
{
    if (size > std::numeric_limits<uInt>::max()) {
        throw std::runtime_error("filtered segment is too large");
    }
    if (output.size() < 64ULL * 1024U) {
        output.resize(64ULL * 1024U);
    }
    zs.next_in = const_cast<Bytef*>(data);
    zs.avail_in = static_cast<uInt>(size);
    for (;;) {
        if (used == output.size()) {
            const size_t nextSize = output.size() > (std::numeric_limits<size_t>::max() / 2U)
                ? output.size() + (1U << 20) : output.size() * 2U;
            if (nextSize > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("compressed PNG chunk is too large");
            }
            output.resize(nextSize);
        }
        zs.next_out = output.data() + used;
        zs.avail_out = static_cast<uInt>(output.size() - used);
        const int result = deflate(&zs, flush);
        if (result == Z_STREAM_ERROR) {
            throw std::runtime_error("deflate failed");
        }
        used = output.size() - zs.avail_out;
        if (flush == Z_FINISH) {
            if (result == Z_STREAM_END) {
                break;
            }
        } else if (zs.avail_in == 0 && zs.avail_out > 0) {
            break;
        }
    }
}

struct PaletteEntry
{
    uint8_t r{ 0 };
    uint8_t g{ 0 };
    uint8_t b{ 0 };
    uint8_t a{ 255 };
};

struct PaletteBuild
{
    // At most 256 entries fit in 512 open-addressed slots, so linear probing
    // always finds an empty slot and stays cache-friendly.
    static constexpr size_t TABLE_SIZE = 512;
    static constexpr uint16_t EMPTY = 0xFFFF;

    std::array<uint16_t, TABLE_SIZE> table{};
    std::vector<uint32_t> keys;
    std::vector<PaletteEntry> entries;

    PaletteBuild()
    {
        table.fill(EMPTY);
    }

    static uint32_t key_of(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return (static_cast<uint32_t>(r) << 24U)
            | (static_cast<uint32_t>(g) << 16U)
            | (static_cast<uint32_t>(b) << 8U) | a;
    }

    static size_t hash(uint32_t key)
    {
        key ^= key >> 16U;
        key *= 0x7FEB352DU;
        key ^= key >> 15U;
        key *= 0x846CA68BU;
        key ^= key >> 16U;
        return key & (TABLE_SIZE - 1U);
    }

    bool add(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        const uint32_t key = key_of(r, g, b, a);
        for (size_t pos = hash(key);; pos = (pos + 1U) & (TABLE_SIZE - 1U)) {
            const uint16_t slot = table[pos];
            if (slot == EMPTY) {
                if (entries.size() >= 256) {
                    return false;
                }
                const uint16_t index =
                    static_cast<uint16_t>(entries.size());
                table[pos] = index;
                keys.push_back(key);
                entries.push_back(PaletteEntry{ r, g, b, a });
                return true;
            }
            if (keys[slot] == key) {
                return true;
            }
        }
    }

    uint16_t lookup(uint8_t r, uint8_t g, uint8_t b, uint8_t a) const
    {
        const uint32_t key = key_of(r, g, b, a);
        for (size_t pos = hash(key);; pos = (pos + 1U) & (TABLE_SIZE - 1U)) {
            const uint16_t slot = table[pos];
            if (slot == EMPTY) {
                return EMPTY;
            }
            if (keys[slot] == key) {
                return slot;
            }
        }
    }
};

uint8_t
palette_alpha(const uint8_t* pixel,
              bool hasAlpha,
              bool hasTransparent,
              uint32_t transparentKey)
{
    if (hasAlpha) {
        return pixel[3];
    }
    if (hasTransparent) {
        const uint32_t key = (static_cast<uint32_t>(pixel[0]) << 16U)
            | (static_cast<uint32_t>(pixel[1]) << 8U) | pixel[2];
        return key == transparentKey ? 0 : 255;
    }
    return 255;
}

bool
scan_palette_colors(PaletteBuild& build,
                    const uint8_t* raw,
                    size_t rowBytes,
                    uint32_t width,
                    uint32_t height,
                    size_t pixelBytes,
                    bool hasAlpha,
                    bool hasTransparent,
                    uint32_t transparentKey)
{
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* pixel = raw + static_cast<size_t>(y) * rowBytes;
        for (uint32_t x = 0; x < width; ++x, pixel += pixelBytes) {
            if (!build.add(pixel[0], pixel[1], pixel[2],
                           palette_alpha(pixel, hasAlpha, hasTransparent,
                                         transparentKey))) {
                return false;
            }
        }
    }
    return true;
}

void
pack_palette_rows(const PaletteBuild& build,
                  const uint8_t* raw,
                  size_t rowBytes,
                  uint32_t width,
                  uint32_t height,
                  size_t pixelBytes,
                  bool hasAlpha,
                  bool hasTransparent,
                  uint32_t transparentKey,
                  uint8_t bitDepth,
                  RawBuffer& packed)
{
    const size_t packedRowBytes =
        static_cast<size_t>((static_cast<uint64_t>(width) * bitDepth + 7U) / 8U);
    packed.resize(packedRowBytes * height);
    if (bitDepth < 8) {
        std::memset(packed.data(), 0, packed.size());
    }
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* pixel = raw + static_cast<size_t>(y) * rowBytes;
        uint8_t* row = packed.data() + static_cast<size_t>(y) * packedRowBytes;
        for (uint32_t x = 0; x < width; ++x, pixel += pixelBytes) {
            const uint16_t value = build.lookup(
                pixel[0], pixel[1], pixel[2],
                palette_alpha(pixel, hasAlpha, hasTransparent,
                              transparentKey));
            if (bitDepth == 8) {
                row[x] = static_cast<uint8_t>(value);
            } else {
                const size_t bit = static_cast<size_t>(x) * bitDepth;
                const unsigned shift =
                    8U - bitDepth - static_cast<unsigned>(bit % 8U);
                row[bit / 8U] |= static_cast<uint8_t>(value << shift);
            }
        }
    }
}

std::vector<uint8_t>
build_trns(const std::vector<PaletteEntry>& entries)
{
    size_t last = 0;
    bool found = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].a != 255) {
            last = i;
            found = true;
        }
    }
    if (!found) {
        return {};
    }
    std::vector<uint8_t> data(last + 1, 255);
    for (size_t i = 0; i <= last; ++i) {
        data[i] = entries[i].a;
    }
    return data;
}

bool
reduce_to_palette_impl(Image& image)
{
    if ((image.colorType != 2 && image.colorType != 6)
        || image.bitDepth != 8
        || (image.channels != 3 && image.channels != 4)) {
        return false;
    }
    const size_t pixelBytes = image.channels;
    const uint64_t rowBytes = static_cast<uint64_t>(image.width) * pixelBytes;
    if (image.rowBytes != rowBytes
        || image.raw.size() != rowBytes * image.height) {
        return false;
    }
    std::vector<size_t> frameRowBytes(image.frames.size(), 0);
    for (size_t i = 0; i < image.frames.size(); ++i) {
        const AnimationFrame& frame = image.frames[i];
        if (frame.defaultImage) {
            continue;
        }
        const size_t frameBytes = static_cast<size_t>(frame.width) * pixelBytes;
        frameRowBytes[i] = frameBytes;
        if (frame.raw.size() != static_cast<uint64_t>(frameBytes)
                * frame.height) {
            return false;
        }
    }
    const bool hasAlpha = image.colorType == 6;
    bool hasTransparent = false;
    uint32_t transparentKey = 0;
    if (!hasAlpha) {
        for (const Chunk& chunk : image.before) {
            if (std::memcmp(chunk.type.data(), "tRNS", 4) == 0
                && chunk.data.size() == 6) {
                const uint32_t red = (static_cast<uint32_t>(chunk.data[0])
                                      << 8U)
                    | chunk.data[1];
                const uint32_t green = (static_cast<uint32_t>(chunk.data[2])
                                        << 8U)
                    | chunk.data[3];
                const uint32_t blue = (static_cast<uint32_t>(chunk.data[4])
                                       << 8U)
                    | chunk.data[5];
                transparentKey = (red << 16U) | (green << 8U) | blue;
                hasTransparent = true;
                break;
            }
        }
    }

    PaletteBuild build;
    build.keys.reserve(256);
    build.entries.reserve(256);
    if (!scan_palette_colors(build, image.raw.data(), image.rowBytes,
                             image.width, image.height, pixelBytes, hasAlpha,
                             hasTransparent, transparentKey)) {
        return false;
    }
    for (size_t i = 0; i < image.frames.size(); ++i) {
        const AnimationFrame& frame = image.frames[i];
        if (frame.defaultImage) {
            continue;
        }
        if (!scan_palette_colors(build, frame.raw.data(), frameRowBytes[i],
                                 frame.width, frame.height, pixelBytes,
                                 hasAlpha, hasTransparent, transparentKey)) {
            return false;
        }
    }
    if (build.entries.empty()) {
        return false;
    }

    uint8_t bitDepth = 1;
    while (bitDepth < 8
           && (static_cast<size_t>(1U) << bitDepth)
               < build.entries.size()) {
        bitDepth = static_cast<uint8_t>(bitDepth << 1U);
    }

    std::vector<uint8_t> palette(build.entries.size() * 3U);
    for (size_t i = 0; i < build.entries.size(); ++i) {
        palette[i * 3U] = build.entries[i].r;
        palette[i * 3U + 1U] = build.entries[i].g;
        palette[i * 3U + 2U] = build.entries[i].b;
    }
    std::vector<uint8_t> transparency = build_trns(build.entries);

    RawBuffer packedRaw;
    pack_palette_rows(build, image.raw.data(), image.rowBytes, image.width,
                      image.height, pixelBytes, hasAlpha, hasTransparent,
                      transparentKey, bitDepth, packedRaw);
    for (size_t i = 0; i < image.frames.size(); ++i) {
        AnimationFrame& frame = image.frames[i];
        if (frame.defaultImage) {
            continue;
        }
        RawBuffer packedFrame;
        pack_palette_rows(build, frame.raw.data(), frameRowBytes[i],
                          frame.width, frame.height, pixelBytes, hasAlpha,
                          hasTransparent, transparentKey, bitDepth,
                          packedFrame);
        frame.raw = std::move(packedFrame);
    }

    image.raw = std::move(packedRaw);
    image.rowBytes = static_cast<size_t>(
        (static_cast<uint64_t>(image.width) * bitDepth + 7U) / 8U);
    image.bitDepth = bitDepth;
    image.colorType = 3;
    image.channels = 1;

    // Standard color chunks must stay before PLTE.  Partition rather than
    // putting PLTE first so retained color metadata still follows PNG ordering.
    auto precedes_plte = [](const Chunk& chunk) {
        static constexpr std::array<std::array<char, 4>, 6> BEFORE{ {
            { 'c', 'H', 'R', 'M' },
            { 'g', 'A', 'M', 'A' },
            { 'i', 'C', 'C', 'P' },
            { 's', 'B', 'I', 'T' },
            { 's', 'R', 'G', 'B' },
            { 'c', 'I', 'C', 'P' },
        } };
        for (const std::array<char, 4>& type : BEFORE) {
            if (std::memcmp(chunk.type.data(), type.data(), 4) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<Chunk> prePlte;
    std::vector<Chunk> postPlte;
    prePlte.reserve(6);
    postPlte.reserve(image.before.size());
    for (Chunk& chunk : image.before) {
        if (std::memcmp(chunk.type.data(), "PLTE", 4) == 0
            || std::memcmp(chunk.type.data(), "tRNS", 4) == 0
            || std::memcmp(chunk.type.data(), "bKGD", 4) == 0
            || std::memcmp(chunk.type.data(), "hIST", 4) == 0) {
            // Palette conversion replaces PLTE/tRNS; bKGD and hIST would
            // otherwise still describe the original truecolor image.
            continue;
        }
        if (std::memcmp(chunk.type.data(), "sBIT", 4) == 0) {
            // Palette sBIT describes the three color samples.  Drop the
            // alpha sample when converting RGBA, and discard malformed
            // lengths rather than writing an invalid chunk.
            if (chunk.data.size() == 4) {
                chunk.data.resize(3);
            } else if (chunk.data.size() != 3) {
                continue;
            }
        }
        if (precedes_plte(chunk)) {
            prePlte.push_back(std::move(chunk));
        } else {
            postPlte.push_back(std::move(chunk));
        }
    }

    std::vector<Chunk> before;
    before.reserve(prePlte.size() + postPlte.size() + 2);
    for (Chunk& chunk : prePlte) {
        before.push_back(std::move(chunk));
    }
    Chunk plte;
    plte.type = { 'P', 'L', 'T', 'E' };
    plte.data = std::move(palette);
    before.push_back(std::move(plte));
    if (!transparency.empty()) {
        Chunk trns;
        trns.type = { 't', 'R', 'N', 'S' };
        trns.data = std::move(transparency);
        before.push_back(std::move(trns));
    }
    for (Chunk& chunk : postPlte) {
        before.push_back(std::move(chunk));
    }
    image.before = std::move(before);
    image.after.erase(
        std::remove_if(image.after.begin(), image.after.end(),
                       [](const Chunk& chunk) {
                           return std::memcmp(chunk.type.data(), "bKGD", 4) == 0
                               || std::memcmp(chunk.type.data(), "hIST", 4) == 0;
                       }),
        image.after.end());
    return true;
}

void
build_fdat(RawCompressor& compressor,
           const std::vector<uint8_t>& filtered,
           uint8_t zlibHeaderByte,
           std::vector<uint8_t>& stream)
{
    const uint32_t adler =
        adler32_bytes(0, filtered.data(), filtered.size());

    // fdAT payload: zlib header, deflate data, Adler-32.  The compressor
    // appends to the stream, so the header and trailer are written directly
    // into the final buffer.
    stream.clear();
    stream.push_back(0x78);
    stream.push_back(zlibHeaderByte);
    compressor.compress(filtered.data(), filtered.size(), stream);
    uint8_t trailer[4];
    store_be32(trailer, adler);
    stream.insert(stream.end(), trailer, trailer + 4);
}

void
write_fdat(FILE* out, const std::vector<uint8_t>& stream, uint32_t& sequence)
{
    const size_t size = stream.size();
    size_t offset = 0;
    do {
        const size_t count = std::min(MAX_FDAT_CHUNK, size - offset);
        uint8_t sequenceBytes[4];
        store_be32(sequenceBytes, sequence++);
        const uint8_t* slice = count != 0 ? stream.data() + offset : nullptr;
        write_chunk_parts(out, "fdAT",
                          { { sequenceBytes, sizeof(sequenceBytes) },
                            { slice, count } });
        offset += count;
    } while (offset < size);
}

std::array<uint8_t, 26>
build_fctl(const AnimationFrame& frame, uint32_t sequence)
{
    std::array<uint8_t, 26> data{};
    uint8_t* p = data.data();
    store_be32(p, sequence);
    store_be32(p + 4, frame.width);
    store_be32(p + 8, frame.height);
    store_be32(p + 12, frame.x);
    store_be32(p + 16, frame.y);
    p[20] = static_cast<uint8_t>(frame.delayNum >> 8U);
    p[21] = static_cast<uint8_t>(frame.delayNum);
    p[22] = static_cast<uint8_t>(frame.delayDen >> 8U);
    p[23] = static_cast<uint8_t>(frame.delayDen);
    p[24] = frame.disposeOp;
    p[25] = frame.blendOp;
    return data;
}

void
compress_group(const Image& image,
               const RowGroup& group,
               int filterMode,
               bool last,
               z_stream& zs,
               FilterScratch* scratch,
               const FilterPlan& plan,
               std::vector<uint8_t>& filtered,
               CompressedGroup& result)
{
    filter_group(image, group, filterMode, filtered, scratch, plan);
    result.adler = adler32_bytes(0, filtered.data(), filtered.size());
    result.uncompressedSize = filtered.size();
    compress_filtered_segment(zs, filtered, last, result.data);
}

// Stream compressed row groups to `emit` in order.  Worker threads and their
// per-worker zlib/scratch state are created once for the whole image instead of
// once per batch.  A single wave buffer is reused; the main thread emits each
// wave before the workers start the next one.
template <typename Emit>
void
compress_groups(const Image& image,
                const std::vector<RowGroup>& groups,
                int level,
                int filterMode,
                const FilterPlan& plan,
                size_t threads,
                const Emit& emit)
{
    const size_t totalGroups = groups.size();
    size_t workers = std::min(std::max<size_t>(1, threads), totalGroups);
    size_t batchSize = std::max<size_t>(1, workers * 2);
    size_t maxGroup = 0;
    for (const RowGroup& group : groups) {
        maxGroup = std::max(maxGroup, group.filteredSize);
    }
    if (maxGroup != 0) {
        const size_t budget = std::max<size_t>(1, MAX_WAVE_BYTES / maxGroup);
        batchSize = std::min(batchSize, budget);
    }
    workers = std::min(workers, batchSize);
    const size_t waveCount = (totalGroups + batchSize - 1) / batchSize;

    if (workers <= 1) {
        FilterScratch scratch;
        std::vector<uint8_t> filtered;
        z_stream zs{};
        if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK) {
            throw std::runtime_error("deflateInit2 failed");
        }
        try {
            for (size_t i = 0; i < totalGroups; ++i) {
                CompressedGroup result;
                compress_group(image, groups[i], filterMode,
                               i + 1 == totalGroups, zs, &scratch, plan,
                               filtered, result);
                emit(i, result);
            }
        } catch (...) {
            deflateEnd(&zs);
            throw;
        }
        deflateEnd(&zs);
        return;
    }

    std::vector<CompressedGroup> buffer(batchSize);

    std::atomic<bool> failed{ false };
    std::mutex errorMutex;
    std::exception_ptr error;
    std::mutex syncMutex;
    std::condition_variable syncCondition;
    size_t generation = 0;
    size_t completed = 0;
    bool stop = false;

    auto worker = [&](size_t index) {
        FilterScratch scratch;
        std::vector<uint8_t> filtered;
        z_stream zs{};
        const bool usable =
            deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                         Z_DEFAULT_STRATEGY) == Z_OK;
        if (!usable) {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!error) {
                error = std::make_exception_ptr(
                    std::runtime_error("deflateInit2 failed"));
            }
            failed.store(true);
        }
        for (size_t wave = 0; wave < waveCount; ++wave) {
            {
                std::unique_lock<std::mutex> lock(syncMutex);
                syncCondition.wait(lock, [&]() {
                    return stop || generation == wave + 1;
                });
                if (stop) {
                    break;
                }
            }
            if (usable && !failed.load()) {
                const size_t begin = wave * batchSize;
                const size_t count = std::min(batchSize, totalGroups - begin);
                for (size_t i = index; i < count && !failed.load();
                     i += workers) {
                    try {
                        compress_group(image, groups[begin + i], filterMode,
                                       begin + i + 1 == totalGroups, zs,
                                       &scratch, plan, filtered, buffer[i]);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(errorMutex);
                        if (!error) {
                            error = std::current_exception();
                        }
                        failed.store(true);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(syncMutex);
                ++completed;
            }
            syncCondition.notify_all();
        }
        if (usable) {
            deflateEnd(&zs);
        }
    };

    std::vector<std::thread> pool;
    pool.reserve(workers);
    auto shutdown_and_join = [&]() {
        {
            std::lock_guard<std::mutex> lock(syncMutex);
            stop = true;
        }
        syncCondition.notify_all();
        for (std::thread& thread : pool) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    };
    try {
        for (size_t i = 0; i < workers; ++i) {
            pool.emplace_back(worker, i);
        }
    } catch (...) {
        shutdown_and_join();
        throw;
    }

    try {
        for (size_t wave = 0; wave < waveCount; ++wave) {
            const size_t begin = wave * batchSize;
            const size_t count = std::min(batchSize, totalGroups - begin);
            {
                std::lock_guard<std::mutex> lock(syncMutex);
                generation = wave + 1;
                completed = 0;
            }
            syncCondition.notify_all();
            {
                std::unique_lock<std::mutex> lock(syncMutex);
                syncCondition.wait(lock, [&]() {
                    return stop || completed == workers;
                });
            }
            if (failed.load()) {
                break;
            }
            for (size_t i = 0; i < count; ++i) {
                emit(begin + i, buffer[i]);
            }
        }
    } catch (...) {
        shutdown_and_join();
        throw;
    }
    shutdown_and_join();
    if (error) {
        std::rethrow_exception(error);
    }
}

void
flush_output(FILE* out)
{
    if (std::fflush(out) != 0) {
        throw std::runtime_error("cannot flush output");
    }
}

void
sync_output(FILE* out)
{
#ifdef _WIN32
    if (_commit(_fileno(out)) != 0) {
        throw std::runtime_error("cannot sync output");
    }
#else
    if (::fsync(fileno(out)) != 0) {
        throw std::runtime_error("cannot sync output");
    }
#endif
}

#ifndef _WIN32
void
sync_parent_directory(const fs::path& path)
{
    fs::path parent = path.parent_path();
    if (parent.empty()) {
        parent = ".";
    }
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int descriptor = ::open(parent.string().c_str(), flags);
    if (descriptor >= 0) {
        (void)::fsync(descriptor);
        ::close(descriptor);
    }
}
#endif

void
write_ihdr(FILE* out, const Image& image, uint8_t interlace)
{
    uint8_t data[13];
    store_be32(data, image.width);
    store_be32(data + 4, image.height);
    data[8] = image.bitDepth;
    data[9] = image.colorType;
    data[10] = image.compression;
    data[11] = image.filterMethod;
    data[12] = interlace;
    write_chunk(out, "IHDR", data, sizeof(data));
}

std::vector<uint8_t>
build_pibp(const std::vector<PibpEntry>& entries,
           size_t chunkSize,
           size_t totalUncompressed)
{
    const size_t headerSize = 24;
    std::vector<uint8_t> data(headerSize + entries.size() * 16);
    uint8_t* p = data.data();
    p[0] = 1;  // version
    p[1] = 0x07;  // independent chunks, constrained boundary filters, IDAT-aligned
    p[2] = 0;
    p[3] = 0;
    store_be32(p + 4, static_cast<uint32_t>(chunkSize));
    store_be32(p + 8, static_cast<uint32_t>(entries.size()));
    store_be64(p + 12, totalUncompressed);
    p[20] = 2;  // zlib header size
    p[21] = 4;  // zlib Adler-32 trailer size
    p[22] = 0;
    p[23] = 0;
    p += headerSize;
    for (const PibpEntry& entry : entries) {
        store_be64(p, entry.offset);
        store_be32(p + 8, entry.compressedSize);
        store_be32(p + 12, entry.uncompressedSize);
        p += 16;
    }
    return data;
}

FILE*
create_temp_file(const fs::path& path, fs::path& tempPath)
{
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(::getpid());
#endif
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const uint64_t counter =
            TEMP_COUNTER.fetch_add(1, std::memory_order_relaxed);
        tempPath = fs::path(path.string() + ".tmp." + std::to_string(pid)
                            + "." + std::to_string(counter));
        int descriptor;
#ifdef _WIN32
        descriptor = _wopen(tempPath.wstring().c_str(),
                            _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                            _S_IREAD | _S_IWRITE);
#else
        descriptor = ::open(tempPath.string().c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
#endif
        if (descriptor >= 0) {
#ifdef _WIN32
            FILE* file = _fdopen(descriptor, "wb");
#else
            FILE* file = ::fdopen(descriptor, "wb");
#endif
            if (file == nullptr) {
                const int saved = errno;
#ifdef _WIN32
                _close(descriptor);
#else
                ::close(descriptor);
#endif
                std::error_code ignored;
                fs::remove(tempPath, ignored);
                throw std::runtime_error("cannot open temporary output: "
                                         + std::string(std::strerror(saved)));
            }
            return file;
        }
        if (errno != EEXIST) {
            throw std::runtime_error("cannot create temporary output: "
                                     + std::string(std::strerror(errno)));
        }
    }
    throw std::runtime_error("cannot create a unique temporary output file");
}

void
validate_image(const Image& image)
{
    const uint8_t channels = png_channels(image.colorType);
    if (channels == 0 || !png_valid_depth(image.colorType, image.bitDepth)) {
        throw std::runtime_error("invalid PNG color type or bit depth");
    }
    if (image.channels != channels) {
        throw std::runtime_error(
            "image channel count does not match its color type");
    }
    if (image.compression != 0 || image.filterMethod != 0) {
        throw std::runtime_error(
            "unsupported PNG compression or filter method");
    }
    if (image.interlace != 0) {
        throw std::runtime_error(
            "interlaced images must be de-interlaced before encoding");
    }
    if (image.colorType == 3) {
        const bool hasPalette = std::any_of(
            image.before.begin(), image.before.end(), [](const Chunk& chunk) {
                return std::memcmp(chunk.type.data(), "PLTE", 4) == 0;
            });
        if (!hasPalette) {
            throw std::runtime_error("palette image is missing its PLTE chunk");
        }
    }
    if (image.width == 0 || image.height == 0
        || image.width > MAX_IMAGE_DIMENSION
        || image.height > MAX_IMAGE_DIMENSION) {
        throw std::runtime_error("invalid image dimensions");
    }
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    const uint64_t expectedRowBytes =
        (static_cast<uint64_t>(image.width) * bitsPerPixel + 7U) / 8U;
    if (image.rowBytes != expectedRowBytes
        || image.rowBytes > MAX_RAW_BYTES / image.height) {
        throw std::runtime_error("image data is too large");
    }
    const uint64_t rawSize =
        static_cast<uint64_t>(image.rowBytes) * image.height;
    if (image.raw.size() != rawSize) {
        throw std::runtime_error("image data size does not match its dimensions");
    }
    if (!image.animated) {
        if (!image.frames.empty()) {
            throw std::runtime_error("animation frames without acTL");
        }
        return;
    }
    if (image.frames.size() != image.animationFrames
        || image.frames.size() > MAX_ANIMATION_FRAMES) {
        throw std::runtime_error("APNG frame count does not match acTL");
    }
    uint64_t animationBytes = image.raw.size();
    for (size_t i = 0; i < image.frames.size(); ++i) {
        const AnimationFrame& frame = image.frames[i];
        if (frame.width == 0 || frame.height == 0
            || frame.x > image.width || frame.y > image.height
            || frame.width > image.width - frame.x
            || frame.height > image.height - frame.y) {
            throw std::runtime_error("invalid APNG frame bounds");
        }
        if (frame.disposeOp > 2 || frame.blendOp > 1) {
            throw std::runtime_error("invalid APNG frame operation");
        }
        if (frame.defaultImage) {
            if (i != 0 || frame.width != image.width
                || frame.height != image.height
                || frame.x != 0 || frame.y != 0) {
                throw std::runtime_error("invalid APNG default frame");
            }
            continue;
        }
        const uint64_t frameRowBytes = frame_row_bytes(image, frame);
        const uint64_t frameRawSize = frameRowBytes * frame.height;
        if (frame.raw.size() != frameRawSize) {
            throw std::runtime_error(
                "APNG frame data size does not match its rectangle");
        }
        if (frameRawSize > MAX_APNG_FRAME_BYTES
            || animationBytes + frameRawSize > MAX_RAW_BYTES) {
            throw std::runtime_error("APNG frames are too large");
        }
        animationBytes += frameRawSize;
    }
}

EncodeStats
encode_candidate(const fs::path& path,
                 const Image& image,
                 int filterMode,
                 const FilterPlan& plan,
                 const std::vector<RowGroup>& groups,
                 size_t chunkSize,
                 size_t poolThreads,
                 int level,
                 bool interlaced,
                 fs::path& temp)
{
    const size_t totalGroups = groups.size();
    const size_t threads = totalGroups == 1 ? 1 : poolThreads;

    FILE* out = create_temp_file(path, temp);

    EncodeStats stats;
    stats.chunks = interlaced ? 1 : totalGroups;
    try {
        write_all(out, PNG_SIGNATURE.data(), PNG_SIGNATURE.size());
        write_ihdr(out, image, interlaced ? 1 : image.interlace);
        for (const Chunk& chunk : image.before) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }

        uint32_t sequence = 0;
        if (image.animated) {
            std::vector<uint8_t> actl(8);
            store_be32(actl.data(), static_cast<uint32_t>(image.frames.size()));
            store_be32(actl.data() + 4, image.animationPlays);
            write_chunk(out, "acTL", actl);
            if (!image.frames.empty() && image.frames.front().defaultImage) {
                const std::array<uint8_t, 26> fctl =
                    build_fctl(image.frames.front(), sequence++);
                write_chunk(out, "fcTL", fctl.data(), fctl.size());
            }
        }

        const uint8_t header = zlib_header(level);
        const uint8_t zlibHeader[2] = { 0x78, header };
        uLong adler = static_cast<uLong>(adler32_bytes(0, nullptr, 0));
        const bool writePibp = !interlaced && totalGroups > 1;
        uint64_t idatOffset = 0;
        uint64_t totalUncompressed = 0;
        std::vector<PibpEntry> pibp;
        if (writePibp) {
            pibp.reserve(totalGroups);
        }

        auto emit = [&](size_t index, const CompressedGroup& result) {
            adler = adler32_combine(adler, static_cast<uLong>(result.adler),
                                    static_cast<z_off_t>(result.uncompressedSize));
            if (writePibp) {
                totalUncompressed += result.uncompressedSize;
            }
            if (result.data.size() > std::numeric_limits<uint32_t>::max()
                || result.uncompressedSize
                    > std::numeric_limits<uint32_t>::max()) {
                throw std::runtime_error("PNG row group is too large");
            }
            const bool first = index == 0;
            const bool last = index + 1 == totalGroups;
            const uint8_t* headerData = first ? zlibHeader : nullptr;
            const size_t headerSize = first ? sizeof(zlibHeader) : 0U;
            uint8_t trailer[4] = { 0, 0, 0, 0 };
            if (last) {
                store_be32(trailer, static_cast<uint32_t>(adler));
            }
            const size_t trailerSize = last ? sizeof(trailer) : 0U;
            const size_t payloadSize =
                headerSize + result.data.size() + trailerSize;
            if (idatOffset > MAX_COMPRESSED_BYTES
                || payloadSize > MAX_COMPRESSED_BYTES - idatOffset) {
                throw std::runtime_error("compressed PNG data is too large");
            }
            if (writePibp) {
                const uint64_t deflateOffset = idatOffset + (first ? 2U : 0U);
                pibp.push_back(PibpEntry{
                    deflateOffset,
                    static_cast<uint32_t>(result.data.size()),
                    static_cast<uint32_t>(result.uncompressedSize) });
            }
            write_chunk_parts(out, "IDAT", {
                { headerData, headerSize },
                { result.data.data(), result.data.size() },
                { trailer, trailerSize },
            });
            idatOffset += payloadSize;
        };

        if (interlaced) {
            // Interlaced output is one continuous deflate stream: the pass
            // rows cannot be split into independently decodable chunks.
            // Filter and compress one pass at a time so the whole filtered
            // raster is never resident.
            std::array<int, 7> modes{};
            if (filterMode == FILTER_AUTO) {
                modes = select_interlaced_modes(image, level);
            } else {
                modes.fill(filterMode);
            }
            const std::array<PassLayout, 7> passes = adam7_layout(
                image.width, image.height, image.bitDepth, image.channels);
            size_t active = 0;
            for (const PassLayout& pass : passes) {
                if (pass.width != 0 && pass.height != 0) {
                    ++active;
                }
            }
            const size_t bpp = std::max<size_t>(
                1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U)
                       / 8U);
            z_stream zs{};
            if (deflateInit2(&zs, level, Z_DEFLATED, -15, 8,
                             Z_DEFAULT_STRATEGY) != Z_OK) {
                throw std::runtime_error("deflateInit2 failed");
            }
            std::vector<uint8_t> compressed;
            size_t used = 0;
            RawBuffer passRaw;
            std::vector<uint8_t> passFiltered;
            FilterScratch scratch;
            scratch.prepare(image.rowBytes + 1);
            uint32_t singleAdler = adler32_bytes(0, nullptr, 0);
            try {
                for (size_t passIndex = 0; passIndex < passes.size();
                     ++passIndex) {
                    const PassLayout& pass = passes[passIndex];
                    if (pass.width == 0 || pass.height == 0) {
                        continue;
                    }
                    filter_one_pass(
                        image.raw.data(), image.rowBytes, image.bitDepth,
                        image.channels, pass, bpp, modes[passIndex], scratch,
                        passRaw, passFiltered);
                    singleAdler = adler32_bytes(
                        singleAdler, passFiltered.data(),
                        passFiltered.size());
                    --active;
                    compress_stream(
                        zs, passFiltered.data(), passFiltered.size(),
                        active == 0 ? Z_FINISH : Z_NO_FLUSH, compressed, used);
                }
            } catch (...) {
                deflateEnd(&zs);
                throw;
            }
            deflateEnd(&zs);
            compressed.resize(used);
            uint8_t trailer[4];
            store_be32(trailer, singleAdler);
            const size_t payloadSize =
                sizeof(zlibHeader) + compressed.size() + sizeof(trailer);
            if (payloadSize > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("compressed PNG data is too large");
            }
            write_chunk_parts(out, "IDAT", {
                { zlibHeader, sizeof(zlibHeader) },
                { compressed.data(), compressed.size() },
                { trailer, sizeof(trailer) },
            });
        } else if (totalGroups == 1) {
            // Small images and --cutoff images skip the thread pool.  The
            // whole filtered raster is available, so use the complete-stream
            // compressor instead of zlib's sync-flush chunk API.
            CompressedGroup result;
            FilterScratch scratch;
            std::vector<uint8_t> filtered;
            filter_group(image, groups[0], filterMode, filtered, &scratch,
                         plan);
            result.adler =
                adler32_bytes(0, filtered.data(), filtered.size());
            result.uncompressedSize = filtered.size();
            RawCompressor compressor(level);
            compressor.compress(filtered.data(), filtered.size(),
                                result.data);
            emit(0, result);
        } else {
            compress_groups(image, groups, level, filterMode, plan, threads,
                            emit);
        }

        // Keep non-APNG trailing ancillary data in place.  Frames are written
        // before them so fcTL/fdAT stay grouped directly after IDAT.
        if (image.animated) {
            std::vector<size_t> frameIndices;
            frameIndices.reserve(image.frames.size());
            for (size_t i = 0; i < image.frames.size(); ++i) {
                if (!image.frames[i].defaultImage) {
                    frameIndices.push_back(i);
                }
            }
            auto build_frame_data = [&](const AnimationFrame& frame,
                                        FilterScratch& scratch,
                                        RawCompressor& compressor,
                                        std::vector<uint8_t>& filtered,
                                        std::vector<uint8_t>& fdat) {
                if (interlaced) {
                    const size_t frameBytes = frame_row_bytes(image, frame);
                    std::array<int, 7> modes{};
                    if (filterMode == FILTER_AUTO) {
                        modes = select_interlaced_modes_raster(
                            frame.raw.data(), frame.width, frame.height,
                            frameBytes, image.bitDepth, image.channels,
                            level);
                    } else {
                        modes.fill(filterMode);
                    }
                    filter_raster_interlaced(
                        frame.raw.data(), frame.width, frame.height,
                        frameBytes, image.bitDepth, image.channels, modes,
                        filtered);
                } else {
                    filter_frame(image, frame, filterMode, scratch, filtered);
                }
                build_fdat(compressor, filtered, header, fdat);
            };

            const size_t frameCount = frameIndices.size();
            size_t workers = 1;
            if (frameCount > 1 && poolThreads > 1) {
                uint64_t maxFrameBytes = 0;
                for (size_t index : frameIndices) {
                    const AnimationFrame& frame = image.frames[index];
                    const uint64_t bytes = static_cast<uint64_t>(
                        frame_row_bytes(image, frame)) * frame.height;
                    maxFrameBytes = std::max(maxFrameBytes, bytes);
                }
                constexpr size_t MAX_FRAME_ENCODE_WORK_BYTES =
                    256ULL * 1024U * 1024U;
                size_t memoryWorkers = 1;
                if (maxFrameBytes != 0) {
                    memoryWorkers = static_cast<size_t>(std::max<uint64_t>(
                        1, MAX_FRAME_ENCODE_WORK_BYTES / maxFrameBytes));
                }
                workers = std::min<size_t>(
                    frameCount, std::min(poolThreads, memoryWorkers));
            }

            if (workers <= 1) {
                FilterScratch frameScratch;
                RawCompressor frameCompressor(level);
                std::vector<uint8_t> frameFiltered;
                std::vector<uint8_t> encoded;
                uint64_t fdatBytes = 0;
                for (size_t index : frameIndices) {
                    const AnimationFrame& frame = image.frames[index];
                    build_frame_data(frame, frameScratch, frameCompressor,
                                     frameFiltered, encoded);
                    const uint64_t encodedSize = encoded.size();
                    if (encodedSize > MAX_COMPRESSED_BYTES
                        || fdatBytes > MAX_APNG_COMPRESSED_BYTES
                        || encodedSize
                            > MAX_APNG_COMPRESSED_BYTES - fdatBytes) {
                        throw std::runtime_error(
                            "compressed APNG frame data is too large");
                    }
                    fdatBytes += encodedSize;
                    const std::array<uint8_t, 26> fctl =
                        build_fctl(frame, sequence++);
                    write_chunk(out, "fcTL", fctl.data(), fctl.size());
                    write_fdat(out, encoded, sequence);
                }
            } else {
                struct FrameResult
                {
                    bool ready{ false };
                    std::vector<uint8_t> data;
                };
                std::vector<FrameResult> results(frameCount);
                std::mutex frameMutex;
                std::condition_variable workCondition;
                std::condition_variable resultCondition;
                size_t nextFrame = 0;
                size_t consumed = 0;
                const size_t maxAhead = workers;
                bool stopFrames = false;
                bool frameFailed = false;
                std::exception_ptr frameError;
                uint64_t totalFdatBytes = 0;
                std::vector<std::vector<uint8_t>> freeBuffers;
                freeBuffers.reserve(workers);

                auto worker = [&]() {
                    try {
                        FilterScratch scratch;
                        RawCompressor compressor(level);
                        std::vector<uint8_t> filtered;
                        for (;;) {
                            size_t pos = 0;
                            std::vector<uint8_t> encoded;
                            {
                                std::unique_lock<std::mutex> lock(frameMutex);
                                workCondition.wait(lock, [&]() {
                                    return stopFrames || frameFailed
                                        || (nextFrame < frameCount
                                            && nextFrame
                                                < consumed + maxAhead);
                                });
                                if (stopFrames || frameFailed
                                    || nextFrame >= frameCount) {
                                    break;
                                }
                                pos = nextFrame++;
                                if (!freeBuffers.empty()) {
                                    encoded = std::move(freeBuffers.back());
                                    freeBuffers.pop_back();
                                }
                            }
                            try {
                                const AnimationFrame& frame =
                                    image.frames[frameIndices[pos]];
                                build_frame_data(frame, scratch, compressor,
                                                 filtered, encoded);
                                const uint64_t encodedSize = encoded.size();
                                {
                                    std::lock_guard<std::mutex> lock(
                                        frameMutex);
                                    if (frameFailed) {
                                        break;
                                    }
                                    if (encodedSize > MAX_COMPRESSED_BYTES
                                        || totalFdatBytes
                                            > MAX_APNG_COMPRESSED_BYTES
                                        || encodedSize
                                            > MAX_APNG_COMPRESSED_BYTES
                                                - totalFdatBytes) {
                                        throw std::runtime_error(
                                            "compressed APNG frame data "
                                            "is too large");
                                    }
                                    totalFdatBytes += encodedSize;
                                    results[pos].data = std::move(encoded);
                                    results[pos].ready = true;
                                }
                                resultCondition.notify_all();
                            } catch (...) {
                                std::lock_guard<std::mutex> lock(frameMutex);
                                if (!frameError) {
                                    frameError = std::current_exception();
                                }
                                frameFailed = true;
                                resultCondition.notify_all();
                                workCondition.notify_all();
                                break;
                            }
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(frameMutex);
                        if (!frameError) {
                            frameError = std::current_exception();
                        }
                        frameFailed = true;
                        resultCondition.notify_all();
                        workCondition.notify_all();
                    }
                };

                std::vector<std::thread> workerPool;
                workerPool.reserve(workers);
                auto stop_and_join = [&]() {
                    {
                        std::lock_guard<std::mutex> lock(frameMutex);
                        stopFrames = true;
                    }
                    workCondition.notify_all();
                    for (std::thread& thread : workerPool) {
                        if (thread.joinable()) {
                            thread.join();
                        }
                    }
                    workerPool.clear();
                };
                try {
                    for (size_t i = 0; i < workers; ++i) {
                        workerPool.emplace_back(worker);
                    }
                } catch (...) {
                    stop_and_join();
                    throw;
                }
                try {
                    for (size_t pos = 0; pos < frameCount; ++pos) {
                        std::vector<uint8_t> encoded;
                        bool failed = false;
                        {
                            std::unique_lock<std::mutex> lock(frameMutex);
                            resultCondition.wait(lock, [&]() {
                                return frameFailed || results[pos].ready;
                            });
                            if (frameFailed) {
                                failed = true;
                            } else {
                                encoded = std::move(results[pos].data);
                                consumed = pos + 1;
                            }
                        }
                        workCondition.notify_all();
                        if (failed) {
                            break;
                        }
                        const AnimationFrame& frame =
                            image.frames[frameIndices[pos]];
                        const std::array<uint8_t, 26> fctl =
                            build_fctl(frame, sequence++);
                        write_chunk(out, "fcTL", fctl.data(), fctl.size());
                        write_fdat(out, encoded, sequence);
                        {
                            std::lock_guard<std::mutex> lock(frameMutex);
                            freeBuffers.push_back(std::move(encoded));
                        }
                    }
                } catch (...) {
                    stop_and_join();
                    throw;
                }
                stop_and_join();
                if (frameError) {
                    std::rethrow_exception(frameError);
                }
            }
        }
        for (const Chunk& chunk : image.after) {
            write_chunk(out, chunk.type.data(), chunk.data);
        }
        if (writePibp) {
            const std::vector<uint8_t> data =
                build_pibp(pibp, chunkSize,
                           static_cast<size_t>(totalUncompressed));
            write_chunk(out, "piBP", data);
        }
        write_chunk(out, "IEND", nullptr, 0);
        flush_output(out);
        sync_output(out);
        if (std::fclose(out) != 0) {
            out = nullptr;
            throw std::runtime_error("cannot close output");
        }
        out = nullptr;

        std::error_code sizeError;
        const uintmax_t outputBytes = fs::file_size(temp, sizeError);
        if (sizeError) {
            throw std::runtime_error("cannot inspect output size: "
                                     + sizeError.message());
        }
        stats.outputBytes = static_cast<size_t>(outputBytes);
    } catch (...) {
        if (out != nullptr) {
            std::fclose(out);
        }
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
    return stats;
}

}  // namespace

bool
reduce_to_palette(Image& image)
{
    return reduce_to_palette_impl(image);
}

EncodeStats
write_png(const fs::path& path, const Image& image, const EncodeOptions& options)
{
    initialize_backends();
    validate_image(image);

    std::vector<int> requested = options.filters;
    if (requested.empty()) {
        requested.push_back(options.filter);
    }
    for (int mode : requested) {
        if (mode < FILTER_NONE || mode > FILTER_AUTO) {
            throw std::runtime_error("invalid filter strategy");
        }
    }

    const size_t chunkSize = std::min(MAX_CHUNK,
        std::max<size_t>(4096, options.chunkSize == 0 ? MAX_CHUNK : options.chunkSize));
    const size_t cutoff = std::min(MAX_CHUNK, options.cutoff);
    const size_t poolThreads = thread_count(options.threads);
    const int level = std::max(0, std::min(9, options.level));
    std::vector<RowGroup> groups;
    if (!options.interlace) {
        groups = make_groups(image, chunkSize, cutoff);
        if (groups.size() > MAX_PIBP_ENTRIES) {
            throw std::runtime_error(
                "PNG row group count exceeds the piBP limit");
        }
    }
    const bool wantsAuto =
        std::find(requested.begin(), requested.end(), FILTER_AUTO)
        != requested.end();
    if (wantsAuto && !options.interlace) {
        const int selected = select_filter(image, groups, level, poolThreads);
        for (int& mode : requested) {
            if (mode == FILTER_AUTO) {
                mode = selected;
            }
        }
    }

    // Duplicates would only encode the same bytes twice.
    std::vector<int> modes;
    modes.reserve(requested.size());
    for (int mode : requested) {
        if (std::find(modes.begin(), modes.end(), mode) == modes.end()) {
            modes.push_back(mode);
        }
    }

    // lz77 and lz77entropy share one greedy parse.  The first of the two is
    // encoded normally while also recording the other heuristic's row
    // decisions; the second then only applies filters.
    std::vector<uint8_t> sharedDecisions;
    size_t decisionProducer = modes.size();
    size_t decisionConsumer = modes.size();
    const auto lz77It = std::find(modes.begin(), modes.end(), FILTER_LZ77);
    const auto lz77EntropyIt = std::find(modes.begin(), modes.end(),
                                         FILTER_LZ77_ENTROPY);
    if (lz77It != modes.end() && lz77EntropyIt != modes.end()) {
        sharedDecisions.assign(image.height, 0);
        const size_t lz77Index =
            static_cast<size_t>(lz77It - modes.begin());
        const size_t lz77EntropyIndex =
            static_cast<size_t>(lz77EntropyIt - modes.begin());
        decisionProducer = std::min(lz77Index, lz77EntropyIndex);
        decisionConsumer = std::max(lz77Index, lz77EntropyIndex);
    }

    // bigrams, bigent and conditionalentropy share one pair-count pass.  The
    // earliest of them records every requested decision; the others only
    // apply filters.
    std::vector<uint8_t> bigramDecisions;
    std::vector<uint8_t> bigentDecisions;
    std::vector<uint8_t> conditionalDecisions;
    size_t bigramProducer = modes.size();
    bool wantBigrams = false;
    bool wantBigent = false;
    bool wantConditional = false;
    for (size_t i = 0; i < modes.size(); ++i) {
        if (modes[i] == FILTER_BIGRAMS) {
            wantBigrams = true;
            bigramProducer = std::min(bigramProducer, i);
        } else if (modes[i] == FILTER_BIGENT) {
            wantBigent = true;
            bigramProducer = std::min(bigramProducer, i);
        } else if (modes[i] == FILTER_CONDITIONAL_ENTROPY) {
            wantConditional = true;
            bigramProducer = std::min(bigramProducer, i);
        }
    }
    const size_t bigramFamily = static_cast<size_t>(wantBigrams)
        + static_cast<size_t>(wantBigent)
        + static_cast<size_t>(wantConditional);
    if (bigramFamily >= 2) {
        if (wantBigrams) {
            bigramDecisions.assign(image.height, 0);
        }
        if (wantBigent) {
            bigentDecisions.assign(image.height, 0);
        }
        if (wantConditional) {
            conditionalDecisions.assign(image.height, 0);
        }
    } else {
        bigramProducer = modes.size();
    }

    std::vector<fs::path> temps;
    std::vector<EncodeStats> results;
    temps.reserve(modes.size());
    results.reserve(modes.size());
    size_t best = 0;
    try {
        for (size_t i = 0; i < modes.size(); ++i) {
            fs::path temp;
            FilterPlan plan;
            // A candidate is either an LZ77 producer or a bigram producer, so
            // the two families land on different candidates here.  filter_group
            // still supports a plan that asks one candidate to produce both.
            if (i == decisionProducer) {
                plan.counterpart = sharedDecisions.data();
            } else if (i == decisionConsumer) {
                plan.chosen = sharedDecisions.data();
            }
            if (bigramFamily >= 2) {
                if (i == bigramProducer) {
                    if (wantBigrams) {
                        plan.bigramsOut = bigramDecisions.data();
                    }
                    if (wantBigent) {
                        plan.bigentOut = bigentDecisions.data();
                    }
                    if (wantConditional) {
                        plan.conditionalOut = conditionalDecisions.data();
                    }
                } else if (modes[i] == FILTER_BIGRAMS) {
                    plan.chosen = bigramDecisions.data();
                } else if (modes[i] == FILTER_BIGENT) {
                    plan.chosen = bigentDecisions.data();
                } else if (modes[i] == FILTER_CONDITIONAL_ENTROPY) {
                    plan.chosen = conditionalDecisions.data();
                }
            }
            const EncodeStats stats = encode_candidate(
                path, image, modes[i], plan, groups, chunkSize,
                poolThreads, level, options.interlace, temp);
            try {
                temps.push_back(std::move(temp));
            } catch (...) {
                std::error_code ignored;
                fs::remove(temp, ignored);
                throw;
            }
            results.push_back(stats);
            if (results[i].outputBytes < results[best].outputBytes) {
                best = i;
            }
        }
    } catch (...) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw;
    }

    std::error_code renameError;
#ifdef _WIN32
    if (!MoveFileExW(temps[best].wstring().c_str(), path.wstring().c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        renameError = std::error_code(static_cast<int>(GetLastError()),
                                      std::system_category());
    }
#else
    fs::rename(temps[best], path, renameError);
#endif
    if (renameError) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw std::runtime_error("cannot replace '" + path.string()
                                 + "': " + renameError.message());
    }
#ifndef _WIN32
    sync_parent_directory(path);
#endif
    for (size_t i = 0; i < temps.size(); ++i) {
        if (i != best) {
            std::error_code ignored;
            fs::remove(temps[i], ignored);
        }
    }

    if (options.verbose) {
        if (image.deinterlaced) {
            std::fprintf(stderr, "interlace: Adam7 input de-interlaced\n");
        }
        if (options.interlace) {
            std::fprintf(stderr, "interlace: writing Adam7 output\n");
        }
        if (image.animated) {
            std::fprintf(stderr, "apng: %u animation frame%s re-encoded\n",
                         image.animationFrames,
                         image.animationFrames == 1 ? "" : "s");
        }
        std::fprintf(stderr, "filter: %s", filter_name(modes[best]));
        if (modes.size() > 1) {
            std::fprintf(stderr, " (best of %zu)", modes.size());
        }
        std::fputc('\n', stderr);
        std::fprintf(stderr,
                     "%s: %ux%u, %zu chunk%s, %s -> %s (%.3fx)\n",
                     path.string().c_str(), image.width, image.height,
                     results[best].chunks,
                     results[best].chunks == 1 ? "" : "s",
                     format_size(image.raw.size()).c_str(),
                     format_size(results[best].outputBytes).c_str(),
                     results[best].outputBytes == 0 ? 0.0
                         : static_cast<double>(image.raw.size())
                             / results[best].outputBytes);
    }
    return results[best];
}

}  // namespace pibp
