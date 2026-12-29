#ifndef PIBP_H
#define PIBP_H

#include <stddef.h>
#include <stdint.h>

#include "pibp_version.h"

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(PIBP_BUILD_SHARED)
#    define PIBP_API __declspec(dllexport)
#  elif defined(PIBP_USE_SHARED)
#    define PIBP_API __declspec(dllimport)
#  else
#    define PIBP_API
#  endif
#elif defined(__GNUC__) && __GNUC__ >= 4 && defined(PIBP_BUILD_SHARED)
#  define PIBP_API __attribute__((visibility("default")))
#else
#  define PIBP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PIBP_MAX_THREADS 64

/*
 * Overview
 *
 * pibp exposes C99-compatible PNG/APNG decoding and encoding operations.
 * A read or write context owns one active image operation at a time.
 * Independent contexts may be used concurrently; a single context must not
 * be accessed from multiple threads at the same time.  Worker pools are
 * internal to the library and are created and joined per operation.
 *
 * Defaults for a newly created context:
 *   threads          0 (automatic)
 *   block size       128 KiB
 *   cutoff           128 KiB
 *   compression      level 6
 *   filter           PIBP_FILTER_AUTO
 *   interlace        disabled
 *   palette reduction disabled in the library (CLI enables it by default)
 *   chunk mode       PIBP_CHUNK_DEFAULT
 *
 * Fixed resource limits (not caller-configurable in this API): image width
 * and height at most 1,000,000 pixels each; 512 MiB raw pixel data;
 * 512 MiB + 1 MiB filtered data; 1 GiB input; 516 MiB compressed IDAT data;
 * 128 MiB ancillary metadata total and 16 MiB per chunk; 100,000 PNG chunks;
 * 100,000 piBP entries; 50,000 APNG frames; 256 MiB raw per APNG frame;
 * 512 MiB raw for default image plus frames; 512 MiB compressed APNG frame
 * data total; and a 96 MiB combined buffered-decode budget.
 *
 * By default allocation uses the library's libc/C++ allocation paths.
 * Optional per-context custom allocation callbacks may be installed with
 * pibp_set_allocator() before the context's first allocation; build-time
 * mimalloc support remains a process-wide build option.  A few internal
 * provider/thread-runtime allocations may still use the system allocator as
 * documented in docs/api.md.
 *
 * Naming note: like some other PNG libraries these entry points are staged,
 * but pibp_read_info() performs the complete decode (not just header parsing)
 * and pibp_write_info() prepares metadata rather than encoding; see the read
 * and write workflow comments below.
 */
typedef struct pibp_struct pibp_struct;
typedef struct pibp_info_struct pibp_info_struct;

typedef pibp_struct *pibp_structp;
typedef pibp_info_struct *pibp_infop;

/*
 * Optional per-context custom allocator callbacks.
 *
 * pibp_allocator is a versioned input structure.  Before calling
 * pibp_set_allocator(), the caller must initialize:
 *   struct_size = sizeof(pibp_allocator)
 *   version     = PIBP_ALLOCATOR_VERSION
 *   user_data   = opaque pointer passed back to every callback
 *   malloc_fn   = allocation callback (may be NULL only when allocator is NULL)
 *   realloc_fn  = resize callback
 *   free_fn     = deallocation callback
 *
 * All three callbacks are mandatory.  They must behave like malloc,
 * realloc and free and return memory with normal malloc alignment (suitable
 * for any C/C++ object type).
 * The library never requests a zero-sized allocation; callbacks need not
 * handle size 0 (though size-0 handling like malloc is recommended).
 * The allocator structure is copied into the context; the caller may release
 * it after pibp_set_allocator() returns.  user_data must remain valid until
 * the context and all images transferred from it have been destroyed and all
 * allocations made through the callbacks have been freed.
 *
 * pibp_set_allocator() must succeed before any allocation associated with
 * the context begins (before creating info handles, configuring file paths,
 * chunk/filter lists, or starting an operation).  Calling it after any such
 * allocation returns PIBP_INVALID_ARGUMENT and leaves the previous
 * allocator unchanged.  Passing NULL restores the default system allocator
 * if allocation has not started.
 */
#define PIBP_ALLOCATOR_VERSION 1u

typedef void *(*pibp_malloc_fn)(void *user_data, size_t size);
typedef void *(*pibp_realloc_fn)(void *user_data, void *ptr, size_t size);
typedef void (*pibp_free_fn)(void *user_data, void *ptr);

typedef struct pibp_allocator {
    size_t struct_size;
    uint32_t version;
    void *user_data;
    pibp_malloc_fn malloc_fn;
    pibp_realloc_fn realloc_fn;
    pibp_free_fn free_fn;
} pibp_allocator;

/*
 * Custom I/O callbacks.  The read callback fills up to length bytes in
 * buffer and returns the number read; returning 0 signals end of input.
 * The write callback consumes up to length bytes from buffer and returns the
 * number written.  A write return of 0 or greater than length is an I/O
 * error.  Both callbacks can retrieve the pointer supplied at registration
 * with pibp_get_io_ptr().
 */
typedef size_t (*pibp_read_fn)(
    pibp_structp pibp,
    void *buffer,
    size_t length);
typedef size_t (*pibp_write_fn)(
    pibp_structp pibp,
    const void *buffer,
    size_t length);

/*
 * Public error categories.  PIBP_INVALID_ARGUMENT covers invalid API
 * arguments and configuration; PIBP_INVALID_PNG covers malformed, corrupt or
 * truncated PNG/APNG input; PIBP_UNSUPPORTED_FEATURE covers valid but
 * unsupported formats/features; PIBP_OUT_OF_MEMORY covers allocation
 * failures; PIBP_IO_ERROR covers file/callback I/O failures; PIBP_ERROR is
 * used for other runtime/backend failures.
 */
typedef enum pibp_error {
    PIBP_OK = 0,
    PIBP_ERROR = 1,
    PIBP_INVALID_ARGUMENT = 2,
    PIBP_INVALID_PNG = 3,
    PIBP_UNSUPPORTED_FEATURE = 4,
    PIBP_OUT_OF_MEMORY = 5,
    PIBP_IO_ERROR = 6
} pibp_error;

/*
 * Error-aware callback variants.  These preserve the transfer conventions of
 * pibp_read_fn/pibp_write_fn while adding an error result and an optional
 * application diagnostic written into a library-provided buffer.
 *
 * Before each callback invocation the library sets *error = PIBP_OK and
 * zero-initializes the message buffer (so it starts as an empty
 * NUL-terminated string); the buffer is non-NULL and has the supplied
 * message_capacity bytes.  The buffer remains valid throughout the callback.
 * Callbacks must not write beyond message_capacity.
 *
 * Transfer rules: a read callback fills up to length bytes and returns the
 * number read; returning 0 with *error == PIBP_OK signals end of input.
 * A write callback consumes up to length bytes and returns the number
 * consumed; partial transfers are accepted.  For either callback, a return
 * value greater than length is an invalid transfer.  A write return of 0 with
 * *error == PIBP_OK is invalid progress.
 *
 * Error rules:
 * - To fail, set *error to one of the existing non-OK pibp_error values.  The
 *   return value is ignored on failure.
 * - Optionally write a NUL-terminated diagnostic into message
 *   (message[0] = '\0' means no application-provided diagnostic).  The
 *   library forces message[message_capacity - 1] = '\0' after the callback
 *   returns and reads at most message_capacity bytes, so a buffer filled
 *   without a terminating NUL is safely truncated rather than over-read.
 *   Nonempty diagnostics are copied into context-owned error storage and
 *   truncated to the existing 255-character message policy; an empty message
 *   uses the library fallback diagnostic.
 * - If *error == PIBP_OK but the transfer return is invalid (read > length,
 *   write 0 or > length), the failure maps to PIBP_IO_ERROR.
 * - A valid non-OK error code takes precedence over an invalid transfer
 *   return.  An invalid/unknown error value maps to PIBP_ERROR.
 * - PIBP_OK is never treated as a failure by itself.  Diagnostic text
 *   supplied on a successful transfer is ignored.
 * - The library never retains a pointer into the provided message buffer and
 *   never frees application-owned callback state or io_ptr.
 */
typedef size_t (*pibp_read_fn_ex)(
    pibp_structp pibp,
    void *buffer,
    size_t length,
    pibp_error *error,
    char *message,
    size_t message_capacity);
typedef size_t (*pibp_write_fn_ex)(
    pibp_structp pibp,
    const void *buffer,
    size_t length,
    pibp_error *error,
    char *message,
    size_t message_capacity);

/*
 * Genuine streaming callbacks.  Unlike legacy/_ex callbacks, which buffer a
 * complete input or output image, these callbacks are invoked incrementally
 * while the decoder or encoder progresses.  They use the same io_ptr,
 * error/message buffer, and validation conventions as the _ex callbacks but
 * are registered independently with the _stream setters below.  User
 * callbacks are invoked synchronously and serially on the calling thread of
 * pibp_read_info() / pibp_write_image(); internal worker threads never call
 * them.
 *
 * Read callback contract:
 *   - Fill up to capacity bytes into buffer and return the number actually
 *     read (0..capacity).  A return of 0 with *error == PIBP_OK is EOF.
 *   - Returning fewer than capacity bytes is valid and means no more data is
 *     currently available; the library will call again as needed.
 *   - Returning more than capacity bytes is an invalid transfer and fails
 *     with PIBP_IO_ERROR unless a valid non-OK *error code is set.
 *   - To report an I/O error, set *error to a non-OK pibp_error (typically
 *     PIBP_IO_ERROR) and optionally write a NUL-terminated message.  EOF is
 *     distinct from an error: EOF is return 0 with *error == PIBP_OK.
 *
 * Write callback contract:
 *   - Consume up to length bytes from buffer and return the number actually
 *     written (0..length).  Partial writes are valid; the library retries
 *     until the complete request is written or an error occurs.
 *   - Returning 0 with *error == PIBP_OK for a non-empty request is invalid
 *     progress and fails with PIBP_IO_ERROR; it never loops forever.
 *   - Returning more than length bytes is invalid and fails with PIBP_IO_ERROR.
 *   - To report an I/O error, set *error to a non-OK pibp_error and optionally
 *     write a NUL-terminated message.
 *
 * For both callbacks: on entry *error is PIBP_OK and message is a writable,
 * zero-initialized buffer of message_capacity bytes (at least one byte); the
 * library forces message[message_capacity - 1] = '\0' after the callback and
 * copies nonempty diagnostic text into context-owned error storage using the
 * same precedence rules as the _ex callbacks.  The library never retains a
 * pointer into message or into the callback's io_ptr.
 */
typedef size_t (*pibp_stream_read_fn)(
    pibp_structp pibp,
    void *buffer,
    size_t capacity,
    pibp_error *error,
    char *message,
    size_t message_capacity);
typedef size_t (*pibp_stream_write_fn)(
    pibp_structp pibp,
    const void *buffer,
    size_t length,
    pibp_error *error,
    char *message,
    size_t message_capacity);

typedef enum pibp_chunk_mode {
    PIBP_CHUNK_DEFAULT = 0,
    PIBP_CHUNK_STRIP_SAFE = 1,
    PIBP_CHUNK_STRIP_ALL = 2,
    PIBP_CHUNK_STRIP = 3,
    PIBP_CHUNK_KEEP = 4
} pibp_chunk_mode;

typedef enum pibp_chunk_location {
    PIBP_CHUNK_BEFORE_IDAT = 0,
    PIBP_CHUNK_AFTER_IDAT = 1
} pibp_chunk_location;

/* Row-filter strategies, matching the CLI --filter numbers. */
typedef enum pibp_filter {
    PIBP_FILTER_NONE = 0,
    PIBP_FILTER_SUB = 1,
    PIBP_FILTER_UP = 2,
    PIBP_FILTER_AVERAGE = 3,
    PIBP_FILTER_PAETH = 4,
    PIBP_FILTER_MIN_SUM = 5,
    PIBP_FILTER_ENTROPY = 6,
    PIBP_FILTER_BIGRAMS = 7,
    PIBP_FILTER_BIGENT = 8,
    PIBP_FILTER_BRUTE = 9,
    PIBP_FILTER_RUN_LENGTH = 10,
    PIBP_FILTER_CONDITIONAL_ENTROPY = 11,
    PIBP_FILTER_LZ77 = 12,
    PIBP_FILTER_LZ77_ENTROPY = 13,
    PIBP_FILTER_AUTO = 14
} pibp_filter;

/*
 * Metadata for one APNG frame (legacy, unversioned layout).  The layout is
 * part of the public ABI: existing fields must not be reordered or removed.
 * pibp_get_frame_info() continues to populate only this legacy layout and
 * remains safe for applications compiled against older headers.  New code
 * that passes a destination structure should use pibp_frame_info_v2 and
 * pibp_get_frame_info_ex() so future fields and older layouts are handled
 * safely.  pibp_add_frame() still accepts this legacy input structure.
 */
typedef struct pibp_frame_info {
    uint32_t width;
    uint32_t height;
    uint32_t x_offset;
    uint32_t y_offset;
    uint16_t delay_num;
    uint16_t delay_den;
    uint8_t dispose_op;
    uint8_t blend_op;
    uint8_t is_default_image;
    size_t row_bytes;
} pibp_frame_info;

/*
 * Versioned, size-aware APNG frame metadata.  Supported structure version:
 * PIBP_FRAME_INFO_VERSION (currently 1).  Before calling
 * pibp_get_frame_info_ex(), the caller must initialize:
 *   frame->struct_size = frame_size (the number of writable bytes supplied)
 *   frame->version     = PIBP_FRAME_INFO_VERSION
 * All other fields are outputs populated by the library.  Fields are an
 * ordered prefix-stable layout: a caller with an older layout may pass its
 * smaller structure size and only fields that fit within frame_size are
 * written.  Bytes after frame_size are never touched.  A structure version
 * newer than this library supports returns PIBP_UNSUPPORTED_FEATURE; invalid
 * size/version combinations return PIBP_INVALID_ARGUMENT.
 */
#define PIBP_FRAME_INFO_VERSION 1u
#define PIBP_FRAME_INFO_VERSION_CURRENT PIBP_FRAME_INFO_VERSION

typedef struct pibp_frame_info_v2 {
    size_t struct_size;
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t x_offset;
    uint32_t y_offset;
    uint16_t delay_num;
    uint16_t delay_den;
    uint8_t dispose_op;
    uint8_t blend_op;
    uint8_t is_default_image;
    uint8_t reserved0;
    size_t row_bytes;
} pibp_frame_info_v2;

/*
 * Create a read or write context.  Returns NULL if memory cannot be
 * allocated.  Free the context with the matching destroy function.
 */
PIBP_API pibp_structp pibp_create_read_struct(void);
PIBP_API pibp_structp pibp_create_write_struct(void);

/*
 * Install (or, with allocator == NULL, reset to the default) a per-context
 * custom allocator.  Must be called after creating the context and before
 * any allocation associated with it begins.  The callbacks and user_data are
 * copied; the allocator structure is not retained.  Returns PIBP_OK on
 * success and clears the context error.  Invalid/null context or callback
 * arguments, version 0 or an undersized structure, or calling after context
 * allocation has begun returns PIBP_INVALID_ARGUMENT and leaves the previous
 * configuration unchanged.  A future allocator version returns
 * PIBP_UNSUPPORTED_FEATURE.
 */
PIBP_API pibp_error pibp_set_allocator(pibp_structp pibp,
                                       const pibp_allocator *allocator);

/*
 * Free a context and every info structure still attached to it, then store
 * NULL in *pibp_ptr.  Passing a NULL pointer or a context pointer already set
 * to NULL is a no-op.  Independent contexts are unaffected.
 *
 * Info validity model: the context owns the active image state and attached
 * info structures are handles to that state.  An info handle is populated by
 * the operation that creates or updates the active image (for example
 * pibp_read_info(), pibp_set_ihdr(), pibp_set_image_data(), pibp_write_info(),
 * pibp_write_image(), or pibp_transfer_image()).  Replacing, resetting or
 * modifying the active image advances the context state and invalidates
 * previously populated handles, including sibling infos attached to the same
 * context.  Accessors on an invalidated/unpopulated info return zero/NULL
 * (and frame/chunk accessors return PIBP_INVALID_ARGUMENT); mutating calls that
 * require a current handle fail with PIBP_INVALID_ARGUMENT.  Destroying one
 * info does not invalidate other valid handles.  Context destruction releases
 * all attached info structures.
 */
PIBP_API void pibp_destroy_read_struct(pibp_structp *pibp_ptr);
PIBP_API void pibp_destroy_write_struct(pibp_structp *pibp_ptr);

/*
 * Create an info structure attached to pibp.  It remains owned by the context
 * and is freed automatically when the context is destroyed unless detached
 * first with pibp_destroy_info_struct().  A new info starts unpopulated (not
 * valid for image metadata or buffers) until populated by a state-creating or
 * state-updating operation.  Returns NULL if pibp is NULL or allocation
 * fails; allocation failure also records PIBP_OUT_OF_MEMORY on the context.
 */
PIBP_API pibp_infop pibp_create_info_struct(pibp_structp pibp);

/*
 * Free an info structure attached to pibp and store NULL in *info_ptr.
 * Passing NULL for info_ptr or *info_ptr is a no-op.  If the info is not
 * owned by pibp, the call does nothing.  Destroying one info does not
 * invalidate sibling infos.
 */
PIBP_API void pibp_destroy_info_struct(pibp_structp pibp, pibp_infop *info_ptr);

/*
 * Return the last error recorded for the context.  PIBP_OK means no error
 * was recorded.  A NULL context returns PIBP_INVALID_ARGUMENT.  Successful
 * setters and operations clear the context error; scalar metadata accessors
 * return default values on null/invalid info without replacing the context's
 * error state, while frame/chunk accessors may record
 * PIBP_INVALID_ARGUMENT.
 */
PIBP_API pibp_error pibp_get_error(pibp_structp pibp);

/*
 * Return a NUL-terminated description of the last error.  The string is
 * owned by the context and remains valid until the context is destroyed or
 * its error state is replaced.  A NULL context returns a static string.
 * Descriptions are diagnostics only; use pibp_error values for control flow.
 */
PIBP_API const char *pibp_get_error_message(pibp_structp pibp);

/*
 * Return the library version as a static string, for example "0.8.1".
 * Compile-time version/API macros are available from pibp_version.h included
 * by this header: PIBP_VERSION_MAJOR, PIBP_VERSION_MINOR,
 * PIBP_VERSION_PATCH, PIBP_VERSION_STRING, and PIBP_API_VERSION.
 */
PIBP_API const char *pibp_get_version_string(void);

/*
 * Return the public C API contract version supported by the loaded library
 * at runtime.  This is independent of the product/release version string
 * returned by pibp_get_version_string().  The value uses the
 * PIBP_API_VERSION_ENCODE(major, minor, patch) encoding from pibp_version.h;
 * PIBP_API_VERSION_MAJOR(value), PIBP_API_VERSION_MINOR(value), and
 * PIBP_API_VERSION_PATCH(value) extract the components.  Applications can
 * detect a header/library mismatch by comparing pibp_get_api_version() with
 * the compile-time PIBP_API_VERSION macro from the header they used.
 */
PIBP_API uint32_t pibp_get_api_version(void);

/*
 * Set the worker thread count for this context.  Applies to both read and
 * write contexts.  0 selects the automatic count (logical CPUs); explicit
 * values are limited by PIBP_MAX_THREADS and values above it are rejected.
 * Worker pools are internal and joined before the operation returns.  The
 * setting is stored only in this context; independent contexts may be used
 * concurrently, but a single context must not be accessed concurrently.
 */
PIBP_API pibp_error pibp_set_threads(pibp_structp pibp, size_t threads);

/*
 * Encoder configuration.  These settings are stored in the write context and
 * apply to its subsequent pibp_write_image() call.
 *
 * The block size is the target uncompressed chunk size in bytes (default
 * 128 KiB, range 4 KiB..128 MiB).  The cutoff is the single-stream threshold
 * in bytes (default 128 KiB, range 0..128 MiB).  Compression level is 0..9
 * (default 6).  Successful setters clear the context error; invalid values
 * record PIBP_INVALID_ARGUMENT.
 */
PIBP_API pibp_error pibp_set_block_size(pibp_structp pibp, size_t block_size);
PIBP_API pibp_error pibp_set_cutoff(pibp_structp pibp, size_t cutoff);
PIBP_API pibp_error pibp_set_compression_level(pibp_structp pibp, int level);

/*
 * Select one filter strategy, or replace the candidate list.
 *
 * pibp_set_filter() accepts concrete strategies
 * PIBP_FILTER_NONE..PIBP_FILTER_LZ77_ENTROPY and PIBP_FILTER_AUTO (the
 * default); setting a single filter clears any previous list.
 *
 * pibp_set_filter_list() accepts 1..14 concrete strategies
 * (PIBP_FILTER_NONE..PIBP_FILTER_LZ77_ENTROPY); PIBP_FILTER_AUTO is not valid
 * in a candidate list.  Every distinct candidate is encoded and the smallest
 * output is kept; duplicate entries are accepted and deduplicated.  An empty
 * list (count == 0) clears the list and returns to the single-filter setting.
 * Invalid lists return PIBP_INVALID_ARGUMENT and leave the previous filter
 * configuration unchanged.  Filter strategies are row filtering heuristics;
 * no compression backend selection is exposed.
 */
PIBP_API pibp_error pibp_set_filter(pibp_structp pibp, pibp_filter filter);
PIBP_API pibp_error pibp_set_filter_list(pibp_structp pibp,
                                const pibp_filter *filters,
                                size_t count);

/*
 * Enable Adam7 interlaced output and enable or disable lossless
 * truecolor-to-palette reduction before encoding.  Zero disables; any nonzero
 * value enables.  Palette reduction is off by default in the library; the CLI
 * enables it unless --no-palette is used.
 */
PIBP_API pibp_error pibp_set_interlace(pibp_structp pibp, int enabled);
PIBP_API pibp_error pibp_set_palette_reduction(pibp_structp pibp, int enabled);

/*
 * Enable or disable emission of the private piBP ancillary chunk on a write
 * context.  Zero disables piBP metadata; any nonzero value enables it
 * (default enabled).  This is context-level output configuration: it applies
 * to subsequent pibp_write_image() calls, persists across successive image
 * operations on the same write context, is not transferred by
 * pibp_transfer_image(), and does not invalidate current info handles or
 * image metadata.  It affects only piBP metadata emission; independent
 * compression groups, parallel encoding, multiple IDAT chunks, block size,
 * cutoff, compression/filter defaults, and interlaced/single-stream output
 * are unchanged.  If disabled, no piBP chunk is written; existing piBP input
 * decoding is unaffected.  Returns PIBP_INVALID_ARGUMENT for a null context
 * or a non-write context (recording PIBP_INVALID_ARGUMENT on a non-write
 * context), and PIBP_OK on success, clearing the context error.
 */
PIBP_API pibp_error pibp_set_pibp_output(pibp_structp pibp, int enabled);

/*
 * Configure ancillary chunk retention for a read context.
 * PIBP_CHUNK_STRIP and PIBP_CHUNK_KEEP use the list set by
 * pibp_set_chunk_list().  Managed chunks (critical chunks, tRNS, APNG chunks,
 * and piBP) are always handled by the library.
 */
PIBP_API pibp_error pibp_set_chunk_mode(pibp_structp pibp, pibp_chunk_mode mode);

/*
 * Replace the read context's chunk list.  Each name must point to a
 * NUL-terminated string containing exactly four ASCII letters in a
 * non-managed ancillary chunk type (lowercase first letter, uppercase third
 * letter); names are copied.  count == 0 clears the list.  The list is used
 * by PIBP_CHUNK_STRIP and PIBP_CHUNK_KEEP.
 */
PIBP_API pibp_error pibp_set_chunk_list(pibp_structp pibp,
                               const char *const *names,
                               size_t count);

/*
 * I/O selection.
 *
 * File input: the path is copied and must name a regular file; symlinks and
 * non-regular files are rejected.  Input size is bounded by the fixed input
 * limit.  File output: encoding writes a temporary file in the destination
 * directory, syncs it, and atomically renames it on success; symlink and
 * non-regular output destinations are refused.  pibp_init_io() itself does
 * not replace the destination or create output.
 *
 * Select custom callback I/O for a read or write context.  io_ptr is stored
 * in the context and returned by pibp_get_io_ptr(); it is borrowed user data
 * and is not interpreted or freed by the library.  Callbacks are synchronous
 * and execute on the calling thread.  Legacy and _ex callbacks are buffered:
 * a legacy/_ex read callback's complete input is buffered before decoding, and
 * a legacy/_ex write callback receives the encoded output after it has been
 * assembled.  Genuine incremental I/O is provided by the _stream callbacks
 * registered with pibp_set_read_callback_stream() and
 * pibp_set_write_callback_stream().  The legacy read callback returns 0 for
 * EOF; a return greater than length is an I/O error.  The legacy write
 * callback returning 0 or greater than length is an I/O error.  Passing NULL
 * for the callback is invalid.  The legacy, _ex, and _stream callback
 * variants are mutually exclusive per direction: configuring one clears the
 * other variants for that direction.
 */
PIBP_API pibp_error pibp_init_io(pibp_structp pibp, const char *filename);

PIBP_API pibp_error pibp_set_read_callback(pibp_structp pibp,
                                  pibp_read_fn read_fn,
                                  void *io_ptr);
PIBP_API pibp_error pibp_set_write_callback(pibp_structp pibp,
                                   pibp_write_fn write_fn,
                                   void *io_ptr);

/*
 * Error-aware callback registration.  These behave like
 * pibp_set_read_callback()/pibp_set_write_callback() and use the same
 * borrowed io_ptr returned by pibp_get_io_ptr(), but register the *_ex
 * callback typedefs above.  Registering any callback family (legacy, _ex, or
 * _stream) clears the other families for that direction.  Read and write
 * callback configuration are independent.  These callbacks execute
 * synchronously on the calling thread in the whole-image buffered model; the
 * library does not invoke callbacks concurrently for one context.  Use the
 * _stream setters for genuine incremental I/O.
 */
PIBP_API pibp_error pibp_set_read_callback_ex(pibp_structp pibp,
                                      pibp_read_fn_ex read_fn,
                                      void *io_ptr);
PIBP_API pibp_error pibp_set_write_callback_ex(pibp_structp pibp,
                                       pibp_write_fn_ex write_fn,
                                       void *io_ptr);

/*
 * Register genuine incremental streaming callbacks.  Registration behaves
 * like the other callback setters and is mutually exclusive per direction:
 * selecting a legacy, _ex, or streaming callback clears the other callback
 * variants for that direction.  The streaming read callback pulls input only
 * as PNG parsing/decoding needs it (it does not first buffer the complete
 * file).  The streaming write callback receives signature, chunks, and
 * compressed data incrementally as it is produced: multi-group IDAT data is
 * written as each group completes, while a single-group/interlaced stream and
 * each APNG frame's compressed stream are written when that stream completes;
 * the complete encoded PNG is never assembled in memory first.  Partial
 * reads/writes follow the contracts documented with the callback typedefs.
 * On failure, callback diagnostics/errors propagate, decoded state or write
 * image state is invalidated per the read/write workflow, and a failed
 * streaming write may already have delivered partial output to the callback.
 */
PIBP_API pibp_error pibp_set_read_callback_stream(
    pibp_structp pibp,
    pibp_stream_read_fn read_fn,
    void *io_ptr);
PIBP_API pibp_error pibp_set_write_callback_stream(
    pibp_structp pibp,
    pibp_stream_write_fn write_fn,
    void *io_ptr);
PIBP_API void *pibp_get_io_ptr(pibp_structp pibp);

/*
 * Memory-buffer I/O convenience API.
 *
 * pibp_set_read_memory() makes a read context decode from data without
 * copying it.  The caller must keep the buffer valid until
 * pibp_read_info() returns (or until the context is destroyed or another
 * input source is selected).  Selecting a new input resets and invalidates
 * the current decoded image and attached info metadata.  A nonzero size with
 * a NULL data pointer, or a size above the fixed input limit, is rejected
 * with PIBP_INVALID_ARGUMENT.
 *
 * pibp_set_write_memory() makes a write context encode into a buffer owned
 * by the context instead of a file or callback.  After a successful
 * pibp_write_image(), pibp_get_output_data() returns that buffer.  The
 * pointer and its contents remain valid until the context is destroyed or
 * another write operation begins; selecting a new output source or another
 * write invalidates the previous output buffer/stats.  pibp_get_output_data()
 * returns NULL and size 0 when the info handle is invalid or the output is
 * not a completed memory write.
 */
PIBP_API pibp_error pibp_set_read_memory(pibp_structp pibp,
                                const uint8_t *data,
                                size_t size);
PIBP_API pibp_error pibp_set_write_memory(pibp_structp pibp);
PIBP_API const uint8_t *pibp_get_output_data(pibp_infop info, size_t *size);

/*
 * Configure a write info structure with a new image.  The IHDR values must
 * describe a valid non-interlaced PNG raster.  compression_method and
 * filter_method must be PNG's standard method 0, and interlace_method must be
 * 0 because this API accepts non-interlaced input rasters.  Any nonzero
 * compression_method, filter_method, or interlace_method reports
 * PIBP_UNSUPPORTED_FEATURE; invalid color types, bit depths, or dimensions
 * report PIBP_INVALID_ARGUMENT.  Interlaced output is requested separately
 * with pibp_set_interlace(), not through interlace_method.  This resets the
 * image pixels, chunks, and animation frames owned by the write context,
 * advances the image state generation, invalidates other attached info
 * handles, and populates the passed info handle on success.  A failed
 * validation leaves the previous active image state untouched.
 */
PIBP_API pibp_error pibp_set_ihdr(pibp_infop info,
                         uint32_t width,
                         uint32_t height,
                         uint8_t bit_depth,
                         uint8_t color_type,
                         uint8_t compression_method,
                         uint8_t filter_method,
                         uint8_t interlace_method);

/*
 * Copy the default-image raster into the write context.  The buffer must
 * contain rowbytes * height bytes in the format described by pibp_set_ihdr().
 * The library owns the stored copy; the caller may release data afterwards.
 */
PIBP_API pibp_error pibp_set_image_data(pibp_infop info,
                               const uint8_t *data,
                               size_t size);

/*
 * Append an ancillary or palette chunk to the write image.  type points to
 * four ASCII chunk-type bytes (not required to be NUL-terminated); the
 * four-byte type is copied, as is the data.  Managed chunks (IHDR, IDAT,
 * IEND, acTL, fcTL, fdAT, piBP) cannot be supplied through this function;
 * PLTE, tRNS, and other non-managed ancillary chunks (lowercase first letter,
 * uppercase third letter) are accepted.  Chunk sizes and counts are subject
 * to the fixed ancillary limits.
 */
PIBP_API pibp_error pibp_set_chunk(pibp_infop info,
                          const char *type,
                          const void *data,
                          size_t size,
                          pibp_chunk_location location);

/*
 * APNG encoding setup.  pibp_set_animation_control() must be called before
 * adding frames; frame_count is the total number of frames including any
 * default-image frame.  pibp_add_frame() appends one frame in acTL order.
 * For a default-image frame, pass is_default_image = 1 and size = 0; its
 * pixels come from the default raster.  Non-default frame data is copied
 * into the write context.
 */
PIBP_API pibp_error pibp_set_animation_control(pibp_infop info,
                                      uint32_t frame_count,
                                      uint32_t plays);
PIBP_API pibp_error pibp_add_frame(pibp_infop info,
                          const pibp_frame_info *frame,
                          const uint8_t *data,
                          size_t size);

/*
 * Move a decoded image from a read context into a write context without
 * copying pixels, frames, ancillary chunks, or animation metadata.  The source
 * read info must be the current populated handle for a decoded image; the
 * destination write info may be any attached info for that write context.  On
 * success the destination write info becomes populated for the new write
 * state, all read info handles are invalidated and the read context no longer
 * has a decoded image; its input configuration remains usable for another
 * read.  Write settings and the destination output selection are unchanged.
 * A stale/unpopulated source read info returns PIBP_INVALID_ARGUMENT; a source
 * with no decoded image returns PIBP_ERROR.  Errors are recorded on the write
 * context and leave source state intact.
 */
PIBP_API pibp_error pibp_transfer_image(pibp_structp destination_pibp,
                               pibp_infop destination_info,
                               pibp_structp source_pibp,
                               pibp_infop source_info);

/*
 * Encode workflow for a write context:
 *   1. Configure context options (threads, block size, cutoff, level,
 *      filter/list, interlace, palette reduction) and select output I/O.
 *   2. Configure the image with pibp_set_ihdr() and pibp_set_image_data().
 *   3. Optionally configure chunks and APNG metadata/frames.
 *   4. Call pibp_write_info(): applies optional palette reduction and prepares
 *      metadata/statistics.  A current info handle is required.
 *   5. Call pibp_write_image(): encodes to file, memory, or callback output.
 *   6. Call pibp_write_end(): confirms the image was written.
 *
 * pibp_write_info() and pibp_write_image() must be called with the current
 * populated info handle in that order (pibp_write_image() requires
 * pibp_write_info() state).  Image content mutators update the active state
 * and invalidate sibling info handles.  A pre-call validation failure
 * (wrong/stale handle or unconfigured image) leaves the existing state intact.
 * Once validation succeeds, a failure in pibp_write_info() or
 * pibp_write_image() invalidates the write image state and info handles and
 * clears exposed output buffers/statistics, so the caller can recover by
 * configuring a new image with pibp_set_ihdr() or pibp_transfer_image().
 * File output is written atomically via a temporary file and rename on
 * success.  Streaming callback output is delivered incrementally, so a failed
 * callback may have already received a prefix of the output.
 */
PIBP_API pibp_error pibp_write_info(pibp_structp pibp, pibp_infop info);
PIBP_API pibp_error pibp_write_image(pibp_structp pibp, pibp_infop info);
PIBP_API pibp_error pibp_write_end(pibp_structp pibp);

/*
 * Return a static filter name such as "auto" or "sub" for a pibp_filter value.
 * Out-of-range values return "unknown".
 */
PIBP_API const char *pibp_get_filter_name(pibp_filter filter);

/*
 * Read workflow:
 *   1. Configure read options (threads, chunk mode/list) and select input I/O.
 *   2. Call pibp_read_info(pibp, info): this performs the entire decode,
 *      including PNG/APNG chunk validation, DEFLATE decompression, PNG row
 *      reconstruction/unfiltering, Adam7 de-interlacing, APNG frame decoding,
 *      palette validation, and piBP chunk decoding.  It populates metadata
 *      and context-owned image data for info.  Returns PIBP_INVALID_ARGUMENT
 *      for invalid handles or input configuration, PIBP_INVALID_PNG for
 *      malformed/truncated input, PIBP_UNSUPPORTED_FEATURE for unsupported
 *      features, PIBP_IO_ERROR for file/callback I/O errors, PIBP_OUT_OF_MEMORY
 *      for allocation failures, and PIBP_ERROR for other decode failures.
 *   3. Call pibp_read_image(): confirms that pibp_read_info() produced a
 *      decoded image for the current populated info handle; it does not decode
 *      further.
 *   4. Call pibp_read_end(): finishes/confirms the read operation.
 *
 * Decoded data is owned by the read context and remains valid until the
 * context is destroyed or another input/read operation replaces the state.
 * pibp_read_info() replaces/invalidates previous decoded state and attached
 * info handles; if validation succeeds but decoding fails, the decoded state
 * is cleared and handles are invalid.  A call-validation failure (wrong
 * context or handle, or unconfigured input) leaves the previous decoded state
 * intact.
 * Input configuration (file/memory/callback) remains usable for another read
 * (callback position is owned by the caller's callback).
 */
PIBP_API pibp_error pibp_read_info(pibp_structp pibp, pibp_infop info);

/*
 * Confirm that pibp_read_info() produced an image for this current info
 * handle.  Returns PIBP_OK when the image is available and populated,
 * PIBP_INVALID_ARGUMENT for an invalidated/unpopulated handle or when input is
 * not initialized, and PIBP_ERROR when a configured read has no decoded image
 * (for example after a failed read or transfer).
 */
PIBP_API pibp_error pibp_read_image(pibp_structp pibp, pibp_infop info);

/*
 * Finish a read operation.  Requires a decoded image; does not free decoded
 * metadata or pixel buffers, which remain valid until the context is
 * destroyed or the next read/input replacement begins.
 */
PIBP_API pibp_error pibp_read_end(pibp_structp pibp);

/*
 * Metadata accessors.  Values are populated by a successful pibp_read_info()
 * or write preparation/encoding for the current info handle.  Passing a NULL,
 * unpopulated, or invalidated info handle returns 0 for scalar accessors and
 * NULL/0 for buffer accessors without exposing stale metadata or pointers;
 * scalar missing metadata is not an error.  pibp_get_interlace_method()
 * reports the source IHDR interlace method; pibp_is_deinterlaced() reports
 * whether the decoded raster was converted to non-interlaced rows.
 */
PIBP_API uint32_t pibp_get_width(pibp_infop info);
PIBP_API uint32_t pibp_get_height(pibp_infop info);
PIBP_API uint8_t pibp_get_bit_depth(pibp_infop info);
PIBP_API uint8_t pibp_get_color_type(pibp_infop info);
PIBP_API uint8_t pibp_get_channels(pibp_infop info);
PIBP_API uint8_t pibp_get_compression_method(pibp_infop info);
PIBP_API uint8_t pibp_get_filter_method(pibp_infop info);
PIBP_API uint8_t pibp_get_interlace_method(pibp_infop info);
PIBP_API size_t pibp_get_rowbytes(pibp_infop info);
PIBP_API int pibp_is_deinterlaced(pibp_infop info);
PIBP_API int pibp_is_animated(pibp_infop info);
PIBP_API uint32_t pibp_get_frame_count(pibp_infop info);
PIBP_API uint32_t pibp_get_animation_plays(pibp_infop info);

/*
 * Number of chunks decoded from piBP metadata in the last read, or 0 when
 * the image was decoded as an ordinary PNG stream.
 */
PIBP_API size_t pibp_get_pibp_chunk_count(pibp_infop info);

/*
 * Encode-result metadata.  These values are populated by pibp_write_info()
 * and pibp_write_image() for the current info handle, and are zero before a
 * write has populated them or after invalidation.  pibp_get_output_chunks()
 * reports the number of compressed output groups/streams (the encoder's
 * independent chunk groups, or 1 for an interlaced single stream), not the
 * total number of PNG chunks in the file.
 */
PIBP_API size_t pibp_get_output_bytes(pibp_infop info);
PIBP_API size_t pibp_get_output_chunks(pibp_infop info);
PIBP_API pibp_filter pibp_get_selected_filter(pibp_infop info);
PIBP_API size_t pibp_get_filter_candidate_count(pibp_infop info);
PIBP_API int pibp_get_palette_reduced(pibp_infop info);
PIBP_API size_t pibp_get_palette_entries(pibp_infop info);

/*
 * Return the active default-image raster for a read or write info handle.
 * For a read context this is the decoded raster; for a write context it is
 * the stored write image (after any palette reduction performed by
 * pibp_write_info()).  The buffer is owned by the context, has
 * rowbytes * height bytes in row-major order, and must not be freed by the
 * caller.  It remains valid until the context is destroyed or an operation
 * replaces or modifies the active image state (for example read input
 * selection, pibp_read_info(), pibp_write_info(), pibp_transfer_image(), or
 * write image mutators).  Changing write output selection does not invalidate
 * the write image.  Returns NULL on error; if size is non-NULL it receives
 * the byte count (0 on error).
 */
PIBP_API const uint8_t *pibp_get_image_data(pibp_infop info, size_t *size);

/*
 * APNG frame access.  Frame indices are 0..pibp_get_frame_count()-1 in
 * acTL order.  A default-image frame reports is_default_image == 1 and its
 * data points at the default raster.  Frame data is owned by the context
 * under the same lifetime rules as pibp_get_image_data().
 */
PIBP_API pibp_error pibp_get_frame_info(pibp_infop info,
                               size_t index,
                               pibp_frame_info *frame);
/*
 * Size/version-aware frame-info getter.  The caller sets frame->struct_size
 * and frame->version as documented at pibp_frame_info_v2; frame_size is the
 * writable size of *frame (and must equal frame->struct_size).  Only fields
 * that fit within frame_size are written, never beyond frame_size.  Returns
 * PIBP_OK on success, PIBP_INVALID_ARGUMENT for null/stale/invalid handle,
 * index, or size/version combination, and PIBP_UNSUPPORTED_FEATURE for a
 * newer unsupported structure version.  Null pointers, invalid size/version
 * combinations, stale/unpopulated handles, and invalid frame indices return
 * PIBP_INVALID_ARGUMENT; the destination is not written on validation
 * failure.
 */
PIBP_API pibp_error pibp_get_frame_info_ex(pibp_infop info,
                                           size_t index,
                                           pibp_frame_info_v2 *frame,
                                           size_t frame_size);
PIBP_API const uint8_t *pibp_get_frame_data(pibp_infop info,
                                   size_t index,
                                   size_t *size);

/*
 * Ancillary chunk access for a read or write info handle.  Exposes the
 * non-managed chunks stored on the active image in order: before-IDAT chunks
 * followed by after-IDAT chunks.  This includes PLTE and tRNS when present.
 * Managed chunks (IHDR, IDAT, IEND, acTL, fcTL, fdAT, piBP) are not listed.
 * For a read context the list is the retained input chunks after applying the
 * chunk mode/list; for a write context it is the chunks stored on the write
 * image, from pibp_set_chunk() or pibp_transfer_image(), and reflects any
 * palette-reduction changes made by pibp_write_info().
 *
 * pibp_get_chunk_count() returns 0 for a NULL, unpopulated, or invalidated
 * info handle.  pibp_get_chunk_info() copies the four-byte chunk type into
 * type (not NUL-terminated), stores the chunk location, and returns a
 * borrowed pointer to the chunk payload and its byte count.  Any output
 * pointer may be NULL to skip that field.  For an empty payload, *data is
 * NULL with *size == 0.  The payload pointer and contents remain valid under
 * the same lifetime rules as pibp_get_image_data().  On success the call
 * clears the context error and returns PIBP_OK; an invalid handle or index
 * returns PIBP_INVALID_ARGUMENT (recording it on the owning context when the
 * handle is attached to one and clearing the supplied outputs).
 */
PIBP_API size_t pibp_get_chunk_count(pibp_infop info);
PIBP_API pibp_error pibp_get_chunk_info(pibp_infop info,
                                        size_t index,
                                        char type[4],
                                        pibp_chunk_location *location,
                                        const uint8_t **data,
                                        size_t *size);

#ifdef __cplusplus
}
#endif

#endif /* PIBP_H */
