# C API guide

`pibp` exposes a C99-compatible public API in `include/pibp.h`; the build
generates and installs `pibp_version.h` alongside it.  The header is wrapped
in `extern "C"` for C++ consumers.  All internal C++ and DEFLATE backend
details are private.

## Version macros and runtime API version

`pibp.h` includes `pibp_version.h`, which defines:

- `PIBP_VERSION_MAJOR`, `PIBP_VERSION_MINOR`, `PIBP_VERSION_PATCH` and
  `PIBP_VERSION_STRING`, matching `pibp_get_version_string()` (the product
  release version)
- `PIBP_API_VERSION`, the public C API contract version, independent of the
  product release version and of the shared-library `SOVERSION`
- `PIBP_API_VERSION_ENCODE(major, minor, patch)` and the extraction helpers
  `PIBP_API_VERSION_MAJOR(v)`, `PIBP_API_VERSION_MINOR(v)`, and
  `PIBP_API_VERSION_PATCH(v)`

The API numeric encoding is explicit: major occupies bits 0..7, minor bits
8..15, and patch bits 16..23.  The current contract is `1.0.0`, whose encoded
value is the stable integer `1` (`PIBP_API_VERSION == 1`).

`pibp_get_api_version()` returns the API contract version implemented by the
**loaded library** at runtime; it does not return the product version string
or a compile-time header constant.  Applications compare it with the
`PIBP_API_VERSION` macro compiled into their header to detect a mismatch
between header and shared library.  Additive API changes keep the same
contract version when they remain source/binary compatible; incompatible
changes advance the API version and the shared-library `SOVERSION`.  Both
static and shared libraries return the same value compiled from the same
public contract.

```c
#include <stdio.h>
#include <stdint.h>
#include "pibp.h"

int
main(void)
{
    const uint32_t runtime = pibp_get_api_version();
    const uint32_t header = (uint32_t)PIBP_API_VERSION;

    printf("product %s, runtime API %u.%u.%u (encoded %u), header API %u.%u.%u\n",
           pibp_get_version_string(),
           (unsigned)PIBP_API_VERSION_MAJOR(runtime),
           (unsigned)PIBP_API_VERSION_MINOR(runtime),
           (unsigned)PIBP_API_VERSION_PATCH(runtime),
           (unsigned)runtime,
           (unsigned)PIBP_API_VERSION_MAJOR(header),
           (unsigned)PIBP_API_VERSION_MINOR(header),
           (unsigned)PIBP_API_VERSION_PATCH(header));
    if (runtime != header) {
        fprintf(stderr, "pibp header/library API version mismatch\n");
        return 1;
    }
    return 0;
}
```

## ABI stability and versioned structures

`pibp_error`, `pibp_chunk_mode`, `pibp_chunk_location`, and `pibp_filter`
enumerator values, public structure layouts, and structure/allocator version
constants are part of the ABI.  Existing public structures keep their layout:
`pibp_frame_info` is the legacy unversioned frame layout and remains
unchanged for `pibp_add_frame()` and `pibp_get_frame_info()`.  New structures
use a size/version preamble so future fields can be appended without
overwriting applications compiled against older headers:

- The caller initializes `struct_size` to the number of writable bytes
  supplied and `version` to a supported version constant before calling a
  versioned getter.  The library never assumes the caller was compiled against
  the same header as the loaded library.
- The library validates the structure version and size, copies only fields
  that fit completely within the supplied size, and never writes beyond that
  size.  Bytes after the supplied size are left untouched.
- A structure version newer than the library supports reports
  `PIBP_UNSUPPORTED_FEATURE`; zero/unknown older versions, invalid sizes, and
  mismatched `struct_size` arguments report `PIBP_INVALID_ARGUMENT`.
- Older layout callers pass their smaller size; the layout is prefix-stable so
  fields that fit in the older prefix are populated.  Larger structures are
  accepted and only fields defined by the library's current version are
  populated; extension bytes beyond the current layout are not written.

The first versioned public structure is `pibp_frame_info_v2` with
`PIBP_FRAME_INFO_VERSION` (currently `1`) and
`PIBP_FRAME_INFO_VERSION_CURRENT`.  Before calling
`pibp_get_frame_info_ex()` the caller must initialize `frame->struct_size =
frame_size` and `frame->version = PIBP_FRAME_INFO_VERSION`; all frame fields are
outputs.  `pibp_get_frame_info()` remains available for existing callers and
populates only the legacy `pibp_frame_info` layout (it does not write any
extension fields because it cannot know the caller's allocation size).

Error behavior is deterministic: null pointers, invalid sizes/versions, stale
or unpopulated handles, and invalid frame indices return
`PIBP_INVALID_ARGUMENT` without writing the destination; a future structure
version returns `PIBP_UNSUPPORTED_FEATURE` without writing the destination.
Both errors are recorded on the owning context when available.  A successful
call clears the context error.

```c
#include <assert.h>
#include <string.h>
#include "pibp.h"

int
main(void)
{
    static const uint8_t pixels[12] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12
    };
    pibp_structp write = pibp_create_write_struct();
    pibp_infop info = pibp_create_info_struct(write);
    assert(write != NULL && info != NULL);
    assert(pibp_set_write_memory(write) == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
    assert(pibp_set_animation_control(info, 1, 0) == PIBP_OK);

    pibp_frame_info leg = { 0 };
    leg.width = 2;
    leg.height = 2;
    leg.row_bytes = 6;
    leg.is_default_image = 1;
    assert(pibp_add_frame(info, &leg, NULL, 0) == PIBP_OK);

    pibp_frame_info_v2 frame;
    memset(&frame, 0, sizeof(frame));
    frame.struct_size = sizeof(frame);
    frame.version = PIBP_FRAME_INFO_VERSION;
    if (pibp_get_frame_info_ex(info, 0, &frame, sizeof(frame)) == PIBP_OK) {
        /* frame.width, height, offsets, delays, dispose/blend,
           is_default_image, and row_bytes were populated by the library. */
    }
    pibp_destroy_write_struct(&write);
    return 0;
}
```

## API characteristics and limitations

Several properties are intentional parts of this API:

- `pibp_read_info()` performs the complete decode (chunks, DEFLATE, row
  reconstruction, de-interlacing, APNG frames, palette validation, and `piBP`
  decoding) before returning even though its name is staged.
  `pibp_read_image()` only confirms that decode result.  Streaming input
  callbacks are pulled incrementally *during* that call; they do not require
  the complete input to be buffered first.
- Legacy `pibp_read_fn`/`pibp_write_fn` and error-aware `_ex` callbacks retain
  their existing whole-image buffering model.  The `_stream` callbacks are
  genuinely incremental: reads are requested only as parsing/decoding needs
  data, and encoded output is delivered chunk/IDAT/fdAT incrementally as it is
  produced.
- Per-context custom allocation callbacks are available through
  `pibp_set_allocator()`.  They cover context-owned images, frames, chunks,
  metadata, containers, temporary buffers, and provider hooks where the
  provider supports them; see [Custom allocators](#custom-allocators) for the
  exact coverage and backend/runtime limitations.  The optional
  `PIBP_MIMALLOC` build option remains a process-wide default allocator
  choice, not a per-context override.
- Contexts own one active image state.  Populating, replacing, or modifying
  that state invalidates previously populated sibling info handles, so use the
  handle populated by the latest state-creating or state-updating call; see
  [Info handle validity](#info-handle-validity) below.
- Callbacks for one context execute synchronously and serially on the thread
  that called `pibp_read_info()` or `pibp_write_image()`; internal worker
  threads never invoke user callbacks.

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

## Custom allocators

`pibp_set_allocator()` installs optional per-context allocation callbacks.
The allocator structure is a versioned input structure:

```c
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
```

Before calling `pibp_set_allocator()` initialize `struct_size =
sizeof(pibp_allocator)`, `version = PIBP_ALLOCATOR_VERSION`, `user_data`, and
all three callbacks.  All three callbacks are mandatory.  Callbacks must
behave like `malloc`/`realloc`/`free` and return memory with normal `malloc`
alignment suitable for any C/C++ object (the library additionally aligns
over-aligned internal allocations itself).  The library never requests a
zero-size allocation from the callbacks; if a callback nevertheless receives
size 0 it should follow normal `malloc` conventions.  Passing `allocator ==
NULL` resets the context to the default system allocator before context
allocation has begun.

Configuration must happen **after** creating a context and **before** any
allocation associated with that context begins (before `pibp_create_info_struct()`,
file path configuration, chunk/filter list allocation, or starting an
operation).  The structure and callbacks are copied into the context; a
pointer to the caller's temporary `pibp_allocator` is never retained.  Changing
the allocator after context allocation has begun returns
`PIBP_INVALID_ARGUMENT` and leaves the previous allocator unchanged.  An
unsupported future allocator version returns `PIBP_UNSUPPORTED_FEATURE`.
`user_data` must remain valid until the context and every image transferred
from it have been destroyed and all allocations made through the callbacks
have been freed.

Allocation failure is reported through the existing `pibp_error` conventions:
`PIBP_OUT_OF_MEMORY` (or `NULL` from `pibp_create_info_struct()` with the
context error set) and the context is left recoverable according to the normal
validation rules.

### Allocation ownership and coverage

- Each allocation carries private deallocation metadata recording the
  callbacks that created it.  `free`/`realloc` always use the originating
  callbacks, including for images moved between contexts or threads.  There is
  no silent pairing of one allocator's allocation with another allocator's
  free callback.
- Context-owned allocations covered by the callbacks include: info handles;
  read/write state; image rasters and filtered/temporary buffers; compressed
  input/output buffers; APNG frame buffers; ancillary chunk storage; metadata,
  paths, chunk/filter lists; C++ containers (`std::vector`/`std::string`/
  `std::deque` equivalents) used by decode/encode/filter/worker scratch code;
  worker-thread scratch allocations (workers capture the operation's
  allocator); and the DEFLATE provider state allocations described below.
- The opaque context handle itself (`pibp_struct`) is allocated before the
  caller can configure an allocator, so it uses the default system allocator.
- Provider hooks:
  - zlib-compatible provider: uses `deflateInit2`/`inflateInit2` with
    per-stream `zalloc`/`zfree` callbacks routed through the context allocator.
  - libdeflate provider: uses `libdeflate_alloc_compressor_ex()` and
    `libdeflate_alloc_decompressor_ex()` with per-object custom allocator
    options (not the process-wide `libdeflate_set_memory_allocator()`).
  - ISA-L provider: its compressor/decompressor states and level buffer are
    allocated through the context allocator; ISA-L itself performs no hidden
    heap allocations for these objects.
  - No AOCL provider is present in this tree; if added later it must use
    provider-specific hooks or be documented as a limitation.
- Remaining system-allocator uses that are **not** controlled by the public
  callbacks (documented limitations, not full coverage): the process-wide
  backend provider registry/initialization structures; C++ standard runtime
  exception message storage and `std::system_error`/`std::filesystem` error
  text; `std::filesystem::path` conversions and temporary/final output path
  objects (including candidate spooling paths for multi-candidate streaming
  writes); `std::thread` stacks/control blocks and thread runtime internals;
  and the bundled `pidb` engine's own internal allocations for `piBP` parallel
  decoding (its worker scratch buffers do use the context allocator).
  No claim is made that these system/runtime allocations use the per-context
  callbacks.

Image transfer between contexts with different allocators moves ownership
together with the per-allocation deallocator metadata (option 1): pixels,
frames, and chunks are not copied, and each moved allocation is later freed
with the allocator that created it.  The source context may be destroyed before
the destination, but the original allocator's `user_data` must remain valid
until those moved allocations are freed.

```c
#include <assert.h>
#include <stdlib.h>
#include "pibp.h"

typedef struct {
    void *(*malloc_fn)(size_t);
    void *(*realloc_fn)(void *, size_t);
    void (*free_fn)(void *);
} StdAlloc;

static void *my_malloc(void *user, size_t size)
{
    return ((StdAlloc *)user)->malloc_fn(size);
}

static void *my_realloc(void *user, void *ptr, size_t size)
{
    return ((StdAlloc *)user)->realloc_fn(ptr, size);
}

static void my_free(void *user, void *ptr)
{
    ((StdAlloc *)user)->free_fn(ptr);
}

int
main(void)
{
    StdAlloc std = { malloc, realloc, free };
    pibp_allocator allocator = {
        sizeof(allocator), PIBP_ALLOCATOR_VERSION, &std,
        my_malloc, my_realloc, my_free
    };

    pibp_structp write = pibp_create_write_struct();
    if (write == NULL) {
        return 1;
    }
    if (pibp_set_allocator(write, &allocator) != PIBP_OK) {
        pibp_destroy_write_struct(&write);
        return 1;
    }
    pibp_infop info = pibp_create_info_struct(write);
    if (info == NULL) {
        pibp_destroy_write_struct(&write);
        return 1;
    }
    /* Continue with the normal write workflow; every context-owned allocation
       is routed through the callbacks. */
    pibp_destroy_write_struct(&write);
    return 0;
}
```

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
- Write output is encoded to unique same-directory temporary files created
  owner-only (0600) on POSIX; the selected candidate is synced and atomically
  renamed into place on success. Existing output paths that are symlinks or
  non-regular files are refused. A failed write is cleaned up without exposing
  partial output through the API.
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

Three callback families are supported per direction.  All use the borrowed
`io_ptr` returned by `pibp_get_io_ptr()` and invocation on the calling thread;
they are mutually exclusive per direction (registering one family clears the
others for that direction).

#### Legacy buffered callbacks

`pibp_set_read_callback()` / `pibp_set_write_callback()` register
`pibp_read_fn` / `pibp_write_fn`.  Their transfer rules remain unchanged:

- Read callbacks fill up to `length` bytes and return bytes read; `0` signals
  EOF.  Returning more than `length` is an I/O error.
- Write callbacks consume up to `length` bytes and return bytes written;
  partial writes are accepted.  Returning `0` or more than `length` is an I/O
  error.
- Legacy and `_ex` read callbacks buffer the **complete input** before
  decoding begins; legacy and `_ex` write callbacks receive the **complete
  encoded output** only after it has been assembled.  They are not incremental
  streaming APIs.  They remain supported for compatibility.

#### Error-aware callbacks (`_ex`)

The `_ex` variants preserve the buffered transfer model and add an error result
and optional diagnostic message (`pibp_read_fn_ex` / `pibp_write_fn_ex`).
Before each `_ex` invocation the library sets `*error = PIBP_OK` and provides a
zero-initialized writable message buffer.  On success, partial transfers and
read EOF follow the legacy rules.  To fail, set `*error` to a valid non-OK
`pibp_error`; the error code and a nonempty diagnostic are copied to
context-owned storage (truncated to 255 characters).  A transfer violation
with `*error == PIBP_OK` maps to `PIBP_IO_ERROR`.  An invalid/unknown error
code maps to `PIBP_ERROR`.  The library forces the last message byte to NUL and
never retains a pointer into the message buffer or callback state.

#### Streaming callbacks (`_stream`)

`pibp_set_read_callback_stream()` / `pibp_set_write_callback_stream()` register
`pibp_stream_read_fn` / `pibp_stream_write_fn` for genuine incremental I/O:

```c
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

pibp_error pibp_set_read_callback_stream(pibp_structp pibp,
                                         pibp_stream_read_fn read_fn,
                                         void *io_ptr);
pibp_error pibp_set_write_callback_stream(pibp_structp pibp,
                                          pibp_stream_write_fn write_fn,
                                          void *io_ptr);
```

The error/message buffer and diagnostic rules are the same as for `_ex`
callbacks before every invocation.  Transfer semantics:

- **Streaming read:** fill up to `capacity` bytes and return the number
  actually read (`0..capacity`).  A return of `0` with `*error == PIBP_OK` is
  EOF and is distinct from an I/O error (which sets a non-OK `*error` and
  optionally writes a message).  Returning fewer bytes than requested is valid;
  the library calls again when it needs more data.  Returning more than
  `capacity` is invalid and maps to `PIBP_IO_ERROR` (with the callback message
  preserved if supplied).  The decoder pulls input incrementally as parsing
  and decoding need it; it does not buffer the entire input file in memory.
  PNG chunk boundaries, CRC checks, DEFLATE streaming, APNG frame sequencing,
  interlaced decoding, palette validation, resource limits, and `piBP`
  validation are preserved.  For APNG, each frame's compressed data is
  accumulated only within the existing frame limits until that frame is
  decoded, rather than retaining the complete file.
- **Streaming write:** consume up to `length` bytes and return the number
  actually written (`0..length`).  Partial writes are valid; the library
  retries the remaining bytes until the complete request is written or an
  error occurs.  Returning `0` with `*error == PIBP_OK` for a non-empty request
  is invalid progress and fails with `PIBP_IO_ERROR` (it never loops forever).
  Returning more than `length` is invalid and fails with `PIBP_IO_ERROR`.  The
  encoder writes the PNG signature, IHDR/ancillary/APNG structural chunks, and
  compressed data incrementally as compression results become available; it
  does not accumulate the complete encoded PNG in memory before calling the
  callback.  Multi-group non-interlaced output emits each IDAT group as it
  completes; single-group/interlaced output emits its one IDAT stream when
  that stream completes, and APNG emits each frame's fcTL/fdAT chunks when
  that frame's compressed stream is ready (workers keep only bounded work in
  flight).  Chunk size limits, CRC generation, `piBP` metadata, independent
  DEFLATE groups, interlaced output, and APNG output are preserved.  For a
  multi-candidate filter list, candidate selection still compares complete
  candidates; each candidate is encoded to a temporary file (candidate bytes
  are not retained in complete in-memory output buffers), and the selected
  candidate is then streamed from its temporary file to the callback.  A
  single concrete filter or resolved `auto` filter streams the selected
  candidate directly.  Output format/compression is preserved; bytes delivered
  to the streaming callback are identical to the memory output for the same
  configuration.
- **Errors:** explicit callback errors propagate unchanged through
  `pibp_read_info()`/`pibp_write_image()` and `pibp_get_error()`; callback
  diagnostics are preserved using the same truncation/precedence rules as
  `_ex`.  On failure processing stops, internal worker threads are joined, and
  temporary buffers/resources are released.
- **Threading:** user callbacks are invoked synchronously and serially on the
  thread that called `pibp_read_info()` or `pibp_write_image()`.  Internal
  worker threads may compress, decompress, or filter concurrently, but they
  never invoke the user callback.  Independent contexts may invoke callbacks
  concurrently with each other, as with all other context operations.
- **Context state after failure:** a streaming read failure in
  `pibp_read_info()` clears the decoded image state and invalidates attached
  info handles (call-validation failures leave previous state intact), so
  reconfigure/replace input to recover.  A streaming write failure in
  `pibp_write_info()`/`pibp_write_image()` invalidates the write image state
  and handles and clears exposed output statistics, so configure a new image
  to recover.  Because output is delivered incrementally, bytes already
  accepted by the write callback before a later failure cannot be recalled;
  the application must treat a failed write callback output as incomplete.
  `pibp_read_end()`/`pibp_write_end()` report `PIBP_ERROR` after a failed
  operation until a new successful operation completes.

Complete streaming input decode example:

```c
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pibp.h"

struct Input {
    const unsigned char *data;
    size_t size;
    size_t pos;
    size_t step; /* e.g. 1 for the smallest partial transfers */
};

static size_t
read_stream(pibp_structp pibp, void *buffer, size_t capacity,
            pibp_error *error, char *message, size_t message_capacity)
{
    struct Input *in = (struct Input *)pibp_get_io_ptr(pibp);
    (void)message_capacity;
    *error = PIBP_OK;
    message[0] = '\0';
    size_t take = capacity;
    if (take > in->step) {
        take = in->step;
    }
    if (take > in->size - in->pos) {
        take = in->size - in->pos;
    }
    if (take != 0) {
        memcpy(buffer, in->data + in->pos, take);
        in->pos += take;
    }
    return take; /* 0 with PIBP_OK means EOF */
}

int
main(void)
{
    static const unsigned char png[] = {
        137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13,
        73, 72, 68, 82, 0, 0, 0, 1, 0, 0, 0, 1,
        8, 2, 0, 0, 0, 144, 119, 83, 222, 0, 0, 0,
        12, 73, 68, 65, 84, 120, 218, 99, 248, 207, 192, 0,
        0, 3, 1, 1, 0, 247, 3, 65, 67, 0, 0, 0,
        0, 73, 69, 78, 68, 174, 66, 96, 130
    };
    struct Input input = { png, sizeof(png), 0, 7 };
    pibp_structp read = pibp_create_read_struct();
    pibp_infop info = pibp_create_info_struct(read);
    assert(read != NULL && info != NULL);
    assert(pibp_set_read_callback_stream(read, read_stream, &input)
           == PIBP_OK);
    if (pibp_read_info(read, info) != PIBP_OK) {
        fprintf(stderr, "decode failed: %s\n", pibp_get_error_message(read));
        pibp_destroy_read_struct(&read);
        return 1;
    }
    assert(pibp_read_image(read, info) == PIBP_OK);
    size_t size = 0;
    const uint8_t *pixels = pibp_get_image_data(info, &size);
    (void)pixels;
    assert(pibp_read_end(read) == PIBP_OK);
    pibp_destroy_read_struct(&read);
    return 0;
}
```

Complete streaming output encode example:

```c
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pibp.h"

struct Output {
    FILE *file;
    size_t step; /* e.g. 1 to force partial writes */
};

static size_t
write_stream(pibp_structp pibp, const void *buffer, size_t length,
             pibp_error *error, char *message, size_t message_capacity)
{
    struct Output *out = (struct Output *)pibp_get_io_ptr(pibp);
    *error = PIBP_OK;
    message[0] = '\0';
    size_t take = length;
    if (take > out->step) {
        take = out->step;
    }
    if (take != 0 && fwrite(buffer, 1, take, out->file) != take) {
        *error = PIBP_IO_ERROR;
        snprintf(message, message_capacity, "write failed");
        return 0;
    }
    return take; /* partial writes are retried by the library */
}

int
main(void)
{
    static const uint8_t pixels[12] = {
        255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255
    };
    FILE *file = fopen("out.png", "wb");
    assert(file != NULL);
    struct Output output = { file, 1 };
    pibp_structp write = pibp_create_write_struct();
    pibp_infop info = pibp_create_info_struct(write);
    assert(write != NULL && info != NULL);
    assert(pibp_set_write_callback_stream(write, write_stream, &output)
           == PIBP_OK);
    assert(pibp_set_ihdr(info, 2, 2, 8, 2, 0, 0, 0) == PIBP_OK);
    assert(pibp_set_image_data(info, pixels, sizeof(pixels)) == PIBP_OK);
    assert(pibp_write_info(write, info) == PIBP_OK);
    assert(pibp_write_image(write, info) == PIBP_OK);
    assert(pibp_write_end(write) == PIBP_OK);
    pibp_destroy_write_struct(&write);
    fclose(file);
    return 0;
}
```

### Error-aware callback error and message rules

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
- **Replacement:** configuring any callback family (legacy, `_ex`, or
  `_stream`) clears the other callback families for that direction. Read and
  write callback configuration remain independent. Each callback invocation
  uses exactly one selected function.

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
- User I/O callbacks are synchronous and serialized on the calling operation
  thread; internal worker threads never invoke callbacks.  Independent contexts
  may call callbacks concurrently with each other.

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

By default the library uses its normal libc/C++ allocation paths; the optional
`PIBP_MIMALLOC` build option selects a process-wide allocator at build time.
Callers can install per-context callbacks with `pibp_set_allocator()` before
the context's first allocation.  Context-owned images, frames, chunks,
metadata, containers, worker scratch buffers, and provider states use those
callbacks where the provider exposes hooks (zlib per-stream, libdeflate
per-object, ISA-L manual buffers).  The opaque context handle itself, provider
registry/process initialization, C++ runtime exception strings, filesystem
path conversions/temporary path strings, `std::thread` runtime internals, and
the bundled `pidb` engine's internal allocations remain on the system
allocator as documented under [Custom allocators](#custom-allocators).
Allocations made through a custom allocator carry their deallocation metadata,
so moved/transferred images are always freed by the callbacks that created
them.  Callers cannot assume a specific allocator for pointers returned by the
public API; all exposed memory remains owned as documented and must not be
freed by the caller.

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
