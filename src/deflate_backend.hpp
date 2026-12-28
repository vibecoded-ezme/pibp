#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pibp::deflate
{
// ---------------------------------------------------------------------------
// Generic result and operation parameters
// ---------------------------------------------------------------------------

enum class result : uint8_t
{
    ok = 0,
    need_input,
    need_output,
    end_of_stream,
    invalid_data,
    incomplete,
    unsupported,
    out_of_memory,
    backend_error
};

enum class format : uint8_t
{
    none = 0,
    raw,
    zlib
};

enum class flush_mode : uint8_t
{
    none = 0,
    sync,
    finish
};

enum class operation_kind : uint32_t
{
    compress_oneshot = 1,
    compress_stream = 2,
    decompress_oneshot = 3,
    decompress_stream = 4,
    crc32_update = 5,
    adler32_update = 6,
    adler32_combine = 7
};

// Operation family capability bits.  Bits are allocated per family; unknown
// bits are reserved for future operation variants.
constexpr uint64_t cap_stream_none_flush = 1ULL << 0;
constexpr uint64_t cap_stream_sync_flush = 1ULL << 1;
constexpr uint64_t cap_stream_finish = 1ULL << 2;
constexpr uint64_t cap_stream_reset = 1ULL << 3;
constexpr uint64_t cap_stream_bound = 1ULL << 4;
constexpr uint64_t cap_checksum_thread_safe = 1ULL << 5;

// ---------------------------------------------------------------------------
// Stream contracts
//
// Compression (compress_stream):
// - Input and output may be processed partially; *input_consumed and
//   *output_written report progress from the current call.
// - flush_mode::none consumes available input without forcing a block
//   boundary.  It returns ok when all supplied input was consumed and output
//   capacity was not exhausted, or need_output if the caller must supply more
//   output space.
// - For any flush mode, a need_output result leaves the call pending.  The
//   caller resumes with the same flush_mode and the unconsumed input (which
//   may be empty); the unconsumed bytes may be moved to a different caller
//   buffer, but the resumed call's input must cover every byte still held by
//   the stream.  Issuing a different flush mode while a call is pending is an
//   invalid state transition.
// - flush_mode::sync consumes all supplied input and then emits one complete
//   sync-flush boundary.  The request stays pending across need_output calls
//   and returns ok when the boundary is complete.
// - flush_mode::finish consumes all supplied input and emits the final block.
//   It returns end_of_stream when the stream is complete, or need_output while
//   output capacity is insufficient.  A completed stream must be reset or
//   destroyed before reuse.
// - Only need_output and normal progress (ok) preserve a resumable state.
//   invalid state transitions and backend errors poison the stream until reset.
//
// Decompression (decompress_stream):
// - Input and output may be processed partially; *input_consumed and
//   *output_written report progress from the current call.  A resumed call
//   supplies input beginning at the first byte not yet reported consumed (the
//   bytes may be moved to a different caller buffer, but the call's input must
//   cover every byte still held by the stream).
// - need_input: all available input was consumed and more input is required.
// - need_output: output capacity was exhausted while more output is pending.
// - end_of_stream: a complete stream was decoded and validated.  Unconsumed
//   input remains visible through *input_consumed for trailing-data checks.
// - finish == true tells the decoder that no additional input will arrive.
//   Repeated calls with empty input and finish == true continue draining
//   pending output.  If the stream ends without completion, the result is
//   incomplete.
// - invalid_data, incomplete, and backend errors poison the stream until
//   reset.  need_input, need_output, ok, and end_of_stream leave state
//   resumable; after end_of_stream the stream is complete and must be reset or
//   destroyed before reuse.
//
// One-shot compression reports consumed input and written output.  It returns
// need_output if capacity is insufficient; *required is set to a sufficient
// size when the backend can compute it.
//
// One-shot decompression reports consumed input and written output on ok.
// On need_output, counts are provider-dependent (zero when the backend cannot
// determine partial progress) and partially written output is unspecified;
// callers enforcing exact-size semantics must retry and require ok with exact
// consumed/written sizes.
//
// Checksum update functions are stateless incremental operations.  CRC-32
// starts at 0; Adler-32 starts at 1 (0 is also accepted as the initial value).
// An Adler-32 combine operation combines two checksums given the uncompressed
// length of the second segment.
// ---------------------------------------------------------------------------

constexpr uint32_t backend_abi_version = 2;

struct descriptor_header
{
    uint32_t abi_version;
    uint32_t struct_size;
};

struct compress_oneshot_ops
{
    result (*create)(void** state, int level);
    void (*destroy)(void* state);
    result (*compress)(void* state,
                       const uint8_t* input,
                       size_t input_size,
                       size_t* input_consumed,
                       uint8_t* output,
                       size_t output_capacity,
                       size_t* output_written,
                       size_t* required);
};

struct compress_stream_ops
{
    result (*create)(void** state, int level);
    void (*destroy)(void* state);
    result (*reset)(void* state);
    result (*bound)(const void* state, size_t input_size, size_t* bound);
    result (*compress)(void* state,
                       const uint8_t* input,
                       size_t input_size,
                       size_t* input_consumed,
                       uint8_t* output,
                       size_t output_capacity,
                       size_t* output_written,
                       flush_mode flush);
};

struct decompress_oneshot_ops
{
    result (*create)(void** state, format stream_format);
    void (*destroy)(void* state);
    result (*decompress)(void* state,
                         const uint8_t* input,
                         size_t input_size,
                         uint8_t* output,
                         size_t output_capacity,
                         size_t* input_consumed,
                         size_t* output_written);
};

struct decompress_stream_ops
{
    result (*create)(void** state, format stream_format);
    void (*destroy)(void* state);
    result (*reset)(void* state);
    result (*decompress)(void* state,
                         const uint8_t* input,
                         size_t input_capacity,
                         size_t* input_consumed,
                         uint8_t* output,
                         size_t output_capacity,
                         size_t* output_written,
                         bool finish);
};

struct crc32_ops
{
    uint32_t (*update)(uint32_t crc, const void* data, size_t size);
};

struct adler32_ops
{
    uint32_t (*update)(uint32_t adler, const void* data, size_t size);
};

struct adler32_combine_ops
{
    result (*combine)(uint32_t first,
                      uint32_t second,
                      uint64_t second_length,
                      uint32_t* out);
};

struct operation_descriptor
{
    descriptor_header header;
    operation_kind kind;
    format stream_format;
    uint64_t requirements;
    int min_level;
    int max_level;
    const void* ops;
};

struct provider_descriptor
{
    descriptor_header header;
    const char* diagnostic_name;      // diagnostics only; never used for selection
    const operation_descriptor* operations;
    size_t operation_count;
    result (*init_once)(void);        // optional; called once before selection
    uint64_t implementation_id;       // stable tie-break key; unique per provider
};

// Only the fields up to these minimum sizes are accessed by the current ABI.
inline constexpr size_t operation_descriptor_min_size =
    offsetof(operation_descriptor, ops) + sizeof(void*);
inline constexpr size_t provider_descriptor_min_size =
    offsetof(provider_descriptor, implementation_id)
    + sizeof(uint64_t);

struct selection_request
{
    operation_kind kind;
    format stream_format{ format::none };
    uint64_t required_capabilities{ 0 };
    int level{ 0 };
    const operation_descriptor* exact{ nullptr };
};

result validate_operation_descriptor(const operation_descriptor* operation);
result validate_provider_descriptor(const provider_descriptor* provider);

// Registration is compile-time only: the build-generated registration unit
// calls register_provider() with provider descriptors.  Tests may also use
// these internal entry points to exercise selection.  Re-registering the same
// provider descriptor is idempotent; a different descriptor with the same
// implementation_id is rejected.  A provider's create() must set *state to
// nullptr on failure and clean up any partial state itself.
result register_provider(const provider_descriptor* provider, int priority);
void register_builtin_providers();

// Initialize registered providers on the calling thread before workers start.
// Providers are initialized at most once; a provider whose init_once fails is
// marked unavailable and skipped by selection while other providers remain
// selectable.  Repeated calls return the first initialization failure, or ok
// if every registered provider initialized successfully.
result initialize();

// Monotonic counter that changes whenever registration or initialization
// state changes, so small caches can notice test-hook registry resets.
uint64_t registry_version();

// Resolve an operation by kind, format, capabilities, level, and optional
// exact descriptor (for deterministic tests).  Only initialized, ready
// providers are considered.  Selection chooses the highest registration
// priority, breaking equal-priority ties by the lower implementation_id.
// Returns unsupported if no suitable provider is ready.
result select_operation(const selection_request& request,
                        const operation_descriptor** out_operation);

// Return ready registered operations of a given kind in registration order.
// Intended for backend tests and tooling; not a hot-path API.
std::vector<const operation_descriptor*>
enumerate_operations(operation_kind kind);

#ifdef PIBP_DEFLATE_TEST_HOOKS
// Test-only: clear the registry and suppress automatic built-in registration
// until the test explicitly calls register_builtin_providers().
void reset_registry_for_tests();
#endif
}  // namespace pibp::deflate
