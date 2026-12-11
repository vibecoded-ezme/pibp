#include "png.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

#include <zlib.h>

namespace pibp
{
namespace
{
constexpr std::array<uint8_t, 8> PNG_SIGNATURE{
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
};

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

}  // namespace

Image
read_png(const fs::path& path)
{
    const std::vector<uint8_t> file = read_file(path);
    if (file.size() < PNG_SIGNATURE.size()
        || !std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), file.begin())) {
        throw std::runtime_error("not a PNG file: " + path.string());
    }

    Image image;
    bool haveHeader = false;
    bool havePalette = false;
    bool sawIdat = false;
    bool afterIdat = false;
    bool sawEnd = false;
    bool animated = false;
    std::vector<uint8_t> compressed;
    const size_t maxChunk = static_cast<size_t>(std::numeric_limits<uint32_t>::max());

    size_t offset = PNG_SIGNATURE.size();
    while (offset < file.size()) {
        if (file.size() - offset < 12) {
            throw std::runtime_error("truncated PNG chunk header");
        }
        const uint32_t length = load_be32(file.data() + offset);
        if (length > file.size() - offset - 12) {
            throw std::runtime_error("truncated PNG chunk");
        }
        Chunk chunk;
        std::memcpy(chunk.type.data(), file.data() + offset + 4, 4);
        chunk.data.assign(file.data() + offset + 8,
                          file.data() + offset + 8 + length);
        const uint32_t storedCrc = load_be32(file.data() + offset + 8 + length);
        uint32_t crc = crc32_bytes(0, chunk.type.data(), chunk.type.size());
        crc = crc32_bytes(crc, chunk.data.data(), chunk.data.size());
        if (crc != storedCrc) {
            throw std::runtime_error("bad CRC in PNG chunk " + type_string(chunk.type));
        }
        offset += 12 + static_cast<size_t>(length);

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
            uint64_t filteredSize = static_cast<uint64_t>(image.height) * (rowBytes + 1U);
            if (image.interlace == 1) {
                // Adam7 transmits seven reduced images.  Their total size is
                // close to, but normally slightly larger than, one raster.
                const std::array<PassLayout, 7> passes =
                    adam7_layout(image.width, image.height, image.bitDepth,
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
            if (rowBytes >= maxChunk || filteredSize >= maxChunk) {
                throw std::runtime_error("PNG image is too large for this build");
            }
            image.rowBytes = static_cast<size_t>(rowBytes);
            haveHeader = true;
        } else if (type_is(chunk.type, "PLTE")) {
            if (!haveHeader || sawIdat) {
                throw std::runtime_error("misplaced PNG PLTE");
            }
            if (chunk.data.empty() || chunk.data.size() % 3 != 0
                || chunk.data.size() > 256U * 3U) {
                throw std::runtime_error("invalid PNG palette");
            }
            havePalette = true;
            image.before.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IDAT")) {
            if (!haveHeader) {
                throw std::runtime_error("PNG IDAT before IHDR");
            }
            if (afterIdat) {
                throw std::runtime_error("non-consecutive PNG IDAT chunks");
            }
            sawIdat = true;
            compressed.insert(compressed.end(), chunk.data.begin(), chunk.data.end());
        } else if (type_is(chunk.type, "piBP")) {
            // Drop stale chunk metadata; the encoder writes fresh metadata.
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
            if (sawIdat) {
                afterIdat = true;
                image.after.push_back(std::move(chunk));
            } else {
                image.before.push_back(std::move(chunk));
            }
        } else if (type_is(chunk.type, "fdAT")) {
            if (!animated) {
                throw std::runtime_error("APNG fdAT without acTL");
            }
            if (!sawIdat || chunk.data.size() < 4) {
                throw std::runtime_error("invalid APNG fdAT");
            }
            afterIdat = true;
            image.after.push_back(std::move(chunk));
        } else if (type_is(chunk.type, "IEND")) {
            if (!sawIdat) {
                throw std::runtime_error("PNG has no image data");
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
                image.after.push_back(std::move(chunk));
            } else {
                image.before.push_back(std::move(chunk));
            }
        }
    }

    if (!haveHeader || !sawIdat || !sawEnd) {
        throw std::runtime_error("incomplete PNG file");
    }
    if (image.colorType == 3 && !havePalette) {
        throw std::runtime_error("palette PNG without PLTE");
    }
    if (animated && image.interlace != 0) {
        throw std::runtime_error(
            "interlaced APNG is not supported yet "
            "(de-interlacing would invalidate the animation frames)");
    }
    if (compressed.empty()) {
        throw std::runtime_error("PNG has empty IDAT data");
    }
    if (compressed.size() > maxChunk) {
        throw std::runtime_error("PNG compressed data is too large for this build");
    }

    uint64_t expectedFiltered = 0;
    std::array<PassLayout, 7> passes{};
    if (image.interlace == 1) {
        passes = adam7_layout(image.width, image.height, image.bitDepth,
                              image.channels);
        for (const PassLayout& pass : passes) {
            if (pass.width == 0 || pass.height == 0) {
                continue;
            }
            expectedFiltered += static_cast<uint64_t>(pass.height)
                * (static_cast<uint64_t>(pass.rowBytes) + 1U);
        }
    } else {
        expectedFiltered = static_cast<uint64_t>(image.height)
            * (static_cast<uint64_t>(image.rowBytes) + 1U);
    }
    const size_t filteredSize = static_cast<size_t>(expectedFiltered);

    std::vector<uint8_t> filtered(filteredSize + 1);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
        throw std::runtime_error("cannot initialize zlib");
    }
    zs.next_in = compressed.data();
    zs.avail_in = static_cast<uInt>(compressed.size());
    zs.next_out = filtered.data();
    zs.avail_out = static_cast<uInt>(filtered.size());
    const int result = inflate(&zs, Z_FINISH);
    const size_t produced = zs.total_out;
    inflateEnd(&zs);
    if (result != Z_STREAM_END) {
        if (result == Z_BUF_ERROR && produced >= filteredSize) {
            throw std::runtime_error("PNG image data is larger than IHDR declares");
        }
        throw std::runtime_error("corrupt PNG image data");
    }
    if (produced != filteredSize) {
        throw std::runtime_error("PNG image data size does not match IHDR");
    }
    filtered.resize(filteredSize);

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
            unfilter(filtered.data() + offset, pass.rowBytes, pass.height,
                     bytesPerPixel, passRaw.data());
            scatter_pass(passRaw, pass, image.bitDepth, pixelBytes,
                         image.rowBytes, image.raw);
            offset += (pass.rowBytes + 1U) * pass.height;
        }
        image.deinterlaced = true;
        image.interlace = 0;
    } else {
        image.raw.resize(image.rowBytes * static_cast<size_t>(image.height));
        unfilter(filtered.data(), image.rowBytes, image.height,
                 bytesPerPixel, image.raw.data());
    }
    return image;
}

}  // namespace pibp
