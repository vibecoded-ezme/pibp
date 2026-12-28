# C API guide

`pibp` exposes a C99-compatible public API in `include/pibp.h`; the build
generates and installs `pibp_version.h` alongside it.  The header is wrapped
in `extern "C"` for C++ consumers.  All internal C++ and DEFLATE backend
details are private.

## Version macros

`pibp.h` includes `pibp_version.h`, which defines:

- `PIBP_VERSION_MAJOR`, `PIBP_VERSION_MINOR`, `PIBP_VERSION_PATCH`
- `PIBP_VERSION_STRING`, matching `pibp_get_version_string()`
- `PIBP_API_VERSION`, the public C API contract version, independent of the
  shared-library `SOVERSION`

The version macros are generated from the CMake project version.

## ABI stability

`pibp_error` and `pibp_chunk_mode` enumerators have explicitly assigned
numeric values that are part of the ABI.  The `pibp_frame_info` structure
layout is also part of the ABI: existing fields are never reordered or
removed, and any new fields are appended only with an API version change.

## API characteristics and limitations

Several properties are intentional parts of this API and differ from
incremental streaming PNG APIs:

- `pibp_read_info()` performs the complete decode (chunks, DEFLATE, row
  reconstruction, de-interlacing, APNG frames, palette validation, and `piBP`
  decoding) even though its name is staged. `pibp_read_image()` only confirms
  that decode result.
- Callback I/O is whole-image: read callbacks are buffered until complete input
  is available, and write callbacks receive output only after
  `pibp_write_image()` has assembled a complete encoded result. Callbacks can
  perform partial transfers but are not incremental streaming producers or
  consumers.
- There is no per-context or process-wide custom allocator hook in the public
  API. Allocation uses the library's libc/C++ allocation paths; the optional
  `PIBP_MIMALLOC` build option selects a process-wide allocator at build time.
- Contexts own one active image state. Populating, replacing, or modifying that
  state invalidates previously populated sibling info handles, so use the handle
  populated by the latest state-creating or state-updating call; see
  [Info handle validity](#info-handle-validity) below.

## Context and info ownership

- `pibp_structp` is an opaque read or write context.
- `pibp_infop` is an opaque info handle attached to one context.
- A context owns **one active image operation** at a time: one decoded image
  for a read context, or one image/output configuration for a write context.
- `pibp_create_info_struct()` attaches an info handle to a context.  The
  context owns it and frees all attached infos when destroyed.
- `pibp_destroy_info_struct()` detaches and frees one info.  Destroying one
  info does not invalidate sibling info handles.
- Independent contexts may be used concurrently.  A single context must not
  be accessed concurrently from multiple threads.

### Info handle validity

Info handles reference the context's active image state; they do not own
independent image storage.

- Operations that create, replace, reset, or modify the active image state
  advance the context state generation and invalidate previously populated
  info handles, including sibling infos attached to the same context.
- The info passed to a successful state-creating/updating operation (for
  example `pibp_read_info()`, `pibp_set_ihdr()`, `pibp_set_image_data()`,
  `pibp_set_chunk()`, `pibp_set_animation_control()`, `pibp_add_frame()`,
  `pibp_write_info()`, `pibp_write_image()`, or `pibp_transfer_image()`)
  becomes the current populated handle for the new state.
- A newly attached info starts unpopulated and is invalid until populated.
- Accessors on a null, unpopulated, or invalidated handle return zero for
  scalar metadata, `NULL`/`0` for buffer accessors, and do not expose stale
  metadata or buffers.  `pibp_get_frame_info()` and `pibp_get_chunk_info()`
  return `PIBP_INVALID_ARGUMENT` for an invalid handle, frame index, or chunk
  index.
- Operations requiring a current populated info handle fail with
  `PIBP_INVALID_ARGUMENT` when given a stale/unpopulated handle while an active
  image state exists.  `pibp_write_image()` returns `PIBP_ERROR` if
  `pibp_write_info()` has not prepared the current image; `pibp_read_image()`
  returns `PIBP_ERROR` when input is configured but no decoded image is
  available; and `pibp_read_end()` / `pibp_write_end()` return `PIBP_ERROR`
  before a successful read or write.  `pibp_read_info()` and `pibp_set_ihdr()`
  may start a new state using any attached info handle for that context;
  `pibp_transfer_image()` requires the current populated source read handle
  and accepts any attached destination write handle.
- Read input selection (`pibp_init_io()`, `pibp_set_read_memory()`, or a read
  callback setter) invalidates decoded state/info handles for a read context.
  Changing output selection on a write context clears output statistics/buffer
  availability without changing the active image metadata.
- A decode failure in `pibp_read_info()` clears decoded state and invalidates
  handles; call-validation failures (wrong context/handle or unconfigured
  input) leave the existing state intact.  Once validation succeeds, a failure
  in `pibp_write_info()` or `pibp_write_image()` invalidates the write image
  state and handles, clearing exposed output data/statistics, so the context
  can be reconfigured safely; write-call validation failures (wrong/stale
  handle or unconfigured image) leave the existing state intact.

## Read workflow

```c
pibp_structp read = pibp_create_read_struct();
pibp_infop info = pibp_create_info_struct(read);

pibp_set_threads(read, 4);
pibp_set_chunk_mode(read, PIBP_CHUNK_DEFAULT);
pibp_init_io(read, "input.png");       /* or memory / callback I/O */
pibp_read_info(read, info);            /* full decode */
pibp_read_image(read, info);           /* confirm decoded image */
/* Query metadata and pixel/frame data from info. */
pibp_read_end(read);                   /* finish read */
pibp_destroy_read_struct(&read);
```

`pibp_read_info()` currently performs the **entire decode** in one call:

- PNG/APNG chunk structure, CRC, palette, and metadata validation
- DEFLATE/zlib decompression
- PNG row unfiltering and reconstruction
- Adam7 de-interlacing
- APNG default image and frame decoding
- `piBP` chunk metadata and chunk decoding
- palette/index validation

`pibp_read_image()` does not decode further; it confirms that
`pibp_read_info()` produced a decoded image for the current info handle.
It returns `PIBP_INVALID_ARGUMENT` for a stale/unpopulated handle or when input
is not initialized, and `PIBP_ERROR` when a configured read has no decoded
image (for example after a failed read or transfer).

`pibp_read_end()` confirms a read completed. It does not free decoded data;
buffers remain valid until the context is destroyed or another input/read
operation replaces the state.

## Write workflow

Required sequence:

1. Configure write context options: threads, block size, cutoff, compression
   level, filter/list, interlace, palette reduction.  Boolean write settings
   (`pibp_set_interlace()`, `pibp_set_palette_reduction()`, and
   `pibp_set_pibp_output()`) treat zero as disabled and any nonzero value as
   enabled.
2. Select output I/O: file, memory, or callback.
3. Set IHDR and default-image pixel data.
4. Optionally add ancillary/palette chunks and APNG animation control/frames.
5. Call `pibp_write_info()` to apply optional palette reduction and prepare
   metadata/statistics.
6. Call `pibp_write_image()` to encode to the selected output.
7. Call `pibp_write_end()` to finish the write.

```c
pibp_structp write = pibp_create_write_struct();
pibp_infop info = pibp_create_info_struct(write);

pibp_set_threads(write, 4);
pibp_set_compression_level(write, 6);
pibp_set_block_size(write, 128U * 1024U);
pibp_set_cutoff(write, 128U * 1024U);
pibp_set_filter(write, PIBP_FILTER_AUTO);
pibp_set_interlace(write, 0);
pibp_set_palette_reduction(write, 0);
pibp_set_write_memory(write);          /* or init_io / set_write_callback */

pibp_set_ihdr(info, width, height, 8, 2, 0, 0, 0);
pibp_set_image_data(info, pixels, rowbytes * height);
pibp_write_info(write, info);
pibp_write_image(write, info);
pibp_write_end(write);
const uint8_t *png = pibp_get_output_data(info, &size);
pibp_destroy_write_struct(&write);
```

`pibp_set_ihdr()` accepts PNG color types and bit depths and validates the
dimensions and raster size. `compression_method` and `filter_method` must be
PNG's standard method `0`, and `interlace_method` must be `0` because encoding
accepts a non-interlaced input raster. A nonzero value in any of those three
IHDR fields returns `PIBP_UNSUPPORTED_FEATURE`; invalid color types, bit
depths, or dimensions return `PIBP_INVALID_ARGUMENT`. Interlaced output is
selected with `pibp_set_interlace()` rather than through
`pibp_set_ihdr()`.

`pibp_set_chunk()` accepts ancillary chunk types plus `PLTE` and `tRNS`;
managed structural chunks (`IHDR`, `IDAT`, `IEND`, `acTL`, `fcTL`, `fdAT`,
`piBP`) and unknown critical chunk names are rejected. Palette/tRNS
contents, palette index ranges, and the fixed ancillary chunk limits are
validated before output is produced.

`pibp_get_output_chunks()` reports the number of compressed output
groups/interlace streams produced by the encoder, not the total number of PNG
chunks in the encoded file. `pibp_get_output_bytes()` reports encoded output
size. Output statistics are invalidated when image content changes or output
is reset.

### Controlling private `piBP` metadata

```c
pibp_error pibp_set_pibp_output(pibp_structp pibp, int enabled);
```

This write-context setter controls only emission of the private `piBP`
ancillary PNG chunk:

- Default is enabled (`pibp_set_pibp_output(pibp, 1)`).
- Zero disables `piBP` metadata; any nonzero value enables it.
- Disabling does **not** disable independent DEFLATE compression groups,
  parallel encoding, multiple IDAT chunks, block-size/cutoff behavior, filter
  selection, or interlaced/single-stream output.
- When disabled, no `piBP` chunk is emitted; all other PNG/APNG chunks and
  IDAT payloads/boundaries remain the same as enabled output (apart from the
  absent `piBP` chunk). This also applies to APNG default-image output where
  the encoder would otherwise emit `piBP`; APNG frame compression and `fdAT`
  sequence handling are unchanged.
- Modes that never emit `piBP` (single compressed group or interlaced output)
  are unchanged by disabling the option.
- The setting is context-level write configuration: it applies to subsequent
  `pibp_write_image()` calls, persists across successive image operations on
  the same write context, and is not copied or transferred by
  `pibp_transfer_image()` (the destination write context keeps its own
  setting). It does not invalidate current info handles or image metadata.
- Changing the setting between `pibp_write_info()` and `pibp_write_image()`
  applies to that write. Changing it after a write applies to subsequent
  writes and does not alter already produced output.
- Returns `PIBP_INVALID_ARGUMENT` for a null context or a non-write context
  (recording `PIBP_INVALID_ARGUMENT` on a non-write context). Success returns
  `PIBP_OK` and clears the context error. No new error code is introduced.

```c
pibp_structp write = pibp_create_write_struct();
if (write != NULL) {
    if (pibp_set_pibp_output(write, 0) != PIBP_OK) {
        /* handle error */
    }

    /* Configure and encode the image using the existing write workflow. */
    pibp_destroy_write_struct(&write);
}
```

Existing `piBP` input decoding is unchanged regardless of this output setting.

`pibp_transfer_image()` moves a decoded read image into a write context
without copying pixels/frames/chunks/metadata. The source read info must be
the current populated handle for the decoded image; the destination write info
may be any attached info for that write context. It populates the destination
write info, invalidates the source read image and its attached handles, and
leaves the read input configuration available for another read. A failed
transfer records its error on the write context and leaves the source state
intact.

## Ancillary chunk access

`pibp_get_chunk_count()` and `pibp_get_chunk_info()` expose the non-managed
chunks stored for the active image on a read or write info handle:

```c
size_t pibp_get_chunk_count(pibp_infop info);
pibp_error pibp_get_chunk_info(pibp_infop info,
                               size_t index,
                               char type[4],
                               pibp_chunk_location *location,
                               const uint8_t **data,
                               size_t *size);
```

- Chunks are ordered before-IDAT chunks first, then after-IDAT chunks, each in
  stored order. The list includes `PLTE` and `tRNS` when present. Managed chunks
  (`IHDR`, `IDAT`, `IEND`, `acTL`, `fcTL`, `fdAT`, `piBP`) are not listed.
- For a read context the list is the retained input metadata after the chunk
  mode/list is applied. For a write context it is the chunks stored on the
  write image, from `pibp_set_chunk()` or `pibp_transfer_image()`, and
  reflects palette-reduction changes made by `pibp_write_info()`.
- `type` receives exactly four chunk-type bytes and is not NUL-terminated.
  `location` receives `PIBP_CHUNK_BEFORE_IDAT` or `PIBP_CHUNK_AFTER_IDAT`.
  `data` and `size` return a borrowed payload pointer and byte count; an empty
  payload yields `NULL` and `0`. Any output pointer may be NULL to skip that
  field.
- The payload remains valid under the same lifetime rules as
  `pibp_get_image_data()`: until the context is destroyed or the active image
  state is replaced or modified.
- `pibp_get_chunk_count()` returns `0` for a NULL, unpopulated, or invalidated
  handle without changing the context error state. `pibp_get_chunk_info()`
  clears the context error and returns `PIBP_OK` on success, and returns
  `PIBP_INVALID_ARGUMENT` for an invalid handle or index (recording it on the
  owning context when available and zeroing the supplied outputs).

## Input and output

### File I/O

`pibp_init_io()` copies the path.

- Read input must be a regular file and is not followed through symlinks; the
  input size is bounded by the fixed input limit.
- Write output is encoded to unique same-directory temporary files; the
  selected candidate is synced and atomically renamed into place on success.
  Existing output paths that are symlinks or non-regular files are refused. A
  failed write is cleaned up without exposing partial output through the API.
- `pibp_init_io()` only selects the path; it does not read or create the file.

### Memory I/O

- `pibp_set_read_memory()` decodes from caller-owned bytes without copying.
  The caller must keep the buffer valid until `pibp_read_info()` returns (or
  until another input source is selected/destroyed). A nonzero size with a
  `NULL` buffer, or a size above the fixed input limit, returns
  `PIBP_INVALID_ARGUMENT`.
- `pibp_set_write_memory()` encodes into a context-owned buffer. After a
  successful `pibp_write_image()`, `pibp_get_output_data()` returns a borrowed
  pointer owned by the context. It remains valid until the context is
  destroyed or another output/write operation begins.

### Callback I/O

- `pibp_set_read_callback()` / `pibp_set_write_callback()` register
  synchronous callbacks and a borrowed `io_ptr` returned by
  `pibp_get_io_ptr()`.
- Read callbacks fill up to `length` bytes and return bytes read; returning
  `0` signals EOF. Returning more than `length` is an I/O error.
- Write callbacks consume up to `length` bytes and return bytes written;
  partial writes are accepted. Returning `0` or more than `length` is an I/O
  error.
- Callback I/O is **not incremental streaming I/O**. Read callbacks currently
  buffer the complete input before decoding. Write callbacks receive encoded
  output only after the complete output has been assembled.
- The library does not free or interpret `io_ptr`. Callback state remains
  caller-owned; context destruction never calls or frees it.
- Callbacks execute synchronously on the calling thread: read callbacks during
  `pibp_read_info()` before decoding, and write callbacks during
  `pibp_write_image()` after encoding. The library does not hold internal
  locks while invoking callbacks and does not invoke callbacks from worker
  threads or concurrently for one context.

### Error-aware callbacks

The additive `_ex` variants preserve the transfer semantics of the existing
callbacks while allowing callbacks to report an existing public `pibp_error`
and an optional diagnostic message:

```c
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

pibp_error pibp_set_read_callback_ex(pibp_structp pibp,
                                     pibp_read_fn_ex read_fn,
                                     void *io_ptr);
pibp_error pibp_set_write_callback_ex(pibp_structp pibp,
                                      pibp_write_fn_ex write_fn,
                                      void *io_ptr);
```

Registration follows the same rules as the legacy setters: null context,
wrong context kind, or null callback returns `PIBP_INVALID_ARGUMENT` (except
null context, which cannot record an error); success clears the context error;
`io_ptr` is borrowed and returned by `pibp_get_io_ptr()`.

Before each `_ex` invocation the library sets `*error = PIBP_OK` and provides
a non-NULL writable message buffer of `message_capacity` bytes,
zero-initialized to an empty NUL-terminated string.  The buffer remains valid
throughout the callback; callbacks must not write beyond `message_capacity`.

- **Success:** return bytes transferred following the existing read/write
  rules and leave/set `*error = PIBP_OK`. Read return `0` means EOF; partial
  reads and partial writes are accepted. Diagnostic text written into
  `message` on a successful transfer is ignored. `PIBP_OK` is never treated
  as a failure.
- **Failure with explicit error:** set `*error` to any existing non-OK
  `pibp_error` value. The return count is ignored on failure. The selected
  error is propagated unchanged to the public API and `pibp_get_error()`, and
  a nonempty callback diagnostic written into `message` is preserved.
- **Failure without error:** leave `*error = PIBP_OK` but return an invalid
  transfer: read return greater than `length`, or write return `0` or greater
  than `length`. The failure maps to `PIBP_IO_ERROR`.
- **Invalid/unknown error value:** a non-`PIBP_OK` value outside the public
  `pibp_error` range maps to `PIBP_ERROR`; the invalid value never reaches the
  context error state. A supplied message is still preserved.
- **Error message without error code:** if the transfer is valid, the call
  succeeds and the message is ignored; if the transfer fails per above, the
  error falls back to `PIBP_IO_ERROR` and the supplied message is preserved.
- **Precedence:** a valid non-OK error code takes priority over an invalid
  transfer return; invalid error codes map to `PIBP_ERROR`; transfer failures
  with `PIBP_OK` fall back to `PIBP_IO_ERROR`.
- **Messages:** an empty `message[0] == '\0'` means no application diagnostic
  and uses a library fallback diagnostic (for example the existing callback
  failure text). A nonempty message must be NUL-terminated within
  `message_capacity`. After the callback returns the library forces
  `message[message_capacity - 1] = '\0'`, reads at most `message_capacity`
  bytes, and truncates to the existing context message limit (255 characters
  plus terminator). This gives deterministic safe behavior if the callback
  fills the entire buffer without a terminating NUL. The library copies the
  resulting diagnostic into context-owned storage and never retains a pointer
  into the provided message buffer or frees application-owned callback state.
- **Replacement:** configuring a legacy callback clears the corresponding
  `_ex` callback, and configuring an `_ex` callback clears the corresponding
  legacy callback. Read and write callback configuration remain independent.
  Each callback invocation uses exactly one selected function.

The following examples use `snprintf` from `<stdio.h>`.

Read example:

```c
static size_t
read_example(pibp_structp pibp, void *buffer, size_t length,
             pibp_error *error, char *message, size_t message_capacity)
{
    struct MyInput *in = pibp_get_io_ptr(pibp);
    size_t count = read_from_input(in, buffer, length);
    if (count == (size_t)-1) {
        *error = PIBP_IO_ERROR;
        snprintf(message, message_capacity, "read_from_input failed");
        return 0;
    }
    return count; /* 0 means EOF; partial reads are allowed */
}

pibp_set_read_callback_ex(read, read_example, &input);
```

Write example:

```c
static size_t
write_example(pibp_structp pibp, const void *buffer, size_t length,
              pibp_error *error, char *message, size_t message_capacity)
{
    struct MyOutput *out = pibp_get_io_ptr(pibp);
    size_t count = write_to_output(out, buffer, length);
    if (count == 0) {
        *error = PIBP_INVALID_ARGUMENT;
        snprintf(message, message_capacity, "output rejected data");
        return 0;
    }
    return count; /* partial writes are allowed */
}

pibp_set_write_callback_ex(write, write_example, &output);
```

Legacy callbacks remain fully supported with unchanged signatures, return
semantics, and error behavior. Existing callers do not need changes.

## Threading

- `pibp_set_threads(context, threads)` applies to both read and write
  contexts.
- `0` selects the automatic worker count (logical CPUs).
- Explicit counts are limited by `PIBP_MAX_THREADS` (64), and values above
  that are rejected with `PIBP_INVALID_ARGUMENT`.
- Worker pools are internal and created/joined per operation; no worker
  thread outlives its owning operation.
- Independent contexts may be used concurrently. A single context must not be
  accessed from multiple threads at the same time.
- Worker startup/allocation failures are reported as `PIBP_OUT_OF_MEMORY` for
  actual allocation failure and `PIBP_ERROR` for other startup/runtime
  failures.

## Defaults and fixed resource limits

Defaults:

| Setting | Default |
| --- | --- |
| Threads | `0` (automatic) |
| Block size | 128 KiB |
| Cutoff | 128 KiB |
| Compression level | `6` |
| Filter | `PIBP_FILTER_AUTO` |
| Interlace | Disabled |
| Palette reduction | Disabled in the library (CLI enables it) |
| Chunk mode | `PIBP_CHUNK_DEFAULT` |

Filter settings and accessors use `pibp_filter`:

- `pibp_set_filter()` accepts concrete strategies `PIBP_FILTER_NONE` through
  `PIBP_FILTER_LZ77_ENTROPY` and `PIBP_FILTER_AUTO` (the default).
- `pibp_set_filter_list()` accepts 1 to 14 concrete strategies
  (`PIBP_FILTER_NONE` through `PIBP_FILTER_LZ77_ENTROPY`). `PIBP_FILTER_AUTO`
  is not valid in a candidate list, and more than 14 entries (including
  duplicates) is rejected with `PIBP_INVALID_ARGUMENT`. Duplicate entries in
  an accepted list are deduplicated; every distinct candidate is encoded and
  the smallest output wins. An empty list (`count == 0`) clears the candidate
  list and returns to the single-filter setting. A rejected list leaves the
  previous filter configuration unchanged.
- `pibp_get_selected_filter()` returns the selected concrete filter, and
  `pibp_get_filter_name()` accepts any `pibp_filter` value (returning
  `"unknown"` for an out-of-range value).

Fixed limits (not currently configurable):

- Image width/height: 1,000,000 pixels each
- Raw pixel data: 512 MiB
- Filtered scanline data: 512 MiB + 1 MiB filter bytes
- Input: 1 GiB
- Compressed IDAT data: 516 MiB
- Ancillary metadata: 128 MiB total, 16 MiB per chunk
- PNG chunks: 100,000
- `piBP` entries: 100,000
- APNG frames: 50,000
- Raw APNG frame: 256 MiB
- APNG default image plus frames: 512 MiB raw
- Compressed APNG frame data: 512 MiB total
- Buffered PNG decode: 96 MiB combined input + raw + filtered budget
- Block size: 4 KiB..128 MiB; cutoff: 0..128 MiB
- `PIBP_MAX_THREADS`: 64

## Allocation behavior

The library uses its own libc/C++ allocation paths (`malloc`/`calloc`,
`new`/`delete`, standard containers, and internal provider allocations). There
is no public custom allocator callback or per-context allocator interface.
The optional `PIBP_MIMALLOC` build option links a process-wide allocator and is
not a per-context control. Callers cannot assume a specific allocator for
returned pointers; all memory exposed through the API is owned as documented
and must not be freed by the caller.

## Error handling

Public errors are stable `pibp_error` values:

| Category | Meaning |
| --- | --- |
| `PIBP_INVALID_ARGUMENT` | Invalid/null arguments, wrong context kind, invalid configuration, stale info handle, invalid image configuration |
| `PIBP_INVALID_PNG` | Malformed, corrupt, truncated, or trailing-data PNG/APNG input |
| `PIBP_UNSUPPORTED_FEATURE` | Valid but unsupported PNG/APNG feature or operation |
| `PIBP_OUT_OF_MEMORY` | Allocation failure |
| `PIBP_IO_ERROR` | File or callback I/O failure |
| `PIBP_ERROR` | Other runtime/internal/backend failure or invalid operation sequence |

- Errors are context-scoped: `pibp_get_error()` returns the last public error
  and `pibp_get_error_message()` returns a context-owned diagnostic string.
- Diagnostic strings are owned by the context and valid until the context is
  destroyed or the error state is replaced. They are for humans; use
  `pibp_error` for control flow.
- NULL contexts are safe for `pibp_get_error()` (`PIBP_INVALID_ARGUMENT`) and
  `pibp_get_error_message()` (static string).
- Successful setters and operations clear the context error to `PIBP_OK` with
  an empty message. Scalar metadata accessors return default values on
  null/invalid info without replacing the context error; frame and chunk
  accessors may record `PIBP_INVALID_ARGUMENT`.
- Backend/provider details and error codes are internal and are not exposed
  through the public error enum or ABI.
