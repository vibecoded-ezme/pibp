/*
 * pidb - Parallel Independent DEFLATE Blocks
 *
 * Single-header C library for decompressing independently decodable raw
 * DEFLATE streams in parallel.  The library does not implement DEFLATE
 * itself; the application supplies a backend callback.
 *
 * Usage:
 *
 *   #include "pidb.h"
 *
 *   In exactly one translation unit:
 *
 *   #define PIDB_IMPLEMENTATION
 *   #include "pidb.h"
 *
 * Threading uses pthreads on POSIX systems and Win32 threads on Windows.
 * Link with -pthread on POSIX; targets where 64-bit atomics need a runtime
 * helper may also require -latomic.  Applications that manage their own
 * threads can use pidb_begin_external() and pidb_worker_execute().
 *
 * License: MIT.
 */

#ifndef PIDB_H
#define PIDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIDB_VERSION_MAJOR 1
#define PIDB_VERSION_MINOR 0
#define PIDB_VERSION_PATCH 0

/* Block flags. */
#define PIDB_BLOCK_SYNC_FLUSH 0x00000001u

/* Context configuration flags. */
#define PIDB_FLAG_ALLOW_INPUT_OVERLAP 0x00000001u

typedef enum pidb_result {
    PIDB_OK = 0,
    PIDB_ERR_INVALID_ARGUMENT = -1,
    PIDB_ERR_INVALID_BLOCK = -2,
    PIDB_ERR_INPUT_OVERLAP = -3,
    PIDB_ERR_OUTPUT_OVERLAP = -4,
    PIDB_ERR_BACKEND = -5,
    PIDB_ERR_SIZE_MISMATCH = -6,
    PIDB_ERR_NO_MEMORY = -7,
    PIDB_ERR_THREAD = -8,
    PIDB_ERR_CANCELLED = -9,
    PIDB_ERR_BUSY = -10,
    PIDB_ERR_UNSUPPORTED = -11,
    PIDB_ERR_INVALID_GZIP = -12,
    PIDB_ERR_GZIP_NOT_INDEPENDENT = -13,
    PIDB_ERR_GZIP_CRC = -14,
    PIDB_ERR_GZIP_ISIZE = -15,
    PIDB_ERR_OUTPUT = -16,
    PIDB_ERR_GZIP_TRIAL_BUDGET = -17
} pidb_result;

/*
 * Compressed input and decompressed output ranges are separate span types so
 * descriptors cannot accidentally mix offsets/sizes from the two address
 * spaces.  Public pidb_block descriptors describe exact-size static blocks;
 * dynamic-output GZIP blocks use a private engine descriptor.
 *
 * block.input.offset/block.input.size locate the compressed bytes in the
 * caller's input buffer; block.input.size must be nonzero (a raw DEFLATE
 * stream needs at least one byte; the empty stream is e.g. 0x03 0x00).
 * block.output.offset/block.output.size locate the exact output region.  A
 * zero block.output.size is valid when the stream decodes to zero bytes: such
 * a block occupies no output bytes, may share its output offset with other
 * zero-size blocks, and may use an offset equal to the total output size, but
 * its offset must still be <= that total.  Input and output ranges of
 * nonzero-size blocks must stay inside their buffers.  Output ranges must not
 * overlap; input ranges must not overlap unless
 * PIDB_FLAG_ALLOW_INPUT_OVERLAP is set in the context config.
 *
 * flags may contain only PIDB_BLOCK_SYNC_FLUSH; reserved must be zero.
 *
 * Set PIDB_BLOCK_SYNC_FLUSH when the compressed bytes end at a Z_SYNC_FLUSH
 * boundary rather than at a final DEFLATE block.  pidb then appends an empty
 * final fixed-Huffman block (0x03 0x00) in a per-worker scratch buffer before
 * calling the backend.  This is the representation written by pizi and piBP
 * for their independent chunks.
 *
 * The descriptor array is not copied: it must remain valid and unmodified
 * until the job has been waited for (see the buffer lifetime notes below).
 */
typedef struct pidb_input_span {
    uint64_t offset;
    uint64_t size;
} pidb_input_span;

typedef struct pidb_output_span {
    uint64_t offset;
    uint64_t size;
} pidb_output_span;

typedef struct pidb_block {
    pidb_input_span input;
    pidb_output_span output;
    uint32_t flags;
    uint32_t reserved;
} pidb_block;

/*
 * Inflate callback.
 *
 * Decode exactly one complete raw DEFLATE stream (no zlib/gzip wrapper; for
 * PIDB_BLOCK_SYNC_FLUSH blocks the input already includes the appended 0x03
 * 0x00 final block).  The callback may be invoked concurrently from different
 * workers, each with a distinct worker_state pointer.  It must not write
 * beyond output_size bytes or read beyond input_size bytes.
 *
 * Pointer rules:
 * - input is always non-NULL and input_size is always > 0.
 * - output is always non-NULL, including when output_size is zero, but when
 *   output_size is zero the pointer must not be dereferenced.  pidb supplies
 *   a valid per-call one-byte placeholder so zlib-style decoders that require
 *   a non-NULL next_out with avail_out == 0 work for empty streams.
 * - actual_output is non-NULL.  On success (return 0) the callback must store
 *   the number of bytes actually produced there; pidb rejects a mismatch with
 *   output_size.  On failure return a nonzero backend-specific error code.
 * - The input and output pointers are valid only for the duration of the
 *   callback.  Decode synchronously and do not retain them (input may point to
 *   pidb's internal SYNC_FLUSH scratch buffer); worker_state persists until
 *   worker_free at context destruction.
 *
 * The callback must reject truncated streams and trailing garbage rather than
 * reporting success alone.  output_size may be zero for a valid empty stream.
 */
typedef int (*pidb_inflate_fn)(
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    size_t *actual_output,
    void *worker_state,
    void *userdata);

/*
 * Capacity-aware inflate callback (optional; required by the GZIP adapter).
 *
 * Like pidb_inflate_fn, but decodes one raw DEFLATE stream whose end is found
 * by the decoder itself.  input_size is an upper bound on available input and
 * output_capacity is the capacity of the output buffer; the buffer may be
 * larger than the stream produces.  On success the callback returns 0 and
 * stores the number of input bytes consumed in *actual_input and the number
 * of output bytes produced in *actual_output (<= output_capacity).  pidb
 * requires *actual_input == input_size; trailing or truncated input accepted
 * with a different consumed size is rejected as PIDB_ERR_SIZE_MISMATCH.
 * If output_capacity is too small, the callback must return
 * PIDB_BACKEND_INSUFFICIENT_OUTPUT without writing past output_capacity.
 * Dynamic-output ring decoding retries with a larger buffer; direct
 * single-worker output into a caller buffer reports PIDB_ERR_SIZE_MISMATCH if
 * that buffer is too small.  Other nonzero values are decoding errors.
 * block_index is the generic block index within the current pidb job (0 for
 * single-block calls).  Callback pointers and worker_state lifetimes are the
 * same as for pidb_inflate_fn.
 */
typedef int (*pidb_inflate_ex_fn)(
    const void *input,
    size_t input_size,
    void *output,
    size_t output_capacity,
    size_t *actual_input,
    size_t *actual_output,
    uint64_t block_index,
    void *worker_state,
    void *userdata);

/* Backend return sentinel for a too-small output buffer in inflate_ex. */
#define PIDB_BACKEND_INSUFFICIENT_OUTPUT 0x7fffffff

/*
 * Optional CRC-32 callback for the GZIP adapter.  Uses the conventional
 * reflected CRC-32/Poly 0xEDB88320 (zlib/libdeflate crc32 semantics): start
 * with crc == 0 and return the updated value.  It is never required: when
 * NULL, pidb uses its own portable CRC-32 implementation.  The callback is
 * used for per-block member CRC-32 verification and for FHCRC header
 * validation when present.  Supplying a fast implementation (for example
 * libdeflate_crc32 or zlib crc32) avoids a serial bottleneck on large
 * members.  The callback may be invoked concurrently from multiple worker
 * threads with distinct data ranges; userdata must be safe for concurrent
 * calls.
 */
typedef uint32_t (*pidb_crc32_fn)(
    uint32_t crc,
    const void *data,
    size_t size,
    void *userdata);

/*
 * Optional per-worker state callbacks.  worker_init is called once per
 * worker slot before its first use; worker_free is called once when the
 * context is destroyed, after all workers have stopped.  worker_init receives
 * the worker index and must set *state (which may remain NULL) and return 0 on
 * success.  For stateless backends both callbacks may be NULL.  Both callbacks
 * receive backend.userdata, which must stay valid until context destruction
 * returns (worker_free may use it).  Callbacks must not re-enter the context.
 */
typedef int (*pidb_worker_init_fn)(
    void **state,
    uint32_t worker_index,
    void *userdata);

typedef void (*pidb_worker_free_fn)(
    void *state,
    uint32_t worker_index,
    void *userdata);

/*
 * Explicit backend capabilities.  Each bit must agree with the corresponding
 * callback pointers: a non-NULL callback requires its bit, and a set bit
 * requires a non-NULL callback.  This keeps context creation and feature checks
 * independent of ad-hoc NULL tests and catches partially initialized backend
 * structs at the API boundary.
 */
typedef enum pidb_backend_capability {
    PIDB_BACKEND_CAP_INFLATE = 1u << 0,
    PIDB_BACKEND_CAP_INFLATE_EX = 1u << 1,
    PIDB_BACKEND_CAP_CRC32 = 1u << 2,
    PIDB_BACKEND_CAP_WORKER_STATE = 1u << 3
} pidb_backend_capability;

#define PIDB_BACKEND_CAP_ALL (     (uint32_t)PIDB_BACKEND_CAP_INFLATE     | (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX     | (uint32_t)PIDB_BACKEND_CAP_CRC32     | (uint32_t)PIDB_BACKEND_CAP_WORKER_STATE)

typedef struct pidb_backend {
    uint32_t capabilities;
    uint32_t reserved;
    pidb_inflate_fn inflate;
    pidb_inflate_ex_fn inflate_ex;
    pidb_crc32_fn crc32;
    pidb_worker_init_fn worker_init;
    pidb_worker_free_fn worker_free;
    void *userdata;
} pidb_backend;

typedef struct pidb_config {
    pidb_backend backend;
    /*
     * 0 selects the detected hardware concurrency (capped at 64 by default;
     * override PIDB_AUTO_WORKER_CAP at build time).  Nonzero values are used
     * as supplied, so the caller controls the maximum worker count.
     */
    uint32_t worker_count;
    /* PIDB_FLAG_* bits; others must be zero. */
    uint32_t flags;
} pidb_config;

typedef struct pidb_error_info {
    pidb_result code;
    uint64_t block_index; /* UINT64_MAX when not tied to one block */
    int backend_code;     /* value returned by backend, or 0 */
} pidb_error_info;

typedef struct pidb_stats {
    uint64_t blocks_total;
    uint64_t blocks_done;
    uint64_t input_bytes;
    uint64_t output_bytes;
    uint64_t total_blocks_done;
    uint64_t total_input_bytes;
    uint64_t total_output_bytes;
    uint32_t workers;
    uint32_t reserved;
} pidb_stats;

typedef struct pidb_context pidb_context;

/* Detect usable logical CPUs (at least 1). */
uint32_t pidb_hardware_threads(void);

/* Human-readable result string. */
const char *pidb_strerror(pidb_result result);

/*
 * Create a generic context.  The config and backend structs are copied by
 * value, but backend callbacks (and backend.userdata) must remain valid until
 * pidb_context_destroy() returns.  backend.inflate is required for generic
 * block jobs; backend.inflate_ex is optional unless the context is used with
 * the GZIP adapter.  The context owns its worker pool, scratch buffers, and
 * worker states.  Returns PIDB_OK and sets *out_context on success.  On
 * failure *out_context is NULL.
 */
pidb_result pidb_context_create(
    const pidb_config *config,
    pidb_context **out_context);

/*
 * Create a context for the GZIP adapter.  Unlike pidb_context_create(), this
 * form requires backend.inflate_ex but does not require backend.inflate, so
 * GZIP-only backends can omit the exact-size callback.  Generic block jobs on
 * such a context report PIDB_ERR_UNSUPPORTED.
 */
pidb_result pidb_gzip_context_create(
    const pidb_config *config,
    pidb_context **out_context);

/*
 * Destroy a context, cancelling any active internal job, joining internal
 * worker threads, and calling worker_free for initialized worker states.
 * If an internal-pool job is still active, input/output/blocks must remain
 * valid until this function returns (in-flight blocks may finish writing).
 * The caller must not race destroy with any other context API call or with a
 * thread still inside begin/run/wait/poll/getter/set_workers; destroy only
 * joins pidb's own internal pool workers.  External jobs are
 * application-threaded: join every pidb_worker_execute() caller and call
 * pidb_wait() before destroying the context.  The context pointer is invalid
 * after this call.
 */
void pidb_context_destroy(pidb_context *context);

/* Change the configured worker count while no job is active. */
pidb_result pidb_set_workers(pidb_context *context, uint32_t worker_count);

/* Return the configured worker count (0 means automatic). */
uint32_t pidb_get_workers(pidb_context *context);

/* Effective number of workers used by the active or most recent job. */
uint32_t pidb_job_workers(pidb_context *context);

/*
 * Buffer and pointer rules for all job entry points (run/begin/begin_external):
 *
 * - input may be NULL only when input_size == 0; output may be NULL only when
 *   output_size == 0; blocks may be NULL only when block_count == 0.
 * - Each block requires nonzero input_size, so a job with input_size == 0 is
 *   valid only when block_count == 0.  A job with block_count == 0 performs
 *   no backend calls and is valid with NULL input, output, and blocks.
 * - Blocks with output.size == 0 are valid (empty DEFLATE stream); they write
 *   no output bytes and may use a NULL output buffer when the total
 *   output_size is zero.  Input spans live in block.input.{offset,size};
 *   output spans live in block.output.{offset,size}.
 * - The input bytes, output bytes, and descriptor array are NOT copied.
 *   Workers read blocks/input and write output directly until the job
 *   finishes.  Keep all three valid and unmodified for the whole job:
 *     * pidb_run(): until pidb_run() returns.
 *     * pidb_begin()/pidb_begin_external(): until pidb_wait() returns.
 *     * If pidb_context_destroy() is called with an active internal job:
 *       until pidb_context_destroy() returns.
 *   Do not free, reallocate, resize, or concurrently modify them while the
 *   job is active, and keep the input and output buffers disjoint.  A
 *   pidb_poll() that observes completion does not finalize the job or release
 *   pidb's references to the buffers; keep them valid until pidb_wait()
 *   returns (or pidb_context_destroy() returns).  Backend worker_state/userdata
 *   must remain valid until context destruction.
 *
 * Decompress blocks synchronously.  Equivalent to pidb_begin() followed by
 * pidb_wait().  Blocks with zero output_size and empty jobs are valid.
 */
pidb_result pidb_run(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count);

/*
 * Start an asynchronous job using the internal worker pool.  Validation is
 * performed before any block is decoded.  If the effective worker count is
 * one, decoding runs inline before this function returns; otherwise worker
 * threads process blocks in the background.  Returns PIDB_ERR_BUSY if a
 * previous job has not been waited for or while a GZIP adapter call owns the
 * context.  The job may complete before return.
 * Buffer/pointer lifetime rules are in the section above: input/output/blocks
 * must stay valid and unmodified until pidb_wait() returns (or until
 * pidb_context_destroy() returns if that cancels the active job).
 */
pidb_result pidb_begin(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count);

/*
 * Start an asynchronous job that the application executes on its own
 * threads.  No internal pool threads are used.  Returns PIDB_ERR_BUSY if a
 * previous job is active or a GZIP adapter call owns the context.  External
 * worker synchronization requirements:
 *
 * 1. A successful call activates the job and initializes per-index backend
 *    states.  Do not call pidb_worker_execute() on another thread until this
 *    function has returned PIDB_OK (establish a happens-before edge with
 *    thread creation, a mutex/condition variable, or equivalent).
 * 2. Query n = pidb_job_workers(context).  If n == 0 (empty job), do not call
 *    pidb_worker_execute(); finish with pidb_wait().  Otherwise, in normal
 *    operation call pidb_worker_execute(context, index) at most once for each
 *    index in [0, n), from one thread per index or sequentially, until every
 *    index has run.  Each index owns its own backend state and must never be
 *    executed concurrently with itself.  After a backend failure or
 *    pidb_cancel(), already-started workers finish, but unstarted worker
 *    indexes may be skipped: wait() completes once all active workers have
 *    returned, and calls for skipped indexes return PIDB_OK as a no-op while
 *    the job is active.  After wait() finalizes the job, skipped-index calls
 *    return PIDB_ERR_INVALID_ARGUMENT.  Callers that already created threads
 *    for remaining indexes must still join them before wait/destroy/reuse.
 * 3. Join all external worker threads before calling pidb_wait(),
 *    pidb_context_destroy(), starting/setting another job, or freeing/reusing
 *    the input/output/block buffers.  pidb does not create, join, or track
 *    application threads; pidb_wait() waiting for the last execute call to
 *    finish is not a substitute for joining its thread.
 * 4. Input/output/blocks remain borrowed from begin_external() until all
 *    worker_execute() calls have returned and pidb_wait() has completed.  See
 *    the buffer lifetime rules above.
 * 5. Do not destroy the context while any pidb_worker_execute() call may
 *    still be running.  Only pidb_cancel() and distinct-index
 *    pidb_worker_execute() calls are designed to run concurrently with an
 *    active external job; serialize other context operations.
 */
pidb_result pidb_begin_external(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count);

/*
 * Execute one externally scheduled worker until no blocks remain or the job
 * is cancelled/failed.  May be called concurrently only with distinct worker
 * indices; each index may be invoked at most once per job (unstarted indexes
 * may be skipped after cancellation/failure).  It must not be called on an
 * internal-pool job or before pidb_begin_external() has returned.
 * Returns PIDB_OK when this worker ran or was skipped as a valid unstarted
 * index after cancellation/failure while the job is still active (job
 * errors/cancellation are reported by pidb_wait()), or
 * PIDB_ERR_INVALID_ARGUMENT for invalid state/index or a duplicate execution
 * of the same index.  Once pidb_wait() has finalized the job, all indexes are
 * invalid.  The caller must join the thread running this call before
 * wait/destroy/reuse; see pidb_begin_external().
 */
pidb_result pidb_worker_execute(pidb_context *context, uint32_t worker_index);

/*
 * Wait for the active job, finalize it, and return its result.  For internal
 * pool jobs this may be called from one thread while workers run.  For
 * external jobs, join all pidb_worker_execute() caller threads first; wait()
 * blocks until every effective worker index has completed its execute call.
 * A completed job remains active after pidb_poll() reports its result until
 * wait() finalizes it.  On return, pidb no longer references
 * input/output/blocks (unless the job was destroyed rather than waited, see
 * destroy; or external workers are still running, which is a contract
 * violation).  Calling wait() with no active job returns the result of the
 * last job (PIDB_OK initially).  wait() itself is not a substitute for joining
 * external worker threads.
 */
pidb_result pidb_wait(pidb_context *context);

/*
 * Query an active job without blocking: PIDB_ERR_BUSY while running, or the
 * job result once finished.  A completing poll does not finalize the job or
 * release its active state; input/output/blocks remain borrowed and the job
 * stays active until pidb_wait() finalizes it.  Polling is therefore safe
 * from a monitoring thread and can be repeated, but callers must keep buffers
 * valid and call wait() before starting another job.  Returns the last
 * result if no job is active.
 */
pidb_result pidb_poll(pidb_context *context);

/*
 * Request cancellation of the active job.  The call is idempotent and safe
 * from any thread.  Blocks already being decoded may finish writing their
 * output; unscheduled blocks are skipped.  A backend error observed before
 * cancellation takes precedence.  For external jobs, wait() completes after
 * already-started workers return; unstarted worker indexes may be skipped and
 * calls for them return PIDB_OK as no-ops while the job is active.  After
 * wait() finalizes the job, worker_execute() calls return
 * PIDB_ERR_INVALID_ARGUMENT.  Callers must still join any threads they created
 * before wait/destroy/reuse.  Cancellation requested during a GZIP adapter
 * call (including between its per-member sub-jobs) is latched and makes that
 * call return PIDB_ERR_CANCELLED.
 */
pidb_result pidb_cancel(pidb_context *context);

/*
 * Copy the most recently finalized statistics snapshot.  While a new job is
 * active (or completed but not yet finalized by pidb_wait()), this still
 * reports the previous finalized job.
 */
pidb_result pidb_get_stats(pidb_context *context, pidb_stats *out_stats);

/* Copy details for the most recent error. */
pidb_result pidb_get_error(pidb_context *context, pidb_error_info *out_error);

/*
 * pigz -i independent-mode GZIP adapter.
 *
 * Buffered-output GZIP entry points.  These are not interchangeable with the
 * streaming forms below: these write into a caller-provided contiguous output
 * buffer and may leave partial bytes from a failed committed member there on
 * error, whereas the streaming forms invoke an ordered callback and cannot
 * retract bytes already delivered after a later failure.
 *
 * Decompress RFC 1952 GZIP data consisting of one or more concatenated
 * members.  Each member is parsed (FEXTRA, FNAME, FCOMMENT, FHCRC, trailer),
 * split into independently decodable DEFLATE blocks at validated pigz -i
 * synchronization markers, decompressed through the generic pidb engine and
 * the context's backend (which must provide inflate_ex), and verified with
 * the member CRC-32 and ISIZE trailer fields.
 *
 * In a member containing pigz markers, every block after a marker boundary is
 * decoded independently; the CRC-32 of each block is computed in parallel and
 * combined in block order.  A member without pigz markers is accepted only if
 * its raw DEFLATE stream is a single final DEFLATE block (e.g. empty or small
 * pigz -i inputs).  Ordinary multi-block GZIP streams are rejected with
 * PIDB_ERR_GZIP_NOT_INDEPENDENT so the application can fall back to another
 * decompressor.
 *
 * Header-like candidate member boundaries are validated by trial-decoding
 * prefixes into a discard sink; false candidates are skipped and remain
 * payload, and in the buffered API failed trials do not write to output.
 * Once a member is committed, a backend decode failure is returned as
 * PIDB_ERR_BACKEND, a size or output-capacity failure as
 * PIDB_ERR_SIZE_MISMATCH, and CRC or ISIZE mismatches as PIDB_ERR_GZIP_CRC or
 * PIDB_ERR_GZIP_ISIZE.  Such failures are reported rather than silently
 * accepted.
 *
 * output_size is the capacity of output; decompressed bytes are written
 * sequentially in member/block order.  On success *out_info (if non-NULL)
 * receives the actual decompressed size, member count and block count.  On
 * failure *out_info reports only completed members/blocks/bytes.  Buffered
 * operation is not atomic on failure: bytes from the committed member whose
 * decode failed may remain in output and its contents are unspecified.
 * Rejected candidate trials do not modify output.
 * output may be NULL only when output_size is 0.  input must be non-NULL and
 * input_size > 0.  The context must be idle, its backend must have inflate_ex,
 * and it and all buffers must remain valid for the duration of the call.
 * There is no fixed limit on member or candidate-header count; input and
 * output are single contiguous size_t-sized buffers supplied by the caller
 * (so 32-bit builds are limited by size_t, and huge inputs need that much
 * address space).  Candidate-header trial decoding is bounded by a cumulative
 * work budget proportional to the input size (see docs/gzip.md); if the
 * budget is exceeded, a single remaining member is still attempted, while a
 * concatenated stream returns PIDB_ERR_GZIP_TRIAL_BUDGET (unless
 * cancellation, an output-capacity/callback error, or a fatal error takes
 * precedence) so callers can fall back to a general-purpose decoder.
 */
typedef struct pidb_gzip_info {
    uint64_t output_size;
    uint64_t members;
    uint64_t blocks;
} pidb_gzip_info;

pidb_result pidb_gzip_run(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    pidb_gzip_info *out_info);

/*
 * Convenience form of pidb_gzip_run() that creates and destroys its own pidb
 * context from config.  The backend must still provide inflate_ex.
 */
pidb_result pidb_gzip_decompress(
    const pidb_config *config,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    pidb_gzip_info *out_info);

/*
 * Ordered streaming callback.  Decoded bytes are delivered in member/block
 * order without requiring a caller output buffer; concatenated independent
 * members are supported.  Return nonzero to abort with PIDB_ERR_OUTPUT.
 * Calls are serialized, but the callback may run on any pidb worker thread
 * rather than on the thread that called pidb_gzip_run_stream(); it must not
 * re-enter the same context (for example by calling pidb_wait(), poll(), or
 * another job API from inside the callback).
 *
 * Before emitting each member, header-like candidates inside the payload are
 * decoded into a discard sink and accepted as the next member boundary only
 * if the prefix validates as a complete GZIP member.  False header matches
 * remain payload.
 *
 * Streaming is not atomic after emission starts: a later failure (backend
 * error, CRC/ISIZE mismatch, unsupported member, callback error, or
 * cancellation) can leave partial bytes already delivered to output_fn; there
 * is no rollback.  Callers that need atomic output should write to a temporary
 * file/buffer and discard it on error.  Cancellation requested via
 * pidb_cancel() while the stream is running makes the call return
 * PIDB_ERR_CANCELLED.  On failure *out_info remains zeroed.
 *
 * The streaming form still takes the complete compressed input in one
 * contiguous size_t-sized buffer; only the decompressed output is delivered
 * incrementally.  There is no fixed limit on member or candidate-header count,
 * but candidate-header trial decoding uses the same input-proportional work
 * budget as pidb_gzip_run(); exceeding it on a concatenated stream returns
 * PIDB_ERR_GZIP_TRIAL_BUDGET after the single-remainder attempt fails (unless
 * cancellation, an output-capacity/callback error, or a fatal error takes
 * precedence).
 */
typedef int (*pidb_gzip_output_fn)(
    void *userdata,
    const void *data,
    size_t size);

pidb_result pidb_gzip_run_stream(
    pidb_context *context,
    const void *input,
    size_t input_size,
    pidb_gzip_output_fn output_fn,
    void *output_userdata,
    pidb_gzip_info *out_info);

pidb_result pidb_gzip_decompress_stream(
    const pidb_config *config,
    const void *input,
    size_t input_size,
    pidb_gzip_output_fn output_fn,
    void *output_userdata,
    pidb_gzip_info *out_info);

#ifdef __cplusplus
}
#endif

#endif /* PIDB_H */

#if defined(PIDB_IMPLEMENTATION) && !defined(PIDB_IMPLEMENTATION_INCLUDED)
#define PIDB_IMPLEMENTATION_INCLUDED

#include <stdlib.h>
#include <string.h>
#include <limits.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef PIDB_AUTO_WORKER_CAP
#define PIDB_AUTO_WORKER_CAP 64u
#endif

#define PIDB_SIZE_MAX ((size_t)-1)
#define PIDB_UINT64_MAX ((uint64_t)-1)
#define PIDB_KNOWN_BLOCK_FLAGS (PIDB_BLOCK_SYNC_FLUSH)
#define PIDB_KNOWN_CONFIG_FLAGS (PIDB_FLAG_ALLOW_INPUT_OVERLAP)
#ifndef PIDB_DYNAMIC_INITIAL_CAPACITY
#define PIDB_DYNAMIC_INITIAL_CAPACITY (256u * 1024u)
#endif
#ifndef PIDB_GZIP_TRIAL_WORK_FACTOR
#define PIDB_GZIP_TRIAL_WORK_FACTOR 2u
#endif

/* ------------------------------------------------------------------------- */
/* Atomics                                                                   */
/* ------------------------------------------------------------------------- */

#if defined(_MSC_VER)
typedef volatile LONG pidb_atomic_u32;
typedef volatile LONG64 pidb_atomic_u64;

static uint32_t
pidb_atomic_u32_load(const pidb_atomic_u32 *value)
{
    return (uint32_t)InterlockedCompareExchange(
        (volatile LONG *)(void *)value, 0, 0);
}

static void
pidb_atomic_u32_store(pidb_atomic_u32 *value, uint32_t desired)
{
    (void)InterlockedExchange((volatile LONG *)(void *)value,
                              (LONG)desired);
}

static uint64_t
pidb_atomic_u64_fetch_add(pidb_atomic_u64 *value, uint64_t increment)
{
    return (uint64_t)InterlockedExchangeAdd64(
        (volatile LONG64 *)(void *)value, (LONG64)increment);
}

static void
pidb_atomic_u64_store(pidb_atomic_u64 *value, uint64_t desired)
{
    (void)InterlockedExchange64((volatile LONG64 *)(void *)value,
                                (LONG64)desired);
}

static uint64_t
pidb_atomic_u64_load_acquire(const pidb_atomic_u64 *value)
{
    /*
     * InterlockedCompareExchange64 is atomic on both 32-bit and 64-bit MSVC
     * targets (a plain volatile LONG64 load can tear on 32-bit targets) and
     * supplies the required acquire barrier.
     */
    return (uint64_t)InterlockedCompareExchange64(
        (volatile LONG64 *)(void *)value, 0, 0);
}

static void
pidb_atomic_u64_store_release(pidb_atomic_u64 *value, uint64_t desired)
{
    (void)InterlockedExchange64((volatile LONG64 *)(void *)value,
                                (LONG64)desired);
}

#elif defined(__GNUC__) || defined(__clang__)
typedef uint32_t pidb_atomic_u32;
/* Keep 64-bit atomics naturally aligned on ILP32 targets. */
typedef uint64_t pidb_atomic_u64 __attribute__((aligned(8)));

static uint32_t
pidb_atomic_u32_load(const pidb_atomic_u32 *value)
{
    return __atomic_load_n(value, __ATOMIC_RELAXED);
}

static void
pidb_atomic_u32_store(pidb_atomic_u32 *value, uint32_t desired)
{
    __atomic_store_n(value, desired, __ATOMIC_RELAXED);
}

static uint64_t
pidb_atomic_u64_fetch_add(pidb_atomic_u64 *value, uint64_t increment)
{
    return __atomic_fetch_add(value, increment, __ATOMIC_RELAXED);
}

static void
pidb_atomic_u64_store(pidb_atomic_u64 *value, uint64_t desired)
{
    __atomic_store_n(value, desired, __ATOMIC_RELAXED);
}

static uint64_t
pidb_atomic_u64_load_acquire(const pidb_atomic_u64 *value)
{
    return __atomic_load_n(value, __ATOMIC_ACQUIRE);
}

static void
pidb_atomic_u64_store_release(pidb_atomic_u64 *value, uint64_t desired)
{
    __atomic_store_n(value, desired, __ATOMIC_RELEASE);
}

#elif !defined(__cplusplus) && defined(__STDC_VERSION__) \
    && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
typedef _Atomic uint32_t pidb_atomic_u32;
typedef _Atomic uint64_t pidb_atomic_u64;

static uint32_t
pidb_atomic_u32_load(const pidb_atomic_u32 *value)
{
    return atomic_load_explicit((pidb_atomic_u32 *)value, memory_order_relaxed);
}

static void
pidb_atomic_u32_store(pidb_atomic_u32 *value, uint32_t desired)
{
    atomic_store_explicit(value, desired, memory_order_relaxed);
}

static uint64_t
pidb_atomic_u64_fetch_add(pidb_atomic_u64 *value, uint64_t increment)
{
    return atomic_fetch_add_explicit(value, increment, memory_order_relaxed);
}

static void
pidb_atomic_u64_store(pidb_atomic_u64 *value, uint64_t desired)
{
    atomic_store_explicit(value, desired, memory_order_relaxed);
}

static uint64_t
pidb_atomic_u64_load_acquire(const pidb_atomic_u64 *value)
{
    return atomic_load_explicit((pidb_atomic_u64 *)value, memory_order_acquire);
}

static void
pidb_atomic_u64_store_release(pidb_atomic_u64 *value, uint64_t desired)
{
    atomic_store_explicit(value, desired, memory_order_release);
}

#else
#error "pidb requires GCC/Clang atomics, MSVC interlocked operations, or C11 atomics"
#endif

/* ------------------------------------------------------------------------- */
/* Platform threading                                                        */
/* ------------------------------------------------------------------------- */

#if defined(_WIN32)
typedef CRITICAL_SECTION pidb_mutex;
typedef CONDITION_VARIABLE pidb_cond;
typedef HANDLE pidb_thread;
typedef unsigned (__stdcall *pidb_thread_fn)(void *);

static int
pidb_mutex_init(pidb_mutex *mutex)
{
    return InitializeCriticalSectionEx(mutex, 0, 0) ? 0 : -1;
}

static void
pidb_mutex_destroy(pidb_mutex *mutex)
{
    DeleteCriticalSection(mutex);
}

static void
pidb_mutex_lock(pidb_mutex *mutex)
{
    EnterCriticalSection(mutex);
}

static void
pidb_mutex_unlock(pidb_mutex *mutex)
{
    LeaveCriticalSection(mutex);
}

static int
pidb_cond_init(pidb_cond *cond)
{
    InitializeConditionVariable(cond);
    return 0;
}

static void
pidb_cond_destroy(pidb_cond *cond)
{
    (void)cond;
}

static int
pidb_cond_wait(pidb_cond *cond, pidb_mutex *mutex)
{
    return SleepConditionVariableCS(cond, mutex, INFINITE) ? 0 : -1;
}

static void
pidb_cond_wait_backoff(pidb_mutex *mutex)
{
    pidb_mutex_unlock(mutex);
    Sleep(1);
    pidb_mutex_lock(mutex);
}

static void
pidb_cond_broadcast(pidb_cond *cond)
{
    WakeAllConditionVariable(cond);
}

static int
pidb_thread_start(pidb_thread *thread, pidb_thread_fn function, void *argument)
{
    uintptr_t handle = _beginthreadex(NULL, 0, function, argument, 0, NULL);
    if (handle == 0) {
        return -1;
    }
    *thread = (HANDLE)handle;
    return 0;
}

static void
pidb_thread_join(pidb_thread thread)
{
    (void)WaitForSingleObject(thread, INFINITE);
    (void)CloseHandle(thread);
}

#define PIDB_THREAD_RETURN_TYPE unsigned __stdcall
#define PIDB_THREAD_RETURN_VALUE 0u

#else
typedef pthread_mutex_t pidb_mutex;
typedef pthread_cond_t pidb_cond;
typedef pthread_t pidb_thread;
typedef void *(*pidb_thread_fn)(void *);

static int
pidb_mutex_init(pidb_mutex *mutex)
{
    return pthread_mutex_init(mutex, NULL);
}

static void
pidb_mutex_destroy(pidb_mutex *mutex)
{
    (void)pthread_mutex_destroy(mutex);
}

static void
pidb_mutex_lock(pidb_mutex *mutex)
{
    (void)pthread_mutex_lock(mutex);
}

static void
pidb_mutex_unlock(pidb_mutex *mutex)
{
    (void)pthread_mutex_unlock(mutex);
}

static int
pidb_cond_init(pidb_cond *cond)
{
    return pthread_cond_init(cond, NULL);
}

static void
pidb_cond_destroy(pidb_cond *cond)
{
    (void)pthread_cond_destroy(cond);
}

static int
pidb_cond_wait(pidb_cond *cond, pidb_mutex *mutex)
{
    return pthread_cond_wait(cond, mutex) == 0 ? 0 : -1;
}

static void
pidb_cond_wait_backoff(pidb_mutex *mutex)
{
    pidb_mutex_unlock(mutex);
    (void)sched_yield();
    pidb_mutex_lock(mutex);
}

static void
pidb_cond_broadcast(pidb_cond *cond)
{
    (void)pthread_cond_broadcast(cond);
}

static int
pidb_thread_start(pidb_thread *thread, pidb_thread_fn function, void *argument)
{
    return pthread_create(thread, NULL, function, argument);
}

static void
pidb_thread_join(pidb_thread thread)
{
    (void)pthread_join(thread, NULL);
}

#define PIDB_THREAD_RETURN_TYPE void *
#define PIDB_THREAD_RETURN_VALUE NULL

#endif

/* ------------------------------------------------------------------------- */
/* Internal types                                                            */
/* ------------------------------------------------------------------------- */

typedef int (*pidb_block_decoded_fn)(
    void *userdata,
    uint64_t block_index,
    const void *output,
    size_t output_size,
    void *worker_state);

typedef int (*pidb_block_emit_fn)(
    void *userdata,
    uint64_t block_index,
    const void *output,
    size_t output_size);

typedef struct pidb_span {
    uint64_t start;
    uint64_t end;
    size_t index;
} pidb_span;

typedef struct pidb_worker_slot_fields {
    void *backend_state;
    uint8_t *scratch;
    size_t scratch_capacity;
    uint64_t blocks_done;
    uint64_t input_bytes;
    uint64_t output_bytes;
    int initialized;
    int external_used;
} pidb_worker_slot_fields;

typedef union pidb_worker_slot {
    pidb_worker_slot_fields f;
    unsigned char padding[128];
} pidb_worker_slot;

typedef struct pidb_pool_thread {
    pidb_context *context;
    uint32_t index;
    pidb_thread thread;
} pidb_pool_thread;

typedef struct pidb_dynamic_slot {
    uint8_t *buffer;
    size_t capacity;
    size_t output_size;
    int ready;
} pidb_dynamic_slot;

/*
 * Private descriptor used only by the GZIP adapter.  Dynamic blocks find
 * their own output end while decoding, so they are kept separate from the
 * public exact-size pidb_block descriptor instead of overloading public
 * fields or flags.
 */
typedef struct pidb_internal_dynamic_block {
    uint64_t input_offset;
    uint64_t input_size;
    size_t max_capacity;
    size_t initial_capacity;
    int sync_flush;
} pidb_internal_dynamic_block;

struct pidb_context {
    pidb_config config;
    pidb_mutex mutex;
    pidb_cond work_cond;
    pidb_cond done_cond;
    pidb_cond emit_cond;
    int shutdown;
    pidb_block_decoded_fn dynamic_decoded;
    pidb_block_emit_fn dynamic_emit;
    void *dynamic_userdata;
    int job_has_dynamic;
    int job_dynamic_direct;
    pidb_atomic_u64 job_emit_next;
    size_t job_dynamic_output_offset;
    size_t job_dynamic_ring_size;
    int job_dynamic_emitter_busy;

    pidb_dynamic_slot *dynamic_slots;
    size_t dynamic_slot_capacity;

    pidb_worker_slot *slots;
    size_t slots_capacity;

    pidb_pool_thread **pool;
    size_t pool_count;
    size_t pool_capacity;

    int job_active;
    int job_running;
    int job_external;
    int job_dispatch_pool;
    uint64_t job_seq;
    const uint8_t *input;
    uint8_t *output;
    size_t output_size;
    const pidb_block *blocks;
    const struct pidb_internal_dynamic_block *dynamic_blocks;
    size_t block_count;
    size_t job_batch_size;
    uint32_t job_effective_workers;
    uint32_t job_workers_finished;
    uint32_t job_external_active;
    pidb_result job_result;
    pidb_atomic_u64 job_next;
    unsigned char job_next_padding[64];
    pidb_atomic_u32 job_stop;
    unsigned char job_stop_padding[64];
    pidb_atomic_u32 cancel_requested;
    unsigned char cancel_padding[64];

    pidb_result last_result;
    pidb_error_info last_error;
    pidb_stats last_stats;
    uint64_t total_blocks_done;
    uint64_t total_input_bytes;
    uint64_t total_output_bytes;

    pidb_span *spans;
    size_t span_capacity;
};

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

uint32_t
pidb_hardware_threads(void)
{
    uint64_t count = 0;
#if defined(_WIN32)
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    count = (uint64_t)info.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
    long value = sysconf(_SC_NPROCESSORS_ONLN);
    if (value > 0) {
        count = (uint64_t)value;
    }
#endif
    if (count < 1) {
        count = 1;
    }
    if (count > (uint64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)count;
}

const char *
pidb_strerror(pidb_result result)
{
    switch (result) {
    case PIDB_OK: return "success";
    case PIDB_ERR_INVALID_ARGUMENT: return "invalid argument";
    case PIDB_ERR_INVALID_BLOCK: return "invalid block descriptor";
    case PIDB_ERR_INPUT_OVERLAP: return "overlapping input blocks";
    case PIDB_ERR_OUTPUT_OVERLAP: return "overlapping output blocks";
    case PIDB_ERR_BACKEND: return "DEFLATE backend error";
    case PIDB_ERR_SIZE_MISMATCH: return "decompressed size mismatch";
    case PIDB_ERR_NO_MEMORY: return "out of memory";
    case PIDB_ERR_THREAD: return "cannot create worker thread";
    case PIDB_ERR_CANCELLED: return "operation cancelled";
    case PIDB_ERR_BUSY: return "context is busy";
    case PIDB_ERR_UNSUPPORTED: return "operation not supported";
    case PIDB_ERR_INVALID_GZIP: return "invalid GZIP data";
    case PIDB_ERR_GZIP_NOT_INDEPENDENT: return "GZIP member is not pigz independent mode";
    case PIDB_ERR_GZIP_CRC: return "GZIP CRC32 mismatch";
    case PIDB_ERR_GZIP_ISIZE: return "GZIP ISIZE mismatch";
    case PIDB_ERR_OUTPUT: return "output callback error";
    case PIDB_ERR_GZIP_TRIAL_BUDGET:
        return "GZIP candidate trial work budget exhausted";
    default: return "unknown pidb error";
    }
}

static uint32_t
pidb_resolve_workers(uint32_t configured)
{
    uint32_t workers;
    if (configured != 0) {
        return configured;
    }
    workers = pidb_hardware_threads();
    if (workers > PIDB_AUTO_WORKER_CAP) {
        workers = PIDB_AUTO_WORKER_CAP;
    }
    return workers;
}

static uint64_t
pidb_saturating_add(uint64_t a, uint64_t b)
{
    if (a > PIDB_UINT64_MAX - b) {
        return PIDB_UINT64_MAX;
    }
    return a + b;
}

static void
pidb_store_error_locked(
    pidb_context *context,
    pidb_result code,
    uint64_t block_index,
    int backend_code)
{
    context->last_error.code = code;
    context->last_error.block_index = block_index;
    context->last_error.backend_code = backend_code;
}

static int
pidb_span_compare(const void *left, const void *right)
{
    const pidb_span *a = (const pidb_span *)left;
    const pidb_span *b = (const pidb_span *)right;
    if (a->start < b->start) {
        return -1;
    }
    if (a->start > b->start) {
        return 1;
    }
    if (a->end < b->end) {
        return -1;
    }
    if (a->end > b->end) {
        return 1;
    }
    if (a->index < b->index) {
        return -1;
    }
    if (a->index > b->index) {
        return 1;
    }
    return 0;
}

static pidb_result
pidb_ensure_spans(pidb_context *context, size_t needed)
{
    pidb_span *spans;
    size_t capacity;
    if (needed <= context->span_capacity) {
        return PIDB_OK;
    }
    if (needed > PIDB_SIZE_MAX / sizeof(pidb_span)) {
        return PIDB_ERR_NO_MEMORY;
    }
    capacity = context->span_capacity == 0 ? 64 : context->span_capacity;
    while (capacity < needed) {
        if (capacity > PIDB_SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    if (capacity > PIDB_SIZE_MAX / sizeof(pidb_span)) {
        capacity = needed;
    }
    spans = (pidb_span *)realloc(context->spans,
                                 capacity * sizeof(pidb_span));
    if (spans == NULL) {
        return PIDB_ERR_NO_MEMORY;
    }
    context->spans = spans;
    context->span_capacity = capacity;
    return PIDB_OK;
}

static pidb_result
pidb_ensure_dynamic_slots(pidb_context *context, size_t needed)
{
    pidb_dynamic_slot *slots;
    size_t capacity;
    if (needed <= context->dynamic_slot_capacity) {
        return PIDB_OK;
    }
    if (needed > PIDB_SIZE_MAX / sizeof(pidb_dynamic_slot)) {
        return PIDB_ERR_NO_MEMORY;
    }
    capacity = context->dynamic_slot_capacity == 0
        ? 8 : context->dynamic_slot_capacity;
    while (capacity < needed) {
        if (capacity > PIDB_SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    if (capacity > PIDB_SIZE_MAX / sizeof(pidb_dynamic_slot)) {
        capacity = needed;
    }
    slots = (pidb_dynamic_slot *)calloc(capacity,
                                        sizeof(pidb_dynamic_slot));
    if (slots == NULL) {
        return PIDB_ERR_NO_MEMORY;
    }
    if (context->dynamic_slots != NULL) {
        memcpy(slots, context->dynamic_slots,
               context->dynamic_slot_capacity * sizeof(pidb_dynamic_slot));
        free(context->dynamic_slots);
    }
    context->dynamic_slots = slots;
    context->dynamic_slot_capacity = capacity;
    return PIDB_OK;
}

static pidb_result
pidb_check_overlap(
    pidb_context *context,
    const pidb_block *blocks,
    size_t block_count,
    int use_output,
    pidb_result overlap_error,
    uint64_t *bad_index)
{
    size_t count = 0;
    size_t i;
    uint64_t max_end = 0;
    uint64_t previous_start = 0;
    pidb_result result;
    int have_previous = 0;
    int sorted = 1;

    /*
     * Common case: descriptors are ordered by offset and disjoint (pizi and
     * piBP metadata is contiguous).  Validate that with one linear pass
     * without allocating or sorting, and only fall back to a sort when the
     * descriptor order is not monotonic.
     */
    for (i = 0; i < block_count; ++i) {
        uint64_t start = use_output
            ? blocks[i].output.offset : blocks[i].input.offset;
        uint64_t size = use_output
            ? blocks[i].output.size : blocks[i].input.size;
        uint64_t end;
        if (size == 0) {
            continue;
        }
        end = start + size;
        if (have_previous) {
            if (start < previous_start) {
                sorted = 0;
                break;
            }
            if (start < max_end) {
                *bad_index = (uint64_t)i;
                return overlap_error;
            }
        }
        previous_start = start;
        max_end = end;
        have_previous = 1;
    }
    if (sorted) {
        return PIDB_OK;
    }
    result = pidb_ensure_spans(context, block_count);
    if (result != PIDB_OK) {
        return result;
    }

    count = 0;
    for (i = 0; i < block_count; ++i) {
        uint64_t start = use_output
            ? blocks[i].output.offset : blocks[i].input.offset;
        uint64_t size = use_output
            ? blocks[i].output.size : blocks[i].input.size;
        if (size == 0) {
            continue;
        }
        context->spans[count].start = start;
        context->spans[count].end = start + size;
        context->spans[count].index = i;
        ++count;
    }
    if (count < 2) {
        return PIDB_OK;
    }
    qsort(context->spans, count, sizeof(pidb_span), pidb_span_compare);
    max_end = context->spans[0].end;
    for (i = 1; i < count; ++i) {
        if (context->spans[i].start < max_end) {
            *bad_index = (uint64_t)context->spans[i].index;
            return overlap_error;
        }
        if (context->spans[i].end > max_end) {
            max_end = context->spans[i].end;
        }
    }
    return PIDB_OK;
}

static pidb_result
pidb_validate_static_job(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count,
    uint64_t *bad_index,
    uint64_t *total_work)
{
    pidb_result result;
    size_t i;
    *bad_index = PIDB_UINT64_MAX;
    *total_work = 0;

    if (input == NULL && input_size != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (output == NULL && output_size != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (block_count != 0 && blocks == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (block_count == 0) {
        return PIDB_OK;
    }
    if (block_count > PIDB_SIZE_MAX / sizeof(pidb_block)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }

    for (i = 0; i < block_count; ++i) {
        const pidb_block *block = &blocks[i];
        if (block->reserved != 0
            || (block->flags & ~PIDB_KNOWN_BLOCK_FLAGS) != 0) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if (block->input.size == 0) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if (block->input.offset > (uint64_t)input_size
            || block->input.size > (uint64_t)input_size - block->input.offset) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if ((block->flags & PIDB_BLOCK_SYNC_FLUSH) != 0
            && block->input.size > (uint64_t)PIDB_SIZE_MAX - 2u) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if (block->output.offset > (uint64_t)output_size
            || block->output.size > (uint64_t)output_size - block->output.offset) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        *total_work = pidb_saturating_add(
            *total_work,
            pidb_saturating_add(block->input.size, block->output.size));
    }

    if ((context->config.flags & PIDB_FLAG_ALLOW_INPUT_OVERLAP) == 0) {
        result = pidb_check_overlap(context, blocks, block_count, 0,
                                    PIDB_ERR_INPUT_OVERLAP, bad_index);
        if (result != PIDB_OK) {
            return result;
        }
    }
    result = pidb_check_overlap(context, blocks, block_count, 1,
                                PIDB_ERR_OUTPUT_OVERLAP, bad_index);
    if (result != PIDB_OK) {
        return result;
    }
    return PIDB_OK;
}

static pidb_result
pidb_validate_dynamic_job(
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_internal_dynamic_block *blocks,
    size_t block_count,
    uint64_t *bad_index)
{
    size_t i;
    *bad_index = PIDB_UINT64_MAX;

    if (input == NULL && input_size != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (output == NULL && output_size != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (block_count != 0 && blocks == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (block_count == 0) {
        return PIDB_OK;
    }
    if (block_count > PIDB_SIZE_MAX
        / sizeof(pidb_internal_dynamic_block)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    for (i = 0; i < block_count; ++i) {
        const pidb_internal_dynamic_block *block = &blocks[i];
        if (block->input_size == 0) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if (block->input_offset > (uint64_t)input_size
            || block->input_size > (uint64_t)input_size - block->input_offset) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
        if (block->sync_flush != 0
            && block->input_size > (uint64_t)PIDB_SIZE_MAX - 2u) {
            *bad_index = (uint64_t)i;
            return PIDB_ERR_INVALID_BLOCK;
        }
    }
    return PIDB_OK;
}

static pidb_result
pidb_ensure_slots(pidb_context *context, size_t needed)
{
    pidb_worker_slot *slots;
    size_t capacity;
    if (needed <= context->slots_capacity) {
        return PIDB_OK;
    }
    if (needed > PIDB_SIZE_MAX / sizeof(pidb_worker_slot)) {
        return PIDB_ERR_NO_MEMORY;
    }
    capacity = context->slots_capacity == 0 ? 4 : context->slots_capacity;
    while (capacity < needed) {
        if (capacity > PIDB_SIZE_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    if (capacity > PIDB_SIZE_MAX / sizeof(pidb_worker_slot)) {
        capacity = needed;
    }
    slots = (pidb_worker_slot *)calloc(capacity, sizeof(pidb_worker_slot));
    if (slots == NULL) {
        return PIDB_ERR_NO_MEMORY;
    }
    if (context->slots != NULL) {
        memcpy(slots, context->slots,
               context->slots_capacity * sizeof(pidb_worker_slot));
        free(context->slots);
    }
    context->slots = slots;
    context->slots_capacity = capacity;
    return PIDB_OK;
}

static pidb_result
pidb_ensure_slot_states(pidb_context *context, uint32_t needed)
{
    uint32_t i;
    pidb_result result = pidb_ensure_slots(context, (size_t)needed);
    if (result != PIDB_OK) {
        pidb_store_error_locked(context, result, PIDB_UINT64_MAX, 0);
        return result;
    }
    for (i = 0; i < needed; ++i) {
        pidb_worker_slot *slot = &context->slots[i];
        slot->f.blocks_done = 0;
        slot->f.input_bytes = 0;
        slot->f.output_bytes = 0;
        slot->f.external_used = 0;
        if (!slot->f.initialized) {
            void *state = NULL;
            if ((context->config.backend.capabilities
                 & (uint32_t)PIDB_BACKEND_CAP_WORKER_STATE) != 0) {
                int rc = context->config.backend.worker_init(
                    &state, i, context->config.backend.userdata);
                if (rc != 0) {
                    pidb_store_error_locked(context, PIDB_ERR_BACKEND,
                                            PIDB_UINT64_MAX, rc);
                    return PIDB_ERR_BACKEND;
                }
            }
            slot->f.backend_state = state;
            slot->f.initialized = 1;
        }
    }
    return PIDB_OK;
}

static void pidb_process_worker(pidb_context *context, uint32_t worker_index);

static PIDB_THREAD_RETURN_TYPE
pidb_pool_entry(void *argument)
{
    pidb_pool_thread *self = (pidb_pool_thread *)argument;
    pidb_context *context = self->context;
    uint32_t index = self->index;
    uint64_t seen_seq = 0;

    for (;;) {
        pidb_mutex_lock(&context->mutex);
        while (!context->shutdown
               && !(context->job_dispatch_pool
                    && context->job_running
                    && context->job_seq != seen_seq
                    && index < context->job_effective_workers)) {
            if (pidb_cond_wait(&context->work_cond, &context->mutex) != 0) {
                pidb_cond_wait_backoff(&context->mutex);
            }
        }
        if (context->shutdown) {
            pidb_mutex_unlock(&context->mutex);
            break;
        }
        seen_seq = context->job_seq;
        pidb_mutex_unlock(&context->mutex);

        pidb_process_worker(context, index);

        pidb_mutex_lock(&context->mutex);
        context->job_workers_finished++;
        if (context->job_workers_finished == context->job_effective_workers) {
            context->job_running = 0;
            pidb_cond_broadcast(&context->done_cond);
        }
        pidb_mutex_unlock(&context->mutex);
    }
    return PIDB_THREAD_RETURN_VALUE;
}

static pidb_result
pidb_ensure_pool(pidb_context *context, uint32_t needed)
{
    pidb_pool_thread **pool;
    size_t capacity;
    if ((size_t)needed > context->pool_capacity) {
#if UINTPTR_MAX <= 0xffffffffu
        if ((size_t)needed > PIDB_SIZE_MAX / sizeof(*pool)) {
            return PIDB_ERR_NO_MEMORY;
        }
#endif
        capacity = context->pool_capacity == 0 ? 4 : context->pool_capacity;
        while (capacity < (size_t)needed) {
            if (capacity > PIDB_SIZE_MAX / 2) {
                capacity = (size_t)needed;
                break;
            }
            capacity *= 2;
        }
        if (capacity > PIDB_SIZE_MAX / sizeof(*pool)) {
            capacity = (size_t)needed;
        }
        pool = (pidb_pool_thread **)realloc(
            context->pool, capacity * sizeof(*pool));
        if (pool == NULL) {
            return PIDB_ERR_NO_MEMORY;
        }
        context->pool = pool;
        context->pool_capacity = capacity;
    }
    while (context->pool_count < (size_t)needed) {
        pidb_pool_thread *thread =
            (pidb_pool_thread *)calloc(1, sizeof(*thread));
        if (thread == NULL) {
            return PIDB_ERR_NO_MEMORY;
        }
        thread->context = context;
        thread->index = (uint32_t)context->pool_count;
        if (pidb_thread_start(&thread->thread, pidb_pool_entry, thread) != 0) {
            free(thread);
            return PIDB_ERR_THREAD;
        }
        context->pool[context->pool_count++] = thread;
    }
    return PIDB_OK;
}

static size_t
pidb_theoretical_deflate_bound(size_t input_size)
{
    const uint64_t limit = (uint64_t)(PIDB_SIZE_MAX - 1024u) / 1032u;
    if ((uint64_t)input_size > limit) {
        return PIDB_SIZE_MAX;
    }
    return input_size * 1032u + 1024u;
}

static void
pidb_record_failure(
    pidb_context *context,
    pidb_result code,
    uint64_t block_index,
    int backend_code)
{
    pidb_mutex_lock(&context->mutex);
    if (context->job_result == PIDB_OK) {
        context->job_result = code;
        pidb_store_error_locked(context, code, block_index, backend_code);
    }
    pidb_atomic_u32_store(&context->job_stop, 1u);
    pidb_cond_broadcast(&context->emit_cond);
    pidb_mutex_unlock(&context->mutex);
}

static int
pidb_drain_dynamic(pidb_context *context)
{
    for (;;) {
        pidb_dynamic_slot *slot;
        uint64_t emit_index;
        uint8_t *data;
        size_t size;
        int rc = 0;
        int stop_drain = 0;

        pidb_mutex_lock(&context->mutex);
        if (context->shutdown || !context->job_running
            || context->job_result != PIDB_OK
            || pidb_atomic_u32_load(&context->job_stop) != 0) {
            context->job_dynamic_emitter_busy = 0;
            pidb_cond_broadcast(&context->emit_cond);
            pidb_mutex_unlock(&context->mutex);
            return -1;
        }
        emit_index = pidb_atomic_u64_load_acquire(&context->job_emit_next);
        if (emit_index >= (uint64_t)context->block_count) {
            context->job_dynamic_emitter_busy = 0;
            pidb_cond_broadcast(&context->emit_cond);
            pidb_mutex_unlock(&context->mutex);
            return 0;
        }
        slot = &context->dynamic_slots[
            (size_t)(emit_index % (uint64_t)context->job_dynamic_ring_size)];
        if (!slot->ready) {
            context->job_dynamic_emitter_busy = 0;
            pidb_cond_broadcast(&context->emit_cond);
            pidb_mutex_unlock(&context->mutex);
            return 0;
        }
        data = slot->buffer;
        size = slot->output_size;
        pidb_mutex_unlock(&context->mutex);

        if (context->dynamic_emit != NULL) {
            rc = context->dynamic_emit(context->dynamic_userdata,
                                       emit_index, data, size);
        }

        pidb_mutex_lock(&context->mutex);
        if (rc != 0) {
            if (context->job_result == PIDB_OK) {
                context->job_result = PIDB_ERR_SIZE_MISMATCH;
                pidb_store_error_locked(context, PIDB_ERR_SIZE_MISMATCH,
                                        emit_index, rc);
            }
            pidb_atomic_u32_store(&context->job_stop, 1u);
            slot->ready = 0;
            stop_drain = 1;
        } else {
            slot->ready = 0;
            pidb_atomic_u64_store_release(&context->job_emit_next,
                                          emit_index + 1u);
        }
        if (stop_drain != 0) {
            context->job_dynamic_emitter_busy = 0;
            pidb_cond_broadcast(&context->emit_cond);
        }
        pidb_mutex_unlock(&context->mutex);
        if (stop_drain != 0) {
            return -1;
        }
    }
}

static void
pidb_process_worker(pidb_context *context, uint32_t worker_index)
{
    pidb_worker_slot *slot = &context->slots[worker_index];
    void *state = slot->f.backend_state;
    uint64_t done = 0;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = 0;
    size_t batch = context->job_batch_size;
    const int dynamic_job = context->job_has_dynamic;
    int stop_loop = 0;

    while (!stop_loop) {
        uint64_t base = pidb_atomic_u64_fetch_add(&context->job_next,
                                                  (uint64_t)batch);
        size_t index;
        size_t end;
        if (base >= (uint64_t)context->block_count) {
            break;
        }
        if (pidb_atomic_u32_load(&context->job_stop) != 0) {
            break;
        }
        index = (size_t)base;
        end = batch > context->block_count - index
            ? context->block_count : index + batch;
        for (; index < end; ++index) {
            const pidb_block *static_block = NULL;
            const void *input;
            size_t input_size;
            uint64_t stat_input_size;
            size_t dynamic_max_cap = 0;
            size_t dynamic_initial_cap = 0;
            int sync_flush = 0;

            if (batch > 1 && ((index - (size_t)base) & 15u) == 0
                && pidb_atomic_u32_load(&context->job_stop) != 0) {
                stop_loop = 1;
                break;
            }
            if (dynamic_job) {
                const pidb_internal_dynamic_block *block =
                    &context->dynamic_blocks[index];
                input = context->input + (size_t)block->input_offset;
                input_size = (size_t)block->input_size;
                stat_input_size = block->input_size;
                sync_flush = block->sync_flush;
                dynamic_max_cap = block->max_capacity;
                dynamic_initial_cap = block->initial_capacity;
            } else {
                static_block = &context->blocks[index];
                input = context->input
                    + (size_t)static_block->input.offset;
                input_size = (size_t)static_block->input.size;
                stat_input_size = static_block->input.size;
                sync_flush =
                    (static_block->flags & PIDB_BLOCK_SYNC_FLUSH) != 0;
            }

            if (sync_flush) {
                size_t needed = input_size + 2u;
                uint8_t *scratch;
                if (slot->f.scratch_capacity < needed) {
                    scratch = (uint8_t *)realloc(slot->f.scratch, needed);
                    if (scratch == NULL) {
                        pidb_record_failure(context, PIDB_ERR_NO_MEMORY,
                                            (uint64_t)index, 0);
                        stop_loop = 1;
                        break;
                    }
                    slot->f.scratch = scratch;
                    slot->f.scratch_capacity = needed;
                }
                memcpy(slot->f.scratch, input, input_size);
                slot->f.scratch[input_size] = 0x03u;
                slot->f.scratch[input_size + 1u] = 0x00u;
                input = slot->f.scratch;
                input_size = needed;
            }

            if (dynamic_job && context->job_dynamic_direct) {
                size_t available;
                size_t actual_in = 0;
                size_t actual_out = 0;
                int backend_code;
                int rc;
                void *direct_output;

                if (context->job_dynamic_output_offset > context->output_size) {
                    pidb_record_failure(context, PIDB_ERR_SIZE_MISMATCH,
                                        (uint64_t)index, 0);
                    stop_loop = 1;
                    break;
                }
                available = context->output_size
                    - context->job_dynamic_output_offset;
                direct_output = (void *)(context->output
                    + context->job_dynamic_output_offset);
                backend_code = context->config.backend.inflate_ex(
                    input, input_size, direct_output, available,
                    &actual_in, &actual_out, (uint64_t)index,
                    state, context->config.backend.userdata);
                if (backend_code == PIDB_BACKEND_INSUFFICIENT_OUTPUT) {
                    pidb_record_failure(context, PIDB_ERR_SIZE_MISMATCH,
                                        (uint64_t)index, backend_code);
                    stop_loop = 1;
                    break;
                }
                if (backend_code != 0) {
                    pidb_record_failure(context, PIDB_ERR_BACKEND,
                                        (uint64_t)index, backend_code);
                    stop_loop = 1;
                    break;
                }
                if (actual_in != input_size || actual_out > available) {
                    pidb_record_failure(context, PIDB_ERR_SIZE_MISMATCH,
                                        (uint64_t)index, 0);
                    stop_loop = 1;
                    break;
                }
                if (context->dynamic_decoded != NULL) {
                    rc = context->dynamic_decoded(
                        context->dynamic_userdata, (uint64_t)index,
                        direct_output, actual_out, state);
                    if (rc != 0) {
                        pidb_record_failure(context, PIDB_ERR_BACKEND,
                                            (uint64_t)index, rc);
                        stop_loop = 1;
                        break;
                    }
                }
                if (context->dynamic_emit != NULL) {
                    rc = context->dynamic_emit(
                        context->dynamic_userdata, (uint64_t)index,
                        direct_output, actual_out);
                    if (rc != 0) {
                        pidb_record_failure(context, PIDB_ERR_SIZE_MISMATCH,
                                            (uint64_t)index, rc);
                        stop_loop = 1;
                        break;
                    }
                }
                pidb_atomic_u64_store_release(&context->job_emit_next,
                                              (uint64_t)index + 1u);
                context->job_dynamic_output_offset += actual_out;
                ++done;
                input_bytes += stat_input_size;
                output_bytes += actual_out;
                continue;
            }

            if (dynamic_job) {
                pidb_dynamic_slot *dslot;
                size_t max_cap = pidb_theoretical_deflate_bound(input_size);
                size_t initial_cap;
                size_t use_cap;
                size_t actual_in = 0;
                size_t actual_out = 0;
                int backend_code;
                int rc;
                uint64_t emit_next;

                emit_next = pidb_atomic_u64_load_acquire(
                    &context->job_emit_next);
                if ((uint64_t)index >= emit_next
                    && (uint64_t)index - emit_next
                        >= (uint64_t)context->job_dynamic_ring_size) {
                    pidb_mutex_lock(&context->mutex);
                    for (;;) {
                        emit_next = pidb_atomic_u64_load_acquire(
                            &context->job_emit_next);
                        if (context->shutdown || !context->job_running
                            || context->job_result != PIDB_OK
                            || pidb_atomic_u32_load(&context->job_stop) != 0) {
                            stop_loop = 1;
                            break;
                        }
                        if ((uint64_t)index < emit_next
                            || (uint64_t)index - emit_next
                                < (uint64_t)context->job_dynamic_ring_size) {
                            break;
                        }
                        if (pidb_cond_wait(&context->emit_cond,
                                           &context->mutex) != 0) {
                            if (context->job_result == PIDB_OK) {
                                context->job_result = PIDB_ERR_THREAD;
                                pidb_store_error_locked(
                                    context, PIDB_ERR_THREAD,
                                    (uint64_t)index, 0);
                            }
                            pidb_atomic_u32_store(&context->job_stop, 1u);
                            pidb_cond_broadcast(&context->emit_cond);
                            stop_loop = 1;
                            break;
                        }
                    }
                    pidb_mutex_unlock(&context->mutex);
                    if (stop_loop) {
                        break;
                    }
                }
                if (pidb_atomic_u32_load(&context->job_stop) != 0) {
                    stop_loop = 1;
                    break;
                }
                dslot = &context->dynamic_slots[
                    index % context->job_dynamic_ring_size];
                if (dynamic_max_cap != 0 && dynamic_max_cap < max_cap) {
                    max_cap = dynamic_max_cap;
                }
                if (max_cap == 0) {
                    max_cap = 1;
                }
                initial_cap = dynamic_initial_cap != 0
                    ? dynamic_initial_cap
                    : PIDB_DYNAMIC_INITIAL_CAPACITY;
                if (initial_cap > max_cap) {
                    initial_cap = max_cap;
                }
                if (initial_cap == 0) {
                    initial_cap = 1;
                }
                {
                    const size_t initial = initial_cap;
                    if (dslot->capacity < initial) {
                        uint8_t *buffer = (uint8_t *)realloc(
                            dslot->buffer, initial);
                        if (buffer == NULL) {
                            pidb_record_failure(context, PIDB_ERR_NO_MEMORY,
                                                (uint64_t)index, 0);
                            stop_loop = 1;
                            break;
                        }
                        dslot->buffer = buffer;
                        dslot->capacity = initial;
                    }
                }
                use_cap = dslot->capacity;
                if (use_cap > max_cap) {
                    use_cap = max_cap;
                }
                for (;;) {
                    actual_in = 0;
                    actual_out = 0;
                    backend_code = context->config.backend.inflate_ex(
                        input, input_size, dslot->buffer, use_cap,
                        &actual_in, &actual_out, (uint64_t)index,
                        state, context->config.backend.userdata);
                    if (backend_code == 0) {
                        if (actual_in != input_size
                            || actual_out > use_cap) {
                            pidb_record_failure(
                                context, PIDB_ERR_SIZE_MISMATCH,
                                (uint64_t)index, 0);
                            stop_loop = 1;
                        }
                        break;
                    }
                    if (backend_code == PIDB_BACKEND_INSUFFICIENT_OUTPUT) {
                        size_t next_cap;
                        uint8_t *buffer;
                        if (use_cap >= max_cap) {
                            pidb_record_failure(
                                context, PIDB_ERR_SIZE_MISMATCH,
                                (uint64_t)index, backend_code);
                            stop_loop = 1;
                            break;
                        }
                        next_cap = use_cap > max_cap / 2
                            ? max_cap : use_cap * 2u;
                        if (next_cap <= use_cap) {
                            next_cap = max_cap;
                        }
                        if (next_cap > dslot->capacity) {
                            buffer = (uint8_t *)realloc(
                                dslot->buffer, next_cap);
                            if (buffer == NULL) {
                                pidb_record_failure(
                                    context, PIDB_ERR_NO_MEMORY,
                                    (uint64_t)index, 0);
                                stop_loop = 1;
                                break;
                            }
                            dslot->buffer = buffer;
                            dslot->capacity = next_cap;
                        }
                        use_cap = next_cap;
                        continue;
                    }
                    pidb_record_failure(context, PIDB_ERR_BACKEND,
                                        (uint64_t)index, backend_code);
                    stop_loop = 1;
                    break;
                }
                if (stop_loop) {
                    break;
                }
                if (context->dynamic_decoded != NULL) {
                    rc = context->dynamic_decoded(
                        context->dynamic_userdata, (uint64_t)index,
                        dslot->buffer, actual_out, state);
                    if (rc != 0) {
                        pidb_record_failure(context, PIDB_ERR_BACKEND,
                                            (uint64_t)index, rc);
                        stop_loop = 1;
                        break;
                    }
                }
                /*
                 * Retain only the buffer actually needed by this block.  The
                 * initial capacity is deliberately generous to avoid retries;
                 * shrinking in place keeps the ordered ring's resident memory
                 * proportional to real block outputs without touching
                 * scheduling or lookahead.
                 */
                if (actual_out < dslot->capacity) {
                    const size_t target = actual_out == 0 ? 1 : actual_out;
                    if (dslot->capacity - target > target / 4u + 4096u) {
                        uint8_t *shrunk = (uint8_t *)realloc(
                            dslot->buffer, target);
                        if (shrunk != NULL) {
                            dslot->buffer = shrunk;
                            dslot->capacity = target;
                        }
                    }
                }
                pidb_mutex_lock(&context->mutex);
                if (context->shutdown || !context->job_running
                    || context->job_result != PIDB_OK
                    || pidb_atomic_u32_load(&context->job_stop) != 0) {
                    pidb_mutex_unlock(&context->mutex);
                    stop_loop = 1;
                    break;
                }
                dslot->output_size = actual_out;
                dslot->ready = 1;
                if (!context->job_dynamic_emitter_busy) {
                    context->job_dynamic_emitter_busy = 1;
                    pidb_mutex_unlock(&context->mutex);
                    if (pidb_drain_dynamic(context) != 0) {
                        stop_loop = 1;
                        break;
                    }
                } else {
                    pidb_mutex_unlock(&context->mutex);
                }
                ++done;
                input_bytes += stat_input_size;
                output_bytes += actual_out;
                continue;
            }

            {
                void *output;
                size_t output_size = (size_t)static_block->output.size;
                unsigned char zero_output = 0;
                size_t actual_output = PIDB_SIZE_MAX;
                int backend_code;

                /*
                 * Zero-length output blocks write no bytes.  Give the backend
                 * a non-NULL, writable one-byte placeholder on this worker's
                 * stack rather than a NULL or one-past pointer; the backend
                 * contract forbids dereferencing it when output_size is zero.
                 */
                if (output_size == 0) {
                    output = (void *)&zero_output;
                } else {
                    output = (void *)(context->output
                                      + (size_t)static_block->output.offset);
                }
                backend_code = context->config.backend.inflate(
                    input, input_size, output, output_size, &actual_output,
                    state, context->config.backend.userdata);
                if (backend_code != 0) {
                    pidb_record_failure(context, PIDB_ERR_BACKEND,
                                        (uint64_t)index, backend_code);
                    stop_loop = 1;
                    break;
                }
                if (actual_output != output_size) {
                    pidb_record_failure(context, PIDB_ERR_SIZE_MISMATCH,
                                        (uint64_t)index, 0);
                    stop_loop = 1;
                    break;
                }
                ++done;
                input_bytes += stat_input_size;
                output_bytes += static_block->output.size;
            }
        }
    }

    slot->f.blocks_done = done;
    slot->f.input_bytes = input_bytes;
    slot->f.output_bytes = output_bytes;
}

static void
pidb_finalize_locked(pidb_context *context)
{
    uint64_t blocks_done = 0;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = 0;
    uint32_t i;
    for (i = 0; i < context->job_effective_workers; ++i) {
        const pidb_worker_slot *slot = &context->slots[i];
        blocks_done = pidb_saturating_add(blocks_done, slot->f.blocks_done);
        input_bytes = pidb_saturating_add(input_bytes, slot->f.input_bytes);
        output_bytes = pidb_saturating_add(output_bytes, slot->f.output_bytes);
    }
    context->total_blocks_done =
        pidb_saturating_add(context->total_blocks_done, blocks_done);
    context->total_input_bytes =
        pidb_saturating_add(context->total_input_bytes, input_bytes);
    context->total_output_bytes =
        pidb_saturating_add(context->total_output_bytes, output_bytes);

    context->last_stats.blocks_total = (uint64_t)context->block_count;
    context->last_stats.blocks_done = blocks_done;
    context->last_stats.input_bytes = input_bytes;
    context->last_stats.output_bytes = output_bytes;
    context->last_stats.total_blocks_done = context->total_blocks_done;
    context->last_stats.total_input_bytes = context->total_input_bytes;
    context->last_stats.total_output_bytes = context->total_output_bytes;
    context->last_stats.workers = context->job_effective_workers;
    context->last_stats.reserved = 0;
}

static pidb_result
pidb_complete_job_locked(pidb_context *context)
{
    pidb_result result;
    pidb_finalize_locked(context);
    result = context->job_result;
    context->last_result = result;
    context->job_active = 0;
    /* Release references to caller-owned buffers; none are used after wait. */
    context->input = NULL;
    context->output = NULL;
    context->output_size = 0;
    context->blocks = NULL;
    context->dynamic_blocks = NULL;
    context->block_count = 0;
    return result;
}

static pidb_result
pidb_start_job_common(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    const pidb_internal_dynamic_block *dynamic_blocks,
    size_t block_count,
    int external,
    int dynamic_job)
{
    pidb_result result;
    uint64_t bad_index = PIDB_UINT64_MAX;
    uint64_t total_work = 0;
    uint32_t workers;
    uint32_t effective;
    size_t batch = 1;
    int inline_run = 0;
    int dynamic_direct = 0;
    size_t dynamic_ring = 0;

    if (context == NULL || (external && dynamic_job)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }

    pidb_mutex_lock(&context->mutex);
    if (context->job_active) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    if (!dynamic_job
        && (context->dynamic_decoded != NULL
            || context->dynamic_emit != NULL)) {
        /* The GZIP adapter owns the context between its per-member jobs. */
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    pidb_store_error_locked(context, PIDB_OK, PIDB_UINT64_MAX, 0);

    if (dynamic_job) {
        result = pidb_validate_dynamic_job(
            input, input_size, output, output_size,
            dynamic_blocks, block_count, &bad_index);
    } else {
        result = pidb_validate_static_job(
            context, input, input_size, output, output_size,
            blocks, block_count, &bad_index, &total_work);
    }
    if (result != PIDB_OK) {
        pidb_store_error_locked(context, result, bad_index, 0);
        pidb_mutex_unlock(&context->mutex);
        return result;
    }
    if (dynamic_job
        && ((context->config.backend.capabilities
             & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0
            || context->dynamic_decoded == NULL
            || context->dynamic_emit == NULL)) {
        pidb_store_error_locked(context, PIDB_ERR_UNSUPPORTED,
                                PIDB_UINT64_MAX, 0);
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_UNSUPPORTED;
    }
    if (!dynamic_job
        && (context->config.backend.capabilities
            & (uint32_t)PIDB_BACKEND_CAP_INFLATE) == 0) {
        pidb_store_error_locked(context, PIDB_ERR_UNSUPPORTED,
                                PIDB_UINT64_MAX, 0);
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_UNSUPPORTED;
    }

    workers = pidb_resolve_workers(context->config.worker_count);
    if (workers > (uint32_t)1 && block_count == 0) {
        effective = 0;
    } else if ((uint64_t)workers > (uint64_t)block_count) {
        effective = (uint32_t)block_count;
    } else {
        effective = workers;
    }
    if (block_count != 0 && effective == 0) {
        effective = 1;
    }
    if (!dynamic_job && effective > 1
        && (uint64_t)block_count > (uint64_t)effective * 64u) {
        uint64_t average_work = total_work / (uint64_t)block_count;
        if (average_work <= 8192u) {
            uint64_t batch64 = (uint64_t)block_count
                / ((uint64_t)effective * 32u);
            if (batch64 == 0) {
                batch64 = 1;
            }
            if (batch64 > 256u) {
                batch64 = 256u;
            }
            batch = (size_t)batch64;
        }
    }

    if (dynamic_job) {
        dynamic_direct = effective == 1 && output != NULL
            && output_size > 0;
        if (!dynamic_direct) {
            size_t extra = effective < 16 ? (size_t)effective : 16;
            size_t ring_index;
            dynamic_ring = (size_t)effective + extra;
            if (dynamic_ring < 4) {
                dynamic_ring = 4;
            }
            if (dynamic_ring > block_count) {
                dynamic_ring = block_count;
            }
            if (dynamic_ring == 0) {
                dynamic_ring = 1;
            }
            result = pidb_ensure_dynamic_slots(context, dynamic_ring);
            if (result != PIDB_OK) {
                pidb_store_error_locked(context, result,
                                        PIDB_UINT64_MAX, 0);
                pidb_mutex_unlock(&context->mutex);
                return result;
            }
            for (ring_index = 0; ring_index < dynamic_ring; ++ring_index) {
                context->dynamic_slots[ring_index].ready = 0;
                context->dynamic_slots[ring_index].output_size = 0;
            }
        }
    }

    result = pidb_ensure_slot_states(context, effective);
    if (result != PIDB_OK) {
        pidb_mutex_unlock(&context->mutex);
        return result;
    }

    if (!external && effective > 1) {
        result = pidb_ensure_pool(context, effective);
        if (result != PIDB_OK) {
            context->last_error.code = result;
            context->last_error.block_index = PIDB_UINT64_MAX;
            context->last_error.backend_code = 0;
            pidb_mutex_unlock(&context->mutex);
            return result;
        }
    }

    context->input = (const uint8_t *)input;
    context->output = (uint8_t *)output;
    context->output_size = output_size;
    context->blocks = dynamic_job ? NULL : blocks;
    context->dynamic_blocks = dynamic_job ? dynamic_blocks : NULL;
    context->block_count = block_count;
    context->job_batch_size = batch;
    context->job_effective_workers = effective;
    context->job_workers_finished = 0;
    context->job_external_active = 0;
    context->job_result = PIDB_OK;
    context->job_active = 1;
    context->job_external = external ? 1 : 0;
    context->job_dispatch_pool = (!external && effective > 1) ? 1 : 0;
    context->job_has_dynamic = dynamic_job;
    context->job_dynamic_direct = dynamic_direct;
    context->job_dynamic_ring_size = dynamic_ring;
    context->job_dynamic_emitter_busy = 0;
    pidb_atomic_u64_store_release(&context->job_emit_next, 0);
    context->job_dynamic_output_offset = 0;
    context->job_running = (block_count == 0) ? 0 : 1;
    context->job_seq++;
    pidb_atomic_u64_store(&context->job_next, 0);
    /*
     * The GZIP adapter runs each member as a separate dynamic sub-job and
     * carries cancellation across those sub-jobs through cancel_requested.
     * A failed sub-job also sets job_stop, so clear job_stop for every new
     * sub-job and re-apply the latched cancellation request if present.
     */
    if (context->dynamic_decoded == NULL && context->dynamic_emit == NULL) {
        pidb_atomic_u32_store(&context->cancel_requested, 0);
        pidb_atomic_u32_store(&context->job_stop, 0);
    } else if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
        pidb_atomic_u32_store(&context->job_stop, 1);
    } else {
        pidb_atomic_u32_store(&context->job_stop, 0);
    }

    if (!external && block_count != 0 && effective == 1) {
        inline_run = 1;
    } else if (context->job_dispatch_pool) {
        pidb_cond_broadcast(&context->work_cond);
    }
    pidb_mutex_unlock(&context->mutex);

    if (inline_run) {
        pidb_process_worker(context, 0);
        pidb_mutex_lock(&context->mutex);
        context->job_workers_finished = 1;
        context->job_running = 0;
        pidb_cond_broadcast(&context->done_cond);
        pidb_mutex_unlock(&context->mutex);
    }
    return PIDB_OK;
}

static pidb_result
pidb_start_job(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count,
    int external)
{
    return pidb_start_job_common(context, input, input_size, output,
                                 output_size, blocks, NULL, block_count,
                                 external, 0);
}

static pidb_result
pidb_begin_dynamic(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_internal_dynamic_block *blocks,
    size_t block_count)
{
    return pidb_start_job_common(context, input, input_size, output,
                                 output_size, NULL, blocks, block_count,
                                 0, 1);
}

static pidb_result
pidb_run_dynamic(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_internal_dynamic_block *blocks,
    size_t block_count)
{
    pidb_result result = pidb_begin_dynamic(context, input, input_size,
                                            output, output_size,
                                            blocks, block_count);
    if (result != PIDB_OK) {
        return result;
    }
    return pidb_wait(context);
}

static pidb_result
pidb_validate_backend(const pidb_backend *backend)
{
    const uint32_t caps = backend->capabilities;
    if (backend->reserved != 0 || (caps & ~PIDB_BACKEND_CAP_ALL) != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (((caps & (uint32_t)PIDB_BACKEND_CAP_INFLATE) != 0)
        != (backend->inflate != NULL)
        || ((caps & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) != 0)
        != (backend->inflate_ex != NULL)
        || ((caps & (uint32_t)PIDB_BACKEND_CAP_CRC32) != 0)
        != (backend->crc32 != NULL)
        || ((caps & (uint32_t)PIDB_BACKEND_CAP_WORKER_STATE) != 0)
        != (backend->worker_init != NULL)
        || ((caps & (uint32_t)PIDB_BACKEND_CAP_WORKER_STATE) != 0)
        != (backend->worker_free != NULL)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    return PIDB_OK;
}

static pidb_result
pidb_context_create_common(const pidb_config *config,
                           pidb_context **out_context,
                           int require_inflate,
                           int require_inflate_ex)
{
    pidb_context *context;
    int mutex_ok;
    int work_ok;
    pidb_result backend_result;

    if (out_context != NULL) {
        *out_context = NULL;
    }
    if (config == NULL || out_context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    backend_result = pidb_validate_backend(&config->backend);
    if (backend_result != PIDB_OK) {
        return backend_result;
    }
    if ((require_inflate
         && (config->backend.capabilities
             & (uint32_t)PIDB_BACKEND_CAP_INFLATE) == 0)
        || (require_inflate_ex
            && (config->backend.capabilities
                & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if ((config->flags & ~PIDB_KNOWN_CONFIG_FLAGS) != 0) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }

    context = (pidb_context *)calloc(1, sizeof(*context));
    if (context == NULL) {
        return PIDB_ERR_NO_MEMORY;
    }
    context->config = *config;
    context->last_result = PIDB_OK;
    context->last_error.code = PIDB_OK;
    context->last_error.block_index = PIDB_UINT64_MAX;
    context->last_error.backend_code = 0;

    mutex_ok = pidb_mutex_init(&context->mutex);
    if (mutex_ok != 0) {
        free(context);
        return PIDB_ERR_THREAD;
    }
    work_ok = pidb_cond_init(&context->work_cond);
    if (work_ok != 0) {
        pidb_mutex_destroy(&context->mutex);
        free(context);
        return PIDB_ERR_THREAD;
    }
    if (pidb_cond_init(&context->done_cond) != 0) {
        pidb_cond_destroy(&context->work_cond);
        pidb_mutex_destroy(&context->mutex);
        free(context);
        return PIDB_ERR_THREAD;
    }
    if (pidb_cond_init(&context->emit_cond) != 0) {
        pidb_cond_destroy(&context->done_cond);
        pidb_cond_destroy(&context->work_cond);
        pidb_mutex_destroy(&context->mutex);
        free(context);
        return PIDB_ERR_THREAD;
    }
    pidb_atomic_u64_store(&context->job_next, 0);
    pidb_atomic_u32_store(&context->job_stop, 0);
    pidb_atomic_u32_store(&context->cancel_requested, 0);
    *out_context = context;
    return PIDB_OK;
}


pidb_result
pidb_context_create(const pidb_config *config, pidb_context **out_context)
{
    return pidb_context_create_common(config, out_context, 1, 0);
}

pidb_result
pidb_gzip_context_create(const pidb_config *config,
                         pidb_context **out_context)
{
    return pidb_context_create_common(config, out_context, 0, 1);
}

void
pidb_context_destroy(pidb_context *context)
{
    size_t i;
    if (context == NULL) {
        return;
    }
    pidb_mutex_lock(&context->mutex);
    context->shutdown = 1;
    pidb_atomic_u32_store(&context->job_stop, 1);
    pidb_cond_broadcast(&context->work_cond);
    pidb_cond_broadcast(&context->done_cond);
    pidb_cond_broadcast(&context->emit_cond);
    pidb_mutex_unlock(&context->mutex);

    for (i = 0; i < context->pool_count; ++i) {
        pidb_pool_thread *thread = context->pool[i];
        pidb_thread_join(thread->thread);
        free(thread);
    }
    free(context->pool);

    for (i = 0; i < context->slots_capacity; ++i) {
        pidb_worker_slot *slot = &context->slots[i];
        free(slot->f.scratch);
        if (slot->f.initialized
            && (context->config.backend.capabilities
                & (uint32_t)PIDB_BACKEND_CAP_WORKER_STATE) != 0) {
            context->config.backend.worker_free(
                slot->f.backend_state, (uint32_t)i,
                context->config.backend.userdata);
        }
    }
    for (i = 0; i < context->dynamic_slot_capacity; ++i) {
        free(context->dynamic_slots[i].buffer);
    }
    free(context->dynamic_slots);
    free(context->slots);
    free(context->spans);
    pidb_cond_destroy(&context->emit_cond);
    pidb_cond_destroy(&context->done_cond);
    pidb_cond_destroy(&context->work_cond);
    pidb_mutex_destroy(&context->mutex);
    free(context);
}

pidb_result
pidb_set_workers(pidb_context *context, uint32_t worker_count)
{
    if (context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    if (context->job_active) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    context->config.worker_count = worker_count;
    pidb_mutex_unlock(&context->mutex);
    return PIDB_OK;
}

uint32_t
pidb_get_workers(pidb_context *context)
{
    uint32_t workers;
    if (context == NULL) {
        return 0;
    }
    pidb_mutex_lock(&context->mutex);
    workers = context->config.worker_count;
    pidb_mutex_unlock(&context->mutex);
    return workers;
}

uint32_t
pidb_job_workers(pidb_context *context)
{
    uint32_t workers;
    if (context == NULL) {
        return 0;
    }
    pidb_mutex_lock(&context->mutex);
    workers = context->job_effective_workers;
    pidb_mutex_unlock(&context->mutex);
    return workers;
}

pidb_result
pidb_run(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count)
{
    pidb_result result = pidb_begin(context, input, input_size, output,
                                    output_size, blocks, block_count);
    if (result != PIDB_OK) {
        return result;
    }
    return pidb_wait(context);
}

pidb_result
pidb_begin(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count)
{
    return pidb_start_job(context, input, input_size, output, output_size,
                          blocks, block_count, 0);
}

pidb_result
pidb_begin_external(
    pidb_context *context,
    const void *input,
    size_t input_size,
    void *output,
    size_t output_size,
    const pidb_block *blocks,
    size_t block_count)
{
    return pidb_start_job(context, input, input_size, output, output_size,
                          blocks, block_count, 1);
}

pidb_result
pidb_worker_execute(pidb_context *context, uint32_t worker_index)
{
    pidb_worker_slot *slot;
    if (context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    if (!context->job_active) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (!context->job_external) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (worker_index >= context->job_effective_workers) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    slot = &context->slots[worker_index];
    if (slot->f.external_used) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if (pidb_atomic_u32_load(&context->job_stop) != 0) {
        slot->f.external_used = 1;
        context->job_workers_finished++;
        if (context->job_workers_finished == context->job_effective_workers
            || context->job_external_active == 0) {
            context->job_running = 0;
            pidb_cond_broadcast(&context->done_cond);
        }
        pidb_mutex_unlock(&context->mutex);
        return PIDB_OK;
    }
    if (!context->job_running) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    slot->f.external_used = 1;
    context->job_external_active++;
    pidb_mutex_unlock(&context->mutex);

    pidb_process_worker(context, worker_index);

    pidb_mutex_lock(&context->mutex);
    context->job_external_active--;
    context->job_workers_finished++;
    if (context->job_workers_finished == context->job_effective_workers
        || (pidb_atomic_u32_load(&context->job_stop) != 0
            && context->job_external_active == 0)) {
        context->job_running = 0;
        pidb_cond_broadcast(&context->done_cond);
    }
    pidb_mutex_unlock(&context->mutex);
    return PIDB_OK;
}

pidb_result
pidb_wait(pidb_context *context)
{
    pidb_result result;
    if (context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    if (!context->job_active) {
        result = context->last_result;
        pidb_mutex_unlock(&context->mutex);
        return result;
    }
    while (context->job_running) {
        if (pidb_cond_wait(&context->done_cond, &context->mutex) != 0) {
            if (context->job_result == PIDB_OK) {
                context->job_result = PIDB_ERR_THREAD;
                pidb_store_error_locked(context, PIDB_ERR_THREAD,
                                        PIDB_UINT64_MAX, 0);
            }
            pidb_atomic_u32_store(&context->job_stop, 1u);
            pidb_cond_broadcast(&context->emit_cond);
            pidb_cond_broadcast(&context->work_cond);
            pidb_cond_wait_backoff(&context->mutex);
        }
    }
    result = pidb_complete_job_locked(context);
    pidb_mutex_unlock(&context->mutex);
    return result;
}

pidb_result
pidb_poll(pidb_context *context)
{
    pidb_result result;
    if (context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    if (!context->job_active) {
        result = context->last_result;
        pidb_mutex_unlock(&context->mutex);
        return result;
    }
    if (context->job_running) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    result = context->job_result;
    pidb_mutex_unlock(&context->mutex);
    return result;
}

pidb_result
pidb_cancel(pidb_context *context)
{
    if (context == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    if (context->job_active && context->job_running) {
        if (context->job_result == PIDB_OK) {
            context->job_result = PIDB_ERR_CANCELLED;
            pidb_store_error_locked(context, PIDB_ERR_CANCELLED,
                                    PIDB_UINT64_MAX, 0);
        }
        pidb_atomic_u32_store(&context->cancel_requested, 1u);
        pidb_atomic_u32_store(&context->job_stop, 1u);
        pidb_cond_broadcast(&context->emit_cond);
        if (context->job_external && context->job_external_active == 0) {
            context->job_running = 0;
            pidb_cond_broadcast(&context->done_cond);
        }
    } else if (context->dynamic_decoded != NULL
               || context->dynamic_emit != NULL) {
        /*
         * A GZIP run is active between its per-member sub-jobs.  Latch the
         * request so the adapter observes it before starting or accepting
         * the next member.
         */
        pidb_atomic_u32_store(&context->cancel_requested, 1u);
    }
    pidb_mutex_unlock(&context->mutex);
    return PIDB_OK;
}

pidb_result
pidb_get_stats(pidb_context *context, pidb_stats *out_stats)
{
    if (context == NULL || out_stats == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    *out_stats = context->last_stats;
    pidb_mutex_unlock(&context->mutex);
    return PIDB_OK;
}

pidb_result
pidb_get_error(pidb_context *context, pidb_error_info *out_error)
{
    if (context == NULL || out_error == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    pidb_mutex_lock(&context->mutex);
    *out_error = context->last_error;
    pidb_mutex_unlock(&context->mutex);
    return PIDB_OK;
}

/* ------------------------------------------------------------------------- */
/* GZIP (pigz -i independent-block) adapter                                  */
/* ------------------------------------------------------------------------- */

static void
pidb_crc32_make_table(uint32_t table[8][256])
{
    uint32_t n;
    for (n = 0; n < 256; ++n) {
        uint32_t c = n;
        int k;
        for (k = 0; k < 8; ++k) {
            c = (c & 1u) != 0 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        }
        table[0][n] = c;
    }
    for (n = 1; n < 8; ++n) {
        uint32_t i;
        for (i = 0; i < 256; ++i) {
            const uint32_t c = table[n - 1][i];
            table[n][i] = table[0][c & 0xffu] ^ (c >> 8);
        }
    }
}

static uint32_t
pidb_crc32_update(uint32_t crc,
                  const void *data,
                  size_t size,
                  uint32_t table[8][256])
{
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (size >= 8) {
        const uint32_t lo = (uint32_t)p[0]
            | ((uint32_t)p[1] << 8)
            | ((uint32_t)p[2] << 16)
            | ((uint32_t)p[3] << 24);
        const uint32_t hi = (uint32_t)p[4]
            | ((uint32_t)p[5] << 8)
            | ((uint32_t)p[6] << 16)
            | ((uint32_t)p[7] << 24);
        crc ^= lo;
        crc = table[7][crc & 0xffu]
            ^ table[6][(crc >> 8) & 0xffu]
            ^ table[5][(crc >> 16) & 0xffu]
            ^ table[4][(crc >> 24) & 0xffu]
            ^ table[3][hi & 0xffu]
            ^ table[2][(hi >> 8) & 0xffu]
            ^ table[1][(hi >> 16) & 0xffu]
            ^ table[0][(hi >> 24) & 0xffu];
        p += 8;
        size -= 8;
    }
    while (size != 0) {
        crc = table[0][(crc ^ *p++) & 0xffu] ^ (crc >> 8);
        --size;
    }
    return ~crc;
}

static uint32_t
pidb_gf2_matrix_times(const uint32_t matrix[32], uint32_t vector)
{
    uint32_t sum = 0;
    int index = 0;
    while (vector != 0) {
        if ((vector & 1u) != 0) {
            sum ^= matrix[index];
        }
        vector >>= 1;
        ++index;
    }
    return sum;
}

static void
pidb_gf2_matrix_square(uint32_t square[32], const uint32_t matrix[32])
{
    int n;
    for (n = 0; n < 32; ++n) {
        square[n] = pidb_gf2_matrix_times(matrix, matrix[n]);
    }
}

/*
 * Matrix powers for CRC-32 combination.  powers[k] represents multiplication
 * by x^(8 * 2^k) in GF(2), matching one bit of a byte-length argument.  The
 * matrices depend only on the CRC polynomial, so build them once per member
 * rather than recomputing the same squarings for every block.
 */
static void
pidb_crc32_powers_ensure(uint32_t powers[64][32],
                         size_t *power_count,
                         size_t bit)
{
    if (*power_count == 0) {
        uint32_t odd[32];
        uint32_t even[32];
        uint32_t row = 1;
        int n;
        odd[0] = 0xedb88320u;
        for (n = 1; n < 32; ++n) {
            odd[n] = row;
            row <<= 1;
        }
        pidb_gf2_matrix_square(even, odd);
        pidb_gf2_matrix_square(odd, even);
        pidb_gf2_matrix_square(powers[0], odd);
        *power_count = 1;
    }
    while (*power_count <= bit) {
        pidb_gf2_matrix_square(powers[*power_count],
                               powers[*power_count - 1]);
        ++*power_count;
    }
}

static uint32_t
pidb_crc32_combine(uint32_t crc1,
                   uint32_t crc2,
                   uint64_t len2,
                   uint32_t powers[64][32],
                   size_t *power_count)
{
    size_t bit = 0;
    if (len2 == 0) {
        return crc1;
    }
    if (crc1 == 0) {
        return crc2;
    }
    while (len2 != 0) {
        if ((len2 & 1u) != 0) {
            pidb_crc32_powers_ensure(powers, power_count, bit);
            crc1 = pidb_gf2_matrix_times(powers[bit], crc1);
        }
        len2 >>= 1;
        ++bit;
    }
    return crc1 ^ crc2;
}

static uint32_t
pidb_load_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

typedef struct pidb_gzip_state {
    uint8_t *output;
    size_t output_limit;
    size_t output_offset;
    size_t block_count;
    uint32_t *block_crcs;
    uint64_t *block_sizes;
    uint8_t *block_decoded;
    uint32_t (*crc_table)[256];
    pidb_crc32_fn crc_callback;
    void *crc_userdata;
    pidb_gzip_output_fn output_fn;
    void *output_fn_userdata;
    int output_failed;
    int output_callback_failed;
    uint64_t trial_work_used;
    uint64_t trial_work_limit;
    int trial_limit_hit;
} pidb_gzip_state;

static uint32_t
pidb_gzip_crc32(pidb_gzip_state *state, const void *data, size_t size)
{
    if (state->crc_callback != NULL) {
        return state->crc_callback(0, data, size, state->crc_userdata);
    }
    return pidb_crc32_update(0, data, size, state->crc_table);
}

static int
pidb_gzip_decoded_callback(void *userdata,
                           uint64_t block_index,
                           const void *output,
                           size_t output_size,
                           void *worker_state)
{
    pidb_gzip_state *state = (pidb_gzip_state *)userdata;
    (void)worker_state;
    if (block_index >= (uint64_t)state->block_count) {
        return 1;
    }
    state->block_crcs[block_index] = pidb_gzip_crc32(state, output,
                                                     output_size);
    state->block_sizes[block_index] = (uint64_t)output_size;
    if (state->block_decoded != NULL) {
        state->block_decoded[block_index] = 1;
    }
    return 0;
}

static int
pidb_gzip_emit_callback(void *userdata,
                        uint64_t block_index,
                        const void *output,
                        size_t output_size)
{
    pidb_gzip_state *state = (pidb_gzip_state *)userdata;
    if (block_index >= (uint64_t)state->block_count) {
        return 1;
    }
    if (output_size != 0) {
        if (state->output_offset > state->output_limit
            || output_size > state->output_limit - state->output_offset) {
            state->output_failed = 1;
            return 2;
        }
        if (state->output_fn != NULL) {
            if (state->output_fn(state->output_fn_userdata,
                                 output, output_size) != 0) {
                state->output_callback_failed = 1;
                return 2;
            }
        } else {
            if (state->output == NULL) {
                state->output_failed = 1;
                return 2;
            }
            if ((const uint8_t *)output
                != state->output + state->output_offset) {
                memcpy(state->output + state->output_offset, output, output_size);
            }
        }
        state->output_offset += output_size;
    }
    return 0;
}

static int
pidb_gzip_discard_output(void *userdata, const void *data, size_t size)
{
    (void)userdata;
    (void)data;
    (void)size;
    return 0;
}

static pidb_result
pidb_gzip_parse_header(const uint8_t *data,
                       size_t input_size,
                       size_t offset,
                       pidb_gzip_state *state,
                       size_t *deflate_start)
{
    uint8_t flags;
    size_t pos;
    if (offset > input_size || input_size - offset < 10) {
        return PIDB_ERR_INVALID_GZIP;
    }
    if (data[offset] != 0x1fu || data[offset + 1] != 0x8bu
        || data[offset + 2] != 8u) {
        return PIDB_ERR_INVALID_GZIP;
    }
    flags = data[offset + 3];
    if ((flags & 0xe0u) != 0) {
        return PIDB_ERR_INVALID_GZIP;
    }
    pos = offset + 10;
    if ((flags & 0x04u) != 0) {
        size_t xlen;
        if (pos > input_size || input_size - pos < 2) {
            return PIDB_ERR_INVALID_GZIP;
        }
        xlen = (size_t)data[pos] | ((size_t)data[pos + 1] << 8);
        pos += 2;
        if (xlen > input_size - pos) {
            return PIDB_ERR_INVALID_GZIP;
        }
        pos += xlen;
    }
    if ((flags & 0x08u) != 0) {
        const uint8_t *nul = (const uint8_t *)memchr(data + pos, 0,
                                                    input_size - pos);
        if (nul == NULL) {
            return PIDB_ERR_INVALID_GZIP;
        }
        pos = (size_t)(nul - data) + 1;
    }
    if ((flags & 0x10u) != 0) {
        const uint8_t *nul = (const uint8_t *)memchr(data + pos, 0,
                                                    input_size - pos);
        if (nul == NULL) {
            return PIDB_ERR_INVALID_GZIP;
        }
        pos = (size_t)(nul - data) + 1;
    }
    if ((flags & 0x02u) != 0) {
        uint16_t expected;
        uint16_t actual;
        if (pos > input_size || input_size - pos < 2) {
            return PIDB_ERR_INVALID_GZIP;
        }
        expected = (uint16_t)data[pos]
            | (uint16_t)((uint16_t)data[pos + 1] << 8);
        actual = (uint16_t)(pidb_gzip_crc32(
            state, data + offset, pos - offset) & 0xffffu);
        if (actual != expected) {
            return PIDB_ERR_INVALID_GZIP;
        }
        pos += 2;
    }
    *deflate_start = pos;
    return PIDB_OK;
}

static pidb_result
pidb_gzip_push_block(pidb_internal_dynamic_block **blocks,
                     size_t *count,
                     size_t *capacity,
                     size_t input_offset,
                     size_t input_size,
                     int sync_flush,
                     size_t max_output)
{
    pidb_internal_dynamic_block *block;
    if (*count >= PIDB_SIZE_MAX / sizeof(pidb_internal_dynamic_block)) {
        return PIDB_ERR_NO_MEMORY;
    }
    if (*count == *capacity) {
        size_t next = *capacity == 0 ? 16 : *capacity * 2;
        pidb_internal_dynamic_block *grown;
        if (next < *count + 1) {
            next = *count + 1;
        }
        if (next > PIDB_SIZE_MAX / sizeof(pidb_internal_dynamic_block)) {
            next = PIDB_SIZE_MAX / sizeof(pidb_internal_dynamic_block);
        }
        grown = (pidb_internal_dynamic_block *)realloc(
            *blocks, next * sizeof(pidb_internal_dynamic_block));
        if (grown == NULL) {
            return PIDB_ERR_NO_MEMORY;
        }
        *blocks = grown;
        *capacity = next;
    }
    block = &(*blocks)[*count];
    memset(block, 0, sizeof(*block));
    block->input_offset = (uint64_t)input_offset;
    block->input_size = (uint64_t)input_size;
    block->max_capacity = max_output == 0 ? 1 : max_output;
    block->initial_capacity = 0;
    block->sync_flush = sync_flush;
    ++(*count);
    return PIDB_OK;
}

typedef struct pidb_gzip_markers {
    size_t *positions;
    size_t count;
    int scanned;
} pidb_gzip_markers;

static pidb_result
pidb_gzip_scan_markers(const uint8_t *data,
                       size_t input_size,
                       pidb_gzip_markers *markers)
{
    static const uint8_t marker[9] = {
        0x00u, 0x00u, 0xffu, 0xffu, 0x00u, 0x00u, 0x00u, 0xffu, 0xffu
    };
    size_t *positions = NULL;
    size_t count = 0;
    size_t capacity = 0;
    size_t scan = 1;
    size_t limit;

    if (markers->scanned) {
        return PIDB_OK;
    }
    if (input_size < 11) {
        markers->scanned = 1;
        return PIDB_OK;
    }
    limit = input_size - 10;
    while (scan <= limit) {
        const uint8_t *hit = (const uint8_t *)memchr(
            data + scan, 0, (limit - scan) + 1);
        size_t position;
        if (hit == NULL) {
            break;
        }
        position = (size_t)(hit - data);
        if (memcmp(data + position, marker, sizeof(marker)) == 0
            && (data[position - 1] & 0xe0u) == 0
            && (data[position + 9] & 0x06u) != 0x06u) {
            if (count == capacity) {
                size_t next = capacity == 0 ? 16 : capacity * 2;
                size_t *grown;
                if (count >= PIDB_SIZE_MAX / sizeof(size_t)) {
                    free(positions);
                    return PIDB_ERR_NO_MEMORY;
                }
                if (next < count + 1) {
                    next = count + 1;
                }
                if (next > PIDB_SIZE_MAX / sizeof(size_t)) {
                    next = PIDB_SIZE_MAX / sizeof(size_t);
                }
                grown = (size_t *)realloc(positions,
                                          next * sizeof(size_t));
                if (grown == NULL) {
                    free(positions);
                    return PIDB_ERR_NO_MEMORY;
                }
                positions = grown;
                capacity = next;
            }
            positions[count++] = position;
        }
        scan = position + 1;
    }
    markers->positions = positions;
    markers->count = count;
    markers->scanned = 1;
    return PIDB_OK;
}

static size_t
pidb_gzip_marker_lower_bound(const size_t *positions,
                             size_t count,
                             size_t value)
{
    size_t low = 0;
    size_t high = count;
    while (low < high) {
        size_t middle = low + (high - low) / 2u;
        if (positions[middle] < value) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

static pidb_result
pidb_gzip_build_blocks(const uint8_t *data,
                       size_t deflate_start,
                       size_t deflate_end,
                       size_t max_output,
                       const pidb_gzip_markers *markers,
                       pidb_internal_dynamic_block **out_blocks,
                       size_t *out_count)
{
    pidb_internal_dynamic_block *blocks = NULL;
    size_t count = 0;
    size_t capacity = 0;
    size_t block_start = deflate_start;
    int found_marker = 0;
    pidb_result result;

    if (deflate_end <= deflate_start) {
        return PIDB_ERR_INVALID_GZIP;
    }
    *out_blocks = NULL;
    *out_count = 0;
    if (deflate_end - deflate_start >= 12) {
        const size_t limit = deflate_end - 11;
        const size_t search_start = deflate_start >= PIDB_SIZE_MAX - 2
            ? PIDB_SIZE_MAX : deflate_start + 2;
        size_t marker_index = pidb_gzip_marker_lower_bound(
            markers->positions, markers->count, search_start);
        while (marker_index < markers->count) {
            size_t position = markers->positions[marker_index];
            if (position > limit) {
                break;
            }
            if (position >= block_start
                && position - block_start >= 2) {
                result = pidb_gzip_push_block(
                    &blocks, &count, &capacity, block_start,
                    (position + 9) - block_start, 1, max_output);
                if (result != PIDB_OK) {
                    free(blocks);
                    return result;
                }
                block_start = position + 9;
                found_marker = 1;
            }
            ++marker_index;
        }
    }
    if (!found_marker) {
        if ((data[deflate_start] & 1u) == 0) {
            return PIDB_ERR_GZIP_NOT_INDEPENDENT;
        }
        result = pidb_gzip_push_block(
            &blocks, &count, &capacity,
            deflate_start, deflate_end - deflate_start, 0, max_output);
    } else {
        if (deflate_end <= block_start) {
            free(blocks);
            return PIDB_ERR_GZIP_NOT_INDEPENDENT;
        }
        result = pidb_gzip_push_block(
            &blocks, &count, &capacity,
            block_start, deflate_end - block_start, 0, max_output);
    }
    if (result != PIDB_OK) {
        free(blocks);
        return result;
    }
    *out_blocks = blocks;
    *out_count = count;
    return PIDB_OK;
}

static uint64_t
pidb_gzip_trial_work_limit(size_t input_size)
{
    const uint64_t bound =
        (uint64_t)pidb_theoretical_deflate_bound(input_size);
    const uint64_t factor = (uint64_t)(uint32_t)PIDB_GZIP_TRIAL_WORK_FACTOR;
    if (factor == 0) {
        return 0;
    }
    if (bound > PIDB_UINT64_MAX / factor) {
        return PIDB_UINT64_MAX;
    }
    return bound * factor;
}

static uint64_t
pidb_gzip_trial_block_charge(const pidb_internal_dynamic_block *block,
                             int decoded,
                             uint64_t output_size)
{
    uint64_t input_size = (uint64_t)block->input_size;
    if (block->sync_flush != 0) {
        input_size = pidb_saturating_add(input_size, 2u);
    }
    if (decoded) {
        return pidb_saturating_add(input_size, output_size);
    }
    /*
     * Failed/attempted blocks do not report actual output.  Charge the
     * theoretical maximum so malformed prefixes that expand before failing
     * are accounted for deterministically.
     */
    return pidb_saturating_add(
        input_size,
        (uint64_t)pidb_theoretical_deflate_bound((size_t)input_size));
}

static pidb_result
pidb_gzip_try_member(pidb_context *context,
                     const uint8_t *data,
                     size_t input_size,
                     size_t deflate_start,
                     size_t deflate_end,
                     uint8_t *output,
                     int validate_only,
                     size_t output_limit,
                     pidb_gzip_state *state,
                     pidb_gzip_markers *markers)
{
    pidb_internal_dynamic_block *blocks = NULL;
    size_t block_count = 0;
    uint32_t *crcs = NULL;
    uint64_t *sizes = NULL;
    uint8_t *decoded = NULL;
    pidb_result result;
    uint32_t member_crc = 0;
    uint64_t member_size = 0;
    uint32_t trailer_crc;
    uint32_t trailer_isize;
    uint32_t crc_powers[64][32];
    size_t crc_power_count = 0;
    size_t i;
    size_t max_cap = output_limit == 0 ? 1 : output_limit;

    if (deflate_end > input_size || input_size - deflate_end < 8) {
        return PIDB_ERR_INVALID_GZIP;
    }
    trailer_isize = pidb_load_le32(data + deflate_end + 4);
    result = pidb_gzip_scan_markers(data, input_size, markers);
    if (result != PIDB_OK) {
        return result;
    }
    result = pidb_gzip_build_blocks(data, deflate_start, deflate_end,
                                    output_limit, markers, &blocks,
                                    &block_count);
    if (result != PIDB_OK) {
        return result;
    }
    if (block_count > PIDB_SIZE_MAX / sizeof(uint32_t)
        || block_count > PIDB_SIZE_MAX / sizeof(uint64_t)) {
        free(blocks);
        return PIDB_ERR_NO_MEMORY;
    }
    if (block_count != 0) {
        const uint64_t isize_hint = (uint64_t)trailer_isize;
        uint64_t average = isize_hint / (uint64_t)block_count;
        size_t hint = 1;
        if (isize_hint % (uint64_t)block_count != 0) {
            ++average;
        }
        while ((uint64_t)hint < average
               && hint <= PIDB_SIZE_MAX / 2) {
            hint <<= 1;
        }
        if ((uint64_t)hint < average) {
            hint = (size_t)PIDB_SIZE_MAX;
        }
        {
            size_t hint_limit = PIDB_DYNAMIC_INITIAL_CAPACITY
                <= PIDB_SIZE_MAX / 2u
                ? PIDB_DYNAMIC_INITIAL_CAPACITY * 2u : PIDB_SIZE_MAX;
            if (hint > hint_limit) {
                hint = hint_limit;
            }
        }
        if ((uint64_t)hint > max_cap) {
            hint = max_cap;
        }
        if (hint == 0) {
            hint = 1;
        }
        {
            size_t hint_index;
            for (hint_index = 0; hint_index < block_count; ++hint_index) {
                size_t block_hint = hint;
                size_t bound = pidb_theoretical_deflate_bound(
                    (size_t)blocks[hint_index].input_size);
                if (bound < block_hint) {
                    block_hint = bound;
                }
                if (block_hint == 0) {
                    block_hint = 1;
                }
                blocks[hint_index].initial_capacity = block_hint;
            }
        }
    }
    crcs = (uint32_t *)calloc(block_count, sizeof(uint32_t));
    sizes = (uint64_t *)calloc(block_count, sizeof(uint64_t));
    if (validate_only && block_count != 0) {
        decoded = (uint8_t *)calloc(block_count, sizeof(uint8_t));
    }
    if (crcs == NULL || sizes == NULL
        || (validate_only && block_count != 0 && decoded == NULL)) {
        free(decoded);
        free(crcs);
        free(sizes);
        free(blocks);
        return PIDB_ERR_NO_MEMORY;
    }
    state->output = output;
    state->output_limit = output_limit;
    state->output_offset = 0;
    state->block_count = block_count;
    state->block_crcs = crcs;
    state->block_sizes = sizes;
    state->block_decoded = decoded;
    state->output_failed = 0;
    state->output_callback_failed = 0;

    result = pidb_run_dynamic(context, data, input_size, output,
                              output != NULL ? output_limit : 0,
                              blocks, block_count);
    if (result == PIDB_OK
        && pidb_atomic_u32_load(&context->cancel_requested) != 0) {
        result = PIDB_ERR_CANCELLED;
    }
    if (validate_only) {
        uint64_t charge = 0;
        for (i = 0; i < block_count; ++i) {
            const int was_decoded = decoded != NULL && decoded[i] != 0;
            const uint64_t block_output = was_decoded ? sizes[i] : 0;
            charge = pidb_saturating_add(
                charge,
                pidb_gzip_trial_block_charge(&blocks[i], was_decoded,
                                             block_output));
        }
        state->trial_work_used =
            pidb_saturating_add(state->trial_work_used, charge);
        if (state->trial_work_used > state->trial_work_limit) {
            state->trial_limit_hit = 1;
        }
    }
    if (result != PIDB_OK) {
        if (!state->output_failed && result == PIDB_ERR_SIZE_MISMATCH) {
            pidb_error_info error;
            if (pidb_get_error(context, &error) == PIDB_OK
                && error.backend_code == PIDB_BACKEND_INSUFFICIENT_OUTPUT) {
                state->output_failed = 1;
            }
        }
        if (state->output_callback_failed) {
            result = PIDB_ERR_OUTPUT;
        } else if (state->output_failed) {
            result = PIDB_ERR_SIZE_MISMATCH;
        } else if (validate_only
                   && (result == PIDB_ERR_BACKEND
                       || result == PIDB_ERR_SIZE_MISMATCH)) {
            result = PIDB_ERR_GZIP_NOT_INDEPENDENT;
        }
        free(blocks);
        free(crcs);
        free(sizes);
        free(decoded);
        return result;
    }
    trailer_crc = pidb_load_le32(data + deflate_end);
    for (i = 0; i < block_count; ++i) {
        if (sizes[i] > PIDB_UINT64_MAX - member_size) {
            result = PIDB_ERR_GZIP_ISIZE;
            break;
        }
        member_size += sizes[i];
        member_crc = pidb_crc32_combine(member_crc, crcs[i], sizes[i],
                                        crc_powers, &crc_power_count);
    }
    if (result == PIDB_OK) {
        if (member_crc != trailer_crc) {
            result = PIDB_ERR_GZIP_CRC;
        } else if ((uint32_t)(member_size & 0xffffffffu) != trailer_isize) {
            result = PIDB_ERR_GZIP_ISIZE;
        } else {
            state->output_offset = (size_t)member_size;
        }
    }
    free(blocks);
    free(crcs);
    free(sizes);
    free(decoded);
    return result;
}

static int
pidb_gzip_result_is_fatal(pidb_result result)
{
    return result == PIDB_ERR_NO_MEMORY
        || result == PIDB_ERR_THREAD
        || result == PIDB_ERR_INVALID_ARGUMENT
        || result == PIDB_ERR_BUSY
        || result == PIDB_ERR_CANCELLED;
}

/*
 * Find the next header-like GZIP member candidate at or after the monotonic
 * scan cursor.  The cursor never moves backwards across members, so each
 * input byte is examined at most once per run.  Candidates are decoded lazily
 * one at a time, so there is no fixed candidate-count limit.
 */
static int
pidb_gzip_next_candidate(const uint8_t *data,
                         size_t input_size,
                         size_t *scan_cursor,
                         size_t deflate_start,
                         pidb_gzip_state *state,
                         size_t *out_position)
{
    size_t scan = *scan_cursor;
    if (scan <= deflate_start) {
        scan = deflate_start + 1;
    }
    while (scan <= input_size && input_size - scan >= 3) {
        const uint8_t *hit = (const uint8_t *)memchr(
            data + scan, 0x1fu, input_size - scan);
        size_t pos;
        size_t start;
        pidb_result header_result;
        if (hit == NULL) {
            break;
        }
        pos = (size_t)(hit - data);
        if (input_size - pos >= 3
            && data[pos + 1] == 0x8bu && data[pos + 2] == 8u
            && pos - deflate_start >= 10) {
            header_result = pidb_gzip_parse_header(
                data, input_size, pos, state, &start);
            if (header_result == PIDB_OK) {
                *scan_cursor = pos + 1;
                *out_position = pos;
                return 1;
            }
        }
        scan = pos + 1;
    }
    *scan_cursor = input_size;
    return 0;
}

pidb_result
pidb_gzip_run(pidb_context *context,
              const void *input,
              size_t input_size,
              void *output,
              size_t output_size,
              pidb_gzip_info *out_info)
{
    const uint8_t *data = (const uint8_t *)input;
    uint8_t *out = (uint8_t *)output;
    uint32_t table[8][256];
    pidb_gzip_state state;
    pidb_gzip_markers markers;
    uint64_t member_output_cursor = 0;
    uint64_t members = 0;
    uint64_t blocks_total = 0;
    size_t member_start = 0;
    size_t scan_cursor = 0;
    pidb_result final_result = PIDB_OK;

    if (out_info != NULL) {
        memset(out_info, 0, sizeof(*out_info));
    }
    if (context == NULL || input == NULL || input_size == 0
        || (output == NULL && output_size != 0)) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if ((context->config.backend.capabilities & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0) {
        return PIDB_ERR_UNSUPPORTED;
    }
    memset(&state, 0, sizeof(state));
    memset(&markers, 0, sizeof(markers));
    state.trial_work_limit = pidb_gzip_trial_work_limit(input_size);
    state.crc_callback = (context->config.backend.capabilities
                          & (uint32_t)PIDB_BACKEND_CAP_CRC32) != 0
        ? context->config.backend.crc32 : NULL;
    state.crc_userdata = context->config.backend.userdata;
    if (state.crc_callback == NULL) {
        pidb_crc32_make_table(table);
        state.crc_table = table;
    }

    pidb_mutex_lock(&context->mutex);
    if (context->job_active || context->dynamic_decoded != NULL
        || context->dynamic_emit != NULL) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    context->dynamic_decoded = pidb_gzip_decoded_callback;
    context->dynamic_emit = pidb_gzip_emit_callback;
    context->dynamic_userdata = &state;
    pidb_atomic_u32_store(&context->cancel_requested, 0);
    pidb_atomic_u32_store(&context->job_stop, 0);
    pidb_mutex_unlock(&context->mutex);

    while (member_start < input_size) {
        size_t deflate_start = 0;
        pidb_result header_result;
        int accepted = 0;
        size_t output_start_size;

        if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
            final_result = PIDB_ERR_CANCELLED;
            break;
        }
        if (member_output_cursor > (uint64_t)output_size) {
            final_result = PIDB_ERR_SIZE_MISMATCH;
            break;
        }
        output_start_size = (size_t)member_output_cursor;
        header_result = pidb_gzip_parse_header(
            data, input_size, member_start, &state, &deflate_start);
        if (header_result != PIDB_OK) {
            final_result = header_result;
            break;
        }
        if (deflate_start >= input_size) {
            final_result = PIDB_ERR_INVALID_GZIP;
            break;
        }
        {
            const size_t remaining_capacity = output_size - output_start_size;
            uint8_t *member_out = out != NULL
                ? out + output_start_size : NULL;
            state.output_fn = pidb_gzip_discard_output;
            state.output_fn_userdata = NULL;
            while (!accepted) {
                size_t candidate_pos = 0;
                pidb_result attempt;
                if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
                    final_result = PIDB_ERR_CANCELLED;
                    break;
                }
                if (!pidb_gzip_next_candidate(
                        data, input_size, &scan_cursor, deflate_start,
                        &state, &candidate_pos)) {
                    break;
                }
                attempt = pidb_gzip_try_member(
                    context, data, input_size, deflate_start,
                    candidate_pos - 8, NULL, 1, remaining_capacity,
                    &state, &markers);
                if (attempt == PIDB_OK) {
                    pidb_result commit;
                    state.output_fn = NULL;
                    state.output_fn_userdata = NULL;
                    commit = pidb_gzip_try_member(
                        context, data, input_size, deflate_start,
                        candidate_pos - 8, member_out,
                        0, remaining_capacity, &state, &markers);
                    if (commit != PIDB_OK) {
                        final_result = commit;
                        break;
                    }
                    member_output_cursor += (uint64_t)state.output_offset;
                    ++members;
                    blocks_total += (uint64_t)state.block_count;
                    member_start = candidate_pos;
                    accepted = 1;
                    break;
                }
                if (pidb_gzip_result_is_fatal(attempt)) {
                    final_result = attempt;
                    break;
                }
                if (state.trial_limit_hit) {
                    break;
                }
            }
            if (final_result != PIDB_OK) {
                break;
            }
            state.output_fn = NULL;
            state.output_fn_userdata = NULL;
            if (!accepted) {
                pidb_result attempt;
                if (input_size >= deflate_start
                    && input_size - deflate_start >= 10) {
                    attempt = pidb_gzip_try_member(
                        context, data, input_size, deflate_start,
                        input_size - 8, member_out,
                        0, remaining_capacity, &state, &markers);
                } else {
                    attempt = PIDB_ERR_INVALID_GZIP;
                }
                if (attempt == PIDB_OK) {
                    member_output_cursor += (uint64_t)state.output_offset;
                    ++members;
                    blocks_total += (uint64_t)state.block_count;
                    member_start = input_size;
                } else if (state.trial_limit_hit
                           && !pidb_gzip_result_is_fatal(attempt)
                           && attempt != PIDB_ERR_OUTPUT
                           && !state.output_failed
                           && !state.output_callback_failed) {
                    final_result = PIDB_ERR_GZIP_TRIAL_BUDGET;
                    break;
                } else {
                    final_result = attempt;
                    break;
                }
            }
        }
    }

    free(markers.positions);
    pidb_mutex_lock(&context->mutex);
    context->dynamic_decoded = NULL;
    context->dynamic_emit = NULL;
    context->dynamic_userdata = NULL;
    pidb_atomic_u32_store(&context->cancel_requested, 0);
    if (final_result != PIDB_OK) {
        context->last_error.code = final_result;
        context->last_error.block_index = PIDB_UINT64_MAX;
        context->last_error.backend_code = 0;
    } else {
        pidb_store_error_locked(context, PIDB_OK, PIDB_UINT64_MAX, 0);
    }
    context->last_result = final_result;
    pidb_mutex_unlock(&context->mutex);
    if (out_info != NULL) {
        /* On failure these count completed members only. */
        out_info->output_size = member_output_cursor;
        out_info->members = members;
        out_info->blocks = blocks_total;
    }
    return final_result;
}

pidb_result
pidb_gzip_decompress(const pidb_config *config,
                     const void *input,
                     size_t input_size,
                     void *output,
                     size_t output_size,
                     pidb_gzip_info *out_info)
{
    pidb_context *context = NULL;
    pidb_result result;
    if (config == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if ((config->backend.capabilities & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0) {
        return PIDB_ERR_UNSUPPORTED;
    }
    result = pidb_gzip_context_create(config, &context);
    if (result != PIDB_OK) {
        return result;
    }
    result = pidb_gzip_run(context, input, input_size, output, output_size,
                           out_info);
    pidb_context_destroy(context);
    return result;
}

pidb_result
pidb_gzip_run_stream(pidb_context *context,
                     const void *input,
                     size_t input_size,
                     pidb_gzip_output_fn output_fn,
                     void *output_userdata,
                     pidb_gzip_info *out_info)
{
    const uint8_t *data = (const uint8_t *)input;
    uint32_t table[8][256];
    pidb_gzip_state state;
    pidb_gzip_markers markers;
    size_t member_start = 0;
    size_t scan_cursor = 0;
    uint64_t members = 0;
    uint64_t blocks_total = 0;
    uint64_t output_total = 0;
    pidb_result result = PIDB_OK;

    if (out_info != NULL) {
        memset(out_info, 0, sizeof(*out_info));
    }
    if (context == NULL || input == NULL || input_size == 0
        || output_fn == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if ((context->config.backend.capabilities
         & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0) {
        return PIDB_ERR_UNSUPPORTED;
    }
    memset(&state, 0, sizeof(state));
    memset(&markers, 0, sizeof(markers));
    state.trial_work_limit = pidb_gzip_trial_work_limit(input_size);
    state.crc_callback = (context->config.backend.capabilities
                          & (uint32_t)PIDB_BACKEND_CAP_CRC32) != 0
        ? context->config.backend.crc32 : NULL;
    state.crc_userdata = context->config.backend.userdata;
    if (state.crc_callback == NULL) {
        pidb_crc32_make_table(table);
        state.crc_table = table;
    }
    state.output_fn = output_fn;
    state.output_fn_userdata = output_userdata;

    pidb_mutex_lock(&context->mutex);
    if (context->job_active || context->dynamic_decoded != NULL
        || context->dynamic_emit != NULL) {
        pidb_mutex_unlock(&context->mutex);
        return PIDB_ERR_BUSY;
    }
    context->dynamic_decoded = pidb_gzip_decoded_callback;
    context->dynamic_emit = pidb_gzip_emit_callback;
    context->dynamic_userdata = &state;
    pidb_atomic_u32_store(&context->cancel_requested, 0);
    pidb_atomic_u32_store(&context->job_stop, 0);
    pidb_mutex_unlock(&context->mutex);

    while (member_start < input_size) {
        size_t deflate_start = 0;
        size_t member_end = input_size;
        int found_boundary = 0;

        if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
            result = PIDB_ERR_CANCELLED;
            break;
        }
        result = pidb_gzip_parse_header(data, input_size, member_start,
                                        &state, &deflate_start);
        if (result != PIDB_OK) {
            break;
        }
        if (deflate_start > input_size
            || input_size - deflate_start < 10) {
            result = PIDB_ERR_INVALID_GZIP;
            break;
        }
        /*
         * Streaming cannot retract bytes already delivered.  Before emitting
         * this member, decode each header-like candidate prefix into a
         * discard sink; the first prefix that validates as a complete member
         * defines this member's end.  Raw header bytes inside compressed
         * payload therefore do not cause false concatenation splits.
         */
        state.output_fn = pidb_gzip_discard_output;
        state.output_fn_userdata = NULL;
        while (!found_boundary) {
            size_t candidate_pos = 0;
            pidb_result attempt;
            if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
                result = PIDB_ERR_CANCELLED;
                break;
            }
            if (!pidb_gzip_next_candidate(
                    data, input_size, &scan_cursor, deflate_start,
                    &state, &candidate_pos)) {
                break;
            }
            attempt = pidb_gzip_try_member(
                context, data, input_size, deflate_start,
                candidate_pos - 8, NULL, 1, PIDB_SIZE_MAX,
                &state, &markers);
            if (attempt == PIDB_OK) {
                member_end = candidate_pos;
                found_boundary = 1;
                break;
            }
            if (pidb_gzip_result_is_fatal(attempt)) {
                result = attempt;
                break;
            }
            if (state.trial_limit_hit) {
                break;
            }
        }
        if (result != PIDB_OK) {
            break;
        }
        if (!found_boundary) {
            member_end = input_size;
        }
        if (pidb_atomic_u32_load(&context->cancel_requested) != 0) {
            result = PIDB_ERR_CANCELLED;
            break;
        }

        state.output_fn = output_fn;
        state.output_fn_userdata = output_userdata;
        result = pidb_gzip_try_member(context, data, input_size,
                                      deflate_start, member_end - 8,
                                      NULL, 0, PIDB_SIZE_MAX,
                                      &state, &markers);
        if (result != PIDB_OK) {
            if (state.trial_limit_hit
                && !pidb_gzip_result_is_fatal(result)
                && result != PIDB_ERR_OUTPUT
                && !state.output_failed
                && !state.output_callback_failed) {
                result = PIDB_ERR_GZIP_TRIAL_BUDGET;
            }
            break;
        }
        output_total = pidb_saturating_add(
            output_total, (uint64_t)state.output_offset);
        ++members;
        blocks_total += (uint64_t)state.block_count;
        member_start = member_end;
    }

    free(markers.positions);
    pidb_mutex_lock(&context->mutex);
    context->dynamic_decoded = NULL;
    context->dynamic_emit = NULL;
    context->dynamic_userdata = NULL;
    pidb_atomic_u32_store(&context->cancel_requested, 0);
    if (result != PIDB_OK) {
        context->last_error.code = result;
        context->last_error.block_index = PIDB_UINT64_MAX;
        context->last_error.backend_code = 0;
    } else {
        pidb_store_error_locked(context, PIDB_OK, PIDB_UINT64_MAX, 0);
    }
    context->last_result = result;
    pidb_mutex_unlock(&context->mutex);
    if (result == PIDB_OK && out_info != NULL) {
        out_info->output_size = output_total;
        out_info->members = members;
        out_info->blocks = blocks_total;
    }
    return result;
}

pidb_result
pidb_gzip_decompress_stream(const pidb_config *config,
                            const void *input,
                            size_t input_size,
                            pidb_gzip_output_fn output_fn,
                            void *output_userdata,
                            pidb_gzip_info *out_info)
{
    pidb_context *context = NULL;
    pidb_result result;
    if (config == NULL || output_fn == NULL) {
        return PIDB_ERR_INVALID_ARGUMENT;
    }
    if ((config->backend.capabilities & (uint32_t)PIDB_BACKEND_CAP_INFLATE_EX) == 0) {
        return PIDB_ERR_UNSUPPORTED;
    }
    result = pidb_gzip_context_create(config, &context);
    if (result != PIDB_OK) {
        return result;
    }
    result = pidb_gzip_run_stream(context, input, input_size, output_fn,
                                  output_userdata, out_info);
    pidb_context_destroy(context);
    return result;
}

#ifdef __cplusplus
}
#endif

#endif /* PIDB_IMPLEMENTATION */
