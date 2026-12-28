#include "deflate_backend.hpp"
#include "deflate_ops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace pibp::deflate::providers
{
extern const provider_descriptor checksum_fallback;
}

using namespace pibp::deflate;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            std::fprintf(stderr, "check failed at %s:%d: %s\n", __FILE__,      \
                         __LINE__, #condition);                                \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace
{
bool
is_compression_kind(operation_kind kind)
{
    return kind == operation_kind::compress_oneshot
        || kind == operation_kind::compress_stream;
}

bool
operation_matches(const operation_descriptor* op,
                  operation_kind kind,
                  format fmt,
                  uint64_t required,
                  int level)
{
    if (op == nullptr || op->kind != kind || op->stream_format != fmt) {
        return false;
    }
    if ((op->requirements & required) != required) {
        return false;
    }
    if (is_compression_kind(kind)
        && (level < op->min_level || level > op->max_level)) {
        return false;
    }
    return true;
}

std::vector<const operation_descriptor*>
matching_operations(operation_kind kind,
                    format fmt,
                    uint64_t required = 0,
                    int level = 0)
{
    std::vector<const operation_descriptor*> result;
    for (const operation_descriptor* op : enumerate_operations(kind)) {
        if (operation_matches(op, kind, fmt, required, level)) {
            result.push_back(op);
        }
    }
    return result;
}

const operation_descriptor*
select_for(operation_kind kind,
           format fmt,
           uint64_t required = 0,
           int level = 0)
{
    selection_request request;
    request.kind = kind;
    request.stream_format = fmt;
    request.required_capabilities = required;
    request.level = level;
    const operation_descriptor* op = nullptr;
    const result status = select_operation(request, &op);
    CHECK(status == result::ok);
    CHECK(op != nullptr);
    return op;
}

int
pick_level(const operation_descriptor* op, int preferred)
{
    if (preferred >= op->min_level && preferred <= op->max_level) {
        return preferred;
    }
    return op->min_level;
}

std::vector<uint8_t>
compress_oneshot(const operation_descriptor* op,
                 const uint8_t* data,
                 size_t size,
                 int preferred_level = 6)
{
    const auto* ops = static_cast<const compress_oneshot_ops*>(op->ops);
    void* state = nullptr;
    const int level = pick_level(op, preferred_level);
    CHECK(ops->create(&state, level) == result::ok);
    CHECK(state != nullptr);

    size_t consumed = 123;
    size_t written = 123;
    size_t required = 0;
    const uint8_t dummy = 0;
    result status = ops->compress(state, data, size, &consumed, nullptr, 0,
                                  &written, &required);
    CHECK(status == result::need_output);
    CHECK(consumed <= size);
    CHECK(written == 0);
    CHECK(required > 0);

    std::vector<uint8_t> output(std::max<size_t>(required, size + 64));
    consumed = 0;
    written = 0;
    status = ops->compress(state, data, size, &consumed, output.data(),
                           output.size(), &written, nullptr);
    CHECK(status == result::ok);
    CHECK(consumed == size);
    CHECK(written > 0 && written <= output.size());
    output.resize(written);

    // A second call on the same state is valid for one-shot compression.
    std::vector<uint8_t> second(std::max<size_t>(required, size + 1024));
    size_t second_consumed = 0;
    size_t second_written = 0;
    status = ops->compress(state, data, size, &second_consumed,
                           second.data(), second.size(), &second_written,
                           nullptr);
    CHECK(status == result::ok);
    CHECK(second_consumed == size);
    CHECK(second_written <= second.size());

    ops->destroy(state);
    (void)dummy;
    return output;
}

struct DecompressOutcome
{
    result status{ result::backend_error };
    size_t consumed{ 0 };
    size_t written{ 0 };
    std::vector<uint8_t> data;
};

DecompressOutcome
decompress_oneshot(const operation_descriptor* op,
                   const uint8_t* input,
                   size_t input_size,
                   size_t output_capacity)
{
    const auto* ops = static_cast<const decompress_oneshot_ops*>(op->ops);
    void* state = nullptr;
    CHECK(ops->create(&state, op->stream_format) == result::ok);
    CHECK(state != nullptr);
    std::vector<uint8_t> buffer(output_capacity);
    DecompressOutcome outcome;
    uint8_t* destination = output_capacity != 0 ? buffer.data() : nullptr;
    outcome.status = ops->decompress(
        state, input, input_size, destination, output_capacity,
        &outcome.consumed, &outcome.written);
    CHECK(outcome.consumed <= input_size);
    CHECK(outcome.written <= output_capacity);
    if (outcome.status == result::ok) {
        buffer.resize(outcome.written);
        outcome.data = std::move(buffer);
    }
    ops->destroy(state);
    return outcome;
}

bool
decompress_oneshot_exact(const operation_descriptor* op,
                         const uint8_t* input,
                         size_t input_size,
                         const std::vector<uint8_t>& expected)
{
    const DecompressOutcome outcome = decompress_oneshot(
        op, input, input_size, expected.size());
    return outcome.status == result::ok
        && outcome.consumed == input_size
        && outcome.written == expected.size()
        && outcome.data == expected;
}

std::vector<uint8_t>
compress_stream_segments(const operation_descriptor* op,
                         int preferred_level,
                         const std::vector<std::vector<uint8_t>>& segments,
                         const std::vector<flush_mode>& modes,
                         size_t forced_chunk_capacity = 0)
{
    const auto* ops = static_cast<const compress_stream_ops*>(op->ops);
    void* state = nullptr;
    CHECK(ops->create(&state, pick_level(op, preferred_level)) == result::ok);
    CHECK(state != nullptr);

    std::vector<uint8_t> output;
    bool completed = false;
    for (size_t segment_index = 0; segment_index < segments.size();
         ++segment_index) {
        const std::vector<uint8_t>& segment = segments[segment_index];
        const flush_mode mode = modes[segment_index];
        size_t offset = 0;
        bool done = false;
        size_t iterations = 0;
        while (!done) {
            CHECK(++iterations < 1000000);
            const size_t remaining = segment.size() - offset;
            const size_t capacity = forced_chunk_capacity != 0
                ? forced_chunk_capacity
                : std::max<size_t>(4096, remaining * 2 + 1024);
            std::vector<uint8_t> chunk(capacity);
            size_t consumed = 0;
            size_t written = 0;
            const uint8_t* source =
                remaining != 0 ? segment.data() + offset : nullptr;
            const result status = ops->compress(
                state, source, remaining, &consumed, chunk.data(),
                chunk.size(), &written, mode);
            CHECK(consumed <= remaining);
            CHECK(written <= chunk.size());
            output.insert(output.end(), chunk.begin(),
                          chunk.begin() + static_cast<std::ptrdiff_t>(written));
            offset += consumed;
            if (status == result::need_output) {
                CHECK(!completed);
                continue;
            }
            if (mode == flush_mode::finish) {
                CHECK(status == result::end_of_stream);
                CHECK(offset == segment.size());
                completed = true;
                done = true;
            } else {
                CHECK(status == result::ok);
                CHECK(offset == segment.size());
                done = true;
            }
        }
    }
    CHECK(completed);
    ops->destroy(state);
    return output;
}

std::vector<uint8_t>
compress_stream_all(const operation_descriptor* op,
                    const uint8_t* data,
                    size_t size,
                    int preferred_level = 6,
                    size_t forced_chunk_capacity = 0)
{
    std::vector<std::vector<uint8_t>> segments;
    std::vector<uint8_t> segment;
    if (size != 0) {
        segment.assign(data, data + size);
    }
    segments.push_back(std::move(segment));
    return compress_stream_segments(
        op, preferred_level, segments, { flush_mode::finish },
        forced_chunk_capacity);
}

struct StreamDecompressOutcome
{
    result status{ result::backend_error };
    size_t consumed{ 0 };
    std::vector<uint8_t> output;
    bool saw_need_input{ false };
    bool saw_need_output{ false };
};

StreamDecompressOutcome
decompress_stream_all(const operation_descriptor* op,
                      const uint8_t* input,
                      size_t input_size,
                      size_t input_chunk,
                      size_t output_chunk,
                      bool stop_at_end = true)
{
    const auto* ops = static_cast<const decompress_stream_ops*>(op->ops);
    void* state = nullptr;
    CHECK(ops->create(&state, op->stream_format) == result::ok);
    CHECK(state != nullptr);

    StreamDecompressOutcome outcome;
    size_t offset = 0;
    bool finish = false;
    size_t iterations = 0;
    for (;;) {
        CHECK(++iterations < 5000000);
        if (offset == input_size) {
            finish = true;
        }
        size_t in_length = 0;
        if (!finish) {
            in_length = input_chunk != 0
                ? std::min(input_chunk, input_size - offset)
                : input_size - offset;
        }
        const uint8_t* source =
            in_length != 0 ? input + offset : nullptr;
        const size_t out_capacity = output_chunk != 0 ? output_chunk : 4096;
        std::vector<uint8_t> buffer(out_capacity);
        size_t consumed = 0;
        size_t written = 0;
        const result status = ops->decompress(
            state, source, in_length, &consumed, buffer.data(),
            buffer.size(), &written, finish);
        CHECK(consumed <= in_length);
        CHECK(written <= buffer.size());
        offset += consumed;
        outcome.output.insert(
            outcome.output.end(), buffer.begin(),
            buffer.begin() + static_cast<std::ptrdiff_t>(written));
        if (status == result::need_input) {
            outcome.saw_need_input = true;
            CHECK(!finish);
            CHECK(consumed == in_length);
            continue;
        }
        if (status == result::need_output) {
            outcome.saw_need_output = true;
            continue;
        }
        if (status == result::ok) {
            continue;
        }
        outcome.status = status;
        outcome.consumed = offset;
        if (status == result::end_of_stream && stop_at_end) {
            CHECK(offset <= input_size);
        }
        ops->destroy(state);
        return outcome;
    }
}

uint32_t
make_wrapper_adler(const uint8_t* data, size_t size)
{
    const operation_descriptor* adler_op =
        select_for(operation_kind::adler32_update, format::none);
    const auto* ops = static_cast<const adler32_ops*>(adler_op->ops);
    return ops->update(1, data, size);
}

std::vector<uint8_t>
wrap_zlib(const std::vector<uint8_t>& raw,
          const uint8_t* uncompressed,
          size_t uncompressed_size)
{
    std::vector<uint8_t> wrapped;
    wrapped.reserve(raw.size() + 6);
    wrapped.push_back(0x78);
    wrapped.push_back(0x01);
    wrapped.insert(wrapped.end(), raw.begin(), raw.end());
    const uint32_t adler = make_wrapper_adler(uncompressed, uncompressed_size);
    wrapped.push_back(static_cast<uint8_t>(adler >> 24U));
    wrapped.push_back(static_cast<uint8_t>(adler >> 16U));
    wrapped.push_back(static_cast<uint8_t>(adler >> 8U));
    wrapped.push_back(static_cast<uint8_t>(adler));
    return wrapped;
}

std::vector<uint8_t>
make_pattern(size_t size, uint32_t seed)
{
    std::vector<uint8_t> data(size);
    uint32_t value = seed;
    for (size_t i = 0; i < size; ++i) {
        value = value * 1664525U + 1013904223U;
        data[i] = static_cast<uint8_t>(value >> 24U);
    }
    return data;
}

void
test_checksum_vectors()
{
    const std::vector<const operation_descriptor*> crc_ops =
        matching_operations(operation_kind::crc32_update, format::none);
    const std::vector<const operation_descriptor*> adler_ops =
        matching_operations(operation_kind::adler32_update, format::none);
    const std::vector<const operation_descriptor*> combine_ops =
        matching_operations(operation_kind::adler32_combine, format::none);
    CHECK(!crc_ops.empty());
    CHECK(!adler_ops.empty());
    CHECK(!combine_ops.empty());

    const uint8_t known[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
    const uint8_t wikipedia[] = { 'W', 'i', 'k', 'i', 'p', 'e', 'd', 'i', 'a' };
    const std::vector<uint8_t> large = make_pattern(256U * 1024U, 7);
    for (const operation_descriptor* op : crc_ops) {
        const auto* ops = static_cast<const crc32_ops*>(op->ops);
        CHECK(ops->update(0, nullptr, 0) == 0);
        CHECK(ops->update(0x12345678U, nullptr, 0) == 0x12345678U);
        CHECK(ops->update(0, known, sizeof(known)) == 0xCBF43926U);
        const uint32_t first = ops->update(0, known, 4);
        const uint32_t split = ops->update(first, known + 4, 5);
        CHECK(split == 0xCBF43926U);
        const uint32_t incremental =
            ops->update(ops->update(0, large.data(), 100000),
                        large.data() + 100000, large.size() - 100000);
        const uint32_t whole = ops->update(0, large.data(), large.size());
        CHECK(incremental == whole);
        const uint32_t empty_chunk =
            ops->update(whole, large.data(), 0);
        CHECK(empty_chunk == whole);
    }

    auto check_adler = [&](const operation_descriptor* op) {
        const auto* ops = static_cast<const adler32_ops*>(op->ops);
        CHECK(ops->update(0, nullptr, 0) == 1U);
        CHECK(ops->update(1, nullptr, 0) == 1U);
        CHECK(ops->update(0, known, sizeof(known)) == 0x091E01DEU);
        CHECK(ops->update(0, wikipedia, sizeof(wikipedia)) == 0x11E60398U);
        const uint32_t first = ops->update(1, known, 4);
        const uint32_t split = ops->update(first, known + 4, 5);
        CHECK(split == 0x091E01DEU);
        const uint32_t incremental =
            ops->update(ops->update(1, large.data(), 100000),
                        large.data() + 100000, large.size() - 100000);
        const uint32_t whole = ops->update(1, large.data(), large.size());
        CHECK(incremental == whole);
        CHECK(ops->update(whole, large.data(), 0) == whole);
    };
    for (const operation_descriptor* op : adler_ops) {
        check_adler(op);
    }

    const operation_descriptor* adler_op = adler_ops.front();
    const auto* adler = static_cast<const adler32_ops*>(adler_op->ops);
    const std::vector<uint8_t> first = make_pattern(70000, 11);
    const std::vector<uint8_t> second = make_pattern(100003, 13);
    std::vector<uint8_t> both = first;
    both.insert(both.end(), second.begin(), second.end());
    const uint32_t first_sum =
        adler->update(1, first.data(), first.size());
    const uint32_t second_sum =
        adler->update(1, second.data(), second.size());
    const uint32_t combined_sum =
        adler->update(1, both.data(), both.size());
    for (const operation_descriptor* op : combine_ops) {
        const auto* ops =
            static_cast<const adler32_combine_ops*>(op->ops);
        uint32_t combined = 0;
        CHECK(ops->combine(first_sum, second_sum, second.size(), &combined)
              == result::ok);
        CHECK(combined == combined_sum);
        const uint32_t empty_sum = adler->update(1, nullptr, 0);
        CHECK(ops->combine(first_sum, empty_sum, 0, &combined)
              == result::ok);
        CHECK(combined == first_sum);
        CHECK(ops->combine(first_sum, second_sum, second.size(), nullptr)
              == result::invalid_data);
    }

    // Large combine lengths must not be truncated by platform integer widths.
    const uint64_t large_lengths[] = {
        0,
        1,
        65521ULL,
        (1ULL << 32) + 123ULL,
        1ULL << 40,
        (1ULL << 55) + 7ULL,
        std::numeric_limits<uint64_t>::max(),
    };
    for (uint64_t length : large_lengths) {
        uint32_t reference = 0;
        bool have_reference = false;
        for (const operation_descriptor* op : combine_ops) {
            const auto* ops =
                static_cast<const adler32_combine_ops*>(op->ops);
            uint32_t combined = 0;
            CHECK(ops->combine(first_sum, second_sum, length, &combined)
                  == result::ok);
            if (!have_reference) {
                reference = combined;
                have_reference = true;
            } else {
                CHECK(combined == reference);
            }
        }
    }
}

void
test_selection_and_validation()
{
    CHECK(initialize() == result::ok);
    CHECK(initialize() == result::ok);

    const operation_descriptor* first =
        select_for(operation_kind::compress_oneshot, format::raw, 0, 6);
    const operation_descriptor* again =
        select_for(operation_kind::compress_oneshot, format::raw, 0, 6);
    CHECK(first == again);
    CHECK(select_for(operation_kind::decompress_oneshot, format::raw)
          != nullptr);
    CHECK(select_for(operation_kind::decompress_oneshot, format::zlib)
          != nullptr);
    CHECK(select_for(operation_kind::crc32_update, format::none)
          != nullptr);
    CHECK(select_for(operation_kind::adler32_update, format::none)
          != nullptr);
    CHECK(select_for(operation_kind::adler32_combine, format::none)
          != nullptr);

    // Streaming selection exists exactly when a matching implementation is
    // registered; otherwise selection explicitly reports unsupported.
    for (const std::pair<operation_kind, format>& request :
         { std::pair{ operation_kind::compress_stream, format::raw },
           std::pair{ operation_kind::decompress_stream, format::raw },
           std::pair{ operation_kind::decompress_stream, format::zlib } }) {
        const uint64_t required =
            request.first == operation_kind::compress_stream
            ? (cap_stream_none_flush | cap_stream_sync_flush
               | cap_stream_finish | cap_stream_reset | cap_stream_bound)
            : (cap_stream_finish | cap_stream_reset);
        const auto matching = matching_operations(
            request.first, request.second, required, 6);
        selection_request selection;
        selection.kind = request.first;
        selection.stream_format = request.second;
        selection.required_capabilities = required;
        selection.level = 6;
        const operation_descriptor* chosen = nullptr;
        const result status = select_operation(selection, &chosen);
        if (matching.empty()) {
            CHECK(status == result::unsupported);
            CHECK(chosen == nullptr);
        } else {
            CHECK(status == result::ok);
            CHECK(chosen != nullptr);
            CHECK(std::find(matching.begin(), matching.end(), chosen)
                  != matching.end());
        }
    }

    // Explicit exact selection and alternate implementations.
    const auto one_shot_ops = matching_operations(
        operation_kind::compress_oneshot, format::raw, 0, 6);
    CHECK(!one_shot_ops.empty());
    for (const operation_descriptor* op : one_shot_ops) {
        selection_request request;
        request.kind = operation_kind::compress_oneshot;
        request.stream_format = format::raw;
        request.level = 6;
        request.exact = op;
        const operation_descriptor* chosen = nullptr;
        CHECK(select_operation(request, &chosen) == result::ok);
        CHECK(chosen == op);

        request.stream_format = format::zlib;
        CHECK(select_operation(request, &chosen) == result::unsupported);
        CHECK(chosen == nullptr);
    }
    if (one_shot_ops.size() > 1) {
        const operation_descriptor* default_op = select_for(
            operation_kind::compress_oneshot, format::raw, 0, 6);
        const operation_descriptor* alternate =
            one_shot_ops[0] == default_op ? one_shot_ops[1] : one_shot_ops[0];
        selection_request request;
        request.kind = operation_kind::compress_oneshot;
        request.stream_format = format::raw;
        request.level = 6;
        request.exact = alternate;
        const operation_descriptor* chosen = nullptr;
        CHECK(select_operation(request, &chosen) == result::ok);
        CHECK(chosen == alternate);
    }

    // Missing capabilities and formats.
    selection_request missing;
    missing.kind = operation_kind::crc32_update;
    missing.stream_format = format::none;
    missing.required_capabilities = 1ULL << 62;
    const operation_descriptor* chosen = nullptr;
    CHECK(select_operation(missing, &chosen) == result::unsupported);
    CHECK(chosen == nullptr);

    missing = selection_request{};
    missing.kind = operation_kind::compress_oneshot;
    missing.stream_format = format::zlib;
    missing.level = 6;
    CHECK(select_operation(missing, &chosen) == result::unsupported);

    missing = selection_request{};
    missing.kind = operation_kind::compress_oneshot;
    missing.stream_format = format::raw;
    missing.level = 13;
    CHECK(select_operation(missing, &chosen) == result::unsupported);
    missing.level = -1;
    CHECK(select_operation(missing, &chosen) == result::unsupported);

    missing = selection_request{};
    missing.kind = operation_kind::decompress_oneshot;
    missing.stream_format = format::none;
    CHECK(select_operation(missing, &chosen) == result::unsupported);

    CHECK(select_operation(selection_request{}, nullptr)
          == result::invalid_data);

    // Descriptor validation rejects malformed descriptors.
    const operation_descriptor* valid = one_shot_ops.front();
    operation_descriptor bad = *valid;
    bad.header.abi_version = backend_abi_version + 1;
    CHECK(validate_operation_descriptor(&bad) != result::ok);
    bad = *valid;
    bad.header.struct_size = 4;
    CHECK(validate_operation_descriptor(&bad) != result::ok);
    bad = *valid;
    bad.ops = nullptr;
    CHECK(validate_operation_descriptor(&bad) != result::ok);
    CHECK(validate_operation_descriptor(nullptr) != result::ok);

    const compress_oneshot_ops incomplete_ops{
        nullptr, nullptr, nullptr
    };
    operation_descriptor bad_functions = *valid;
    bad_functions.ops = &incomplete_ops;
    CHECK(validate_operation_descriptor(&bad_functions) != result::ok);

    if (!matching_operations(operation_kind::compress_stream,
                             format::raw).empty()) {
        const operation_descriptor* stream_op =
            matching_operations(operation_kind::compress_stream,
                                format::raw).front();
        operation_descriptor bad_stream = *stream_op;
        auto ops = *static_cast<const compress_stream_ops*>(stream_op->ops);
        ops.reset = nullptr;
        bad_stream.ops = &ops;
        CHECK(validate_operation_descriptor(&bad_stream)
              != result::ok);
    }

    const provider_descriptor invalid_provider{
        { backend_abi_version, sizeof(provider_descriptor) },
        "invalid",
        nullptr,
        1,
        nullptr,
        9999
    };
    CHECK(validate_provider_descriptor(&invalid_provider) != result::ok);
    CHECK(register_provider(&invalid_provider, 0) != result::ok);
    CHECK(validate_provider_descriptor(nullptr) != result::ok);
    provider_descriptor bad_provider = invalid_provider;
    bad_provider.operations = valid;
    bad_provider.operation_count = 1;
    bad_provider.header.abi_version = backend_abi_version - 1;
    CHECK(validate_provider_descriptor(&bad_provider) != result::ok);
    bad_provider.header.abi_version = backend_abi_version;
    bad_provider.header.struct_size = provider_descriptor_min_size - 1;
    CHECK(validate_provider_descriptor(&bad_provider) != result::ok);
}

struct DummyState
{
};

result
dummy_create(void** state, int)
{
    *state = nullptr;
    return result::unsupported;
}

void
dummy_destroy(void*)
{
}

result
dummy_compress(void*,
               const uint8_t*,
               size_t,
               size_t*,
               uint8_t*,
               size_t,
               size_t*,
               size_t*)
{
    return result::unsupported;
}

const compress_oneshot_ops kDummyOps{
    dummy_create,
    dummy_destroy,
    dummy_compress
};

void
test_multiple_implementations_per_provider()
{
    const uint64_t cap_a = 1ULL << 40;
    const uint64_t cap_b = 1ULL << 41;
    static const operation_descriptor operations[] = {
        { { backend_abi_version, sizeof(operation_descriptor) },
          operation_kind::compress_oneshot,
          format::raw,
          cap_a,
          25,
          30,
          &kDummyOps },
        { { backend_abi_version, sizeof(operation_descriptor) },
          operation_kind::compress_oneshot,
          format::raw,
          cap_b,
          25,
          30,
          &kDummyOps },
    };
    static const provider_descriptor provider{
        { backend_abi_version, sizeof(provider_descriptor) },
        "test provider",
        operations,
        2,
        nullptr,
        1000
    };
    CHECK(register_provider(&provider, 0) == result::ok);
    CHECK(initialize() == result::ok);

    const auto matches = matching_operations(
        operation_kind::compress_oneshot, format::raw, cap_a, 25);
    CHECK(std::find(matches.begin(), matches.end(), &operations[0])
          != matches.end());
    CHECK(std::find(matches.begin(), matches.end(), &operations[1])
          == matches.end());

    selection_request request;
    request.kind = operation_kind::compress_oneshot;
    request.stream_format = format::raw;
    request.required_capabilities = cap_a;
    request.level = 25;
    const operation_descriptor* chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &operations[0]);

    request.required_capabilities = cap_b;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &operations[1]);

    request.required_capabilities = cap_a | cap_b;
    CHECK(select_operation(request, &chosen) == result::unsupported);

    request.required_capabilities = cap_a;
    request.exact = &operations[1];
    CHECK(select_operation(request, &chosen) == result::unsupported);

    request.required_capabilities = 0;
    request.exact = &operations[1];
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &operations[1]);
}

void
test_oneshot_compression_and_decompression()
{
    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> small = {
        'h', 'e', 'l', 'l', 'o', ' ', 'w', 'o', 'r', 'l', 'd'
    };
    const std::vector<uint8_t> large = make_pattern(256U * 1024U, 3);

    const auto compress_ops =
        matching_operations(operation_kind::compress_oneshot, format::raw);
    CHECK(!compress_ops.empty());
    const auto decompress_raw_ops =
        matching_operations(operation_kind::decompress_oneshot, format::raw);
    const auto decompress_zlib_ops =
        matching_operations(operation_kind::decompress_oneshot, format::zlib);
    CHECK(!decompress_raw_ops.empty());
    CHECK(!decompress_zlib_ops.empty());

    for (const operation_descriptor* op : compress_ops) {
        for (int invalid : { -1, 13, 100 }) {
            const auto* ops =
                static_cast<const compress_oneshot_ops*>(op->ops);
            void* state = reinterpret_cast<void*>(1);
            CHECK(ops->create(&state, invalid) == result::unsupported);
            CHECK(state == nullptr);
        }
        const std::vector<uint8_t> empty_stream =
            compress_oneshot(op, nullptr, 0);
        const std::vector<uint8_t> small_stream =
            compress_oneshot(op, small.data(), small.size());
        const std::vector<uint8_t> large_stream =
            compress_oneshot(op, large.data(), large.size());
        CHECK(!empty_stream.empty());
        CHECK(!small_stream.empty());
        CHECK(!large_stream.empty());

        for (const operation_descriptor* dec : decompress_raw_ops) {
            CHECK(decompress_oneshot_exact(dec, empty_stream.data(),
                                           empty_stream.size(), empty));
            CHECK(decompress_oneshot_exact(dec, small_stream.data(),
                                           small_stream.size(), small));
            CHECK(decompress_oneshot_exact(dec, large_stream.data(),
                                           large_stream.size(), large));
        }
    }

    const operation_descriptor* comp_op = compress_ops.front();
    const std::vector<uint8_t> compressed =
        compress_oneshot(comp_op, small.data(), small.size());

    for (const operation_descriptor* dec : decompress_raw_ops) {
        const auto* ops =
            static_cast<const decompress_oneshot_ops*>(dec->ops);
        void* state = nullptr;
        CHECK(ops->create(&state, format::raw) == result::ok);
        CHECK(state != nullptr);

        // Too-small output.
        std::vector<uint8_t> tiny(small.size() - 1);
        size_t consumed = 0;
        size_t written = 0;
        result status = ops->decompress(
            state, compressed.data(), compressed.size(), tiny.data(),
            tiny.size(), &consumed, &written);
        CHECK(status == result::need_output);

        // Too-large expected output is detected by exact-size enforcement.
        std::vector<uint8_t> oversized(small.size() + 8);
        status = ops->decompress(
            state, compressed.data(), compressed.size(), oversized.data(),
            oversized.size(), &consumed, &written);
        CHECK(status == result::ok);
        CHECK(consumed == compressed.size());
        CHECK(written == small.size());
        CHECK(written != oversized.size());

        // Truncated input.
        std::vector<uint8_t> truncated(compressed.begin(), compressed.end() - 1);
        std::vector<uint8_t> output(small.size());
        status = ops->decompress(
            state, truncated.data(), truncated.size(), output.data(),
            output.size(), &consumed, &written);
        CHECK(status != result::ok);

        // Trailing input is visible through consumed input.
        std::vector<uint8_t> trailing = compressed;
        trailing.push_back(0xAA);
        output.assign(small.size(), 0);
        status = ops->decompress(
            state, trailing.data(), trailing.size(), output.data(),
            output.size(), &consumed, &written);
        if (status == result::ok) {
            CHECK(consumed < trailing.size());
            CHECK(!decompress_oneshot_exact(
                dec, trailing.data(), trailing.size(), small));
        }

        // Invalid data.
        const uint8_t bad_data[] = { 0xFF, 0xFF, 0xFF, 0x00, 0x12 };
        status = ops->decompress(
            state, bad_data, sizeof(bad_data), output.data(), output.size(),
            &consumed, &written);
        CHECK(status == result::invalid_data);

        // State is reusable after errors for one-shot operations.
        output.assign(small.size(), 0);
        status = ops->decompress(
            state, compressed.data(), compressed.size(), output.data(),
            output.size(), &consumed, &written);
        CHECK(status == result::ok);
        CHECK(consumed == compressed.size());
        CHECK(written == small.size());
        CHECK(output == small);
        ops->destroy(state);
    }

    // Zlib-wrapper one-shot decompression.
    const std::vector<uint8_t> wrapped =
        wrap_zlib(compressed, small.data(), small.size());
    for (const operation_descriptor* dec : decompress_zlib_ops) {
        CHECK(decompress_oneshot_exact(dec, wrapped.data(), wrapped.size(),
                                       small));
        CHECK(wrapped.size() > 6);
        std::vector<uint8_t> bad = wrapped;
        if (!bad.empty()) {
            bad[bad.size() - 1] ^= 1U;
        }
        CHECK(!decompress_oneshot_exact(dec, bad.data(), bad.size(), small));
        std::vector<uint8_t> truncated(wrapped.begin(), wrapped.end() - 1);
        CHECK(!decompress_oneshot_exact(dec, truncated.data(),
                                        truncated.size(), small));
    }
}

void
test_streaming_compression()
{
    const auto stream_ops = matching_operations(
        operation_kind::compress_stream, format::raw);
    if (stream_ops.empty()) {
        return;
    }
    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> small = {
        'a', 'b', 'c', 'd', 'e', 'f'
    };
    const std::vector<uint8_t> large = make_pattern(200U * 1024U, 19);
    const auto raw_decompress = matching_operations(
        operation_kind::decompress_oneshot, format::raw);
    CHECK(!raw_decompress.empty());

    for (const operation_descriptor* op : stream_ops) {
        const auto* ops = static_cast<const compress_stream_ops*>(op->ops);
        if ((op->requirements & cap_stream_bound) != 0) {
            void* state = nullptr;
            CHECK(ops->create(&state, pick_level(op, 6)) == result::ok);
            size_t bound = 0;
            CHECK(ops->bound(state, 1000, &bound) == result::ok);
            CHECK(bound >= 1000);
            CHECK(ops->reset(state) == result::ok);
            ops->destroy(state);
        }

        // Empty stream with finish.
        const std::vector<uint8_t> empty_stream =
            compress_stream_all(op, nullptr, 0);
        CHECK(!empty_stream.empty());
        for (const operation_descriptor* dec : raw_decompress) {
            CHECK(decompress_oneshot_exact(
                dec, empty_stream.data(), empty_stream.size(), empty));
        }

        // Empty stream with one-byte output capacity forces pending output.
        const std::vector<uint8_t> empty_tiny =
            compress_stream_all(op, nullptr, 0, 6, 1);
        CHECK(empty_tiny == empty_stream);

        const std::vector<uint8_t> small_stream =
            compress_stream_all(op, small.data(), small.size(), 6, 1);
        const std::vector<uint8_t> large_stream =
            compress_stream_all(op, large.data(), large.size(), 6, 4096);
        for (const operation_descriptor* dec : raw_decompress) {
            CHECK(decompress_oneshot_exact(
                dec, small_stream.data(), small_stream.size(), small));
            CHECK(decompress_oneshot_exact(
                dec, large_stream.data(), large_stream.size(), large));
        }

        // none + sync + finish segments, partial output, reset and reuse.
        const std::vector<std::vector<uint8_t>> segments = {
            std::vector<uint8_t>(small.begin(), small.begin() + 3),
            large,
            empty,
        };
        const std::vector<uint8_t> concatenated = [&]() {
            std::vector<uint8_t> value;
            value.insert(value.end(), segments[0].begin(), segments[0].end());
            value.insert(value.end(), segments[1].begin(), segments[1].end());
            return value;
        }();
        const std::vector<uint8_t> multi = compress_stream_segments(
            op, 6, segments,
            { flush_mode::none, flush_mode::sync, flush_mode::finish }, 7);
        for (const operation_descriptor* dec : raw_decompress) {
            CHECK(decompress_oneshot_exact(
                dec, multi.data(), multi.size(), concatenated));
        }

        // Reset and reuse: finish, invalid state transition, reset recovery.
        void* state = nullptr;
        CHECK(ops->create(&state, pick_level(op, 6)) == result::ok);
        std::vector<uint8_t> output(65536);
        size_t consumed = 0;
        size_t written = 0;
        result status = ops->compress(
            state, small.data(), small.size(), &consumed, output.data(),
            output.size(), &written, flush_mode::finish);
        CHECK(status == result::end_of_stream);
        CHECK(consumed == small.size());

        // A completed stream requires reset.
        status = ops->compress(
            state, nullptr, 0, &consumed, output.data(), output.size(),
            &written, flush_mode::finish);
        CHECK(status == result::backend_error);
        CHECK(ops->reset(state) == result::ok);

        // A pending sync flush cannot be replaced by a different flush request.
        std::vector<uint8_t> one(1);
        status = ops->compress(
            state, large.data(), large.size(), &consumed, one.data(),
            one.size(), &written, flush_mode::sync);
        CHECK(status == result::need_output);
        status = ops->compress(
            state, nullptr, 0, &consumed, output.data(), output.size(),
            &written, flush_mode::none);
        CHECK(status == result::backend_error);
        CHECK(ops->reset(state) == result::ok);

        // A pending none request also rejects a changed flush mode.
        status = ops->compress(
            state, large.data(), large.size(), &consumed, one.data(),
            one.size(), &written, flush_mode::none);
        CHECK(status == result::need_output);
        status = ops->compress(
            state, large.data() + consumed, large.size() - consumed,
            &consumed, output.data(), output.size(), &written,
            flush_mode::finish);
        CHECK(status == result::backend_error);
        CHECK(ops->reset(state) == result::ok);

        // Same sync request resumes and completes after reset.
        size_t input_offset = 0;
        size_t iterations = 0;
        for (;;) {
            CHECK(++iterations < 1000000);
            const size_t remaining = large.size() - input_offset;
            const uint8_t* source =
                remaining != 0 ? large.data() + input_offset : nullptr;
            const size_t capacity = std::max<size_t>(4096, remaining + 1024);
            std::vector<uint8_t> buffer(capacity);
            consumed = 0;
            written = 0;
            status = ops->compress(
                state, source, remaining, &consumed, buffer.data(),
                buffer.size(), &written, flush_mode::sync);
            input_offset += consumed;
            if (status == result::ok) {
                break;
            }
            CHECK(status == result::need_output);
        }
        CHECK(input_offset == large.size());
        CHECK(ops->reset(state) == result::ok);

        // Invalid arguments poison the stream until reset.
        consumed = 0;
        written = 0;
        status = ops->compress(
            state, large.data(), large.size(), &consumed, nullptr, 1,
            &written, flush_mode::finish);
        CHECK(status == result::invalid_data);
        status = ops->compress(
            state, large.data(), large.size(), &consumed, output.data(),
            output.size(), &written, flush_mode::finish);
        CHECK(status == result::backend_error);
        CHECK(ops->reset(state) == result::ok);

        // A pending need_output call resumes with its unconsumed input moved
        // to a different buffer; corrupting the previous buffer exposes any
        // stale internal input pointer.
        const std::vector<uint8_t> moved_input = make_pattern(512, 77);
        size_t moved_offset = 0;
        std::vector<uint8_t> moved_output;
        std::vector<uint8_t> previous;
        size_t moved_iterations = 0;
        for (;;) {
            CHECK(++moved_iterations < 1000000);
            std::vector<uint8_t> source(
                moved_input.begin() + static_cast<std::ptrdiff_t>(moved_offset),
                moved_input.end());
            std::fill(previous.begin(), previous.end(), 0xFF);
            std::vector<uint8_t> chunk(8);
            consumed = 0;
            written = 0;
            const uint8_t* source_data =
                source.empty() ? nullptr : source.data();
            status = ops->compress(
                state, source_data, source.size(), &consumed, chunk.data(),
                chunk.size(), &written, flush_mode::finish);
            CHECK(consumed <= source.size());
            CHECK(written <= chunk.size());
            moved_offset += consumed;
            moved_output.insert(moved_output.end(), chunk.begin(),
                                chunk.begin()
                                    + static_cast<std::ptrdiff_t>(written));
            previous = std::move(source);
            if (status == result::end_of_stream) {
                break;
            }
            CHECK(status == result::need_output);
        }
        CHECK(moved_offset == moved_input.size());
        CHECK(!raw_decompress.empty());
        CHECK(decompress_oneshot_exact(
            raw_decompress.front(), moved_output.data(), moved_output.size(),
            moved_input));
        CHECK(ops->reset(state) == result::ok);
        ops->destroy(state);
    }
}

void
test_streaming_decompression()
{
    const auto stream_ops = matching_operations(
        operation_kind::decompress_stream, format::raw);
    if (stream_ops.empty()) {
        return;
    }
    const auto compress_ops = matching_operations(
        operation_kind::compress_oneshot, format::raw);
    CHECK(!compress_ops.empty());
    const operation_descriptor* comp = compress_ops.front();
    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> small = {
        's', 't', 'r', 'e', 'a', 'm', ' ', 't', 'e', 's', 't'
    };
    const std::vector<uint8_t> large = make_pattern(150U * 1024U, 23);
    const std::vector<uint8_t> small_raw =
        compress_oneshot(comp, small.data(), small.size());
    const std::vector<uint8_t> large_raw =
        compress_oneshot(comp, large.data(), large.size());
    const std::vector<uint8_t> empty_raw = compress_oneshot(comp, nullptr, 0);
    const std::vector<uint8_t> small_zlib =
        wrap_zlib(small_raw, small.data(), small.size());
    const std::vector<uint8_t> large_zlib =
        wrap_zlib(large_raw, large.data(), large.size());
    const std::vector<uint8_t> empty_zlib =
        wrap_zlib(empty_raw, nullptr, 0);

    for (const operation_descriptor* op : stream_ops) {
        const auto* ops = static_cast<const decompress_stream_ops*>(op->ops);
        const bool zlib = op->stream_format == format::zlib;
        const std::vector<uint8_t>& small_data = zlib ? small_zlib : small_raw;
        const std::vector<uint8_t>& large_data = zlib ? large_zlib : large_raw;
        const std::vector<uint8_t>& empty_data = zlib ? empty_zlib : empty_raw;

        // Incremental input and one-byte output chunks.
        StreamDecompressOutcome outcome = decompress_stream_all(
            op, small_data.data(), small_data.size(), 1, 1);
        CHECK(outcome.status == result::end_of_stream);
        CHECK(outcome.consumed == small_data.size());
        CHECK(outcome.output == small);
        CHECK(outcome.saw_need_output);

        outcome = decompress_stream_all(
            op, large_data.data(), large_data.size(), 777, 4096);
        CHECK(outcome.status == result::end_of_stream);
        CHECK(outcome.consumed == large_data.size());
        CHECK(outcome.output == large);

        outcome = decompress_stream_all(
            op, empty_data.data(), empty_data.size(), 1, 16);
        CHECK(outcome.status == result::end_of_stream);
        CHECK(outcome.consumed == empty_data.size());
        CHECK(outcome.output.empty());

        // Explicit repeated need_input and finish-without-input behavior.
        void* state = nullptr;
        CHECK(ops->create(&state, op->stream_format) == result::ok);
        std::vector<uint8_t> buffer(1024);
        size_t consumed = 0;
        size_t written = 0;
        result status = ops->decompress(
            state, nullptr, 0, &consumed, buffer.data(), buffer.size(),
            &written, false);
        CHECK(status == result::need_input);
        CHECK(consumed == 0 && written == 0);

        // Feed the stream, then finish with empty input.
        size_t input_offset = 0;
        bool saw_need_input = false;
        bool saw_need_output = false;
        status = result::ok;
        while (status != result::end_of_stream) {
            const size_t in_remaining = small_data.size() - input_offset;
            const size_t take = std::min<size_t>(in_remaining, 2);
            const uint8_t* source =
                take != 0 ? small_data.data() + input_offset : nullptr;
            consumed = 0;
            written = 0;
            const bool finish = input_offset == small_data.size();
            status = ops->decompress(
                state, source, take, &consumed, buffer.data(), buffer.size(),
                &written, finish);
            CHECK(consumed <= take);
            input_offset += consumed;
            if (status == result::need_input) {
                saw_need_input = true;
                CHECK(consumed == take);
            } else if (status == result::need_output) {
                saw_need_output = true;
            } else if (status == result::ok) {
                CHECK(consumed != 0 || written != 0);
            } else {
                CHECK(status == result::end_of_stream);
            }
        }
        CHECK(input_offset == small_data.size());
        (void)saw_need_input;
        (void)saw_need_output;

        // Completed stream requires reset.
        status = ops->decompress(
            state, nullptr, 0, &consumed, buffer.data(), buffer.size(),
            &written, true);
        CHECK(status == result::backend_error);
        if ((op->requirements & cap_stream_reset) != 0) {
            CHECK(ops->reset(state) == result::ok);
        }
        ops->destroy(state);

        // Trailing input remains unconsumed.
        std::vector<uint8_t> trailing = small_data;
        trailing.push_back(0xAB);
        outcome = decompress_stream_all(
            op, trailing.data(), trailing.size(), 4, 64, false);
        CHECK(outcome.status == result::end_of_stream);
        CHECK(outcome.consumed == small_data.size());

        // Truncated input.
        std::vector<uint8_t> truncated(small_data.begin(), small_data.end() - 1);
        outcome = decompress_stream_all(
            op, truncated.data(), truncated.size(), 3, 64);
        CHECK(outcome.status == result::incomplete);

        // Invalid compressed data.
        const uint8_t invalid[] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
        outcome = decompress_stream_all(
            op, invalid, sizeof(invalid), 2, 64);
        CHECK(outcome.status == result::invalid_data);

        // Reset after an error recovers the stream.
        if ((op->requirements & cap_stream_reset) != 0) {
            state = nullptr;
            CHECK(ops->create(&state, op->stream_format) == result::ok);
            std::vector<uint8_t> output(small.size());
            status = ops->decompress(
                state, invalid, sizeof(invalid), &consumed, output.data(),
                output.size(), &written, true);
            (void)status;
            CHECK(ops->reset(state) == result::ok);
            status = ops->decompress(
                state, small_data.data(), small_data.size(), &consumed,
                output.data(), output.size(), &written, true);
            CHECK(status == result::end_of_stream);
            CHECK(consumed == small_data.size());
            CHECK(written == small.size());
            CHECK(output == small);
            ops->destroy(state);
        }

        // Invalid arguments poison the decompression stream until reset.
        void* moved_state = nullptr;
        CHECK(ops->create(&moved_state, op->stream_format) == result::ok);
        consumed = 0;
        written = 0;
        status = ops->decompress(
            moved_state, small_data.data(), small_data.size(), &consumed,
            nullptr, 1, &written, true);
        CHECK(status == result::invalid_data);
        status = ops->decompress(
            moved_state, small_data.data(), small_data.size(), &consumed,
            buffer.data(), buffer.size(), &written, true);
        CHECK(status == result::backend_error);
        CHECK(ops->reset(moved_state) == result::ok);

        // A pending need_output call resumes with its unconsumed input moved
        // to a different buffer; corrupting the previous buffer exposes any
        // stale internal input pointer.
        const std::vector<uint8_t> moved_uncompressed = make_pattern(2048, 91);
        const std::vector<uint8_t> moved_raw = compress_oneshot(
            comp, moved_uncompressed.data(), moved_uncompressed.size());
        const std::vector<uint8_t> moved_compressed = zlib
            ? wrap_zlib(moved_raw, moved_uncompressed.data(),
                        moved_uncompressed.size())
            : moved_raw;
        size_t moved_offset = 0;
        std::vector<uint8_t> moved_decoded;
        std::vector<uint8_t> previous;
        size_t moved_iterations = 0;
        for (;;) {
            CHECK(++moved_iterations < 1000000);
            std::vector<uint8_t> source(
                moved_compressed.begin()
                    + static_cast<std::ptrdiff_t>(moved_offset),
                moved_compressed.end());
            std::fill(previous.begin(), previous.end(), 0xFF);
            std::vector<uint8_t> chunk(13);
            consumed = 0;
            written = 0;
            const bool moved_finish = moved_offset == moved_compressed.size();
            const uint8_t* source_data =
                source.empty() ? nullptr : source.data();
            status = ops->decompress(
                moved_state, source_data, source.size(), &consumed,
                chunk.data(), chunk.size(), &written, moved_finish);
            CHECK(consumed <= source.size());
            CHECK(written <= chunk.size());
            moved_offset += consumed;
            moved_decoded.insert(
                moved_decoded.end(), chunk.begin(),
                chunk.begin() + static_cast<std::ptrdiff_t>(written));
            previous = std::move(source);
            if (status == result::end_of_stream) {
                break;
            }
            if (status == result::need_output) {
                // Pending output may remain after all input was supplied with
                // finish=true; repeated calls drain it.
                continue;
            }
            CHECK(status == result::need_input);
            CHECK(!moved_finish);
        }
        CHECK(moved_offset == moved_compressed.size());
        CHECK(moved_decoded == moved_uncompressed);
        ops->destroy(moved_state);
    }
}

void
test_cross_provider_interoperability()
{
    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> small = {
        'c', 'r', 'o', 's', 's', ' ', 'p', 'r', 'o', 'v', 'i', 'd', 'e', 'r'
    };
    const std::vector<uint8_t> large = make_pattern(120U * 1024U, 29);
    const std::vector<uint8_t> inputs[] = { empty, small, large };

    const auto oneshot_compress = matching_operations(
        operation_kind::compress_oneshot, format::raw);
    const auto oneshot_decompress_raw = matching_operations(
        operation_kind::decompress_oneshot, format::raw);
    const auto oneshot_decompress_zlib = matching_operations(
        operation_kind::decompress_oneshot, format::zlib);
    const auto stream_compress = matching_operations(
        operation_kind::compress_stream, format::raw,
        cap_stream_sync_flush | cap_stream_finish | cap_stream_reset, 6);
    const auto stream_decompress_raw = matching_operations(
        operation_kind::decompress_stream, format::raw,
        cap_stream_finish, 0);
    const auto stream_decompress_zlib = matching_operations(
        operation_kind::decompress_stream, format::zlib,
        cap_stream_finish, 0);

    for (const operation_descriptor* comp : oneshot_compress) {
        for (const std::vector<uint8_t>& input : inputs) {
            const std::vector<uint8_t> compressed = compress_oneshot(
                comp, input.empty() ? nullptr : input.data(), input.size());
            for (const operation_descriptor* dec : oneshot_decompress_raw) {
                CHECK(decompress_oneshot_exact(
                    dec, compressed.data(), compressed.size(), input));
            }
            for (const operation_descriptor* dec : stream_decompress_raw) {
                const StreamDecompressOutcome outcome = decompress_stream_all(
                    dec, compressed.data(), compressed.size(), 17, 1024);
                CHECK(outcome.status == result::end_of_stream);
                CHECK(outcome.consumed == compressed.size());
                CHECK(outcome.output == input);
            }
            const std::vector<uint8_t> wrapped =
                wrap_zlib(compressed, input.empty() ? nullptr : input.data(),
                          input.size());
            for (const operation_descriptor* dec : oneshot_decompress_zlib) {
                CHECK(decompress_oneshot_exact(
                    dec, wrapped.data(), wrapped.size(), input));
            }
            for (const operation_descriptor* dec : stream_decompress_zlib) {
                const StreamDecompressOutcome outcome = decompress_stream_all(
                    dec, wrapped.data(), wrapped.size(), 19, 1024);
                CHECK(outcome.status == result::end_of_stream);
                CHECK(outcome.consumed == wrapped.size());
                CHECK(outcome.output == input);
            }
        }
    }

    for (const operation_descriptor* comp : stream_compress) {
        for (const std::vector<uint8_t>& input : inputs) {
            const std::vector<uint8_t> compressed = compress_stream_all(
                comp, input.empty() ? nullptr : input.data(), input.size(),
                6, 4096);
            for (const operation_descriptor* dec : oneshot_decompress_raw) {
                CHECK(decompress_oneshot_exact(
                    dec, compressed.data(), compressed.size(), input));
            }
            for (const operation_descriptor* dec : stream_decompress_raw) {
                const StreamDecompressOutcome outcome = decompress_stream_all(
                    dec, compressed.data(), compressed.size(), 23, 1024);
                CHECK(outcome.status == result::end_of_stream);
                CHECK(outcome.consumed == compressed.size());
                CHECK(outcome.output == input);
            }
        }
    }
}

operation_descriptor
make_operation(operation_kind kind,
               format fmt,
               uint64_t requirements,
               int min_level,
               int max_level,
               const void* ops)
{
    return operation_descriptor{
        { backend_abi_version, sizeof(operation_descriptor) },
        kind,
        fmt,
        requirements,
        min_level,
        max_level,
        ops
    };
}

provider_descriptor
make_provider(const char* name,
              const operation_descriptor* operations,
              size_t count,
              result (*init_once)(void),
              uint64_t implementation_id)
{
    return provider_descriptor{
        { backend_abi_version, sizeof(provider_descriptor) },
        name,
        operations,
        count,
        init_once,
        implementation_id
    };
}

void
restore_builtin_registry()
{
    reset_registry_for_tests();
    register_builtin_providers();
    CHECK(initialize() == result::ok);
}

uint32_t
stub_checksum_update(uint32_t value, const void*, size_t)
{
    return value;
}

result
stub_combine(uint32_t, uint32_t, uint64_t, uint32_t* out)
{
    if (out != nullptr) {
        *out = 1;
    }
    return result::ok;
}

result
stub_decompress_create(void** state, format)
{
    *state = nullptr;
    return result::unsupported;
}

result
stub_stream_compress_create(void** state, int)
{
    *state = nullptr;
    return result::unsupported;
}

result
stub_stream_decompress_create(void** state, format)
{
    *state = nullptr;
    return result::unsupported;
}

result
stub_decompress_oneshot(void*,
                        const uint8_t*,
                        size_t,
                        uint8_t*,
                        size_t,
                        size_t* consumed,
                        size_t* written)
{
    if (consumed != nullptr) {
        *consumed = 0;
    }
    if (written != nullptr) {
        *written = 0;
    }
    return result::unsupported;
}

result
stub_stream_compress(void*,
                     const uint8_t*,
                     size_t,
                     size_t* consumed,
                     uint8_t*,
                     size_t,
                     size_t* written,
                     flush_mode)
{
    if (consumed != nullptr) {
        *consumed = 0;
    }
    if (written != nullptr) {
        *written = 0;
    }
    return result::unsupported;
}

result
stub_stream_decompress(void*,
                       const uint8_t*,
                       size_t,
                       size_t* consumed,
                       uint8_t*,
                       size_t,
                       size_t* written,
                       bool)
{
    if (consumed != nullptr) {
        *consumed = 0;
    }
    if (written != nullptr) {
        *written = 0;
    }
    return result::unsupported;
}

result
stub_stream_reset(void*)
{
    return result::ok;
}

result
stub_stream_bound(const void*, size_t input_size, size_t* bound)
{
    if (bound != nullptr) {
        *bound = input_size + 64;
    }
    return result::ok;
}

const decompress_oneshot_ops kStubDecompressOneshotOps{
    stub_decompress_create,
    dummy_destroy,
    stub_decompress_oneshot
};

const compress_stream_ops kStubCompressStreamOps{
    stub_stream_compress_create,
    dummy_destroy,
    nullptr,
    nullptr,
    stub_stream_compress
};

const compress_stream_ops kStubCompressStreamResetOps{
    stub_stream_compress_create,
    dummy_destroy,
    stub_stream_reset,
    stub_stream_bound,
    stub_stream_compress
};

const decompress_stream_ops kStubDecompressStreamResetOps{
    stub_stream_decompress_create,
    dummy_destroy,
    stub_stream_reset,
    stub_stream_decompress
};

const crc32_ops kStubCrcOps{ stub_checksum_update };
const adler32_ops kStubAdlerOps{ stub_checksum_update };
const adler32_combine_ops kStubCombineOps{ stub_combine };

void
test_deterministic_selection()
{
    static const operation_descriptor ops_a[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const operation_descriptor ops_b[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const operation_descriptor ops_c[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const provider_descriptor provider_a =
        make_provider("A", ops_a, 1, nullptr, 200);
    static const provider_descriptor provider_b =
        make_provider("B", ops_b, 1, nullptr, 100);
    static const provider_descriptor provider_c =
        make_provider("C", ops_c, 1, nullptr, 50);

    selection_request request;
    request.kind = operation_kind::compress_oneshot;
    request.stream_format = format::raw;
    request.level = 6;
    const operation_descriptor* chosen = nullptr;

    reset_registry_for_tests();
    CHECK(register_provider(&provider_a, 10) == result::ok);
    CHECK(register_provider(&provider_b, 10) == result::ok);
    CHECK(register_provider(&provider_c, 5) == result::ok);
    // Duplicate registration of the same descriptor pointer is idempotent.
    CHECK(register_provider(&provider_a, 10) == result::ok);
    // A different descriptor claiming the same implementation_id is rejected.
    provider_descriptor duplicate_id = provider_a;
    duplicate_id.diagnostic_name = "A duplicate";
    CHECK(register_provider(&duplicate_id, 50) == result::invalid_data);
    CHECK(initialize() == result::ok);
    CHECK(enumerate_operations(operation_kind::compress_oneshot).size() == 3);

    // Selection is deterministic once initialize() has marked providers ready.
    for (int i = 0; i < 100; ++i) {
        chosen = nullptr;
        CHECK(select_operation(request, &chosen) == result::ok);
        CHECK(chosen == &ops_b[0]);
    }

    // Equal-priority tie breaks by lower implementation_id, not registration
    // order.
    reset_registry_for_tests();
    CHECK(register_provider(&provider_c, 5) == result::ok);
    CHECK(register_provider(&provider_b, 10) == result::ok);
    CHECK(register_provider(&provider_a, 10) == result::ok);
    CHECK(initialize() == result::ok);
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &ops_b[0]);

    // Higher priority wins regardless of implementation_id.
    reset_registry_for_tests();
    CHECK(register_provider(&provider_a, 10) == result::ok);
    CHECK(register_provider(&provider_c, 20) == result::ok);
    CHECK(initialize() == result::ok);
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &ops_c[0]);

    // Exact descriptor selection ignores priority and tie-breaking, but still
    // enforces all request constraints.
    request.exact = &ops_a[0];
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &ops_a[0]);
    request.level = 10;
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::unsupported);
    CHECK(chosen == nullptr);
    request.level = 6;
    request.stream_format = format::zlib;
    CHECK(select_operation(request, &chosen) == result::unsupported);
    request.stream_format = format::raw;
    request.required_capabilities = cap_stream_finish;
    CHECK(select_operation(request, &chosen) == result::unsupported);

    // Before initialization no provider is selectable or enumerated.
    reset_registry_for_tests();
    CHECK(register_provider(&provider_a, 10) == result::ok);
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::unsupported);
    CHECK(enumerate_operations(operation_kind::compress_oneshot).empty());

    restore_builtin_registry();
}

void
test_independent_operations_and_partial_providers()
{
    static const operation_descriptor p1_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps),
        make_operation(operation_kind::crc32_update, format::none,
                       0, 0, 0, &kStubCrcOps)
    };
    static const operation_descriptor p2_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps),
        make_operation(operation_kind::decompress_oneshot, format::raw,
                       0, 0, 0, &kStubDecompressOneshotOps),
        make_operation(operation_kind::adler32_update, format::none,
                       cap_checksum_thread_safe, 0, 0, &kStubAdlerOps),
        make_operation(operation_kind::adler32_combine, format::none,
                       cap_checksum_thread_safe, 0, 0, &kStubCombineOps)
    };
    static const operation_descriptor p3_ops[] = {
        make_operation(operation_kind::compress_stream, format::raw,
                       0, 0, 9, &kStubCompressStreamOps)
    };
    static const operation_descriptor p4_ops[] = {
        make_operation(operation_kind::decompress_stream, format::raw,
                       cap_stream_finish | cap_stream_reset, 0, 0,
                       &kStubDecompressStreamResetOps)
    };
    static const operation_descriptor p5_ops[] = {
        make_operation(operation_kind::compress_stream, format::raw,
                       cap_stream_none_flush | cap_stream_sync_flush
                           | cap_stream_finish | cap_stream_reset
                           | cap_stream_bound,
                       0, 9, &kStubCompressStreamResetOps)
    };
    static const provider_descriptor p1 =
        make_provider("partial-1", p1_ops, 2, nullptr, 401);
    static const provider_descriptor p2 =
        make_provider("partial-2", p2_ops, 4, nullptr, 402);
    static const provider_descriptor p3 =
        make_provider("partial-3", p3_ops, 1, nullptr, 403);
    static const provider_descriptor p4 =
        make_provider("partial-4", p4_ops, 1, nullptr, 404);
    static const provider_descriptor p5 =
        make_provider("partial-5", p5_ops, 1, nullptr, 405);

    auto select = [](operation_kind kind, format fmt, uint64_t required,
                     int level, const operation_descriptor* exact,
                     result* status) {
        selection_request request;
        request.kind = kind;
        request.stream_format = fmt;
        request.required_capabilities = required;
        request.level = level;
        request.exact = exact;
        const operation_descriptor* op = nullptr;
        *status = select_operation(request, &op);
        return op;
    };

    reset_registry_for_tests();
    CHECK(register_provider(&p3, 10) == result::ok);
    CHECK(register_provider(&p2, 20) == result::ok);
    CHECK(register_provider(&p1, 30) == result::ok);
    CHECK(register_provider(&p4, 5) == result::ok);
    CHECK(register_provider(&p5, 15) == result::ok);
    CHECK(initialize() == result::ok);

    result status = result::backend_error;
    // Each operation is selected independently from the highest-priority
    // provider that implements it.
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, 6,
                 nullptr, &status) == &p1_ops[0]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::crc32_update, format::none, 0, 0,
                 nullptr, &status) == &p1_ops[1]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::compress_stream, format::raw, 0, 6,
                 nullptr, &status) == &p5_ops[0]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::decompress_oneshot, format::raw, 0, 0,
                 nullptr, &status) == &p2_ops[1]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::adler32_update, format::none, 0, 0,
                 nullptr, &status) == &p2_ops[2]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::adler32_combine, format::none, 0, 0,
                 nullptr, &status) == &p2_ops[3]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::decompress_stream, format::raw,
                 cap_stream_finish | cap_stream_reset, 0, nullptr,
                 &status) == &p4_ops[0]);
    CHECK(status == result::ok);

    // Capability requirements are never silently downgraded.
    CHECK(select(operation_kind::compress_stream, format::raw,
                 cap_stream_finish | cap_stream_reset | cap_stream_bound, 6,
                 nullptr, &status) == &p5_ops[0]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::compress_stream, format::raw,
                 cap_stream_reset, 6, nullptr, &status) == &p5_ops[0]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::decompress_stream, format::raw,
                 cap_stream_bound, 0, nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::decompress_stream, format::raw,
                 cap_stream_finish | cap_stream_reset | 1ULL << 50, 0,
                 nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::adler32_combine, format::none,
                 cap_checksum_thread_safe, 0, nullptr, &status)
          == &p2_ops[3]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::crc32_update, format::none,
                 cap_checksum_thread_safe, 0, nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);

    // Missing operation kinds/formats and out-of-range levels fail cleanly.
    CHECK(select(operation_kind::decompress_stream, format::zlib,
                 cap_stream_finish, 0, nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::decompress_oneshot, format::zlib, 0, 0,
                 nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, 10,
                 nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, -1,
                 nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::compress_oneshot, format::zlib, 0, 6,
                 nullptr, &status) == nullptr);
    CHECK(status == result::unsupported);

    // Descriptor callback/capability mismatches are rejected for streaming
    // decompression as well.
    {
        operation_descriptor bad_dec = p4_ops[0];
        decompress_stream_ops ops =
            *static_cast<const decompress_stream_ops*>(p4_ops[0].ops);
        ops.reset = nullptr;
        bad_dec.ops = &ops;
        CHECK(validate_operation_descriptor(&bad_dec)
              != result::ok);
        operation_descriptor bad_comp = p5_ops[0];
        compress_stream_ops comp_ops =
            *static_cast<const compress_stream_ops*>(p5_ops[0].ops);
        comp_ops.bound = nullptr;
        bad_comp.ops = &comp_ops;
        CHECK(validate_operation_descriptor(&bad_comp)
              != result::ok);
    }

    // Exact selection cannot select an unregistered descriptor or violate a
    // capability/format constraint.
    operation_descriptor foreign_op = p2_ops[0];
    foreign_op.min_level = 3;
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, 6,
                 &foreign_op, &status) == nullptr);
    CHECK(status == result::unsupported);
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, 6,
                 &p2_ops[0], &status) == &p2_ops[0]);
    CHECK(status == result::ok);
    CHECK(select(operation_kind::compress_oneshot, format::raw, 0, 10,
                 &p2_ops[0], &status) == nullptr);
    CHECK(status == result::unsupported);

    restore_builtin_registry();
}

int g_bad_init_calls = 0;
int g_good_init_calls = 0;
int g_late_init_calls = 0;

result
counted_bad_init()
{
    ++g_bad_init_calls;
    return result::out_of_memory;
}

result
counted_good_init()
{
    ++g_good_init_calls;
    return result::ok;
}

result
counted_late_init()
{
    ++g_late_init_calls;
    return result::ok;
}

result
throwing_init()
{
    throw std::runtime_error("init failure");
}

void
test_registration_and_initialization_lifecycle()
{
    static const operation_descriptor bad_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const operation_descriptor good_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const operation_descriptor late_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kDummyOps)
    };
    static const provider_descriptor bad =
        make_provider("bad-init", bad_ops, 1, counted_bad_init, 501);
    static const provider_descriptor good =
        make_provider("good-init", good_ops, 1, counted_good_init, 502);
    static const provider_descriptor late =
        make_provider("late-init", late_ops, 1, counted_late_init, 503);

    g_bad_init_calls = 0;
    g_good_init_calls = 0;
    g_late_init_calls = 0;
    reset_registry_for_tests();
    CHECK(register_provider(&bad, 100) == result::ok);
    CHECK(register_provider(&good, 50) == result::ok);

    selection_request request;
    request.kind = operation_kind::compress_oneshot;
    request.stream_format = format::raw;
    request.level = 6;
    const operation_descriptor* chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::unsupported);

    // A failed provider is marked failed once and skipped; a valid lower
    // priority provider remains selectable.
    CHECK(initialize() == result::out_of_memory);
    CHECK(g_bad_init_calls == 1);
    CHECK(g_good_init_calls == 1);
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &good_ops[0]);
    request.exact = &bad_ops[0];
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::unsupported);
    CHECK(chosen == nullptr);
    request.exact = nullptr;
    const auto ready = enumerate_operations(operation_kind::compress_oneshot);
    CHECK(ready.size() == 1);
    CHECK(ready.front() == &good_ops[0]);

    // Repeated initialization does not rerun hooks and returns the first
    // initialization failure.
    CHECK(initialize() == result::out_of_memory);
    CHECK(g_bad_init_calls == 1);
    CHECK(g_good_init_calls == 1);

    // Registering a provider after initialize() leaves it uninitialized until
    // the next initialize() call; ready providers are not reinitialized.
    CHECK(register_provider(&late, 1) == result::ok);
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &good_ops[0]);
    CHECK(initialize() == result::out_of_memory);
    CHECK(g_late_init_calls == 1);
    CHECK(g_good_init_calls == 1);
    CHECK(enumerate_operations(operation_kind::compress_oneshot).size() == 2);
    CHECK(initialize() == result::out_of_memory);
    CHECK(g_late_init_calls == 1);

    // A throwing init hook is contained as backend_error and leaves the
    // provider unavailable without corrupting the registry.
    static const provider_descriptor throwing =
        make_provider("throwing-init", bad_ops, 1, throwing_init, 504);
    reset_registry_for_tests();
    CHECK(register_provider(&throwing, 100) == result::ok);
    CHECK(register_provider(&good, 50) == result::ok);
    g_good_init_calls = 0;
    CHECK(initialize() == result::backend_error);
    CHECK(g_good_init_calls == 1);
    chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::ok);
    CHECK(chosen == &good_ops[0]);
    request.exact = &bad_ops[0];
    CHECK(select_operation(request, &chosen) == result::unsupported);

    // Successful initialization is idempotent.
    reset_registry_for_tests();
    CHECK(register_provider(&good, 50) == result::ok);
    g_good_init_calls = 0;
    CHECK(initialize() == result::ok);
    CHECK(initialize() == result::ok);
    CHECK(g_good_init_calls == 1);

    restore_builtin_registry();
}

struct TrackedStreamState
{
    int level{ 0 };
};

int g_stream_creates = 0;
int g_stream_destroys = 0;
int g_stream_resets = 0;
int g_create_limit = -1;
bool g_reset_fails = false;

result
tracked_stream_create(void** state, int level)
{
    if (state == nullptr) {
        return result::invalid_data;
    }
    *state = nullptr;
    ++g_stream_creates;
    if (level < 0 || level > 9) {
        return result::unsupported;
    }
    if (g_create_limit >= 0 && g_stream_creates > g_create_limit) {
        return result::out_of_memory;
    }
    auto* value = new (std::nothrow) TrackedStreamState{ level };
    if (value == nullptr) {
        return result::out_of_memory;
    }
    *state = value;
    return result::ok;
}

void
tracked_stream_destroy(void* state)
{
    if (state != nullptr) {
        ++g_stream_destroys;
        delete static_cast<TrackedStreamState*>(state);
    }
}

result
tracked_stream_reset(void* state)
{
    ++g_stream_resets;
    if (state == nullptr) {
        return result::invalid_data;
    }
    if (g_reset_fails) {
        return result::backend_error;
    }
    return result::ok;
}

result
tracked_compress_oneshot(void*,
                         const uint8_t*,
                         size_t,
                         size_t* consumed,
                         uint8_t*,
                         size_t,
                         size_t* written,
                         size_t* required)
{
    if (consumed != nullptr) {
        *consumed = 0;
    }
    if (written != nullptr) {
        *written = 0;
    }
    if (required != nullptr) {
        *required = 0;
    }
    return result::unsupported;
}

const compress_oneshot_ops kTrackedOneShotCompressOps{
    tracked_stream_create,
    tracked_stream_destroy,
    tracked_compress_oneshot
};

result
tracked_decompress_create(void** state, format)
{
    return tracked_stream_create(state, 0);
}

const decompress_stream_ops kTrackedDecompressStreamOps{
    tracked_decompress_create,
    tracked_stream_destroy,
    tracked_stream_reset,
    stub_stream_decompress
};

const decompress_stream_ops kTrackedDecompressStreamNoResetOps{
    tracked_decompress_create,
    tracked_stream_destroy,
    nullptr,
    stub_stream_decompress
};

const compress_stream_ops kTrackedCompressStreamOps{
    tracked_stream_create,
    tracked_stream_destroy,
    tracked_stream_reset,
    nullptr,
    stub_stream_compress
};

const compress_stream_ops kTrackedCompressStreamNoResetOps{
    tracked_stream_create,
    tracked_stream_destroy,
    nullptr,
    nullptr,
    stub_stream_compress
};

void
test_state_ownership_and_reset_fallback()
{
    static const operation_descriptor reset_ops[] = {
        make_operation(operation_kind::compress_stream, format::raw,
                       cap_stream_reset, 0, 9, &kTrackedCompressStreamOps)
    };
    static const operation_descriptor noreset_ops[] = {
        make_operation(operation_kind::compress_stream, format::raw,
                       0, 0, 9, &kTrackedCompressStreamNoResetOps)
    };
    static const operation_descriptor decomp_reset_ops[] = {
        make_operation(operation_kind::decompress_stream, format::raw,
                       cap_stream_reset, 0, 0,
                       &kTrackedDecompressStreamOps)
    };
    static const operation_descriptor decomp_noreset_ops[] = {
        make_operation(operation_kind::decompress_stream, format::raw,
                       0, 0, 0,
                       &kTrackedDecompressStreamNoResetOps)
    };
    static const operation_descriptor oneshot_ops[] = {
        make_operation(operation_kind::compress_oneshot, format::raw,
                       0, 0, 9, &kTrackedOneShotCompressOps)
    };
    static const provider_descriptor reset_provider =
        make_provider("tracked-reset", reset_ops, 1, nullptr, 601);
    static const provider_descriptor noreset_provider =
        make_provider("tracked-noreset", noreset_ops, 1, nullptr, 602);
    static const provider_descriptor decomp_provider =
        make_provider("tracked-decomp", decomp_reset_ops, 1, nullptr, 603);
    static const provider_descriptor oneshot_provider =
        make_provider("tracked-oneshot", oneshot_ops, 1, nullptr, 604);
    static const provider_descriptor decomp_noreset_provider =
        make_provider("tracked-decomp-noreset", decomp_noreset_ops, 1,
                      nullptr, 605);

    static_assert(!std::is_copy_constructible_v<pibp::OneShotCompressor>);
    static_assert(!std::is_copy_assignable_v<pibp::OneShotCompressor>);
    static_assert(!std::is_move_constructible_v<pibp::OneShotCompressor>);
    static_assert(!std::is_move_assignable_v<pibp::OneShotCompressor>);
    static_assert(!std::is_copy_constructible_v<pibp::StreamCompressor>);
    static_assert(!std::is_copy_assignable_v<pibp::StreamCompressor>);
    static_assert(!std::is_move_constructible_v<pibp::StreamCompressor>);
    static_assert(!std::is_move_assignable_v<pibp::StreamCompressor>);
    static_assert(!std::is_copy_constructible_v<pibp::OneShotDecompressor>);
    static_assert(!std::is_copy_assignable_v<pibp::OneShotDecompressor>);
    static_assert(!std::is_move_constructible_v<pibp::OneShotDecompressor>);
    static_assert(!std::is_move_assignable_v<pibp::OneShotDecompressor>);
    static_assert(!std::is_copy_constructible_v<pibp::StreamDecompressor>);
    static_assert(!std::is_copy_assignable_v<pibp::StreamDecompressor>);
    static_assert(!std::is_move_constructible_v<pibp::StreamDecompressor>);
    static_assert(!std::is_move_assignable_v<pibp::StreamDecompressor>);

    auto reset_counters = []() {
        g_stream_creates = 0;
        g_stream_destroys = 0;
        g_stream_resets = 0;
        g_create_limit = -1;
        g_reset_fails = false;
    };

    // Failed state creation does not leave a state to destroy.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&reset_provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    g_create_limit = 0;
    bool threw = false;
    try {
        pibp::StreamCompressor compressor(6, cap_stream_reset);
        (void)compressor;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(g_stream_creates == 1);
    CHECK(g_stream_destroys == 0);

    // Repeated create/destroy cycles destroy every state exactly once.
    reset_counters();
    for (int i = 0; i < 50; ++i) {
        pibp::StreamCompressor compressor(6, cap_stream_reset);
        CHECK(compressor.reset() == result::ok);
    }
    CHECK(g_stream_creates == 50);
    CHECK(g_stream_destroys == 50);
    CHECK(g_stream_resets == 50);

    // Failed reset returns the error and the wrapper still destroys the state
    // once on scope exit.
    reset_counters();
    g_reset_fails = true;
    {
        pibp::StreamCompressor compressor(6, cap_stream_reset);
        CHECK(compressor.reset() == result::backend_error);
        CHECK(g_stream_resets == 1);
        CHECK(g_stream_destroys == 0);
    }
    CHECK(g_stream_creates == 1);
    CHECK(g_stream_destroys == 1);

    // Without reset support the wrapper recreates its state.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&noreset_provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    {
        pibp::StreamCompressor compressor(6, 0);
        CHECK(compressor.bound(10, nullptr) == result::unsupported);
        size_t bound = 0;
        CHECK(compressor.bound(10, &bound) == result::unsupported);
        CHECK(compressor.reset() == result::ok);
        CHECK(g_stream_creates == 2);
        CHECK(g_stream_destroys == 1);
        CHECK(g_stream_resets == 0);
    }
    CHECK(g_stream_destroys == 2);

    // Recreate failure reports out_of_memory, leaves no dangling state, and
    // the destructor does not destroy the already-destroyed old state.
    reset_counters();
    g_create_limit = 1;
    {
        pibp::StreamCompressor compressor(6, 0);
        CHECK(compressor.reset() == result::out_of_memory);
        CHECK(g_stream_creates == 2);
        CHECK(g_stream_destroys == 1);
    }
    CHECK(g_stream_destroys == 1);

    // Decompressor reset failures and destructor cleanup behave identically.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&decomp_provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    g_reset_fails = true;
    {
        pibp::StreamDecompressor decompressor(
            format::raw, cap_stream_reset);
        CHECK(decompressor.reset() == result::backend_error);
        CHECK(g_stream_resets == 1);
    }
    CHECK(g_stream_creates == 1);
    CHECK(g_stream_destroys == 1);

    // Decompressor without reset support also recreates its state and cleans
    // up correctly when recreation fails.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&decomp_noreset_provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    {
        pibp::StreamDecompressor decompressor(format::raw, 0);
        CHECK(decompressor.reset() == result::ok);
        CHECK(g_stream_creates == 2);
        CHECK(g_stream_destroys == 1);
    }
    CHECK(g_stream_destroys == 2);
    reset_counters();
    g_create_limit = 1;
    {
        pibp::StreamDecompressor decompressor(format::raw, 0);
        CHECK(decompressor.reset() == result::out_of_memory);
        CHECK(g_stream_creates == 2);
        CHECK(g_stream_destroys == 1);
    }
    CHECK(g_stream_destroys == 1);

    // One-shot wrapper creation failure propagates and creates no state.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&oneshot_provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    g_create_limit = 0;
    threw = false;
    try {
        pibp::OneShotCompressor compressor(6);
        (void)compressor;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(g_stream_creates == 1);
    CHECK(g_stream_destroys == 0);

    reset_counters();
    {
        pibp::OneShotCompressor compressor(6);
        CHECK(g_stream_destroys == 0);
    }
    CHECK(g_stream_creates == 1);
    CHECK(g_stream_destroys == 1);

    // Unsupported wrapper requirements throw before selecting any provider.
    reset_counters();
    reset_registry_for_tests();
    CHECK(register_provider(&providers::checksum_fallback, 10) == result::ok);
    CHECK(initialize() == result::ok);
    threw = false;
    try {
        pibp::StreamCompressor compressor(6, 0);
        (void)compressor;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        pibp::OneShotDecompressor decoder(format::raw);
        (void)decoder;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);

    restore_builtin_registry();

    // Real providers reject invalid levels through the same error path.
    threw = false;
    try {
        pibp::OneShotCompressor compressor(-1);
        (void)compressor;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        pibp::StreamCompressor compressor(99, cap_stream_finish);
        (void)compressor;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

void
test_checksum_fallback_independence()
{
    const auto saved_crc = matching_operations(
        operation_kind::crc32_update, format::none);
    const auto saved_adler = matching_operations(
        operation_kind::adler32_update, format::none);
    const auto saved_combine = matching_operations(
        operation_kind::adler32_combine, format::none);
    CHECK(!saved_crc.empty());
    CHECK(!saved_adler.empty());
    CHECK(!saved_combine.empty());

    const uint8_t known[] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
    const std::vector<uint8_t> large = make_pattern(256U * 1024U, 41);

    reset_registry_for_tests();
    CHECK(register_provider(&providers::checksum_fallback, 10) == result::ok);
    CHECK(initialize() == result::ok);

    // Only checksum operations are available; DEFLATE operations stay absent.
    selection_request request;
    request.kind = operation_kind::compress_oneshot;
    request.stream_format = format::raw;
    request.level = 6;
    const operation_descriptor* chosen = nullptr;
    CHECK(select_operation(request, &chosen) == result::unsupported);
    CHECK(enumerate_operations(operation_kind::compress_oneshot).empty());

    const operation_descriptor* crc_op =
        select_for(operation_kind::crc32_update, format::none);
    const operation_descriptor* adler_op =
        select_for(operation_kind::adler32_update, format::none);
    const operation_descriptor* combine_op =
        select_for(operation_kind::adler32_combine, format::none);
    CHECK(crc_op != nullptr);
    CHECK(adler_op != nullptr);
    CHECK(combine_op != nullptr);
    const auto* crc = static_cast<const crc32_ops*>(crc_op->ops);
    const auto* adler = static_cast<const adler32_ops*>(adler_op->ops);
    const auto* combine =
        static_cast<const adler32_combine_ops*>(combine_op->ops);

    CHECK(crc->update(0, nullptr, 0) == 0);
    CHECK(crc->update(0, known, sizeof(known)) == 0xCBF43926U);
    CHECK(adler->update(0, nullptr, 0) == 1U);
    CHECK(adler->update(0, known, sizeof(known)) == 0x091E01DEU);

    // Fallback results match every accelerated implementation exactly.
    for (const operation_descriptor* op : saved_crc) {
        const auto* other = static_cast<const crc32_ops*>(op->ops);
        for (const uint8_t* input : { known, large.data() }) {
            const size_t size =
                input == known ? sizeof(known) : large.size();
            CHECK(crc->update(0, input, size)
                  == other->update(0, input, size));
            const uint32_t half = other->update(0, input, size / 2);
            CHECK(crc->update(crc->update(0, input, size / 2),
                              input + size / 2, size - size / 2)
                  == other->update(half, input + size / 2, size - size / 2));
        }
    }
    for (const operation_descriptor* op : saved_adler) {
        const auto* other = static_cast<const adler32_ops*>(op->ops);
        for (const uint8_t* input : { known, large.data() }) {
            const size_t size =
                input == known ? sizeof(known) : large.size();
            CHECK(adler->update(1, input, size)
                  == other->update(1, input, size));
            const uint32_t half = other->update(1, input, size / 2);
            CHECK(adler->update(adler->update(1, input, size / 2),
                                input + size / 2, size - size / 2)
                  == other->update(half, input + size / 2, size - size / 2));
        }
    }

    const uint32_t first_sum = adler->update(1, large.data(), 12345);
    const uint32_t second_sum =
        adler->update(1, large.data() + 12345, large.size() - 12345);
    const uint64_t lengths[] = {
        0,
        1,
        65521ULL,
        (1ULL << 32) + 7ULL,
        std::numeric_limits<uint64_t>::max()
    };
    for (const operation_descriptor* op : saved_combine) {
        const auto* other =
            static_cast<const adler32_combine_ops*>(op->ops);
        for (uint64_t length : lengths) {
            uint32_t expected = 0;
            uint32_t actual = 0;
            CHECK(other->combine(first_sum, second_sum, length, &expected)
                  == result::ok);
            CHECK(combine->combine(first_sum, second_sum, length, &actual)
                  == result::ok);
            CHECK(actual == expected);
        }
    }

    // Concurrent fallback calls are independent and race-free.
    const uint32_t expected_crc = crc->update(0, large.data(), large.size());
    const uint32_t expected_adler =
        adler->update(1, large.data(), large.size());
    std::atomic<bool> failed{ false };
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            try {
                for (int iteration = 0; iteration < 50; ++iteration) {
                    const uint32_t split =
                        static_cast<uint32_t>((t * 4096 + iteration * 257)
                                              % large.size());
                    const uint32_t first_crc =
                        crc->update(0, large.data(), split);
                    const uint32_t total_crc =
                        crc->update(first_crc, large.data() + split,
                                    large.size() - split);
                    const uint32_t first_adler =
                        adler->update(1, large.data(), split);
                    const uint32_t total_adler =
                        adler->update(first_adler, large.data() + split,
                                      large.size() - split);
                    if (total_crc != expected_crc
                        || total_adler != expected_adler) {
                        failed.store(true);
                    }
                    uint32_t combined = 0;
                    if (combine->combine(first_adler, total_adler,
                                         large.size() - split, &combined)
                        != result::ok) {
                        failed.store(true);
                    }
                }
            } catch (...) {
                failed.store(true);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(!failed.load());

    restore_builtin_registry();
}

void
test_checksum_cache_refresh()
{
    static const operation_descriptor ops[] = {
        make_operation(operation_kind::crc32_update, format::none,
                       cap_checksum_thread_safe, 0, 0, &kStubCrcOps),
        make_operation(operation_kind::adler32_update, format::none,
                       cap_checksum_thread_safe, 0, 0, &kStubAdlerOps),
        make_operation(operation_kind::adler32_combine, format::none,
                       cap_checksum_thread_safe, 0, 0, &kStubCombineOps)
    };
    static const provider_descriptor provider =
        make_provider("stub checksums", ops, 3, nullptr, 999);

    const uint8_t data[] = { 1, 2, 3, 4 };
    restore_builtin_registry();
    (void)pibp::checksum_crc32(0, data, sizeof(data));
    (void)pibp::checksum_adler32(1, data, sizeof(data));

    reset_registry_for_tests();
    CHECK(register_provider(&provider, 10) == result::ok);
    CHECK(initialize() == result::ok);
    CHECK(pibp::checksum_crc32(123, data, sizeof(data)) == 123);
    CHECK(pibp::checksum_adler32(456, data, sizeof(data)) == 456);
    CHECK(pibp::checksum_adler32_combine(1, 2, 3) == 1);
    restore_builtin_registry();
}

void
test_concurrent_contexts()
{
    restore_builtin_registry();
    const auto crc_op = select_for(operation_kind::crc32_update, format::none);
    const auto adler_op =
        select_for(operation_kind::adler32_update, format::none);
    const auto* crc = static_cast<const crc32_ops*>(crc_op->ops);
    const auto* adler = static_cast<const adler32_ops*>(adler_op->ops);

    const bool have_streaming = !matching_operations(
        operation_kind::compress_stream, format::raw,
        cap_stream_finish, 6).empty() && !matching_operations(
        operation_kind::decompress_stream, format::raw,
        cap_stream_finish, 0).empty();
    std::atomic<bool> failed{ false };
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            try {
                const std::vector<uint8_t> input =
                    make_pattern(8192, static_cast<uint32_t>(100 + t));
                for (int iteration = 0; iteration < 8; ++iteration) {
                    CHECK(initialize() == result::ok);
                    // Concurrent selection returns a stable descriptor.
                    const operation_descriptor* comp = nullptr;
                    selection_request request;
                    request.kind = operation_kind::compress_oneshot;
                    request.stream_format = format::raw;
                    request.level = 6;
                    CHECK(select_operation(request, &comp) == result::ok);
                    CHECK(comp != nullptr);
                    CHECK(select_operation(request, &comp) == result::ok);

                    {
                        pibp::OneShotCompressor compressor(6);
                        size_t consumed = 0;
                        size_t written = 0;
                        size_t required = 0;
                        CHECK(compressor.compress(
                                  input.data(), input.size(), &consumed,
                                  nullptr, 0, &written, &required)
                              == result::need_output);
                        CHECK(consumed <= input.size());
                        CHECK(required > 0);
                        std::vector<uint8_t> output(
                            std::max<size_t>(required, input.size() + 64));
                        CHECK(compressor.compress(
                                  input.data(), input.size(), &consumed,
                                  output.data(), output.size(), &written,
                                  nullptr)
                              == result::ok);
                        CHECK(consumed == input.size());
                        output.resize(written);

                        pibp::OneShotDecompressor decompressor(format::raw);
                        std::vector<uint8_t> decoded(input.size());
                        size_t decoded_consumed = 0;
                        size_t decoded_written = 0;
                        CHECK(decompressor.decompress(
                                  output.data(), output.size(),
                                  decoded.data(), decoded.size(),
                                  &decoded_consumed, &decoded_written)
                              == result::ok);
                        CHECK(decoded_consumed == output.size());
                        CHECK(decoded_written == input.size());
                        CHECK(decoded == input);
                    }

                    if (have_streaming && iteration < 2) {
                        // Mixed streaming contexts with partial output.
                        pibp::StreamCompressor compressor(
                            6, cap_stream_finish);
                        std::vector<uint8_t> streamed;
                        size_t offset = 0;
                        bool complete = false;
                        size_t iterations = 0;
                        while (!complete) {
                            CHECK(++iterations < 100000);
                            std::array<uint8_t, 127> chunk{};
                            size_t consumed = 0;
                            size_t written = 0;
                            const size_t remaining = input.size() - offset;
                            const result status = compressor.compress(
                                offset == input.size() ? nullptr
                                                       : input.data() + offset,
                                remaining, &consumed, chunk.data(),
                                chunk.size(), &written, flush_mode::finish);
                            CHECK(consumed <= remaining);
                            offset += consumed;
                            streamed.insert(
                                streamed.end(), chunk.begin(),
                                chunk.begin()
                                    + static_cast<std::ptrdiff_t>(written));
                            if (status == result::end_of_stream) {
                                complete = true;
                            } else {
                                CHECK(status == result::need_output);
                            }
                        }
                        CHECK(offset == input.size());

                        pibp::StreamDecompressor decompressor(
                            format::raw, cap_stream_finish);
                        std::vector<uint8_t> decoded;
                        size_t input_offset = 0;
                        size_t iterations2 = 0;
                        for (;;) {
                            CHECK(++iterations2 < 1000000);
                            std::array<uint8_t, 113> chunk{};
                            size_t consumed = 0;
                            size_t written = 0;
                            const bool finish =
                                input_offset == streamed.size();
                            const size_t capacity =
                                finish ? 0 : streamed.size() - input_offset;
                            const uint8_t* source =
                                capacity != 0 ? streamed.data() + input_offset
                                              : nullptr;
                            const result status = decompressor.decompress(
                                source, capacity, &consumed, chunk.data(),
                                chunk.size(), &written, finish);
                            input_offset += consumed;
                            decoded.insert(
                                decoded.end(), chunk.begin(),
                                chunk.begin()
                                    + static_cast<std::ptrdiff_t>(written));
                            if (status == result::end_of_stream) {
                                break;
                            }
                            CHECK(status == result::need_input
                                  || status == result::need_output);
                        }
                        CHECK(decoded == input);
                    }

                    const uint32_t crc_value =
                        crc->update(0, input.data(), input.size());
                    const uint32_t adler_value =
                        adler->update(1, input.data(), input.size());
                    CHECK(crc_value
                          == pibp::checksum_crc32(
                              0, input.data(), input.size()));
                    CHECK(adler_value
                          == pibp::checksum_adler32(
                              1, input.data(), input.size()));
                }
            } catch (...) {
                failed.store(true);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(!failed.load());
}

std::vector<uint8_t>
read_binary_file(const std::filesystem::path& path)
{
    FILE* file = std::fopen(path.string().c_str(), "rb");
    CHECK(file != nullptr);
    CHECK(std::fseek(file, 0, SEEK_END) == 0);
    const long length = std::ftell(file);
    CHECK(length >= 0);
    CHECK(std::fseek(file, 0, SEEK_SET) == 0);
    std::vector<uint8_t> data(static_cast<size_t>(length));
    if (!data.empty()) {
        CHECK(std::fread(data.data(), 1, data.size(), file) == data.size());
    }
    std::fclose(file);
    return data;
}

void
write_binary_file(const std::filesystem::path& path,
                  const std::vector<uint8_t>& data)
{
    FILE* file = std::fopen(path.string().c_str(), "wb");
    CHECK(file != nullptr);
    if (!data.empty()) {
        CHECK(std::fwrite(data.data(), 1, data.size(), file) == data.size());
    }
    CHECK(std::fclose(file) == 0);
}

void
emit_cross_provider_artifacts(const std::filesystem::path& directory)
{
    CHECK(initialize() == result::ok);
    std::filesystem::create_directories(directory);
    const std::vector<uint8_t> small = {
        'c', 'r', 'o', 's', 's', '-', 'b', 'u', 'i', 'l', 'd', ' ',
        'z', 'l', 'i', 'b', ' ', 'i', 'n', 't', 'e', 'r', 'o', 'p'
    };
    const std::vector<uint8_t> large = make_pattern(96U * 1024U, 31);
    const std::vector<uint8_t> samples[] = {
        std::vector<uint8_t>{}, small, large
    };
    const auto oneshot_ops = matching_operations(
        operation_kind::compress_oneshot, format::raw);
    const auto stream_ops = matching_operations(
        operation_kind::compress_stream, format::raw,
        cap_stream_finish, 6);
    size_t emitted = 0;
    for (size_t operation_index = 0;
         operation_index < oneshot_ops.size(); ++operation_index) {
        for (size_t sample_index = 0; sample_index < 3; ++sample_index) {
            const std::vector<uint8_t>& sample = samples[sample_index];
            const std::vector<uint8_t> raw = compress_oneshot(
                oneshot_ops[operation_index],
                sample.empty() ? nullptr : sample.data(), sample.size());
            const std::filesystem::path base =
                directory / ("oneshot_" + std::to_string(operation_index)
                             + "_" + std::to_string(sample_index));
            write_binary_file(base.string() + ".raw", raw);
            write_binary_file(
                base.string() + ".zlib",
                wrap_zlib(raw, sample.empty() ? nullptr : sample.data(),
                          sample.size()));
            ++emitted;
        }
    }
    for (size_t operation_index = 0;
         operation_index < stream_ops.size(); ++operation_index) {
        for (size_t sample_index = 0; sample_index < 3; ++sample_index) {
            const std::vector<uint8_t>& sample = samples[sample_index];
            const std::vector<uint8_t> raw = compress_stream_all(
                stream_ops[operation_index],
                sample.empty() ? nullptr : sample.data(), sample.size(), 6,
                4096);
            const std::filesystem::path base =
                directory / ("stream_" + std::to_string(operation_index)
                             + "_" + std::to_string(sample_index));
            write_binary_file(base.string() + ".raw", raw);
            write_binary_file(
                base.string() + ".zlib",
                wrap_zlib(raw, sample.empty() ? nullptr : sample.data(),
                          sample.size()));
            ++emitted;
        }
    }
    std::printf("emitted %zu cross-provider artifacts\n", emitted);
}

void
verify_cross_provider_artifacts(const std::filesystem::path& directory)
{
    CHECK(initialize() == result::ok);
    const std::vector<uint8_t> small = {
        'c', 'r', 'o', 's', 's', '-', 'b', 'u', 'i', 'l', 'd', ' ',
        'z', 'l', 'i', 'b', ' ', 'i', 'n', 't', 'e', 'r', 'o', 'p'
    };
    const std::vector<uint8_t> large = make_pattern(96U * 1024U, 31);
    const std::vector<uint8_t> samples[] = {
        std::vector<uint8_t>{}, small, large
    };
    const auto raw_oneshot = matching_operations(
        operation_kind::decompress_oneshot, format::raw);
    const auto zlib_oneshot = matching_operations(
        operation_kind::decompress_oneshot, format::zlib);
    const auto raw_stream = matching_operations(
        operation_kind::decompress_stream, format::raw,
        cap_stream_finish, 0);
    const auto zlib_stream = matching_operations(
        operation_kind::decompress_stream, format::zlib,
        cap_stream_finish, 0);
    size_t verified = 0;
    for (const char* prefix : { "oneshot_", "stream_" }) {
        for (size_t operation_index = 0; operation_index < 16;
             ++operation_index) {
            for (size_t sample_index = 0; sample_index < 3; ++sample_index) {
                const std::filesystem::path base =
                    directory / (std::string(prefix)
                                 + std::to_string(operation_index) + "_"
                                 + std::to_string(sample_index));
                const std::filesystem::path raw_path = base.string() + ".raw";
                if (!std::filesystem::exists(raw_path)) {
                    continue;
                }
                const std::vector<uint8_t>& expected = samples[sample_index];
                const std::vector<uint8_t> raw = read_binary_file(raw_path);
                for (const operation_descriptor* op : raw_oneshot) {
                    CHECK(decompress_oneshot_exact(
                        op, raw.empty() ? nullptr : raw.data(), raw.size(),
                        expected));
                }
                for (const operation_descriptor* op : raw_stream) {
                    const StreamDecompressOutcome outcome =
                        decompress_stream_all(
                            op, raw.empty() ? nullptr : raw.data(), raw.size(),
                            4096, 4096);
                    CHECK(outcome.status == result::end_of_stream);
                    CHECK(outcome.consumed == raw.size());
                    CHECK(outcome.output == expected);
                }
                const std::vector<uint8_t> wrapped =
                    read_binary_file(base.string() + ".zlib");
                for (const operation_descriptor* op : zlib_oneshot) {
                    CHECK(decompress_oneshot_exact(
                        op, wrapped.empty() ? nullptr : wrapped.data(),
                        wrapped.size(), expected));
                }
                for (const operation_descriptor* op : zlib_stream) {
                    const StreamDecompressOutcome outcome =
                        decompress_stream_all(
                            op, wrapped.empty() ? nullptr : wrapped.data(),
                            wrapped.size(), 4096, 4096);
                    CHECK(outcome.status == result::end_of_stream);
                    CHECK(outcome.consumed == wrapped.size());
                    CHECK(outcome.output == expected);
                }
                ++verified;
            }
        }
    }
    CHECK(verified != 0);
    std::printf("verified %zu cross-provider artifact sets\n", verified);
}

}  // namespace

int
main(int argc, char** argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--emit-artifacts") == 0) {
        emit_cross_provider_artifacts(argv[2]);
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "--verify-artifacts") == 0) {
        verify_cross_provider_artifacts(argv[2]);
        return 0;
    }
    CHECK(initialize() == result::ok);
    test_checksum_vectors();
    test_selection_and_validation();
    test_multiple_implementations_per_provider();
    test_oneshot_compression_and_decompression();
    test_streaming_compression();
    test_streaming_decompression();
    test_cross_provider_interoperability();
    test_deterministic_selection();
    test_independent_operations_and_partial_providers();
    test_registration_and_initialization_lifecycle();
    test_state_ownership_and_reset_fallback();
    test_checksum_fallback_independence();
    test_checksum_cache_refresh();
    test_concurrent_contexts();
    std::puts("deflate backend tests passed");
    return 0;
}
