#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "allocator.hpp"

namespace pibp
{
namespace fs = std::filesystem;

// Public API paths are UTF-8 byte strings.  Use the explicit UTF-8 path
// conversion so Windows builds handle non-ASCII names instead of applying
// the ANSI code page.
inline fs::path
path_from_utf8(const char* text)
{
    return fs::u8path(text);
}

inline fs::path
path_from_utf8(const std::string& text)
{
    return fs::u8path(text);
}

inline fs::path
path_from_utf8(const String& text)
{
    return fs::u8path(text.begin(), text.end());
}

// Byte buffer for decoded rasters and inflate targets.  Unlike std::vector,
// resizing does not zero-initialise new storage; every caller must fill the
// requested bytes before reading them.  This avoids a full-raster memset (and
// its page faults) on decode paths that overwrite every byte immediately.
class RawBuffer
{
public:
    RawBuffer() noexcept = default;
    ~RawBuffer()
    {
        pibp::free_bytes(data_);
    }
    RawBuffer(RawBuffer&& other) noexcept
        : data_(other.data_), size_(other.size_), capacity_(other.capacity_)
    {
        other.data_ = nullptr;
        other.size_ = 0;
        other.capacity_ = 0;
    }
    RawBuffer& operator=(RawBuffer&& other) noexcept
    {
        if (this != &other) {
            pibp::free_bytes(data_);
            data_ = other.data_;
            size_ = other.size_;
            capacity_ = other.capacity_;
            other.data_ = nullptr;
            other.size_ = 0;
            other.capacity_ = 0;
        }
        return *this;
    }

    uint8_t* data() noexcept { return data_; }
    const uint8_t* data() const noexcept { return data_; }
    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return capacity_; }
    bool empty() const noexcept { return size_ == 0; }
    const uint8_t& operator[](size_t index) const noexcept
    {
        return data_[index];
    }

    // Leaves newly added bytes uninitialised.
    void resize(size_t size)
    {
        if (size > capacity_) {
            reallocate(size);
        }
        size_ = size;
    }
    void reserve(size_t capacity)
    {
        if (capacity > capacity_) {
            reallocate(capacity);
        }
    }
    void assign(size_t size, uint8_t value)
    {
        resize(size);
        if (size_ != 0) {
            std::memset(data_, value, size_);
        }
    }
    void clear() noexcept { size_ = 0; }
    // Fault pages in on the calling thread without writing the whole buffer.
    // Use before handing a large buffer to multiple worker threads; concurrent
    // first-touch faults contend in the kernel.
    void prefault()
    {
        for (size_t offset = 0; offset < size_; offset += 4096U) {
            data_[offset] = 0;
        }
    }
    void shrink_to_fit()
    {
        if (size_ == capacity_) {
            return;
        }
        if (size_ == 0) {
            pibp::free_bytes(data_);
            data_ = nullptr;
            capacity_ = 0;
            return;
        }
        uint8_t* fresh = static_cast<uint8_t*>(
            pibp::alloc_bytes(size_, alignof(uint8_t)));
        std::memcpy(fresh, data_, size_);
        pibp::free_bytes(data_);
        data_ = fresh;
        capacity_ = size_;
    }

private:
    void reallocate(size_t capacity)
    {
        uint8_t* fresh = static_cast<uint8_t*>(
            pibp::realloc_bytes(data_, capacity, alignof(uint8_t)));
        data_ = fresh;
        capacity_ = capacity;
        if (size_ > capacity_) {
            size_ = capacity_;
        }
    }

    uint8_t* data_{ nullptr };
    size_t size_{ 0 };
    size_t capacity_{ 0 };
};

static_assert(sizeof(std::size_t) >= 8, "pibp requires a 64-bit size_t");

constexpr size_t MAX_THREADS = 64;

// Hard limits for untrusted input.  They bound the memory used by the
// decoder, encoder, and filter search.
constexpr uint32_t MAX_IMAGE_DIMENSION = 1000000U;
// PNG specifies that a chunk data field must not exceed 2^31 - 1 bytes.
constexpr uint32_t MAX_PNG_CHUNK_BYTES = 0x7FFFFFFFU;
constexpr uint64_t MAX_RAW_BYTES = 512ULL * 1024 * 1024;
constexpr uint64_t MAX_FILTERED_BYTES = MAX_RAW_BYTES + 1024ULL * 1024;
// Buffered generic-PNG decode is used only when the complete compressed
// stream, filtered raster and raw raster fit in this budget; this keeps peak
// RSS below roughly 100 MiB while using libdeflate for small images.
constexpr uint64_t MAX_BUFFERED_DECODE_BYTES = 96ULL * 1024 * 1024;
constexpr uint64_t MAX_COMPRESSED_BYTES =
    MAX_RAW_BYTES + 4ULL * 1024 * 1024;
constexpr uint64_t MAX_APNG_FRAME_BYTES = 256ULL * 1024 * 1024;
// Total compressed bytes accepted across all APNG frames.  This is separate
// from the per-frame compressed-data limit and from the raw-pixel budget.
constexpr uint64_t MAX_APNG_COMPRESSED_BYTES = 512ULL * 1024 * 1024;
constexpr uint64_t MAX_INPUT_BYTES = 1024ULL * 1024 * 1024;
constexpr uint64_t MAX_ANCILLARY_BYTES = 128ULL * 1024 * 1024;
constexpr uint64_t MAX_ANCILLARY_CHUNK = 16ULL * 1024 * 1024;
constexpr size_t MAX_PNG_CHUNKS = 100000;
constexpr size_t MAX_PIBP_ENTRIES = 100000;
constexpr uint32_t MAX_ANIMATION_FRAMES = 50000;
constexpr size_t MAX_BLOCK_BYTES = 128ULL * 1024U * 1024U;
// The encoder merges a trailing row group smaller than this into its
// predecessor, so a decoder must accept a group this much larger than the
// requested chunk size.
constexpr size_t GROUP_MERGE_SLACK = 4096;

// Number of samples per pixel for a PNG color type, or 0 when unsupported.
inline uint8_t
png_channels(uint8_t colorType)
{
    switch (colorType) {
        case 0: return 1;  // grayscale
        case 2: return 3;  // RGB
        case 3: return 1;  // palette index
        case 4: return 2;  // grayscale + alpha
        case 6: return 4;  // RGBA
        default: return 0;
    }
}

inline bool
png_valid_depth(uint8_t colorType, uint8_t bitDepth)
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

// Validate a grayscale or truecolor tRNS chunk payload.  The sample value(s)
// are stored as 16-bit big-endian integers and must fit the image bit depth.
inline bool
png_valid_trns(uint8_t colorType, uint8_t bitDepth,
               const uint8_t* data, size_t size)
{
    if (data == nullptr) {
        return false;
    }
    if (colorType == 0) {
        if (size != 2) {
            return false;
        }
        const uint32_t value =
            (static_cast<uint32_t>(data[0]) << 8U) | data[1];
        const uint32_t maximum =
            bitDepth >= 16 ? 0xFFFFU : ((1U << bitDepth) - 1U);
        return value <= maximum;
    }
    if (colorType == 2) {
        if (size != 6) {
            return false;
        }
        const uint32_t maximum = bitDepth >= 16 ? 0xFFFFU : 0xFFU;
        for (size_t i = 0; i < 6; i += 2) {
            const uint32_t value =
                (static_cast<uint32_t>(data[i]) << 8U) | data[i + 1];
            if (value > maximum) {
                return false;
            }
        }
        return true;
    }
    return false;
}

// Geometry of one Adam7 pass.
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

inline std::array<PassLayout, 7>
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

// Resolve a -p style thread count.  0 selects all logical CPUs.
size_t thread_count(size_t requested);

inline uint32_t
load_be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24U)
        | (static_cast<uint32_t>(p[1]) << 16U)
        | (static_cast<uint32_t>(p[2]) << 8U)
        | static_cast<uint32_t>(p[3]);
}

inline void
store_be32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24U);
    p[1] = static_cast<uint8_t>(v >> 16U);
    p[2] = static_cast<uint8_t>(v >> 8U);
    p[3] = static_cast<uint8_t>(v);
}

inline uint64_t
load_be64(const uint8_t* p)
{
    return (static_cast<uint64_t>(load_be32(p)) << 32U)
        | static_cast<uint64_t>(load_be32(p + 4));
}

inline void
store_be64(uint8_t* p, uint64_t v)
{
    store_be32(p, static_cast<uint32_t>(v >> 32U));
    store_be32(p + 4, static_cast<uint32_t>(v));
}

// PNG uses the standard CRC-32 polynomial.
uint32_t crc32_bytes(uint32_t crc, const void* data, size_t size);

// Run the compression backends' one-time CPU/function dispatch on the calling
// thread before worker threads start.  Their dispatch globals are not safe for
// concurrent first use.
void initialize_backends();

void write_all(FILE* file, const void* data, size_t size);

}  // namespace pibp
