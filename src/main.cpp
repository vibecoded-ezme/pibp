#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

#include "pibp.h"
#include "pibp_version.h"

namespace
{
namespace fs = std::filesystem;

// Named presets.  They are ordinary candidate lists: every member is encoded
// fully and the smallest output wins.
constexpr int FAST_FILTERS[] = {
    PIBP_FILTER_NONE, PIBP_FILTER_LZ77_ENTROPY
};
constexpr int GOOD_FILTERS[] = {
    PIBP_FILTER_NONE, PIBP_FILTER_BIGENT, PIBP_FILTER_BRUTE,
    PIBP_FILTER_LZ77_ENTROPY
};

// At most the fourteen concrete strategies (0-13) may be listed.  Duplicates
// above this bound are a usage error; the encoder deduplicates the accepted
// list.
constexpr size_t MAX_FILTER_CANDIDATES = PIBP_FILTER_LZ77_ENTROPY + 1;

enum class CliChunkMode
{
    Default,
    StripSafe,
    StripAll,
    Strip,
    Keep
};

struct CliEncodeOptions
{
    int level{ 6 };
    size_t threads{ 0 };
    size_t chunkSize{ 128ULL * 1024U };
    size_t cutoff{ 128ULL * 1024U };
    std::vector<int> filters;
    bool interlace{ false };
    bool verbose{ false };
};

struct CliOptions
{
    CliEncodeOptions encode;
    fs::path input;
    fs::path output;
    bool force{ false };
    bool help{ false };
    bool version{ false };
    bool cutoffSet{ false };
    bool palette{ true };
    bool printDiff{ false };
    CliChunkMode chunkMode{ CliChunkMode::Default };
    std::vector<std::array<char, 4>> chunkList;
};

struct ReadSession
{
    pibp_structp pibp{ nullptr };
    pibp_infop info{ nullptr };

    ~ReadSession()
    {
        if (pibp != nullptr) {
            pibp_destroy_read_struct(&pibp);
        }
    }
};

struct WriteSession
{
    pibp_structp pibp{ nullptr };
    pibp_infop info{ nullptr };

    ~WriteSession()
    {
        if (pibp != nullptr) {
            pibp_destroy_write_struct(&pibp);
        }
    }
};

pibp_chunk_mode
to_pibp_chunk_mode(CliChunkMode mode)
{
    switch (mode) {
        case CliChunkMode::StripSafe:
            return PIBP_CHUNK_STRIP_SAFE;
        case CliChunkMode::StripAll:
            return PIBP_CHUNK_STRIP_ALL;
        case CliChunkMode::Strip:
            return PIBP_CHUNK_STRIP;
        case CliChunkMode::Keep:
            return PIBP_CHUNK_KEEP;
        case CliChunkMode::Default:
        default:
            return PIBP_CHUNK_DEFAULT;
    }
}

std::string
format_size(uint64_t bytes)
{
    if ((bytes >= (1ULL << 20)) && (bytes % (1ULL << 20)) == 0) {
        return std::to_string(bytes >> 20) + " MiB";
    }
    if ((bytes >= 1024) && (bytes % 1024) == 0) {
        return std::to_string(bytes >> 10) + " KiB";
    }
    return std::to_string(bytes) + " B";
}

void
run_cli_conversion(const CliOptions& options)
{
    ReadSession read;
    read.pibp = pibp_create_read_struct();
    if (read.pibp == nullptr) {
        throw std::runtime_error("cannot create read context");
    }
    read.info = pibp_create_info_struct(read.pibp);
    if (read.info == nullptr) {
        throw std::runtime_error(pibp_get_error_message(read.pibp));
    }
    const auto check_read = [&](pibp_error error) {
        if (error != PIBP_OK) {
            throw std::runtime_error(pibp_get_error_message(read.pibp));
        }
    };
    check_read(pibp_set_threads(read.pibp, options.encode.threads));
    check_read(pibp_set_chunk_mode(read.pibp,
                                   to_pibp_chunk_mode(options.chunkMode)));
    if (!options.chunkList.empty()) {
        std::vector<std::string> names;
        names.reserve(options.chunkList.size());
        for (const std::array<char, 4>& chunk : options.chunkList) {
            names.emplace_back(chunk.data(), chunk.size());
        }
        std::vector<const char*> pointers;
        pointers.reserve(names.size());
        for (const std::string& name : names) {
            pointers.push_back(name.c_str());
        }
        check_read(pibp_set_chunk_list(read.pibp, pointers.data(),
                                       pointers.size()));
    }
    const std::string inputPath = options.input.u8string();
    check_read(pibp_init_io(read.pibp, inputPath.c_str()));
    check_read(pibp_read_info(read.pibp, read.info));
    check_read(pibp_read_image(read.pibp, read.info));
    if (options.encode.verbose) {
        const size_t chunks = pibp_get_pibp_chunk_count(read.info);
        if (chunks != 0) {
            std::fprintf(stderr,
                         "decode: %zu chunk%s from piBP metadata\n",
                         chunks, chunks == 1 ? "" : "s");
        }
    }
    check_read(pibp_read_end(read.pibp));

    WriteSession write;
    write.pibp = pibp_create_write_struct();
    if (write.pibp == nullptr) {
        throw std::runtime_error("cannot create write context");
    }
    write.info = pibp_create_info_struct(write.pibp);
    if (write.info == nullptr) {
        throw std::runtime_error(pibp_get_error_message(write.pibp));
    }
    const auto check_write = [&](pibp_error error) {
        if (error != PIBP_OK) {
            throw std::runtime_error(pibp_get_error_message(write.pibp));
        }
    };
    check_write(pibp_set_threads(write.pibp, options.encode.threads));
    check_write(pibp_set_block_size(write.pibp, options.encode.chunkSize));
    check_write(pibp_set_cutoff(write.pibp, options.encode.cutoff));
    check_write(pibp_set_compression_level(write.pibp,
                                           options.encode.level));
    if (options.encode.filters.size() == 1) {
        check_write(pibp_set_filter(
            write.pibp,
            static_cast<pibp_filter>(options.encode.filters[0])));
    } else if (!options.encode.filters.empty()) {
        std::vector<pibp_filter> filters;
        filters.reserve(options.encode.filters.size());
        for (int mode : options.encode.filters) {
            filters.push_back(static_cast<pibp_filter>(mode));
        }
        check_write(pibp_set_filter_list(write.pibp, filters.data(),
                                         filters.size()));
    }
    check_write(pibp_set_interlace(write.pibp,
                                   options.encode.interlace ? 1 : 0));
    check_write(pibp_set_palette_reduction(write.pibp,
                                           options.palette ? 1 : 0));
    const std::string outputPath = options.output.u8string();
    check_write(pibp_init_io(write.pibp, outputPath.c_str()));
    check_write(pibp_transfer_image(write.pibp, write.info,
                                    read.pibp, read.info));
    pibp_destroy_read_struct(&read.pibp);
    check_write(pibp_write_info(write.pibp, write.info));
    if (options.encode.verbose && pibp_get_palette_reduced(write.info)) {
        std::fprintf(stderr, "palette: %zu entries, %u-bit indices\n",
                     pibp_get_palette_entries(write.info),
                     static_cast<unsigned>(pibp_get_bit_depth(write.info)));
    }
    check_write(pibp_write_image(write.pibp, write.info));
    check_write(pibp_write_end(write.pibp));
    if (options.encode.verbose) {
        if (pibp_is_deinterlaced(write.info)) {
            std::fprintf(stderr, "interlace: Adam7 input de-interlaced\n");
        }
        if (options.encode.interlace) {
            std::fprintf(stderr, "interlace: writing Adam7 output\n");
        }
        if (pibp_is_animated(write.info)) {
            const uint32_t frames = pibp_get_frame_count(write.info);
            std::fprintf(stderr, "apng: %u animation frame%s re-encoded\n",
                         frames, frames == 1 ? "" : "s");
        }
        std::fprintf(stderr, "filter: %s",
                     pibp_get_filter_name(
                         pibp_get_selected_filter(write.info)));
        const size_t candidates =
            pibp_get_filter_candidate_count(write.info);
        if (candidates > 1) {
            std::fprintf(stderr, " (best of %zu)", candidates);
        }
        std::fputc('\n', stderr);
        const size_t outputBytes = pibp_get_output_bytes(write.info);
        const size_t chunks = pibp_get_output_chunks(write.info);
        const uint32_t width = pibp_get_width(write.info);
        const uint32_t height = pibp_get_height(write.info);
        const size_t rawBytes = pibp_get_rowbytes(write.info) * height;
        std::fprintf(stderr,
                     "%s: %ux%u, %zu chunk%s, %s -> %s (%.3fx)\n",
                     outputPath.c_str(), width, height,
                     chunks, chunks == 1 ? "" : "s",
                     format_size(rawBytes).c_str(),
                     format_size(outputBytes).c_str(),
                     outputBytes == 0 ? 0.0
                         : static_cast<double>(rawBytes) / outputBytes);
    }
}

void
usage(bool verbose)
{
    static constexpr char SHORT_HELP[] = R"HELP(
Usage:
  pibp [options] INPUT.png OUTPUT.png

Options:
  -b N               Target uncompressed chunk size in KiB (default 128,
                     4..131072; alias --block-size)
  -p N               Worker threads for encoding and decoding
                     (0 = all logical CPUs, or 1..64; default 0; alias --threads)
  -l N               Compression level 0..9 (default 6; alias --level)
  -o FILE            Output path (alternative to positional OUTPUT)
  -f, --force        Overwrite an existing output file
  -v, --verbose      Print chunk, decode, and size information
  -h, --help         Show this help
                     Pass --verbose to display expanded information.
  -V, --version      Show the version
  -0..-9             Shorthand for -l 0..9
)HELP";
    static constexpr char VERBOSE_HELP[] = R"HELP(
Usage:
  pibp [options] INPUT.png OUTPUT.png

Options:
  -b N               Target uncompressed chunk size in KiB (default 128,
                     4..131072; alias --block-size)
  -p N               Worker threads for encoding and decoding
                     (0 = all logical CPUs, or 1..64; default 0; alias --threads)
  -l N               Compression level 0..9 (default 6; alias --level)
  -o FILE            Output path (alternative to positional OUTPUT)
  -f, --force        Overwrite an existing output file
  -v, --verbose      Print chunk, decode, and size information
  -h, --help         Show this help
                     Pass --verbose to display expanded information.
  -V, --version      Show the version
  -0..-9             Shorthand for -l 0..9
      --cutoff N     Single-shot threshold in KiB (0..131072; default:
                     same as -b; 0 always uses the independent-chunk path)
      --filter LIST  Row filters, comma separated:
                     0 none, 1 sub, 2 up, 3 average, 4 paeth
                     oxipng heuristics are also accepted:
                     5 minsum (alias adaptive), 6 entropy, 7 bigrams,
                     8 bigent, 9 brute
                     pibp extras:
                     10 runlength, 11 conditionalentropy,
                     12 lz77, 13 lz77entropy
                     Names and ranges such as 0-13 are accepted;
                     all = 0-13, fast = 0,13, good = 0,8,9,13
                     auto searches 0-5, default; it must be used alone.
                     With --interlace it selects one per Adam7 pass.
                     Several filters are all encoded and the smallest
                     output wins
      --interlace    Write an Adam7-interlaced PNG
      --strip LIST   Strip chunks listed in a comma-separated list
      --keep LIST    Keep only chunks listed in a comma-separated list
      --strip-safe   Strip all unneeded chunks except the standard
                     color chunks cHRM,gAMA,iCCP,sBIT,sRGB,cICP
      --strip-all    Strip all unneeded chunks
      --no-palette   Keep 8-bit truecolor images as truecolor instead of
                     converting images with 256 or fewer colors to an
                     indexed palette
      --print-diff   Print signed output size change from input,
                     e.g. -0.1%, +5.0%

INPUT may be a PNG or APNG.  Adam7 interlaced images and APNG frames
are de-interlaced.  Pixel data is re-filtered and recompressed.
By default safe-to-copy ancillary chunks and the standard color chunks
cHRM, gAMA, iCCP, sBIT, sRGB, and cICP are preserved; other unsafe-to-
copy chunks are dropped unless explicitly kept with --keep.  PLTE,
tRNS, APNG chunks, and piBP layout are handled internally and always
preserved.  Images with more than one chunk carry a private piBP chunk
describing the chunk layout.  Input that already carries piBP is
decoded chunk by chunk using the same worker count as the encoder.
)HELP";
    std::printf("pibp %s - Parallel Independent Blocks for PNG\n%s",
                PIBP_VERSION, verbose ? VERBOSE_HELP : SHORT_HELP);
}

bool
all_digits(const std::string& text)
{
    if (text.empty()) {
        return false;
    }
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool
parse_u64(const char* text, uint64_t& value)
{
    if (text == nullptr || !all_digits(text)) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return false;
    }
    value = static_cast<uint64_t>(parsed);
    return true;
}

bool
parse_filter_name(const std::string& text, int& filter)
{
    if (text == "none") {
        filter = PIBP_FILTER_NONE;
    } else if (text == "sub") {
        filter = PIBP_FILTER_SUB;
    } else if (text == "up") {
        filter = PIBP_FILTER_UP;
    } else if (text == "average") {
        filter = PIBP_FILTER_AVERAGE;
    } else if (text == "paeth") {
        filter = PIBP_FILTER_PAETH;
    } else if (text == "adaptive" || text == "minsum") {
        filter = PIBP_FILTER_MIN_SUM;
    } else if (text == "entropy") {
        filter = PIBP_FILTER_ENTROPY;
    } else if (text == "bigrams") {
        filter = PIBP_FILTER_BIGRAMS;
    } else if (text == "bigent") {
        filter = PIBP_FILTER_BIGENT;
    } else if (text == "brute") {
        filter = PIBP_FILTER_BRUTE;
    } else if (text == "runlength") {
        filter = PIBP_FILTER_RUN_LENGTH;
    } else if (text == "conditionalentropy") {
        filter = PIBP_FILTER_CONDITIONAL_ENTROPY;
    } else if (text == "lz77" || text == "lz77matchpotential") {
        filter = PIBP_FILTER_LZ77;
    } else if (text == "lz77entropy") {
        filter = PIBP_FILTER_LZ77_ENTROPY;
    } else if (text == "auto") {
        filter = PIBP_FILTER_AUTO;
    } else {
        return false;
    }
    return true;
}

std::string
trim(const std::string& text)
{
    const size_t first = text.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return {};
    }
    const size_t last = text.find_last_not_of(" \t");
    return text.substr(first, last - first + 1);
}

bool
parse_chunk_name(const std::string& text, std::array<char, 4>& name)
{
    if (text.size() != 4) {
        return false;
    }
    for (char c : text) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            return false;
        }
    }
    if (text[2] < 'A' || text[2] > 'Z') {
        return false;
    }
    name = { text[0], text[1], text[2], text[3] };
    return true;
}

bool
is_managed_chunk(const std::array<char, 4>& name)
{
    if (name[0] >= 'A' && name[0] <= 'Z') {
        return true;
    }
    static constexpr std::array<std::array<char, 4>, 5> MANAGED{ {
        { 't', 'R', 'N', 'S' },
        { 'a', 'c', 'T', 'L' },
        { 'f', 'c', 'T', 'L' },
        { 'f', 'd', 'A', 'T' },
        { 'p', 'i', 'B', 'P' },
    } };
    for (const std::array<char, 4>& candidate : MANAGED) {
        if (candidate == name) {
            return true;
        }
    }
    return false;
}

bool
parse_chunk_list(const std::string& text,
                 std::vector<std::array<char, 4>>& chunks,
                 const char* option)
{
    const size_t before = chunks.size();
    const size_t textSize = text.size();
    size_t start = 0;
    while (start <= textSize) {
        const size_t comma = text.find(',', start);
        const size_t end = comma == std::string::npos ? textSize : comma;
        const std::string token = trim(text.substr(start, end - start));
        if (token.empty()) {
            std::fprintf(stderr, "pibp: empty chunk name in %s\n", option);
            return false;
        }
        std::array<char, 4> name{};
        if (!parse_chunk_name(token, name)) {
            std::fprintf(stderr, "pibp: invalid chunk name '%s'\n",
                         token.c_str());
            return false;
        }
        if (is_managed_chunk(name)) {
            std::fprintf(stderr,
                         "pibp: chunk '%s' is managed internally\n",
                         token.c_str());
            return false;
        }
        chunks.push_back(name);
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return chunks.size() != before;
}

// Parse oxipng-compatible filter lists such as "0,1,6-9" or
// "none,sub,entropy".  "all" expands to 0-13; "fast" and "good" expand to the
// named presets above.  Strategies are appended in the order given.
bool
parse_filter_list(const std::string& text, std::vector<int>& filters)
{
    const size_t before = filters.size();
    const size_t textSize = text.size();
    size_t start = 0;
    while (start <= textSize) {
        const size_t comma = text.find(',', start);
        const size_t end = comma == std::string::npos ? textSize : comma;
        const std::string token = trim(text.substr(start, end - start));
        if (token.empty()) {
            return false;
        }
        if (token == "all") {
            for (int value = PIBP_FILTER_NONE;
                 value <= PIBP_FILTER_LZ77_ENTROPY; ++value) {
                filters.push_back(value);
            }
        } else if (token == "fast") {
            for (int value : FAST_FILTERS) {
                filters.push_back(value);
            }
        } else if (token == "good") {
            for (int value : GOOD_FILTERS) {
                filters.push_back(value);
            }
        } else {
            const size_t dash = token.find('-');
            if (dash != std::string::npos) {
                if (token.find('-', dash + 1) != std::string::npos) {
                    return false;
                }
                const std::string lowText = trim(token.substr(0, dash));
                const std::string highText = trim(token.substr(dash + 1));
                uint64_t low = 0;
                uint64_t high = 0;
                if (!parse_u64(lowText.c_str(), low)
                    || !parse_u64(highText.c_str(), high)
                    || low > high || high > PIBP_FILTER_LZ77_ENTROPY) {
                    return false;
                }
                for (uint64_t value = low; value <= high; ++value) {
                    filters.push_back(static_cast<int>(value));
                }
            } else {
                uint64_t value = 0;
                int filter = 0;
                if (parse_u64(token.c_str(), value)) {
                    if (value > PIBP_FILTER_LZ77_ENTROPY) {
                        return false;
                    }
                    filters.push_back(static_cast<int>(value));
                } else if (parse_filter_name(token, filter)) {
                    filters.push_back(filter);
                } else {
                    return false;
                }
            }
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return filters.size() != before;
}

bool
parse_options(int argc, char** argv, CliOptions& options)
{
    bool endOfOptions = false;
    std::vector<std::string> positional;
    auto set_chunk_mode = [&](CliChunkMode mode) {
        if (options.chunkMode != CliChunkMode::Default) {
            std::fprintf(stderr,
                         "pibp: conflicting chunk selection options\n");
            return false;
        }
        options.chunkMode = mode;
        return true;
    };
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        if (!endOfOptions && arg == "--") {
            endOfOptions = true;
            continue;
        }
        if (!endOfOptions && (arg == "-h" || arg == "--help")) {
            options.help = true;
            continue;
        }
        if (!endOfOptions && (arg == "-V" || arg == "--version")) {
            options.version = true;
            continue;
        }
        if (!endOfOptions && arg.size() == 2 && arg[0] == '-'
            && arg[1] >= '0' && arg[1] <= '9') {
            options.encode.level = arg[1] - '0';
            continue;
        }
        if (!endOfOptions && (arg == "-b" || arg == "--block-size")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: -b needs a value\n");
                return false;
            }
            uint64_t value = 0;
            if (!parse_u64(argv[index], value) || value < 4
                || value > (128ULL << 10)) {
                std::fprintf(stderr, "pibp: -b must be 4..131072 KiB\n");
                return false;
            }
            options.encode.chunkSize = static_cast<size_t>(value) * 1024U;
            continue;
        }
        if (!endOfOptions && arg == "--cutoff") {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: --cutoff needs a value\n");
                return false;
            }
            uint64_t value = 0;
            if (!parse_u64(argv[index], value) || value > (128ULL << 10)) {
                std::fprintf(stderr, "pibp: --cutoff must be 0..131072 KiB\n");
                return false;
            }
            options.encode.cutoff = static_cast<size_t>(value) * 1024U;
            options.cutoffSet = true;
            continue;
        }
        if (!endOfOptions && (arg == "-p" || arg == "--threads")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: -p needs a value\n");
                return false;
            }
            uint64_t value = 0;
            if (!parse_u64(argv[index], value) || value > PIBP_MAX_THREADS) {
                std::fprintf(stderr, "pibp: -p must be 0..%u\n",
                             (unsigned)PIBP_MAX_THREADS);
                return false;
            }
            options.encode.threads = static_cast<size_t>(value);
            continue;
        }
        if (!endOfOptions && (arg == "-l" || arg == "--level")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: -l needs a value\n");
                return false;
            }
            uint64_t value = 0;
            if (!parse_u64(argv[index], value) || value > 9) {
                std::fprintf(stderr, "pibp: -l must be 0..9\n");
                return false;
            }
            options.encode.level = static_cast<int>(value);
            continue;
        }
        if (!endOfOptions && arg == "--filter") {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: --filter needs a value\n");
                return false;
            }
            if (!parse_filter_list(argv[index], options.encode.filters)) {
                std::fprintf(stderr, "pibp: invalid --filter value '%s'\n", argv[index]);
                return false;
            }
            if (options.encode.filters.size() > MAX_FILTER_CANDIDATES) {
                std::fprintf(stderr,
                             "pibp: too many --filter candidates (max %zu)\n",
                             MAX_FILTER_CANDIDATES);
                return false;
            }
            if (options.encode.filters.size() > 1
                && std::find(options.encode.filters.begin(),
                             options.encode.filters.end(),
                             static_cast<int>(PIBP_FILTER_AUTO))
                       != options.encode.filters.end()) {
                std::fprintf(stderr,
                             "pibp: auto filter must be selected alone\n");
                return false;
            }
            continue;
        }
        if (!endOfOptions && arg == "-o") {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: -o needs a path\n");
                return false;
            }
            options.output = fs::u8path(argv[index]);
            continue;
        }
        if (!endOfOptions && (arg == "-f" || arg == "--force")) {
            options.force = true;
            continue;
        }
        if (!endOfOptions && (arg == "-v" || arg == "--verbose")) {
            options.encode.verbose = true;
            continue;
        }
        if (!endOfOptions && arg == "--interlace") {
            options.encode.interlace = true;
            continue;
        }
        if (!endOfOptions && arg == "--strip-safe") {
            if (!set_chunk_mode(CliChunkMode::StripSafe)) {
                return false;
            }
            continue;
        }
        if (!endOfOptions && arg == "--strip-all") {
            if (!set_chunk_mode(CliChunkMode::StripAll)) {
                return false;
            }
            continue;
        }
        if (!endOfOptions && (arg == "--strip" || arg == "--keep")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: %s needs a list\n", arg.c_str());
                return false;
            }
            if (options.chunkMode != CliChunkMode::Default) {
                std::fprintf(stderr,
                             "pibp: conflicting chunk selection options\n");
                return false;
            }
            options.chunkList.clear();
            if (!parse_chunk_list(argv[index], options.chunkList,
                                  arg.c_str())) {
                return false;
            }
            options.chunkMode = arg == "--strip"
                ? CliChunkMode::Strip
                : CliChunkMode::Keep;
            continue;
        }
        if (!endOfOptions && arg == "--no-palette") {
            options.palette = false;
            continue;
        }
        if (!endOfOptions && arg == "--print-diff") {
            options.printDiff = true;
            continue;
        }
        if (!endOfOptions && !arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "pibp: unknown option '%s'\n", arg.c_str());
            return false;
        }
        positional.push_back(arg);
    }

    if (options.help || options.version) {
        return true;
    }
    if (positional.empty()) {
        std::fprintf(stderr, "pibp: missing input file\n");
        return false;
    }
    options.input = fs::u8path(positional[0]);
    if (positional.size() == 2) {
        if (!options.output.empty()) {
            std::fprintf(stderr, "pibp: output given twice\n");
            return false;
        }
        options.output = fs::u8path(positional[1]);
    } else if (positional.size() > 2) {
        std::fprintf(stderr, "pibp: too many positional arguments\n");
        return false;
    }
    if (options.output.empty()) {
        std::fprintf(stderr, "pibp: missing output file\n");
        return false;
    }
    return true;
}

}  // namespace

#ifdef _WIN32
std::string
wide_to_utf8(const wchar_t* text)
{
    const int length = static_cast<int>(std::wcslen(text));
    if (length == 0) {
        return std::string();
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        throw std::runtime_error("cannot decode command line");
    }
    std::string result(static_cast<size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text, length, &result[0], needed,
                            nullptr, nullptr) != needed) {
        throw std::runtime_error("cannot decode command line");
    }
    return result;
}
#endif

int
run_main(int argc, char** argv)
{
    CliOptions options;
    if (!parse_options(argc, argv, options)) {
        std::fprintf(stderr, "Try 'pibp --help' for usage.\n");
        return 2;
    }
    if (options.help) {
        usage(options.encode.verbose);
        return 0;
    }
    if (options.version) {
        std::printf("pibp %s\n", PIBP_VERSION);
        return 0;
    }
    // The default single-shot threshold tracks -b.  An explicit --cutoff
    // overrides it.
    if (!options.cutoffSet) {
        options.encode.cutoff = options.encode.chunkSize;
    }

    try {
        std::error_code error;
        const fs::file_status outputStatus =
            fs::symlink_status(options.output, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            throw std::runtime_error("cannot inspect output path: "
                                     + error.message());
        }
        error.clear();
        const bool outputExists =
            outputStatus.type() != fs::file_type::not_found;
        if (fs::is_symlink(outputStatus)) {
            throw std::runtime_error("refusing to write to a symlink: "
                                     + options.output.u8string());
        }
        if (outputExists) {
            if (!options.force) {
                throw std::runtime_error("output exists (use -f to overwrite): "
                                         + options.output.u8string());
            }
            if (!fs::is_regular_file(outputStatus)) {
                throw std::runtime_error("refusing to replace a non-regular file: "
                                         + options.output.u8string());
            }
            std::error_code equivalentError;
            if (fs::equivalent(options.input, options.output,
                                     equivalentError)
                && !equivalentError) {
                throw std::runtime_error("input and output are the same file");
            }
        }
        run_cli_conversion(options);
        if (options.printDiff) {
            std::error_code inputSizeError;
            const auto inputBytes =
                fs::file_size(options.input, inputSizeError);
            if (inputSizeError) {
                throw std::runtime_error("cannot inspect input size: "
                                         + inputSizeError.message());
            }
            std::error_code outputSizeError;
            const auto outputBytes =
                fs::file_size(options.output, outputSizeError);
            if (outputSizeError) {
                throw std::runtime_error("cannot inspect output size: "
                                         + outputSizeError.message());
            }
            if (outputBytes == inputBytes) {
                std::puts("0.0%");
            } else {
                const double difference = inputBytes == 0
                    ? 0.0
                    : (static_cast<double>(outputBytes)
                       - static_cast<double>(inputBytes))
                        / static_cast<double>(inputBytes) * 100.0;
                char formatted[64];
                std::snprintf(formatted, sizeof(formatted), "%+.1f%%",
                              difference);
                std::puts(formatted);
            }
        }
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "pibp: %s\n", exception.what());
        return 1;
    }
    return 0;
}

#ifdef _WIN32
int
wmain(int argc, wchar_t** argv)
{
    std::vector<std::string> storage;
    std::vector<char*> converted;
    try {
        storage.reserve(static_cast<size_t>(argc));
        converted.reserve(static_cast<size_t>(argc));
        for (int i = 0; i < argc; ++i) {
            storage.push_back(wide_to_utf8(argv[i]));
        }
        for (std::string& arg : storage) {
            converted.push_back(&arg[0]);
        }
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "pibp: %s\n", exception.what());
        return 2;
    }
    return run_main(argc, converted.data());
}
#else
int
main(int argc, char** argv)
{
    return run_main(argc, argv);
}
#endif
