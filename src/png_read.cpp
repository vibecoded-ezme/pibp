#include "png.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

#include <zlib.h>

namespace pibp
{
namespace
{
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

// Parallel decoding only pays for itself once each worker has enough data.
constexpr size_t MIN_PARALLEL_DECODE = 256U * 1024U;

uint8_t
channels_for(uint8_t colorType)
{
    switch (colorType) {
        case 0: return 1;  // grayscale
        case 2: return 3;  // RGB
        case 3: return 1;  // palette index
        case 4: return 2;  // grayscale + alpha
        case 6: return 4;  // RGBA
        default: break;
    }
    throw std::runtime_error("unsupported PNG color type");
}

bool
valid_depth(uint8_t colorType, uint8_t bitDepth)
{
    switch (colorType) {
        case 0: return bitDepth == 1 || bitDepth == 2 || bitDepth == 4
                    || bitDepth == 8 || bitDepth == 16;
        case 2: return bitDepth == 8 || bitDepth == 16;
        case 3: return bitDepth == 1 || bitDepth == 2 || bitDepth == 4
                    || bitDepth == 8;
        case 4: return bitDepth == 8 || bitDepth == 16;
        case 6: return bitDepth == 8 || bitDepth == 16;
        default: return false;
    }
}

bool
is_critical(const std::array<char, 4>& type)
{
    return type[0] >= 'A' && type[0] <= 'Z';
}

bool
is_safe_to_copy(const std::array<char, 4>& type)
{
    // An uppercase fourth letter means the chunk is unsafe to copy when the
    // image data changes.  pibp re-encodes the image, so only chunks it
    // explicitly understands may bypass this check.
    return type[3] >= 'a' && type[3] <= 'z';
}

// Standard unsafe-to-copy color chunks whose meaning depends only on the
// decoded samples, color type, and bit depth, all of which pibp preserves.
// They stay valid after a lossless re-encode, so --keep-safe may retain them.
// Digital signatures, palettes, and unknown or private chunks stay dropped.
bool
is_standard_chunk_safe_to_keep(const std::array<char, 4>& type)
{
    static constexpr std::array<std::array<char, 4>, 6> TYPES{ {
        { 'c', 'H', 'R', 'M' },
        { 'g', 'A', 'M', 'A' },
        { 'i', 'C', 'C', 'P' },
        { 's', 'B', 'I', 'T' },
        { 's', 'R', 'G', 'B' },
        { 'c', 'I', 'C', 'P' },
    } };
    for (const std::array<char, 4>& candidate : TYPES) {
        if (candidate == type) {
            return true;
        }
    }
    return false;
}

bool
valid_chunk_type(const std::array<char, 4>& type)
{
    for (char c : type) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            return false;
        }
    }
    // The reserved bit is the third character's lowercase bit.
    return type[2] >= 'A' && type[2] <= 'Z';
}

bool
type_is(const std::array<char, 4>& type, const char* name)
{
    return std::memcmp(type.data(), name, 4) == 0;
}

std::string
type_string(const std::array<char, 4>& type)
{
    return std::string(type.data(), sizeof(type));
}

uint8_t
paeth(uint8_t a, uint8_t b, uint8_t c)
{
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = p >= static_cast<int>(a) ? p - static_cast<int>(a) : static_cast<int>(a) - p;
    const int pb = p >= static_cast<int>(b) ? p - static_cast<int>(b) : static_cast<int>(b) - p;
    const int pc = p >= static_cast<int>(c) ? p - static_cast<int>(c) : static_cast<int>(c) - p;
    if (pa <= pb && pa <= pc) {
        return a;
    }
    return pb <= pc ? b : c;
}

struct PassLayout
{
    uint32_t x0{ 0 };
    uint32_t y0{ 0 };
    uint32_t dx{ 1 };
    uint32_t dy{ 1 };
    uint32_t width{ 0 };
    uint32_t height{ 0 };
    size_t rowBytes{ 0 };
};

std::array<PassLayout, 7>
adam7_layout(uint32_t width, uint32_t height, uint8_t bitDepth, uint8_t channels)
{
    static constexpr std::array<uint32_t, 7> X0{ 0, 4, 0, 2, 0, 1, 0 };
    static constexpr std::array<uint32_t, 7> Y0{ 0, 0, 4, 0, 2, 0, 1 };
    static constexpr std::array<uint32_t, 7> DX{ 8, 8, 4, 4, 2, 2, 1 };
    static constexpr std::array<uint32_t, 7> DY{ 8, 8, 8, 4, 4, 2, 2 };
    const uint64_t bitsPerPixel = static_cast<uint64_t>(channels) * bitDepth;

    std::array<PassLayout, 7> passes{};
    for (size_t i = 0; i < passes.size(); ++i) {
        PassLayout& pass = passes[i];
        pass.x0 = X0[i];
        pass.y0 = Y0[i];
        pass.dx = DX[i];
        pass.dy = DY[i];
        if (width > pass.x0) {
            pass.width = (width - pass.x0 + pass.dx - 1) / pass.dx;
        }
        if (height > pass.y0) {
            pass.height = (height - pass.y0 + pass.dy - 1) / pass.dy;
        }
        const uint64_t rowBits = static_cast<uint64_t>(pass.width) * bitsPerPixel;
        pass.rowBytes = static_cast<size_t>((rowBits + 7U) / 8U);
    }
    return passes;
}

void
unfilter(const uint8_t* filtered,
         size_t rowBytes,
         uint32_t height,
         uint8_t bytesPerPixel,
         uint8_t* raw)
{
    const size_t stride = rowBytes + 1;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* src = filtered + static_cast<size_t>(y) * stride;
        const uint8_t filter = src[0];
        src += 1;
        uint8_t* dst = raw + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prev = y == 0 ? nullptr : dst - rowBytes;
        switch (filter) {
            case 0:
                std::memcpy(dst, src, rowBytes);
                break;
            case 1:
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= bytesPerPixel ? dst[x - bytesPerPixel] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + left);
                }
                break;
            case 2:
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t up = prev != nullptr ? prev[x] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + up);
                }
                break;
            case 3:
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= bytesPerPixel ? dst[x - bytesPerPixel] : 0;
                    const uint8_t up = prev != nullptr ? prev[x] : 0;
                    dst[x] = static_cast<uint8_t>(src[x]
                        + static_cast<uint8_t>((static_cast<unsigned>(left)
                                                + static_cast<unsigned>(up)) / 2U));
                }
                break;
            case 4:
                for (size_t x = 0; x < rowBytes; ++x) {
                    const uint8_t left = x >= bytesPerPixel ? dst[x - bytesPerPixel] : 0;
                    const uint8_t up = prev != nullptr ? prev[x] : 0;
                    const uint8_t upLeft = (prev != nullptr && x >= bytesPerPixel)
                        ? prev[x - bytesPerPixel] : 0;
                    dst[x] = static_cast<uint8_t>(src[x] + paeth(left, up, upLeft));
                }
                break;
            default:
                throw std::runtime_error("invalid PNG row filter");
        }
    }
}

void
scatter_pass(const std::vector<uint8_t>& passRaw,
             const PassLayout& pass,
             uint8_t bitDepth,
             size_t pixelBytes,
             size_t rowBytes,
             std::vector<uint8_t>& raw)
{
    if (bitDepth >= 8) {
        for (uint32_t py = 0; py < pass.height; ++py) {
            const uint8_t* src = passRaw.data()
                + static_cast<size_t>(py) * pass.rowBytes;
            const uint32_t y = pass.y0 + py * pass.dy;
            uint8_t* dst = raw.data() + static_cast<size_t>(y) * rowBytes;
            for (uint32_t px = 0; px < pass.width; ++px) {
                const uint32_t x = pass.x0 + px * pass.dx;
                std::memcpy(dst + static_cast<size_t>(x) * pixelBytes,
                            src + static_cast<size_t>(px) * pixelBytes,
                            pixelBytes);
            }
        }
        return;
    }

    // Sub-byte pixels (grayscale or palette) are packed MSB first.
    const unsigned mask = (1U << bitDepth) - 1U;
    for (uint32_t py = 0; py < pass.height; ++py) {
        const uint8_t* src = passRaw.data()
            + static_cast<size_t>(py) * pass.rowBytes;
        const uint32_t y = pass.y0 + py * pass.dy;
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * rowBytes;
        for (uint32_t px = 0; px < pass.width; ++px) {
            const size_t srcBit = static_cast<size_t>(px) * bitDepth;
            const unsigned value = (src[srcBit / 8U]
                >> (8U - bitDepth - static_cast<unsigned>(srcBit % 8U))) & mask;
            const uint32_t x = pass.x0 + px * pass.dx;
            const size_t dstBit = static_cast<size_t>(x) * bitDepth;
            dst[dstBit / 8U] |= static_cast<uint8_t>(
                value << (8U - bitDepth - static_cast<unsigned>(dstBit % 8U)));
        }
    }
}

struct PibpEntry
{
    uint64_t offset{ 0 };
    uint32_t compressedSize{ 0 };
    uint32_t uncompressedSize{ 0 };
};

struct PibpInfo
{
    std::vector<PibpEntry> entries;
    uint64_t total{ 0 };
    uint32_t chunkSize{ 0 };
};

bool
parse_pibp(const std::vector<uint8_t>& data, PibpInfo& info)
{
    if (data.size() < 24 || data[0] != 1) {
        return false;
    }
    // Only the three defined flags are accepted; all others must be zero.
    if (data[1] != 0x07U || data[2] != 0 || data[3] != 0) {
        return false;
    }
    if (data[20] != 2 || data[21] != 4 || data[22] != 0 || data[23] != 0) {
        return false;
    }
    const size_t count = load_be32(data.data() + 8);
    if (count < 2 || count > MAX_PIBP_ENTRIES
        || count > (data.size() - 24) / 16
        || data.size() != 24 + count * 16) {
        return false;
    }
    info.chunkSize = load_be32(data.data() + 4);
    if (info.chunkSize < 4096 || info.chunkSize > MAX_BLOCK_BYTES) {
        return false;
    }
    info.total = load_be64(data.data() + 12);
    info.entries.resize(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* p = data.data() + 24 + i * 16;
        info.entries[i].offset = load_be64(p);
        info.entries[i].compressedSize = load_be32(p + 8);
        info.entries[i].uncompressedSize = load_be32(p + 12);
    }
    return true;
}

bool
inflate_group(const uint8_t* input,
              size_t inputSize,
              uint8_t* output,
              size_t outputSize,
              bool last)
{
    z_stream zs{};
    if (inflateInit2(&zs, -15) != Z_OK) {
        return false;
    }
    zs.next_in = const_cast<Bytef*>(input);
    zs.avail_in = static_cast<uInt>(inputSize);
    zs.next_out = output;
    zs.avail_out = static_cast<uInt>(outputSize);

    uint8_t discard[256];
    bool ok = false;
    for (;;) {
        const int result = inflate(&zs, last ? Z_FINISH : Z_NO_FLUSH);
        if (zs.total_out > static_cast<uLong>(outputSize)) {
            break;
        }
        if (result == Z_STREAM_END) {
            ok = last && zs.total_out == static_cast<uLong>(outputSize);
            break;
        }
        if (result != Z_OK) {
            break;
        }
        if (!last && zs.avail_in == 0) {
            // Non-final chunks end with Z_SYNC_FLUSH.  Append an empty
            // fixed-Huffman final block to complete the raw stream.
            static constexpr std::array<uint8_t, 2> FINAL_BLOCK{ 0x03, 0x00 };
            zs.next_in = const_cast<Bytef*>(FINAL_BLOCK.data());
            zs.avail_in = static_cast<uInt>(FINAL_BLOCK.size());
            if (zs.avail_out == 0) {
                zs.next_out = discard;
                zs.avail_out = static_cast<uInt>(sizeof(discard));
            }
            const int tail = inflate(&zs, Z_FINISH);
            ok = tail == Z_STREAM_END
                && zs.total_out == static_cast<uLong>(outputSize);
            break;
        }
        if (zs.avail_out == 0) {
            // Let zlib consume any trailing end-of-block bits after the
            // expected output has been produced.  A real overflow is caught
            // by the total_out check.
            zs.next_out = discard;
            zs.avail_out = static_cast<uInt>(sizeof(discard));
        }
    }
    inflateEnd(&zs);
    return ok;
}

struct DecodeGroup
{
    uint32_t startRow{ 0 };
    uint32_t rows{ 0 };
    size_t compressedOffset{ 0 };
    size_t compressedSize{ 0 };
    size_t filteredOffset{ 0 };
    size_t uncompressedSize{ 0 };
};

// Decode a piBP-tagged IDAT stream chunk by chunk.  Non-final chunks are
// completed with an empty final block, so every group can be inflated and
// unfiltered independently.  Returns false when the metadata does not exactly
// match the image; the caller rejects the file.
bool
decode_chunked(const Image& image,
               const std::vector<uint8_t>& compressed,
               const std::vector<uint32_t>& idatSizes,
               const std::vector<uint8_t>& pibpData,
               size_t filteredSize,
               size_t threadLimit,
               std::vector<uint8_t>& raw,
               size_t& chunkCount)
{
    PibpInfo info;
    if (!parse_pibp(pibpData, info) || info.total != filteredSize) {
        return false;
    }
    if (compressed.size() < 6) {
        return false;
    }
    // The standard zlib header is still at the start of the IDAT payload.
    if ((compressed[0] & 0x0FU) != 8U
        || (compressed[0] >> 4U) > 7U
        || ((static_cast<unsigned>(compressed[0]) << 8U)
            + static_cast<unsigned>(compressed[1])) % 31U != 0U) {
        return false;
    }
    // The metadata is IDAT-aligned: each entry must correspond to exactly one
    // IDAT chunk, with the zlib wrapper on the outer ends.
    if (idatSizes.size() != info.entries.size()) {
        return false;
    }
    for (size_t i = 0; i < idatSizes.size(); ++i) {
        uint64_t expected = info.entries[i].compressedSize;
        if (i == 0) {
            expected += 2;
        }
        if (i + 1 == idatSizes.size()) {
            expected += 4;
        }
        if (idatSizes[i] != expected) {
            return false;
        }
    }

    const size_t stride = image.rowBytes + 1;
    std::vector<DecodeGroup> groups;
    groups.reserve(info.entries.size());
    uint64_t rows = 0;
    size_t filteredOffset = 0;
    uint64_t compressedOffset = 2;
    for (const PibpEntry& entry : info.entries) {
        if (entry.offset != compressedOffset || entry.compressedSize == 0) {
            return false;
        }
        if (entry.uncompressedSize == 0
            || entry.uncompressedSize % stride != 0) {
            return false;
        }
        const uint64_t maxGroup =
            std::max<uint64_t>(info.chunkSize, stride) + 4096U;
        if (entry.uncompressedSize > maxGroup) {
            return false;
        }
        const uint64_t groupRows = entry.uncompressedSize / stride;
        if (groupRows > static_cast<uint64_t>(image.height) - rows) {
            return false;
        }
        const uint64_t end = entry.offset + entry.compressedSize;
        if (end > compressed.size()
            || filteredOffset + entry.uncompressedSize > filteredSize) {
            return false;
        }
        groups.push_back(DecodeGroup{
            static_cast<uint32_t>(rows), static_cast<uint32_t>(groupRows),
            static_cast<size_t>(entry.offset), entry.compressedSize,
            filteredOffset, entry.uncompressedSize });
        rows += groupRows;
        filteredOffset += entry.uncompressedSize;
        compressedOffset = end;
    }
    if (rows != image.height || filteredOffset != filteredSize
        || compressedOffset + 4 != compressed.size()) {
        return false;
    }

    const size_t workers = filteredSize >= MIN_PARALLEL_DECODE
        ? std::min(threadLimit, groups.size()) : 1;
    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(image.channels) * image.bitDepth
                             + 7U) / 8U));
    std::unique_ptr<uint8_t[]> filtered(new uint8_t[filteredSize]);
    std::vector<uint32_t> adlers(groups.size(), 0);
    raw.assign(image.rowBytes * static_cast<size_t>(image.height), 0);

    std::atomic<bool> failed{ false };
    std::mutex errorMutex;
    std::exception_ptr error;

    auto worker = [&](size_t index) {
        for (size_t i = index; i < groups.size() && !failed.load(); i += workers) {
            const DecodeGroup& group = groups[i];
            if (!inflate_group(compressed.data() + group.compressedOffset,
                               group.compressedSize,
                               filtered.get() + group.filteredOffset,
                               group.uncompressedSize,
                               i + 1 == groups.size())) {
                failed.store(true);
                return;
            }
            // Every chunk after the first must start with None or Sub so it
            // does not depend on the previous chunk's last row.
            if (i != 0 && filtered[group.filteredOffset] > 1U) {
                failed.store(true);
                return;
            }
            uLong adler = adler32(0L, Z_NULL, 0);
            adler = adler32(adler, filtered.get() + group.filteredOffset,
                            static_cast<uInt>(group.uncompressedSize));
            adlers[i] = static_cast<uint32_t>(adler);
            try {
                unfilter(filtered.get() + group.filteredOffset, image.rowBytes,
                         group.rows, bytesPerPixel,
                         raw.data() + static_cast<size_t>(group.startRow)
                             * image.rowBytes);
            } catch (...) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (!error) {
                    error = std::current_exception();
                }
                failed.store(true);
                return;
            }
        }
    };

    if (workers == 1) {
        worker(0);
    } else {
        std::vector<std::thread> pool;
        pool.reserve(workers);
        try {
            for (size_t i = 0; i < workers; ++i) {
                pool.emplace_back(worker, i);
            }
        } catch (...) {
            failed.store(true);
            for (std::thread& thread : pool) {
                if (thread.joinable()) {
                    thread.join();
                }
            }
            return false;
        }
        for (std::thread& thread : pool) {
            thread.join();
        }
    }
    if (failed.load() || error) {
        return false;
    }

    uLong adler = adler32(0L, Z_NULL, 0);
    for (size_t i = 0; i < groups.size(); ++i) {
        adler = adler32_combine(adler, static_cast<uLong>(adlers[i]),
                                static_cast<z_off_t>(groups[i].uncompressedSize));
    }
    if (adler != static_cast<uLong>(load_be32(compressed.data()
                                              + compressed.size() - 4))) {
        return false;
    }

    chunkCount = groups.size();
    return true;
}

struct FileReader
{
    explicit FileReader(const fs::path& path)
    {
        std::error_code error;
        const fs::file_status status = fs::symlink_status(path, error);
        if (error || !fs::is_regular_file(status)) {
            throw std::runtime_error("'" + path.string() + "' is not a regular file");
        }
        const uint64_t size = fs::file_size(path, error);
        if (error) {
            throw std::runtime_error("cannot stat '" + path.string() + "': "
                                     + error.message());
        }
        if (size > MAX_INPUT_BYTES) {
            throw std::runtime_error("input is too large");
        }
        file = std::fopen(path.string().c_str(), "rb");
        if (file == nullptr) {
            throw std::runtime_error("cannot open '" + path.string() + "': "
                                     + std::strerror(errno));
        }
        remaining = size;
    }

    ~FileReader()
    {
        if (file != nullptr) {
            std::fclose(file);
        }
    }

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    void read_exact(void* data, size_t size, const char* what)
    {
        if (size > remaining) {
            throw std::runtime_error(std::string("truncated PNG ") + what);
        }
        if (size != 0 && std::fread(data, 1, size, file) != size) {
            throw std::runtime_error(std::string("cannot read PNG ") + what);
        }
        remaining -= size;
    }

    FILE* file{ nullptr };
    uint64_t remaining{ 0 };
};

}  // namespace

Image
read_png(const fs::path& path, const ReadOptions& options)
{
    FileReader reader(path);
    std::array<uint8_t, 8> signature{};
    reader.read_exact(signature.data(), signature.size(), "signature");
    if (!std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), signature.begin())) {
        throw std::runtime_error("not a PNG file: " + path.string());
    }

    Image image;
    bool haveHeader = false;
    bool havePalette = false;
    bool haveTrns = false;
    bool sawIdat = false;
    bool afterIdat = false;
    bool sawEnd = false;
    bool sawPibp = false;
    bool animated = false;
    bool haveDefaultFctl = false;
    uint32_t nextSequence = 0;
    uint32_t frameControlCount = 0;
    uint32_t paletteEntries = 0;
    std::vector<uint8_t> compressed;
    std::vector<uint32_t> idatSizes;
    std::vector<uint8_t> pibpData;
    uint64_t ancillaryBytes = 0;
    size_t chunkCount = 0;
    std::array<PassLayout, 7> passes{};
    uint64_t filteredSize = 0;

    while (!sawEnd) {
        if (++chunkCount > MAX_PNG_CHUNKS) {
            throw std::runtime_error("PNG has too many chunks");
        }
        std::array<uint8_t, 8> header{};
        reader.read_exact(header.data(), header.size(), "chunk header");
        const uint32_t length = load_be32(header.data());
        Chunk chunk;
        std::memcpy(chunk.type.data(), header.data() + 4, 4);
        if (!valid_chunk_type(chunk.type)) {
            throw std::runtime_error("invalid PNG chunk type");
        }
        if (sawPibp && !type_is(chunk.type, "IEND")) {
            throw std::runtime_error("PNG chunk after piBP");
        }
        uint32_t crc = crc32_bytes(0, chunk.type.data(), chunk.type.size());

        if (type_is(chunk.type, "IDAT")) {
            if (!haveHeader) {
                throw std::runtime_error("PNG IDAT before IHDR");
            }
            if (afterIdat) {
                throw std::runtime_error("non-consecutive PNG IDAT chunks");
            }
            sawIdat = true;
            if (static_cast<uint64_t>(compressed.size()) + length
                > MAX_COMPRESSED_BYTES) {
                throw std::runtime_error("PNG compressed data is too large");
            }
            idatSizes.push_back(length);
            const size_t start = compressed.size();
            compressed.resize(start + length);
            std::array<uint8_t, 64U * 1024U> buffer;
            size_t left = length;
            size_t offset = start;
            while (left != 0) {
                const size_t count = std::min<size_t>(left, buffer.size());
                reader.read_exact(buffer.data(), count, "IDAT data");
                crc = crc32_bytes(crc, buffer.data(), count);
                std::memcpy(compressed.data() + offset, buffer.data(), count);
                offset += count;
                left -= count;
            }
        } else {
            if (length > MAX_ANCILLARY_CHUNK) {
                throw std::runtime_error("PNG chunk is too large");
            }
            if (ancillaryBytes + static_cast<uint64_t>(length)
                > MAX_ANCILLARY_BYTES) {
                throw std::runtime_error("PNG ancillary data is too large");
            }
            chunk.data.resize(length);
            if (length != 0) {
                reader.read_exact(chunk.data.data(), length, "chunk data");
            }
            ancillaryBytes += length;
            crc = crc32_bytes(crc, chunk.data.data(), chunk.data.size());
        }

        uint8_t crcBytes[4];
        reader.read_exact(crcBytes, sizeof(crcBytes), "chunk CRC");
        if (crc != load_be32(crcBytes)) {
            throw std::runtime_error("bad CRC in PNG chunk " + type_string(chunk.type));
        }

        if (!haveHeader && !type_is(chunk.type, "IHDR")) {
            throw std::runtime_error("PNG IHDR must be the first chunk");
        }
        if (type_is(chunk.type, "IHDR")) {
            if (haveHeader || sawIdat) {
                throw std::runtime_error("misplaced PNG IHDR");
            }
            if (chunk.data.size() != 13) {
                throw std::runtime_error("invalid PNG IHDR length");
            }
            image.width = load_be32(chunk.data.data());
            image.height = load_be32(chunk.data.data() + 4);
            image.bitDepth = chunk.data[8];
            image.colorType = chunk.data[9];
            image.compression = chunk.data[10];
            image.filterMethod = chunk.data[11];
            image.interlace = chunk.data[12];
            if (image.width == 0 || image.height == 0) {
                throw std::runtime_error("PNG dimensions must be non-zero");
            }
            if (image.width > MAX_IMAGE_DIMENSION
                || image.height > MAX_IMAGE_DIMENSION) {
                throw std::runtime_error("PNG dimensions exceed the supported limit");
            }
            if (!valid_depth(image.colorType, image.bitDepth)) {
                throw std::runtime_error("invalid PNG bit depth for color type");
            }
            if (image.compression != 0 || image.filterMethod != 0) {
                throw std::runtime_error("unsupported PNG compression or filter method");
            }
            if (image.interlace > 1) {
                throw std::runtime_error("unsupported PNG interlace method");
            }
            image.channels = channels_for(image.colorType);
            const uint64_t bitsPerPixel =
                static_cast<uint64_t>(image.channels) * image.bitDepth;
            const uint64_t rowBits = static_cast<uint64_t>(image.width) * bitsPerPixel;
            if (rowBits > (std::numeric_limits<uint64_t>::max() - 7U)) {
                throw std::runtime_error("PNG row is too large");
            }
            const uint64_t rowBytes = (rowBits + 7U) / 8U;
            if (rowBytes > MAX_RAW_BYTES / image.height) {
                throw std::runtime_error("PNG pixel data is too large");
            }
            filteredSize = static_cast<uint64_t>(image.height) * (rowBytes + 1U);
            if (image.interlace == 1) {
                // Adam7 transmits seven reduced images.  Their total size is
                // close to, but normally slightly larger than, one raster.
                passes = adam7_layout(image.width, image.height, image.bitDepth,
                                      image.channels);
                filteredSize = 0;
                for (const PassLayout& pass : passes) {
                    if (pass.width == 0 || pass.height == 0) {
                        continue;
                    }
                    filteredSize += static_cast<uint64_t>(pass.height)
                        * (static_cast<uint64_t>(pass.rowBytes) + 1U);
                }
            }
            if (filteredSize > MAX_FILTERED_BYTES) {
                throw std::runtime_error("PNG filtered data is too large");
            }
            image.rowBytes = static_cast<size_t>(rowBytes);
            haveHeader = true;
        } else if (type_is(chunk.type, "PLTE")) {
            if (!haveHeader || sawIdat || havePalette || haveTrns) {
                throw std::runtime_error("misplaced or duplicate PNG PLTE");
            }
            if (image.colorType == 0 || image.colorType == 4) {
                throw std::runtime_error("PNG PLTE is not allowed for grayscale");
            }
            if (chunk.data.empty() || chunk.data.size() % 3 != 0
                || chunk.data.size() > 256U * 3U) {
                throw std::runtime_error("invalid PNG palette");
            }
            paletteEntries = static_cast<uint32_t>(chunk.data.size() / 3);
            if (image.colorType == 3
                && paletteEntries > (1U << image.bitDepth)) {
                throw std::runtime_error("PNG palette exceeds the bit depth");
            }
            havePalette = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "tRNS")) {
            if (!haveHeader || sawIdat || haveTrns) {
                throw std::runtime_error("misplaced or duplicate PNG tRNS");
            }
            switch (image.colorType) {
                case 0:
                    if (chunk.data.size() != 2) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                case 2:
                    if (chunk.data.size() != 6) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                case 3:
                    if (!havePalette || chunk.data.empty()
                        || chunk.data.size() > paletteEntries) {
                        throw std::runtime_error("invalid PNG tRNS");
                    }
                    break;
                default:
                    throw std::runtime_error("PNG tRNS is not allowed for this color type");
            }
            haveTrns = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IDAT")) {
            // The data was streamed directly into `compressed` above.
        } else if (type_is(chunk.type, "piBP")) {
            // The private layout chunk is only valid after IDAT and only once.
            if (!sawIdat || sawPibp) {
                throw std::runtime_error("misplaced or duplicate PNG piBP");
            }
            sawPibp = true;
            pibpData = std::move(chunk.data);
        } else if (type_is(chunk.type, "acTL")) {
            if (!haveHeader || sawIdat) {
                throw std::runtime_error("misplaced APNG acTL");
            }
            if (animated || chunk.data.size() != 8) {
                throw std::runtime_error("invalid APNG acTL");
            }
            const uint32_t frames = load_be32(chunk.data.data());
            if (frames == 0) {
                throw std::runtime_error("invalid APNG frame count");
            }
            animated = true;
            image.animated = true;
            image.animationFrames = frames;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "fcTL")) {
            if (!animated) {
                throw std::runtime_error("APNG fcTL without acTL");
            }
            if (chunk.data.size() != 26) {
                throw std::runtime_error("invalid APNG fcTL");
            }
            if (load_be32(chunk.data.data()) != nextSequence++) {
                throw std::runtime_error("invalid APNG sequence number");
            }
            ++frameControlCount;
            const uint32_t frameWidth = load_be32(chunk.data.data() + 4);
            const uint32_t frameHeight = load_be32(chunk.data.data() + 8);
            const uint32_t frameX = load_be32(chunk.data.data() + 12);
            const uint32_t frameY = load_be32(chunk.data.data() + 16);
            if (frameWidth == 0 || frameHeight == 0
                || frameX > image.width || frameY > image.height
                || frameWidth > image.width - frameX
                || frameHeight > image.height - frameY) {
                throw std::runtime_error("invalid APNG frame bounds");
            }
            if (!sawIdat) {
                if (haveDefaultFctl || frameWidth != image.width
                    || frameHeight != image.height
                    || frameX != 0 || frameY != 0) {
                    throw std::runtime_error("invalid APNG default frame");
                }
                haveDefaultFctl = true;
                image.before.push_back(std::move(chunk));
            } else {
                afterIdat = true;
                image.after.push_back(std::move(chunk));
            }
        } else if (type_is(chunk.type, "fdAT")) {
            if (!animated) {
                throw std::runtime_error("APNG fdAT without acTL");
            }
            if (!sawIdat || chunk.data.size() < 4) {
                throw std::runtime_error("invalid APNG fdAT");
            }
            if (load_be32(chunk.data.data()) != nextSequence++) {
                throw std::runtime_error("invalid APNG sequence number");
            }
            afterIdat = true;
            image.after.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IEND")) {
            if (!sawIdat) {
                throw std::runtime_error("PNG has no image data");
            }
            if (length != 0) {
                throw std::runtime_error("invalid PNG IEND");
            }
            sawEnd = true;
            break;
        } else {
            if (is_critical(chunk.type)) {
                throw std::runtime_error("unsupported critical PNG chunk "
                                         + type_string(chunk.type));
            }
            if (sawIdat) {
                afterIdat = true;
            }
            // PLTE, tRNS, acTL, fcTL, and fdAT are handled above because pibp
            // understands them.  Every other unsafe-to-copy chunk may depend
            // on the original encoding, so it is dropped unless --keep-safe
            // recognizes it as standard color metadata that stays valid when
            // only the compressed representation changes.
            if (!is_safe_to_copy(chunk.type)
                && !(options.keepSafe
                     && is_standard_chunk_safe_to_keep(chunk.type))) {
                continue;
            }
            if (!sawIdat) {
                image.before.push_back(std::move(chunk));
            } else {
                image.after.push_back(std::move(chunk));
            }
        }
    }

    if (!haveHeader || !sawIdat || !sawEnd) {
        throw std::runtime_error("incomplete PNG file");
    }
    if (reader.remaining != 0) {
        throw std::runtime_error("trailing data after PNG IEND");
    }
    if (image.colorType == 3 && !havePalette) {
        throw std::runtime_error("palette PNG without PLTE");
    }
    if (animated && (nextSequence == 0
                     || frameControlCount != image.animationFrames)) {
        throw std::runtime_error("invalid APNG frame count");
    }
    if (animated && image.interlace != 0) {
        throw std::runtime_error(
            "interlaced APNG is not supported yet "
            "(de-interlacing would invalidate the animation frames)");
    }
    if (compressed.empty()) {
        throw std::runtime_error("PNG has empty IDAT data");
    }
    const size_t filteredBytes = static_cast<size_t>(filteredSize);

    if (sawPibp) {
        if (pibpData.empty()) {
            throw std::runtime_error("empty piBP metadata");
        }
        if (image.interlace != 0) {
            throw std::runtime_error(
                "piBP metadata on an interlaced image is not supported");
        }
        std::vector<uint8_t> decoded;
        size_t decodedChunks = 0;
        if (!decode_chunked(image, compressed, idatSizes, pibpData,
                            filteredBytes, thread_count(options.threads),
                            decoded, decodedChunks)) {
            throw std::runtime_error("invalid or corrupt piBP metadata");
        }
        image.raw = std::move(decoded);
        if (options.verbose) {
            std::fprintf(stderr, "decode: %zu chunk%s from piBP metadata\n",
                         decodedChunks, decodedChunks == 1 ? "" : "s");
        }
        return image;
    }

    std::unique_ptr<uint8_t[]> filtered(new uint8_t[filteredBytes + 1]);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        throw std::runtime_error("cannot initialize zlib");
    }
    zs.next_in = compressed.data();
    zs.avail_in = static_cast<uInt>(compressed.size());
    zs.next_out = filtered.get();
    zs.avail_out = static_cast<uInt>(filteredBytes + 1);
    const int result = inflate(&zs, Z_FINISH);
    const size_t produced = zs.total_out;
    const bool consumedAll = zs.avail_in == 0;
    inflateEnd(&zs);
    if (result != Z_STREAM_END) {
        if (result == Z_BUF_ERROR && produced >= filteredBytes) {
            throw std::runtime_error("PNG image data is larger than IHDR declares");
        }
        throw std::runtime_error("corrupt PNG image data");
    }
    if (produced != filteredBytes) {
        throw std::runtime_error("PNG image data size does not match IHDR");
    }
    if (!consumedAll) {
        throw std::runtime_error("trailing data after PNG image data");
    }

    const uint8_t bytesPerPixel = static_cast<uint8_t>(
        std::max<size_t>(1, (static_cast<size_t>(image.channels) * image.bitDepth + 7U) / 8U));
    const size_t pixelBytes = static_cast<size_t>(image.channels) * image.bitDepth / 8U;

    if (image.interlace == 1) {
        image.raw.assign(image.rowBytes * static_cast<size_t>(image.height), 0);
        size_t offset = 0;
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            std::vector<uint8_t> passRaw(pass.rowBytes * pass.height);
            unfilter(filtered.get() + offset, pass.rowBytes, pass.height,
                     bytesPerPixel, passRaw.data());
            scatter_pass(passRaw, pass, image.bitDepth, pixelBytes,
                         image.rowBytes, image.raw);
            offset += (pass.rowBytes + 1U) * pass.height;
        }
        image.deinterlaced = true;
        image.interlace = 0;
    } else {
        image.raw.resize(image.rowBytes * static_cast<size_t>(image.height));
        unfilter(filtered.get(), image.rowBytes, image.height,
                 bytesPerPixel, image.raw.data());
    }
    return image;
}

}  // namespace pibp
