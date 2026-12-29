#include "png.hpp"
#include "codec.hpp"
#include "deflate_ops.hpp"
#include "filter.hpp"
#include "internal_error.hpp"
#include "worker.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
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
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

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
// Bound the total filtered input held in the compressed-group ring so a very
// large -b does not allocate a full image's worth of filtered buffers.
constexpr size_t MAX_IN_FLIGHT_BYTES = 128ULL * 1024U * 1024U;
std::atomic<uint64_t> TEMP_COUNTER{ 0 };
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

// PNG color-space chunks that must precede PLTE, and palette-dependent
// chunks that must follow it when a PLTE chunk is present.
bool
chunk_precedes_plte(const Chunk& chunk)
{
    static constexpr std::array<std::array<char, 4>, 8> TYPES{ {
        { 'c', 'H', 'R', 'M' },
        { 'g', 'A', 'M', 'A' },
        { 'i', 'C', 'C', 'P' },
        { 's', 'B', 'I', 'T' },
        { 's', 'R', 'G', 'B' },
        { 'c', 'I', 'C', 'P' },
        { 'm', 'D', 'C', 'V' },
        { 'c', 'L', 'L', 'i' },
    } };
    for (const auto& type : TYPES) {
        if (std::memcmp(chunk.type.data(), type.data(), 4) == 0) {
            return true;
        }
    }
    return false;
}

bool
chunk_follows_plte(const Chunk& chunk)
{
    return std::memcmp(chunk.type.data(), "bKGD", 4) == 0
        || std::memcmp(chunk.type.data(), "hIST", 4) == 0;
}

struct CompressedGroup
{
    pibp::Vector<uint8_t> data;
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

class OutputWriter
{
public:
    virtual ~OutputWriter() = default;
    virtual void write(const void* data, size_t size) = 0;
    virtual void finish() {}
    size_t chunkCount{ 0 };
};

void
write_chunk_parts(OutputWriter& out,
                  const char type[4],
                  std::initializer_list<ChunkPart> parts)
{
    size_t total = 0;
    for (const ChunkPart& part : parts) {
        if (part.size > MAX_PNG_CHUNK_BYTES - total) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "PNG chunk is too large");
        }
        total += part.size;
    }
    if (out.chunkCount >= MAX_PNG_CHUNKS) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "PNG has too many chunks");
    }
    ++out.chunkCount;
    uint8_t header[8];
    store_be32(header, static_cast<uint32_t>(total));
    std::memcpy(header + 4, type, 4);
    out.write(header, sizeof(header));
    uint32_t crc = crc32_bytes(0, type, 4);
    for (const ChunkPart& part : parts) {
        if (part.size == 0) {
            continue;
        }
        out.write(part.data, part.size);
        crc = crc32_bytes(crc, part.data, part.size);
    }
    uint8_t trailer[4];
    store_be32(trailer, crc);
    out.write(trailer, sizeof(trailer));
}

void
write_chunk(OutputWriter& out, const char type[4], const uint8_t* data, size_t size)
{
    write_chunk_parts(out, type, { { data, size } });
}

void
write_chunk(OutputWriter& out, const char type[4], const pibp::Vector<uint8_t>& data)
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

pibp::Vector<RowGroup>
make_groups(const Image& image, size_t chunkSize, size_t cutoff)
{
    const size_t stride = image.rowBytes + 1;
    const uint64_t total = static_cast<uint64_t>(stride) * image.height;
    pibp::Vector<RowGroup> groups;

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

// Feed one filtered segment to an initialized streaming compressor and
// append the compressed bytes to `output`.  `used` is the number of valid
// bytes in `output`; it is updated in place.  None-flush segments do not force
// a block boundary, so the result matches compressing the concatenation.
void
compress_stream(StreamCompressor& compressor,
                const uint8_t* data,
                size_t size,
                flush_mode flush,
                pibp::Vector<uint8_t>& output,
                size_t& used)
{
    if (output.size() < 64ULL * 1024U) {
        output.resize(64ULL * 1024U);
    }
    size_t input_offset = 0;
    for (;;) {
        if (used == output.size()) {
            const size_t next_size =
                output.size() > (std::numeric_limits<size_t>::max() / 2U)
                ? output.size() + (1U << 20) : output.size() * 2U;
            if (next_size > MAX_COMPRESSED_BYTES) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG chunk is too large");
            }
            output.resize(next_size);
        }
        const uint8_t* source = input_offset < size
            ? data + input_offset : nullptr;
        size_t consumed = 0;
        size_t written = 0;
        const result status = compressor.compress(
            source, size - input_offset, &consumed, output.data() + used,
            output.size() - used, &written, flush);
        input_offset += consumed;
        used += written;
        if (status == (flush == flush_mode::finish
                           ? result::end_of_stream
                           : result::ok)) {
            if (input_offset != size) {
                pibp::raise(PIBP_ERROR, "compression failed");
            }
            break;
        }
        if (status == result::need_output) {
            continue;
        }
        if (status == result::out_of_memory) {
            throw std::bad_alloc();
        }
        pibp::raise(PIBP_ERROR, "compression failed");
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
    pibp::Vector<uint32_t> keys;
    pibp::Vector<PaletteEntry> entries;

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

pibp::Vector<uint8_t>
build_trns(const pibp::Vector<PaletteEntry>& entries)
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
    pibp::Vector<uint8_t> data(last + 1, 255);
    for (size_t i = 0; i <= last; ++i) {
        data[i] = entries[i].a;
    }
    return data;
}

bool
reduce_to_palette_impl(Image& image)
{
    if (image.bitDepth != 8
        || !((image.colorType == 2 && image.channels == 3)
             || (image.colorType == 6 && image.channels == 4))) {
        return false;
    }
    const size_t pixelBytes = image.channels;
    const uint64_t rowBytes = static_cast<uint64_t>(image.width) * pixelBytes;
    if (image.rowBytes != rowBytes
        || image.raw.size() != rowBytes * image.height) {
        return false;
    }
    pibp::Vector<size_t> frameRowBytes(image.frames.size(), 0);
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

    pibp::Vector<uint8_t> palette(build.entries.size() * 3U);
    for (size_t i = 0; i < build.entries.size(); ++i) {
        palette[i * 3U] = build.entries[i].r;
        palette[i * 3U + 1U] = build.entries[i].g;
        palette[i * 3U + 2U] = build.entries[i].b;
    }
    pibp::Vector<uint8_t> transparency = build_trns(build.entries);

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
    pibp::Vector<Chunk> prePlte;
    pibp::Vector<Chunk> postPlte;
    prePlte.reserve(8);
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
        if (chunk_precedes_plte(chunk)) {
            prePlte.push_back(std::move(chunk));
        } else {
            postPlte.push_back(std::move(chunk));
        }
    }

    pibp::Vector<Chunk> before;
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
           const pibp::Vector<uint8_t>& filtered,
           uint8_t zlibHeaderByte,
           pibp::Vector<uint8_t>& stream)
{
    const size_t filteredSize = filtered.size();
    const uint32_t adler =
        adler32_bytes(0, filtered.data(), filteredSize);

    // fdAT payload: zlib header, deflate data, Adler-32.  The compressor
    // appends to the stream, so the header and trailer are written directly
    // into the final buffer.
    stream.clear();
    stream.push_back(0x78);
    stream.push_back(zlibHeaderByte);
    compressor.compress(filtered.data(), filteredSize, stream);
    uint8_t trailer[4];
    store_be32(trailer, adler);
    stream.insert(stream.end(), trailer, trailer + 4);
}

void
write_fdat(OutputWriter& out, const pibp::Vector<uint8_t>& stream, uint32_t& sequence)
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
               StreamCompressor& compressor,
               FilterScratch* scratch,
               const FilterPlan& plan,
               pibp::Vector<uint8_t>& filtered,
               CompressedGroup& result)
{
    filter_group(image, group, filterMode, filtered, scratch, plan);
    const size_t filteredSize = filtered.size();
    result.adler = adler32_bytes(0, filtered.data(), filteredSize);
    result.uncompressedSize = filteredSize;
    compress_filtered_segment(compressor, filtered, last, result.data);
}

// Stream compressed row groups to `emit` in order.  Worker threads and their
// per-worker compression/scratch state are created once for the whole image.
// Completed groups occupy bounded ring slots: workers claim the next group as
// soon as a slot is free, and the main thread emits slots in order and releases
// them for reuse.
template <typename Emit>
void
compress_groups(const Image& image,
                const pibp::Vector<RowGroup>& groups,
                int level,
                int filterMode,
                const FilterPlan& plan,
                size_t threads,
                const Emit& emit)
{
    const size_t totalGroups = groups.size();
    size_t workers = std::min(std::max<size_t>(1, threads), totalGroups);
    size_t capacity = std::max<size_t>(1, workers * 2);
    size_t maxGroup = 0;
    for (const RowGroup& group : groups) {
        maxGroup = std::max(maxGroup, group.filteredSize);
    }
    if (maxGroup != 0) {
        const size_t budget = std::max<size_t>(1, MAX_IN_FLIGHT_BYTES / maxGroup);
        capacity = std::min(capacity, budget);
    }
    workers = std::min(workers, capacity);

    if (workers <= 1) {
        FilterScratch scratch;
        pibp::Vector<uint8_t> filtered;
        CompressedGroup result;
        StreamCompressor compressor(
            level, deflate::cap_stream_sync_flush | deflate::cap_stream_finish);
        for (size_t i = 0; i < totalGroups; ++i) {
            compress_group(image, groups[i], filterMode,
                           i + 1 == totalGroups, compressor, &scratch, plan,
                           filtered, result);
            emit(i, result);
        }
        return;
    }

    // A bounded ring of group slots lets workers keep claiming the next
    // group immediately instead of waiting at a barrier for the slowest
    // group.  The main thread emits slots in group order and frees them for
    // reuse, so memory stays bounded and output order is unchanged.
    pibp::Vector<CompressedGroup> buffer(capacity);
    pibp::Vector<uint8_t> ready(capacity, 0);

    std::mutex stateMutex;
    std::condition_variable workCondition;
    std::condition_variable resultCondition;
    std::exception_ptr error;
    bool failed = false;
    bool stop = false;
    size_t nextTask = 0;
    size_t nextEmit = 0;

    const auto recordError = [&](std::exception_ptr exception) {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            if (!error) {
                error = exception;
            }
            failed = true;
            stop = true;
        }
        workCondition.notify_all();
        resultCondition.notify_all();
    };

    auto worker = [&]() {
        try {
            FilterScratch scratch;
            pibp::Vector<uint8_t> filtered;
            pibp::UniquePtr<StreamCompressor> compressor;
            try {
                compressor = pibp::make_unique_custom<StreamCompressor>(
                    level, deflate::cap_stream_sync_flush
                               | deflate::cap_stream_finish);
            } catch (...) {
                recordError(std::current_exception());
                return;
            }
            for (;;) {
                size_t task = 0;
                {
                    std::unique_lock<std::mutex> lock(stateMutex);
                    workCondition.wait(lock, [&]() {
                        return stop || failed || nextTask >= totalGroups
                            || nextTask < nextEmit + capacity;
                    });
                    if (stop || failed || nextTask >= totalGroups) {
                        return;
                    }
                    task = nextTask++;
                }
                const size_t slot = task % capacity;
                try {
                    compress_group(image, groups[task], filterMode,
                                   task + 1 == totalGroups, *compressor,
                                   &scratch, plan, filtered, buffer[slot]);
                } catch (...) {
                    recordError(std::current_exception());
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    ready[slot] = 1;
                }
                resultCondition.notify_one();
            }
        } catch (...) {
            recordError(std::current_exception());
        }
    };

    pibp::Vector<std::thread> pool;
    pool.reserve(workers);
    const auto stop_and_join = [&]() {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            stop = true;
        }
        workCondition.notify_all();
        resultCondition.notify_all();
        for (std::thread& thread : pool) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    };
    try {
        for (size_t i = 0; i < workers; ++i) {
            pool.push_back(spawn_worker(worker));
        }
    } catch (...) {
        stop_and_join();
        throw;
    }

    try {
        for (;;) {
            const size_t slot = nextEmit % capacity;
            {
                std::unique_lock<std::mutex> lock(stateMutex);
                resultCondition.wait(lock, [&]() {
                    return stop || failed || nextEmit >= totalGroups
                        || ready[slot] != 0;
                });
                if (nextEmit >= totalGroups || stop || failed) {
                    break;
                }
            }
            emit(nextEmit, buffer[slot]);
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                ready[slot] = 0;
                ++nextEmit;
            }
            workCondition.notify_all();
        }
    } catch (...) {
        stop_and_join();
        throw;
    }
    stop_and_join();
    if (error) {
        std::rethrow_exception(error);
    }
}

void
flush_output(FILE* out)
{
    if (std::fflush(out) != 0) {
        pibp::raise(PIBP_IO_ERROR, "cannot flush output");
    }
}

void
sync_file_path(const fs::path& path)
{
#ifdef _WIN32
    const int descriptor = _wopen(path.wstring().c_str(), _O_RDWR | _O_BINARY);
    if (descriptor < 0) {
        pibp::raise(PIBP_IO_ERROR, "cannot sync output");
    }
    if (_commit(descriptor) != 0) {
        (void)_close(descriptor);
        pibp::raise(PIBP_IO_ERROR, "cannot sync output");
    }
    if (_close(descriptor) != 0) {
        pibp::raise(PIBP_IO_ERROR, "cannot close output");
    }
#else
    int flags = O_RDWR;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        pibp::raise(PIBP_IO_ERROR, "cannot sync output");
    }
    if (::fsync(descriptor) != 0) {
        (void)::close(descriptor);
        pibp::raise(PIBP_IO_ERROR, "cannot sync output");
    }
    if (::close(descriptor) != 0) {
        pibp::raise(PIBP_IO_ERROR, "cannot close output");
    }
#endif
}

class FileOutputWriter final : public OutputWriter
{
public:
    explicit FileOutputWriter(FILE* file) : file_(file)
    {
        // Larger stdio buffering coalesces the many small chunk headers,
        // trailers, and piBP entry writes into fewer system calls.
        (void)std::setvbuf(file_, nullptr, _IOFBF, 64ULL * 1024U);
    }

    ~FileOutputWriter() override
    {
        if (file_ != nullptr) {
            // Close errors cannot be reported from a destructor.
            const int closed = std::fclose(file_);
            (void)closed;
        }
    }

    void write(const void* data, size_t size) override
    {
        write_all(file_, data, size);
    }

    void finish() override
    {
        flush_output(file_);
        FILE* file = file_;
        file_ = nullptr;
        if (std::fclose(file) != 0) {
            pibp::raise(PIBP_IO_ERROR, "cannot close output");
        }
    }

private:
    FILE* file_{ nullptr };
};

class MemoryOutputWriter final : public OutputWriter
{
public:
    explicit MemoryOutputWriter(pibp::Vector<uint8_t>& output)
        : output_(output)
    {
    }

    void write(const void* data, size_t size) override
    {
        if (size == 0) {
            return;
        }
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        if (size > output_.max_size() - output_.size()) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "PNG output is too large");
        }
        output_.insert(output_.end(), bytes, bytes + size);
    }

private:
    pibp::Vector<uint8_t>& output_;
};

class SinkOutputWriter final : public OutputWriter
{
public:
    explicit SinkOutputWriter(ByteSink& sink) : sink_(sink) {}

    void write(const void* data, size_t size) override
    {
        if (size == 0) {
            return;
        }
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        sink_.write(bytes, size);
        bytesWritten_ += size;
    }

    size_t bytes_written() const noexcept { return bytesWritten_; }

private:
    ByteSink& sink_;
    size_t bytesWritten_{ 0 };
};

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
    const int descriptor = ::open(parent.c_str(), flags);
    if (descriptor >= 0) {
        (void)::fsync(descriptor);
        ::close(descriptor);
    }
}
#endif

void
write_ihdr(OutputWriter& out, const Image& image, uint8_t interlace)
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

// Write the piBP chunk directly from the entry table without staging a
// temporary payload vector.
void
write_pibp_chunk(OutputWriter& out,
                 const pibp::Vector<PibpEntry>& entries,
                 size_t chunkSize,
                 uint64_t totalUncompressed)
{
    constexpr size_t headerSize = 24;
    const size_t entryCount = entries.size();
    const uint64_t payloadSize = headerSize
        + static_cast<uint64_t>(entryCount) * 16U;
    if (payloadSize > MAX_PNG_CHUNK_BYTES) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "PNG chunk is too large");
    }
    if (out.chunkCount >= MAX_PNG_CHUNKS) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "PNG has too many chunks");
    }
    ++out.chunkCount;
    uint8_t chunkHeader[8];
    store_be32(chunkHeader, static_cast<uint32_t>(payloadSize));
    std::memcpy(chunkHeader + 4, "piBP", 4);
    out.write(chunkHeader, sizeof(chunkHeader));

    uint8_t header[headerSize]{};
    uint8_t* p = header;
    p[0] = 1;  // version
    p[1] = 0x07;  // independent chunks, constrained boundary filters, IDAT-aligned
    p[2] = 0;
    p[3] = 0;
    store_be32(p + 4, static_cast<uint32_t>(chunkSize));
    store_be32(p + 8, static_cast<uint32_t>(entryCount));
    store_be64(p + 12, totalUncompressed);
    p[20] = 2;  // zlib header size
    p[21] = 4;  // zlib Adler-32 trailer size
    p[22] = 0;
    p[23] = 0;
    out.write(header, sizeof(header));

    uint32_t crc = crc32_bytes(0, "piBP", 4);
    crc = crc32_bytes(crc, header, sizeof(header));
    constexpr size_t ENTRY_BATCH = 256;
    uint8_t batch[ENTRY_BATCH * 16];
    size_t batchCount = 0;
    for (const PibpEntry& entry : entries) {
        uint8_t* encoded = batch + batchCount * 16U;
        store_be64(encoded, entry.offset);
        store_be32(encoded + 8, entry.compressedSize);
        store_be32(encoded + 12, entry.uncompressedSize);
        if (++batchCount == ENTRY_BATCH) {
            out.write(batch, sizeof(batch));
            crc = crc32_bytes(crc, batch, sizeof(batch));
            batchCount = 0;
        }
    }
    if (batchCount != 0) {
        const size_t batchBytes = batchCount * 16U;
        out.write(batch, batchBytes);
        crc = crc32_bytes(crc, batch, batchBytes);
    }
    uint8_t trailer[4];
    store_be32(trailer, crc);
    out.write(trailer, sizeof(trailer));
}

FILE*
create_temp_file(const fs::path& path, fs::path& tempPath)
{
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(::getpid());
#endif
    const std::string suffixBase = ".tmp." + std::to_string(pid) + ".";
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const uint64_t counter =
            TEMP_COUNTER.fetch_add(1, std::memory_order_relaxed);
        tempPath = path;
        tempPath += fs::path(suffixBase + std::to_string(counter));
        int descriptor;
#ifdef _WIN32
        descriptor = _wopen(tempPath.c_str(),
                            _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                            _S_IREAD | _S_IWRITE);
#else
        // Create the temporary file private (0600) so spooled candidates and
        // the atomically renamed output are not exposed to other local users.
        descriptor = ::open(tempPath.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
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
                pibp::raise(PIBP_IO_ERROR, "cannot open temporary output: "
                                         + pibp::String(std::strerror(saved)));
            }
            return file;
        }
        if (errno != EEXIST) {
            pibp::raise(PIBP_IO_ERROR, "cannot create temporary output: "
                                     + pibp::String(std::strerror(errno)));
        }
    }
    pibp::raise(PIBP_IO_ERROR, "cannot create a unique temporary output file");
}

bool
is_chunk_type(const Chunk& chunk, const char* type)
{
    return std::memcmp(chunk.type.data(), type, 4) == 0;
}

void
validate_palette_row(const uint8_t* row,
                     uint32_t width,
                     uint8_t bitDepth,
                     uint32_t paletteEntries)
{
    if (bitDepth == 8) {
        for (uint32_t x = 0; x < width; ++x) {
            if (row[x] >= paletteEntries) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG palette index out of range");
            }
        }
        return;
    }
    const unsigned mask = (1U << bitDepth) - 1U;
    for (uint32_t x = 0; x < width; ++x) {
        const size_t bit = static_cast<size_t>(x) * bitDepth;
        const unsigned shift =
            8U - bitDepth - static_cast<unsigned>(bit % 8U);
        const unsigned value = (row[bit / 8U] >> shift) & mask;
        if (value >= paletteEntries) {
            pibp::raise(PIBP_INVALID_ARGUMENT,
                        "PNG palette index out of range");
        }
    }
}

void
validate_palette_rows(const uint8_t* raw,
                      size_t rowBytes,
                      uint32_t width,
                      uint32_t height,
                      uint8_t bitDepth,
                      uint32_t paletteEntries)
{
    // Every sample value is valid when the palette fills the bit depth.
    if (paletteEntries >= (1U << bitDepth)) {
        return;
    }
    for (uint32_t y = 0; y < height; ++y) {
        validate_palette_row(raw + static_cast<size_t>(y) * rowBytes,
                             width, bitDepth, paletteEntries);
    }
}

void
validate_image(const Image& image)
{
    const uint8_t channels = png_channels(image.colorType);
    if (channels == 0 || !png_valid_depth(image.colorType, image.bitDepth)) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "invalid PNG color type or bit depth");
    }
    if (image.channels != channels) {
        pibp::raise(PIBP_INVALID_ARGUMENT, 
            "image channel count does not match its color type");
    }
    if (image.compression != 0 || image.filterMethod != 0) {
        pibp::raise(PIBP_UNSUPPORTED_FEATURE, 
            "unsupported PNG compression or filter method");
    }
    if (image.interlace != 0) {
        pibp::raise(PIBP_UNSUPPORTED_FEATURE,
            "interlaced images must be de-interlaced before encoding");
    }
    if (image.before.size() + image.after.size() > MAX_PNG_CHUNKS) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "PNG has too many chunks");
    }
    // PLTE is the only critical chunk stored in the chunk lists; emitting
    // another critical type would duplicate a structural chunk.
    const auto reject_critical = [&](const pibp::Vector<Chunk>& chunks) {
        for (const Chunk& chunk : chunks) {
            if (chunk.type[0] >= 'A' && chunk.type[0] <= 'Z'
                && !is_chunk_type(chunk, "PLTE")) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "unexpected critical PNG chunk");
            }
        }
    };
    reject_critical(image.before);
    reject_critical(image.after);
    uint64_t ancillaryBytes = 0;
    auto add_chunk_bytes = [&](const pibp::Vector<Chunk>& chunks) {
        for (const Chunk& chunk : chunks) {
            const uint64_t size = chunk.data.size();
            if (size > MAX_ANCILLARY_CHUNK) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "PNG chunk is too large");
            }
            if (ancillaryBytes > MAX_ANCILLARY_BYTES - size) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG ancillary data is too large");
            }
            ancillaryBytes += size;
        }
    };
    add_chunk_bytes(image.before);
    add_chunk_bytes(image.after);
    // PNG requires color-space chunks to precede PLTE and palette-dependent
    // chunks (bKGD, hIST) to follow it.  Reject caller-supplied chunks in the
    // wrong order rather than emitting a spec-invalid PNG.
    uint32_t paletteEntries = 0;
    bool havePalette = false;
    bool haveTrns = false;
    size_t paletteIndex = 0;
    size_t beforeIndex = 0;
    for (const Chunk& chunk : image.before) {
        if (is_chunk_type(chunk, "PLTE")) {
            if (havePalette) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "duplicate PNG PLTE chunk");
            }
            if (haveTrns) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "misplaced PNG PLTE chunk");
            }
            if (image.colorType == 0 || image.colorType == 4) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG PLTE is not allowed for grayscale");
            }
            if (chunk.data.empty() || chunk.data.size() % 3 != 0
                || chunk.data.size() > 256ULL * 3U) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "invalid PNG palette");
            }
            paletteEntries = static_cast<uint32_t>(chunk.data.size() / 3);
            if (image.colorType == 3
                && paletteEntries > (1U << image.bitDepth)) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG palette exceeds the bit depth");
            }
            havePalette = true;
            paletteIndex = beforeIndex;
        } else if (is_chunk_type(chunk, "tRNS")) {
            if (haveTrns) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "duplicate PNG tRNS chunk");
            }
            switch (image.colorType) {
                case 0:
                case 2:
                    if (!png_valid_trns(image.colorType, image.bitDepth,
                                        chunk.data.data(), chunk.data.size())) {
                        pibp::raise(PIBP_INVALID_ARGUMENT,
                                    "invalid PNG tRNS");
                    }
                    break;
                case 3:
                    if (!havePalette || chunk.data.empty()
                        || chunk.data.size() > paletteEntries) {
                        pibp::raise(PIBP_INVALID_ARGUMENT,
                                    "invalid PNG tRNS");
                    }
                    break;
                default:
                    pibp::raise(PIBP_INVALID_ARGUMENT,
                                "PNG tRNS is not allowed for this color type");
            }
            haveTrns = true;
        }
        ++beforeIndex;
    }
    if (havePalette) {
        for (size_t i = 0; i < image.before.size(); ++i) {
            const Chunk& chunk = image.before[i];
            if (i < paletteIndex && chunk_follows_plte(chunk)) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG chunk must follow PLTE");
            }
            if (i > paletteIndex && chunk_precedes_plte(chunk)) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "PNG chunk must precede PLTE");
            }
        }
    }
    for (const Chunk& chunk : image.after) {
        if (is_chunk_type(chunk, "PLTE") || is_chunk_type(chunk, "tRNS")) {
            pibp::raise(PIBP_INVALID_ARGUMENT,
                        "PLTE and tRNS chunks must precede IDAT");
        }
    }
    if (image.colorType == 3) {
        if (!havePalette) {
            pibp::raise(PIBP_INVALID_ARGUMENT,
                        "palette image is missing its PLTE chunk");
        }
    }
    if (image.width == 0 || image.height == 0
        || image.width > MAX_IMAGE_DIMENSION
        || image.height > MAX_IMAGE_DIMENSION) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "invalid image dimensions");
    }
    const uint64_t bitsPerPixel =
        static_cast<uint64_t>(image.channels) * image.bitDepth;
    const uint64_t expectedRowBytes =
        (static_cast<uint64_t>(image.width) * bitsPerPixel + 7U) / 8U;
    if (image.rowBytes != expectedRowBytes
        || image.rowBytes > MAX_RAW_BYTES / image.height) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "image data is too large");
    }
    const uint64_t rawSize =
        static_cast<uint64_t>(image.rowBytes) * image.height;
    if (image.raw.size() != rawSize) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "image data size does not match its dimensions");
    }
    if (!image.animated) {
        if (!image.frames.empty()) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "animation frames without acTL");
        }
        if (image.colorType == 3) {
            validate_palette_rows(image.raw.data(), image.rowBytes,
                                  image.width, image.height, image.bitDepth,
                                  paletteEntries);
        }
        return;
    }
    if (image.animationFrames == 0
        || image.animationFrames > MAX_ANIMATION_FRAMES
        || image.frames.size() != image.animationFrames) {
        pibp::raise(PIBP_INVALID_ARGUMENT, "APNG frame count does not match acTL");
    }
    if (image.colorType == 3) {
        validate_palette_rows(image.raw.data(), image.rowBytes, image.width,
                              image.height, image.bitDepth, paletteEntries);
    }
    uint64_t animationBytes = rawSize;
    for (size_t i = 0; i < image.frames.size(); ++i) {
        const AnimationFrame& frame = image.frames[i];
        if (frame.width == 0 || frame.height == 0
            || frame.x > image.width || frame.y > image.height
            || frame.width > image.width - frame.x
            || frame.height > image.height - frame.y) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "invalid APNG frame bounds");
        }
        if (frame.disposeOp > 2 || frame.blendOp > 1) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "invalid APNG frame operation");
        }
        if (frame.defaultImage) {
            if (i != 0 || frame.width != image.width
                || frame.height != image.height
                || frame.x != 0 || frame.y != 0) {
                pibp::raise(PIBP_INVALID_ARGUMENT, "invalid APNG default frame");
            }
            continue;
        }
        const uint64_t frameRowBytes = frame_row_bytes(image, frame);
        const uint64_t frameRawSize = frameRowBytes * frame.height;
        if (frame.raw.size() != frameRawSize) {
            pibp::raise(PIBP_INVALID_ARGUMENT, 
                "APNG frame data size does not match its rectangle");
        }
        if (frameRawSize > MAX_APNG_FRAME_BYTES
            || animationBytes + frameRawSize > MAX_RAW_BYTES) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "APNG frames are too large");
        }
        animationBytes += frameRawSize;
        if (image.colorType == 3) {
            validate_palette_rows(frame.raw.data(),
                                  static_cast<size_t>(frameRowBytes),
                                  frame.width, frame.height, image.bitDepth,
                                  paletteEntries);
        }
    }
}

size_t
encode_candidate_stream(OutputWriter& out,
                        const Image& image,
                        int filterMode,
                        const FilterPlan& plan,
                        const pibp::Vector<RowGroup>& groups,
                        size_t chunkSize,
                        size_t poolThreads,
                        int level,
                        bool interlaced,
                        bool pibpOutput)
{
    const size_t totalGroups = groups.size();

    out.write(PNG_SIGNATURE.data(), PNG_SIGNATURE.size());
    write_ihdr(out, image, interlaced ? 1 : image.interlace);
    for (const Chunk& chunk : image.before) {
        write_chunk(out, chunk.type.data(), chunk.data);
    }

    uint32_t sequence = 0;
    if (image.animated) {
        std::array<uint8_t, 8> actl{};
        store_be32(actl.data(), static_cast<uint32_t>(image.frames.size()));
        store_be32(actl.data() + 4, image.animationPlays);
        write_chunk(out, "acTL", actl.data(), actl.size());
        if (!image.frames.empty() && image.frames.front().defaultImage) {
            const std::array<uint8_t, 26> fctl =
                build_fctl(image.frames.front(), sequence++);
            write_chunk(out, "fcTL", fctl.data(), fctl.size());
        }
    }

    const uint8_t header = zlib_header(level);
    const uint8_t zlibHeader[2] = { 0x78, header };
    uint32_t adler = adler32_bytes(0, nullptr, 0);
    const bool writePibp = pibpOutput && !interlaced && totalGroups > 1;
    uint64_t idatOffset = 0;
    uint64_t totalUncompressed = 0;
    pibp::Vector<PibpEntry> pibp;
    if (writePibp) {
        pibp.reserve(totalGroups);
    }

    auto emit = [&](size_t index, const CompressedGroup& result) {
        const size_t compressedSize = result.data.size();
        const size_t uncompressedSize = result.uncompressedSize;
        adler = adler32_combine_bytes(adler, result.adler,
                                      uncompressedSize);
        if (writePibp) {
            totalUncompressed += uncompressedSize;
        }
        if (compressedSize > std::numeric_limits<uint32_t>::max()
            || uncompressedSize > std::numeric_limits<uint32_t>::max()) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "PNG row group is too large");
        }
        const bool first = index == 0;
        const bool last = index + 1 == totalGroups;
        const uint8_t* headerData = first ? zlibHeader : nullptr;
        const size_t headerSize = first ? sizeof(zlibHeader) : 0U;
        uint8_t trailer[4] = { 0, 0, 0, 0 };
        if (last) {
            store_be32(trailer, adler);
        }
        const size_t trailerSize = last ? sizeof(trailer) : 0U;
        const size_t payloadSize =
            headerSize + compressedSize + trailerSize;
        if (idatOffset > MAX_COMPRESSED_BYTES
            || payloadSize > MAX_COMPRESSED_BYTES - idatOffset) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG data is too large");
        }
        if (writePibp) {
            const uint64_t deflateOffset = idatOffset + (first ? 2U : 0U);
            pibp.push_back(PibpEntry{
                deflateOffset,
                static_cast<uint32_t>(compressedSize),
                static_cast<uint32_t>(uncompressedSize) });
        }
        write_chunk_parts(out, "IDAT", {
            { headerData, headerSize },
            { result.data.data(), compressedSize },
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
        StreamCompressor compressor(
            level, deflate::cap_stream_none_flush | deflate::cap_stream_finish);
        pibp::Vector<uint8_t> compressed;
        size_t used = 0;
        RawBuffer passRaw;
        pibp::Vector<uint8_t> passFiltered;
        FilterScratch scratch;
        scratch.prepare(image.rowBytes + 1);
        uint32_t singleAdler = adler32_bytes(0, nullptr, 0);
        for (size_t passIndex = 0; passIndex < passes.size();
             ++passIndex) {
            const PassLayout& pass = passes[passIndex];
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            passFiltered.clear();
            filter_one_pass(
                image.raw.data(), image.rowBytes, image.bitDepth,
                image.channels, pass, bpp, modes[passIndex], scratch,
                passRaw, passFiltered);
            singleAdler = adler32_bytes(
                singleAdler, passFiltered.data(),
                passFiltered.size());
            --active;
            compress_stream(
                compressor, passFiltered.data(), passFiltered.size(),
                active == 0 ? flush_mode::finish : flush_mode::none,
                compressed, used);
        }
        compressed.resize(used);
        uint8_t trailer[4];
        store_be32(trailer, singleAdler);
        const size_t compressedSize = compressed.size();
        const size_t payloadSize =
            sizeof(zlibHeader) + compressedSize + sizeof(trailer);
        if (payloadSize > MAX_COMPRESSED_BYTES) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "compressed PNG data is too large");
        }
        write_chunk_parts(out, "IDAT", {
            { zlibHeader, sizeof(zlibHeader) },
            { compressed.data(), compressedSize },
            { trailer, sizeof(trailer) },
        });
    } else if (totalGroups == 1) {
        // Small images and --cutoff images skip the thread pool.  The
        // whole filtered raster is available, so use the complete-stream
        // compressor instead of the streaming sync-flush path.
        CompressedGroup result;
        FilterScratch scratch;
        pibp::Vector<uint8_t> filtered;
        filter_group(image, groups[0], filterMode, filtered, &scratch,
                     plan);
        const size_t filteredSize = filtered.size();
        result.adler =
            adler32_bytes(0, filtered.data(), filteredSize);
        result.uncompressedSize = filteredSize;
        RawCompressor compressor(level);
        compressor.compress(filtered.data(), filteredSize,
                            result.data);
        emit(0, result);
    } else {
        compress_groups(image, groups, level, filterMode, plan, poolThreads,
                        emit);
    }

    // Keep non-APNG trailing ancillary data in place.  Frames are written
    // before them so fcTL/fdAT stay grouped directly after IDAT.
    if (image.animated) {
        pibp::Vector<size_t> frameIndices;
        frameIndices.reserve(image.frames.size());
        for (size_t i = 0; i < image.frames.size(); ++i) {
            if (!image.frames[i].defaultImage) {
                frameIndices.push_back(i);
            }
        }
        auto build_frame_data = [&](const AnimationFrame& frame,
                                    FilterScratch& scratch,
                                    RawCompressor& compressor,
                                    pibp::Vector<uint8_t>& filtered,
                                    pibp::Vector<uint8_t>& fdat) {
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
            pibp::Vector<uint8_t> frameFiltered;
            pibp::Vector<uint8_t> encoded;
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
                    pibp::raise(PIBP_INVALID_ARGUMENT, 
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
                pibp::Vector<uint8_t> data;
            };
            pibp::Vector<FrameResult> results(frameCount);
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
            pibp::Vector<pibp::Vector<uint8_t>> freeBuffers;
            freeBuffers.reserve(workers);

            auto worker = [&]() {
                try {
                    FilterScratch scratch;
                    RawCompressor compressor(level);
                    pibp::Vector<uint8_t> filtered;
                    for (;;) {
                        size_t pos = 0;
                        pibp::Vector<uint8_t> encoded;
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
                                    pibp::raise(PIBP_INVALID_ARGUMENT, 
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

            pibp::Vector<std::thread> workerPool;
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
                    workerPool.push_back(spawn_worker(worker));
                }
            } catch (...) {
                stop_and_join();
                throw;
            }
            try {
                for (size_t pos = 0; pos < frameCount; ++pos) {
                    pibp::Vector<uint8_t> encoded;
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
        write_pibp_chunk(out, pibp, chunkSize, totalUncompressed);
    }
    write_chunk(out, "IEND", nullptr, 0);
    out.finish();
    return interlaced ? 1 : totalGroups;
}

EncodeStats
encode_candidate(const fs::path& path,
                 const Image& image,
                 int filterMode,
                 const FilterPlan& plan,
                 const pibp::Vector<RowGroup>& groups,
                 size_t chunkSize,
                 size_t poolThreads,
                 int level,
                 bool interlaced,
                 bool pibpOutput,
                 fs::path& temp)
{
    FILE* out = create_temp_file(path, temp);
    EncodeStats stats;
    try {
        {
            FileOutputWriter writer(out);
            stats.chunks = encode_candidate_stream(
                writer, image, filterMode, plan, groups, chunkSize,
                poolThreads, level, interlaced, pibpOutput);
        }
        std::error_code sizeError;
        const uintmax_t outputBytes = fs::file_size(temp, sizeError);
        if (sizeError) {
            pibp::raise(PIBP_IO_ERROR, "cannot inspect output size: "
                                     + sizeError.message());
        }
        stats.outputBytes = static_cast<size_t>(outputBytes);
    } catch (...) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw;
    }
    return stats;
}

EncodeStats
encode_candidate_memory(pibp::Vector<uint8_t>& output,
                        const Image& image,
                        int filterMode,
                        const FilterPlan& plan,
                        const pibp::Vector<RowGroup>& groups,
                        size_t chunkSize,
                        size_t poolThreads,
                        int level,
                        bool interlaced,
                        bool pibpOutput)
{
    output.clear();
    EncodeStats stats;
    MemoryOutputWriter writer(output);
    stats.chunks = encode_candidate_stream(
        writer, image, filterMode, plan, groups, chunkSize, poolThreads,
        level, interlaced, pibpOutput);
    stats.outputBytes = output.size();
    return stats;
}

}  // namespace

bool
reduce_to_palette(Image& image)
{
    return reduce_to_palette_impl(image);
}

namespace
{
struct CandidateResult
{
    EncodeStats stats;
    size_t best{ 0 };
};

template <typename EncodeFn>
CandidateResult
encode_best_candidate(const Image& image,
                      const EncodeOptions& options,
                      EncodeFn&& encode)
{
    pibp::Vector<int> requested = options.filters;
    if (requested.empty()) {
        if (options.filter < FILTER_NONE || options.filter > FILTER_AUTO) {
            pibp::raise(PIBP_INVALID_ARGUMENT, "invalid filter strategy");
        }
        requested.push_back(options.filter);
    } else {
        for (int mode : requested) {
            if (mode < FILTER_NONE || mode > FILTER_LZ77_ENTROPY) {
                pibp::raise(PIBP_INVALID_ARGUMENT,
                            "invalid filter candidate");
            }
        }
    }

    const size_t chunkSize = std::min(MAX_CHUNK,
        std::max<size_t>(4096, options.chunkSize == 0 ? MAX_CHUNK : options.chunkSize));
    const size_t cutoff = std::min(MAX_CHUNK, options.cutoff);
    const size_t poolThreads = thread_count(options.threads);
    const int level = std::max(0, std::min(9, options.level));
    pibp::Vector<RowGroup> groups;
    if (!options.interlace) {
        groups = make_groups(image, chunkSize, cutoff);
        if (options.pibpOutput && groups.size() > MAX_PIBP_ENTRIES) {
            pibp::raise(PIBP_INVALID_ARGUMENT, 
                "PNG row group count exceeds the piBP limit");
        }
    }
    if (requested.size() == 1 && requested[0] == FILTER_AUTO
        && !options.interlace) {
        requested[0] = select_filter(image, groups, level, poolThreads);
    }

    // Duplicates would only encode the same bytes twice.
    pibp::Vector<int> modes;
    modes.reserve(requested.size());
    for (int mode : requested) {
        if (std::find(modes.begin(), modes.end(), mode) == modes.end()) {
            modes.push_back(mode);
        }
    }

    // lz77 and lz77entropy share one greedy parse.  The first of the two is
    // encoded normally while also recording the other heuristic's row
    // decisions; the second then only applies filters.
    pibp::Vector<uint8_t> sharedDecisions;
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
    pibp::Vector<uint8_t> bigramDecisions;
    pibp::Vector<uint8_t> bigentDecisions;
    pibp::Vector<uint8_t> conditionalDecisions;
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

    pibp::Vector<EncodeStats> results;
    results.reserve(modes.size());
    size_t best = 0;
    for (size_t i = 0; i < modes.size(); ++i) {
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
        results.push_back(encode(i, modes[i], plan, groups, chunkSize,
                                 poolThreads, level, options.interlace,
                                 modes.size()));
        if (results[i].outputBytes < results[best].outputBytes) {
            best = i;
        }
    }

    EncodeStats finalStats = results[best];
    finalStats.filterMode = modes[best];
    finalStats.filterCandidates = modes.size();
    return CandidateResult{ finalStats, best };
}
}  // namespace

EncodeStats
write_png(const fs::path& path, const Image& image, const EncodeOptions& options)
{
    initialize_backends();
    validate_image(image);
    std::error_code statusError;
    const fs::file_status outputStatus = fs::symlink_status(path, statusError);
    if (statusError
        && statusError != std::errc::no_such_file_or_directory) {
        pibp::raise(PIBP_IO_ERROR, "cannot inspect output path: "
                                 + statusError.message());
    }
    statusError.clear();
    if (fs::is_symlink(outputStatus)) {
        pibp::raise(PIBP_IO_ERROR, "refusing to write to a symlink: "
                                 + path.u8string());
    }
    if (outputStatus.type() != fs::file_type::not_found
        && !fs::is_regular_file(outputStatus)) {
        pibp::raise(PIBP_IO_ERROR,
                    "refusing to replace a non-regular file: "
                    + path.u8string());
    }

    pibp::Vector<fs::path> temps;
    CandidateResult result;
    try {
        result = encode_best_candidate(
            image, options,
            [&](size_t, int mode, const FilterPlan& plan,
                const pibp::Vector<RowGroup>& groups, size_t chunkSize,
                size_t poolThreads, int level, bool interlaced,
                size_t) {
                fs::path temp;
                const EncodeStats stats = encode_candidate(
                    path, image, mode, plan, groups, chunkSize, poolThreads,
                    level, interlaced, options.pibpOutput, temp);
                try {
                    temps.push_back(std::move(temp));
                } catch (...) {
                    std::error_code ignored;
                    fs::remove(temp, ignored);
                    throw;
                }
                return stats;
            });
    } catch (...) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw;
    }

    const size_t best = result.best;
    try {
        sync_file_path(temps[best]);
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
        pibp::raise(PIBP_IO_ERROR, "cannot replace '" + path.u8string()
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

    return result.stats;
}

EncodeStats
write_png_memory(const Image& image,
                 const EncodeOptions& options,
                 pibp::Vector<uint8_t>& output)
{
    initialize_backends();
    validate_image(image);
    output.clear();

    pibp::Vector<uint8_t> bestOutput;
    pibp::Vector<uint8_t> candidateOutput;
    size_t bestBytes = std::numeric_limits<size_t>::max();
    bool haveBest = false;
    const CandidateResult result = encode_best_candidate(
        image, options,
        [&](size_t, int mode, const FilterPlan& plan,
            const pibp::Vector<RowGroup>& groups, size_t chunkSize,
            size_t poolThreads, int level, bool interlaced,
            size_t) {
            const EncodeStats stats = encode_candidate_memory(
                candidateOutput, image, mode, plan, groups, chunkSize,
                poolThreads, level, interlaced, options.pibpOutput);
            if (!haveBest || stats.outputBytes < bestBytes) {
                bestOutput.swap(candidateOutput);
                bestBytes = stats.outputBytes;
                haveBest = true;
            }
            return stats;
        });
    output = std::move(bestOutput);
    return result.stats;
}

EncodeStats
write_png_stream(const Image& image,
                 const EncodeOptions& options,
                 ByteSink& sink)
{
    initialize_backends();
    validate_image(image);

    pibp::Vector<fs::path> temps;
    CandidateResult result;
    try {
        result = encode_best_candidate(
            image, options,
            [&](size_t index, int mode, const FilterPlan& plan,
                const pibp::Vector<RowGroup>& groups, size_t chunkSize,
                size_t poolThreads, int level, bool interlaced,
                size_t candidateCount) {
                if (candidateCount == 1) {
                    SinkOutputWriter writer(sink);
                    EncodeStats stats;
                    stats.chunks = encode_candidate_stream(
                        writer, image, mode, plan, groups, chunkSize,
                        poolThreads, level, interlaced, options.pibpOutput);
                    stats.outputBytes = writer.bytes_written();
                    return stats;
                }
                std::error_code error;
                fs::path base = fs::temp_directory_path(error);
                if (error) {
                    base = fs::path(".");
                }
                base /= "pibp-stream-candidate";
                fs::path temp;
                const EncodeStats stats = encode_candidate(
                    base, image, mode, plan, groups, chunkSize, poolThreads,
                    level, interlaced, options.pibpOutput, temp);
                try {
                    temps.push_back(std::move(temp));
                } catch (...) {
                    std::error_code ignored;
                    fs::remove(temp, ignored);
                    throw;
                }
                (void)index;
                return stats;
            });
    } catch (...) {
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
        throw;
    }

    if (!temps.empty()) {
        const size_t best = result.best;
        const fs::path& path = temps[best];
#ifdef _WIN32
        FILE* input = _wfopen(path.wstring().c_str(), L"rb");
#else
        FILE* input = std::fopen(path.c_str(), "rb");
#endif
        if (input == nullptr) {
            for (const fs::path& temp : temps) {
                std::error_code ignored;
                fs::remove(temp, ignored);
            }
            pibp::raise(PIBP_IO_ERROR, "cannot open encoded candidate");
        }
        try {
            pibp::UniqueArray<uint8_t> buffer =
                pibp::make_array_unique<uint8_t>(64U * 1024U);
            for (;;) {
                const size_t got =
                    std::fread(buffer.get(), 1, 64U * 1024U, input);
                if (got == 0) {
                    if (std::ferror(input)) {
                        pibp::raise(PIBP_IO_ERROR,
                                    "cannot read encoded candidate");
                    }
                    break;
                }
                sink.write(buffer.get(), got);
            }
            if (std::fclose(input) != 0) {
                input = nullptr;
                pibp::raise(PIBP_IO_ERROR, "cannot close encoded candidate");
            }
            input = nullptr;
        } catch (...) {
            if (input != nullptr) {
                std::fclose(input);
            }
            for (const fs::path& temp : temps) {
                std::error_code ignored;
                fs::remove(temp, ignored);
            }
            throw;
        }
        for (const fs::path& temp : temps) {
            std::error_code ignored;
            fs::remove(temp, ignored);
        }
    }
    return result.stats;
}

}  // namespace pibp
