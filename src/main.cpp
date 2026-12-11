#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "common.hpp"
#include "png.hpp"
#include "pibp_version.h"

namespace
{
struct CliOptions
{
    pibp::EncodeOptions encode;
    pibp::fs::path input;
    pibp::fs::path output;
    bool force{ false };
    bool help{ false };
    bool version{ false };
    bool cutoffSet{ false };
};

void
usage()
{
    std::fputs(
        "pibp " PIBP_VERSION " - parallel independent blocks for PNG\n"
        "\n"
        "Usage:\n"
        "  pibp [options] INPUT.png OUTPUT.png\n"
        "\n"
        "Options:\n"
        "  -b N           Target uncompressed chunk size in KiB (default 128)\n"
        "  -p N           Worker threads for encoding and decoding\n"
        "                 (0 = all logical CPUs, default)\n"
        "  -l N           Compression level 0..9 (default 6)\n"
        "      --cutoff N Single-shot threshold in KiB (default: same as -b)\n"
        "      --filter F Row filter: none, sub, up, average, paeth,\n"
        "                 adaptive, entropy, bigrams, bigent, brute, or auto\n"
        "  -o FILE        Output path (alternative to positional OUTPUT)\n"
        "  -f             Overwrite an existing output file\n"
        "  -v             Print chunk, decode, and size information\n"
        "  -h, --help     Show this help\n"
        "  -V, --version  Show the version\n"
        "\n"
        "INPUT may be a PNG or APNG.  Adam7 interlaced images are de-interlaced;\n"
        "interlaced APNG is not supported.  The pixel data is re-filtered and\n"
        "recompressed; ancillary chunks and APNG frames are preserved.  Images\n"
        "with more than one chunk carry a private piBP chunk describing the\n"
        "chunk layout.  Input that already carries piBP is decoded chunk by\n"
        "chunk using the same worker count as the encoder.\n",
        stdout);
}

bool
parse_u64(const char* text, uint64_t& value)
{
    if (text == nullptr || *text == '\0' || *text == '-') {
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
parse_filter(const char* text, int& filter)
{
    if (std::strcmp(text, "adaptive") == 0) {
        filter = 5;
        return true;
    }
    if (std::strcmp(text, "auto") == 0) {
        filter = 6;
        return true;
    }
    if (std::strcmp(text, "none") == 0) {
        filter = 0;
        return true;
    }
    if (std::strcmp(text, "sub") == 0) {
        filter = 1;
        return true;
    }
    if (std::strcmp(text, "up") == 0) {
        filter = 2;
        return true;
    }
    if (std::strcmp(text, "average") == 0) {
        filter = 3;
        return true;
    }
    if (std::strcmp(text, "paeth") == 0) {
        filter = 4;
        return true;
    }
    if (std::strcmp(text, "entropy") == 0) {
        filter = 7;
        return true;
    }
    if (std::strcmp(text, "bigrams") == 0) {
        filter = 8;
        return true;
    }
    if (std::strcmp(text, "bigent") == 0) {
        filter = 9;
        return true;
    }
    if (std::strcmp(text, "brute") == 0) {
        filter = 10;
        return true;
    }
    uint64_t value = 0;
    if (!parse_u64(text, value) || value > 10) {
        return false;
    }
    filter = static_cast<int>(value);
    return true;
}

bool
parse_options(int argc, char** argv, CliOptions& options)
{
    bool endOfOptions = false;
    std::vector<std::string> positional;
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
            if (!parse_u64(argv[index], value) || value == 0
                || value > (128ULL << 10)) {
                std::fprintf(stderr, "pibp: -b must be 1..131072 KiB\n");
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
            options.encode.threads = static_cast<size_t>(std::min<uint64_t>(value, 64));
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
            if (!parse_filter(argv[index], options.encode.filter)) {
                std::fprintf(stderr, "pibp: invalid --filter value '%s'\n", argv[index]);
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
        if (!endOfOptions && arg == "-f") {
            options.force = true;
            continue;
        }
        if (!endOfOptions && (arg == "-v" || arg == "--verbose")) {
            options.encode.verbose = true;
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
        usage();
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
        const pibp::Image image = pibp::read_png(
            options.input,
            pibp::ReadOptions{ options.encode.threads, options.encode.verbose });
        pibp::write_png(options.output, image, options.encode);
    } catch (const std::exception& exception) {
        std::fprintf(stderr, "pibp: %s\n", exception.what());
        return 1;
    }
    return 0;
}
