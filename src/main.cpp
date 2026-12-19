#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "common.hpp"
#include "png.hpp"
#include "pibp_version.h"

namespace
{
// Named presets.  They are ordinary candidate lists: every member is encoded
// fully and the smallest output wins.
constexpr int FAST_FILTERS[] = {
    pibp::FILTER_NONE, pibp::FILTER_LZ77_ENTROPY
};
constexpr int GOOD_FILTERS[] = {
    pibp::FILTER_NONE, pibp::FILTER_BIGENT, pibp::FILTER_BRUTE,
    pibp::FILTER_LZ77_ENTROPY
};

// At most the fourteen concrete strategies (0-13) may be listed.  Duplicates
// above this bound are a usage error; the encoder deduplicates the accepted
// list.
constexpr size_t MAX_FILTER_CANDIDATES = pibp::FILTER_LZ77_ENTROPY + 1;

struct CliOptions
{
    pibp::EncodeOptions encode;
    pibp::fs::path input;
    pibp::fs::path output;
    bool force{ false };
    bool help{ false };
    bool version{ false };
    bool cutoffSet{ false };
    bool palette{ true };
    bool printDiff{ false };
    pibp::ChunkMode chunkMode{ pibp::ChunkMode::Default };
    std::vector<std::array<char, 4>> chunkList;
};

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
                     (0 = all logical CPUs, max 64, default; alias --threads)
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
                     (0 = all logical CPUs, max 64, default; alias --threads)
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
                     auto searches 0-5, default.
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
        filter = pibp::FILTER_NONE;
    } else if (text == "sub") {
        filter = pibp::FILTER_SUB;
    } else if (text == "up") {
        filter = pibp::FILTER_UP;
    } else if (text == "average") {
        filter = pibp::FILTER_AVERAGE;
    } else if (text == "paeth") {
        filter = pibp::FILTER_PAETH;
    } else if (text == "adaptive" || text == "minsum") {
        filter = pibp::FILTER_MIN_SUM;
    } else if (text == "entropy") {
        filter = pibp::FILTER_ENTROPY;
    } else if (text == "bigrams") {
        filter = pibp::FILTER_BIGRAMS;
    } else if (text == "bigent") {
        filter = pibp::FILTER_BIGENT;
    } else if (text == "brute") {
        filter = pibp::FILTER_BRUTE;
    } else if (text == "runlength") {
        filter = pibp::FILTER_RUN_LENGTH;
    } else if (text == "conditionalentropy") {
        filter = pibp::FILTER_CONDITIONAL_ENTROPY;
    } else if (text == "lz77" || text == "lz77matchpotential") {
        filter = pibp::FILTER_LZ77;
    } else if (text == "lz77entropy") {
        filter = pibp::FILTER_LZ77_ENTROPY;
    } else if (text == "auto") {
        filter = pibp::FILTER_AUTO;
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
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = text.find(',', start);
        const size_t end = comma == std::string::npos ? text.size() : comma;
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
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = text.find(',', start);
        const size_t end = comma == std::string::npos ? text.size() : comma;
        const std::string token = trim(text.substr(start, end - start));
        if (token.empty()) {
            return false;
        }
        if (token == "all") {
            for (int value = pibp::FILTER_NONE;
                 value <= pibp::FILTER_LZ77_ENTROPY; ++value) {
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
                    || low > high || high > pibp::FILTER_LZ77_ENTROPY) {
                    return false;
                }
                for (uint64_t value = low; value <= high; ++value) {
                    filters.push_back(static_cast<int>(value));
                }
            } else {
                uint64_t value = 0;
                int filter = 0;
                if (all_digits(token)) {
                    if (!parse_u64(token.c_str(), value)
                        || value > pibp::FILTER_LZ77_ENTROPY) {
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
    auto set_chunk_mode = [&](pibp::ChunkMode mode) {
        if (options.chunkMode != pibp::ChunkMode::Default) {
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
            if (!parse_u64(argv[index], value)) {
                std::fprintf(stderr, "pibp: -p needs a non-negative integer\n");
                return false;
            }
            options.encode.threads = static_cast<size_t>(
                std::min<uint64_t>(value, pibp::MAX_THREADS));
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
            continue;
        }
        if (!endOfOptions && arg == "-o") {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: -o needs a path\n");
                return false;
            }
            options.output = argv[index];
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
            if (!set_chunk_mode(pibp::ChunkMode::StripSafe)) {
                return false;
            }
            continue;
        }
        if (!endOfOptions && arg == "--strip-all") {
            if (!set_chunk_mode(pibp::ChunkMode::StripAll)) {
                return false;
            }
            continue;
        }
        if (!endOfOptions && (arg == "--strip" || arg == "--keep")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pibp: %s needs a list\n", arg.c_str());
                return false;
            }
            if (options.chunkMode != pibp::ChunkMode::Default) {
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
                ? pibp::ChunkMode::Strip
                : pibp::ChunkMode::Keep;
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
    options.input = positional[0];
    if (positional.size() == 2) {
        if (!options.output.empty()) {
            std::fprintf(stderr, "pibp: output given twice\n");
            return false;
        }
        options.output = positional[1];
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

int
main(int argc, char** argv)
{
    CliOptions options;
    options.encode.cutoff = options.encode.chunkSize;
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
        const pibp::fs::file_status outputStatus =
            pibp::fs::symlink_status(options.output, error);
        if (error && error != std::errc::no_such_file_or_directory) {
            throw std::runtime_error("cannot inspect output path: "
                                     + error.message());
        }
        error.clear();
        const bool outputExists =
            outputStatus.type() != pibp::fs::file_type::not_found;
        if (pibp::fs::is_symlink(outputStatus)) {
            throw std::runtime_error("refusing to write to a symlink: "
                                     + options.output.string());
        }
        if (outputExists) {
            if (!options.force) {
                throw std::runtime_error("output exists (use -f to overwrite): "
                                         + options.output.string());
            }
            if (!pibp::fs::is_regular_file(outputStatus)) {
                throw std::runtime_error("refusing to replace a non-regular file: "
                                         + options.output.string());
            }
            std::error_code equivalentError;
            if (pibp::fs::equivalent(options.input, options.output,
                                     equivalentError)
                && !equivalentError) {
                throw std::runtime_error("input and output are the same file");
            }
        }
        const pibp::ReadOptions readOptions{
            options.encode.threads, options.encode.verbose,
            options.chunkMode, options.chunkList };
        pibp::Image image = pibp::read_png(options.input, readOptions);
        if (options.palette && pibp::reduce_to_palette(image)
            && options.encode.verbose) {
            size_t entries = 0;
            for (const pibp::Chunk& chunk : image.before) {
                if (std::memcmp(chunk.type.data(), "PLTE", 4) == 0) {
                    entries = chunk.data.size() / 3U;
                    break;
                }
            }
            std::fprintf(stderr, "palette: %zu entries, %u-bit indices\n",
                         entries, static_cast<unsigned>(image.bitDepth));
        }
        pibp::write_png(options.output, image, options.encode);
        if (options.printDiff) {
            std::error_code inputSizeError;
            const auto inputBytes =
                pibp::fs::file_size(options.input, inputSizeError);
            if (inputSizeError) {
                throw std::runtime_error("cannot inspect input size: "
                                         + inputSizeError.message());
            }
            std::error_code outputSizeError;
            const auto outputBytes =
                pibp::fs::file_size(options.output, outputSizeError);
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
