#include "pibp_private.h"
#include "pibp_version.h"

#include <stdlib.h>
#include <string.h>

void
pibp_set_error(pibp_structp pibp, pibp_error error, const char *message)
{
    if (pibp == NULL) {
        return;
    }
    pibp->error = error;
    if (message == NULL) {
        message = "";
    }
    size_t length = strlen(message);
    if (length >= sizeof(pibp->error_message)) {
        length = sizeof(pibp->error_message) - 1U;
    }
    if (length != 0) {
        memcpy(pibp->error_message, message, length);
    }
    pibp->error_message[length] = '\0';
}

static int
pibp_valid_chunk_name(const char *name)
{
    if (name == NULL || strlen(name) != 4) {
        return 0;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (!((name[i] >= 'A' && name[i] <= 'Z')
              || (name[i] >= 'a' && name[i] <= 'z'))) {
            return 0;
        }
    }
    if (name[2] < 'A' || name[2] > 'Z') {
        return 0;
    }
    // Critical chunks (IHDR, IDAT, IEND, PLTE) are rejected here because
    // their first letter is uppercase.  The list below covers the managed
    // ancillary chunks that the library handles itself.
    if (name[0] >= 'A' && name[0] <= 'Z') {
        return 0;
    }
    static const char managed[5][5] = {
        "tRNS", "acTL", "fcTL", "fdAT", "piBP"
    };
    for (size_t i = 0; i < 5; ++i) {
        if (memcmp(name, managed[i], 4) == 0) {
            return 0;
        }
    }
    return 1;
}

static pibp_structp
pibp_create_context(pibp_context_kind kind)
{
    pibp_structp pibp = pibp_alloc_raw(NULL, sizeof(*pibp),
                                       sizeof(void *));
    if (pibp == NULL) {
        return NULL;
    }
    memset(pibp, 0, sizeof(*pibp));
    pibp_init_allocator_callbacks(&pibp->allocator);
    pibp->kind = kind;
    pibp->error = PIBP_OK;
    pibp->threads = 0;
    pibp->block_size = PIBP_DEFAULT_BLOCK_SIZE;
    pibp->cutoff = PIBP_DEFAULT_BLOCK_SIZE;
    pibp->compression_level = PIBP_DEFAULT_COMPRESSION_LEVEL;
    pibp->filter = PIBP_DEFAULT_FILTER;
    pibp->interlace = 0;
    pibp->palette_reduction = 0;
    pibp->pibp_output = 1;
    pibp->chunk_mode = PIBP_CHUNK_DEFAULT;
    pibp->generation = 0;
    return pibp;
}

void
pibp_clear_metadata(pibp_structp pibp)
{
    if (pibp != NULL) {
        memset(&pibp->meta, 0, sizeof(pibp->meta));
    }
}

void
pibp_advance_generation(pibp_structp pibp)
{
    if (pibp == NULL) {
        return;
    }
    ++pibp->generation;
    if (pibp->generation == 0) {
        ++pibp->generation;
    }
}

void
pibp_begin_image_state(pibp_structp pibp)
{
    if (pibp == NULL) {
        return;
    }
    pibp_clear_metadata(pibp);
    pibp_advance_generation(pibp);
}

void
pibp_mark_info_current(pibp_structp pibp, pibp_infop info)
{
    if (pibp == NULL || info == NULL || info->owner != pibp) {
        return;
    }
    info->generation = pibp->generation;
}

const pibp_metadata *
pibp_info_metadata(pibp_infop info)
{
    if (info == NULL || info->owner == NULL || info->generation == 0
        || info->generation != info->owner->generation
        || !info->owner->meta.has_info) {
        return NULL;
    }
    return &info->owner->meta;
}

static void
pibp_destroy_context(pibp_structp *pibp_ptr)
{
    if (pibp_ptr == NULL || *pibp_ptr == NULL) {
        return;
    }
    pibp_structp pibp = *pibp_ptr;
    pibp_read_state_destroy(pibp->read_state);
    pibp->read_state = NULL;
    pibp_write_state_destroy(pibp->write_state);
    pibp->write_state = NULL;
    pibp_free_raw(pibp->chunk_list);
    pibp->chunk_list = NULL;
    pibp->chunk_list_count = 0;
    pibp_free_raw(pibp->filter_list);
    pibp->filter_list = NULL;
    pibp->filter_list_count = 0;
    pibp_infop info = pibp->info_head;
    while (info != NULL) {
        pibp_infop next = info->next;
        info->owner = NULL;
        info->next = NULL;
        pibp_free_raw(info);
        info = next;
    }
    pibp->info_head = NULL;
    pibp_free_raw(pibp);
    *pibp_ptr = NULL;
}

pibp_structp
pibp_create_read_struct(void)
{
    return pibp_create_context(PIBP_CONTEXT_READ);
}

pibp_structp
pibp_create_write_struct(void)
{
    return pibp_create_context(PIBP_CONTEXT_WRITE);
}

void
pibp_destroy_read_struct(pibp_structp *pibp_ptr)
{
    pibp_destroy_context(pibp_ptr);
}

void
pibp_destroy_write_struct(pibp_structp *pibp_ptr)
{
    pibp_destroy_context(pibp_ptr);
}

pibp_infop
pibp_create_info_struct(pibp_structp pibp)
{
    if (pibp == NULL) {
        return NULL;
    }
    pibp->allocations_started = 1;
    pibp_infop info = pibp_alloc_raw(&pibp->allocator, sizeof(*info),
                                     sizeof(void *));
    if (info == NULL) {
        pibp_set_error(pibp, PIBP_OUT_OF_MEMORY,
                       "cannot allocate info structure");
        return NULL;
    }
    memset(info, 0, sizeof(*info));
    info->owner = pibp;
    info->next = pibp->info_head;
    pibp->info_head = info;
    return info;
}

void
pibp_destroy_info_struct(pibp_structp pibp, pibp_infop *info_ptr)
{
    if (pibp == NULL || info_ptr == NULL || *info_ptr == NULL) {
        return;
    }
    pibp_infop info = *info_ptr;
    if (info->owner != pibp) {
        return;
    }
    pibp_infop *link = &pibp->info_head;
    while (*link != NULL) {
        if (*link == info) {
            *link = info->next;
            break;
        }
        link = &(*link)->next;
    }
    info->owner = NULL;
    info->next = NULL;
    pibp_free_raw(info);
    *info_ptr = NULL;
}

pibp_error
pibp_get_error(pibp_structp pibp)
{
    if (pibp == NULL) {
        return PIBP_INVALID_ARGUMENT;
    }
    return pibp->error;
}

const char *
pibp_get_error_message(pibp_structp pibp)
{
    if (pibp == NULL) {
        return "null context";
    }
    return pibp->error_message;
}

const char *
pibp_get_version_string(void)
{
    return PIBP_VERSION_STRING;
}

uint32_t
pibp_get_api_version(void)
{
    return (uint32_t)PIBP_API_VERSION;
}

pibp_error
pibp_set_allocator(pibp_structp pibp, const pibp_allocator *allocator)
{
    if (pibp == NULL) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->allocations_started) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "allocator must be configured before allocations begin");
        return PIBP_INVALID_ARGUMENT;
    }
    if (allocator == NULL) {
        pibp_init_allocator_callbacks(&pibp->allocator);
        pibp_set_error(pibp, PIBP_OK, "");
        return PIBP_OK;
    }
    if (allocator->version > PIBP_ALLOCATOR_VERSION) {
        pibp_set_error(pibp, PIBP_UNSUPPORTED_FEATURE,
                       "unsupported allocator structure version");
        return PIBP_UNSUPPORTED_FEATURE;
    }
    if (allocator->version != PIBP_ALLOCATOR_VERSION
        || allocator->struct_size < sizeof(pibp_allocator)) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "invalid allocator structure size or version");
        return PIBP_INVALID_ARGUMENT;
    }
    if (allocator->malloc_fn == NULL || allocator->realloc_fn == NULL
        || allocator->free_fn == NULL) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "all allocator callbacks are required");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->allocator.struct_size = sizeof(pibp_allocator);
    pibp->allocator.version = PIBP_ALLOCATOR_VERSION;
    pibp->allocator.user_data = allocator->user_data;
    pibp->allocator.malloc_fn = allocator->malloc_fn;
    pibp->allocator.realloc_fn = allocator->realloc_fn;
    pibp->allocator.free_fn = allocator->free_fn;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

void *
pibp_get_io_ptr(pibp_structp pibp)
{
    return pibp != NULL ? pibp->io_ptr : NULL;
}

pibp_error
pibp_set_threads(pibp_structp pibp, size_t threads)
{
    if (pibp == NULL) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (threads > PIBP_MAX_THREADS) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "thread count exceeds maximum");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->threads = threads;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

static pibp_error
pibp_require_write_context(pibp_structp pibp)
{
    if (pibp == NULL) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (pibp->kind != PIBP_CONTEXT_WRITE) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "context is not a write context");
        return PIBP_INVALID_ARGUMENT;
    }
    return PIBP_OK;
}

pibp_error
pibp_set_block_size(pibp_structp pibp, size_t block_size)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (block_size < 4096U
        || block_size > 128ULL * 1024U * 1024U) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "block size must be 4 KiB..128 MiB");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->block_size = block_size;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_cutoff(pibp_structp pibp, size_t cutoff)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (cutoff > 128ULL * 1024U * 1024U) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "cutoff must be 0..128 MiB");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->cutoff = cutoff;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_compression_level(pibp_structp pibp, int level)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (level < 0 || level > 9) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "compression level must be 0..9");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->compression_level = level;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_filter(pibp_structp pibp, pibp_filter filter)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    if ((int)filter < PIBP_FILTER_NONE || (int)filter > PIBP_FILTER_AUTO) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "invalid filter strategy");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp_free_raw(pibp->filter_list);
    pibp->filter_list = NULL;
    pibp->filter_list_count = 0;
    pibp->filter = (int)filter;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_filter_list(pibp_structp pibp,
                     const pibp_filter *filters,
                     size_t count)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    if (count != 0 && filters == NULL) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT, "null filter list");
        return PIBP_INVALID_ARGUMENT;
    }
    if (count > (size_t)PIBP_FILTER_LZ77_ENTROPY + 1U) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                       "filter list may contain at most 14 strategies");
        return PIBP_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < count; ++i) {
        if ((int)filters[i] < PIBP_FILTER_NONE
            || (int)filters[i] > PIBP_FILTER_LZ77_ENTROPY) {
            pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                           "filter list requires concrete strategies");
            return PIBP_INVALID_ARGUMENT;
        }
    }
    int *list = NULL;
    if (count != 0) {
        if (count > (size_t)-1 / sizeof(*list)) {
            pibp_set_error(pibp, PIBP_OUT_OF_MEMORY,
                           "filter list is too large");
            return PIBP_OUT_OF_MEMORY;
        }
        pibp->allocations_started = 1;
        list = pibp_alloc_raw(&pibp->allocator, count * sizeof(*list),
                              sizeof(void *));
        if (list == NULL) {
            pibp_set_error(pibp, PIBP_OUT_OF_MEMORY,
                           "cannot allocate filter list");
            return PIBP_OUT_OF_MEMORY;
        }
        for (size_t i = 0; i < count; ++i) {
            list[i] = (int)filters[i];
        }
    }
    pibp_free_raw(pibp->filter_list);
    pibp->filter_list = list;
    pibp->filter_list_count = count;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_interlace(pibp_structp pibp, int enabled)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->interlace = enabled != 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_palette_reduction(pibp_structp pibp, int enabled)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->palette_reduction = enabled != 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_pibp_output(pibp_structp pibp, int enabled)
{
    if (pibp_require_write_context(pibp) != PIBP_OK) {
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->pibp_output = enabled != 0;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_chunk_mode(pibp_structp pibp, pibp_chunk_mode mode)
{
    if (pibp == NULL || pibp->kind != PIBP_CONTEXT_READ) {
        if (pibp != NULL) {
            pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                           "context is not a read context");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    if (mode < PIBP_CHUNK_DEFAULT || mode > PIBP_CHUNK_KEEP) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT, "invalid chunk mode");
        return PIBP_INVALID_ARGUMENT;
    }
    pibp->chunk_mode = mode;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}

pibp_error
pibp_set_chunk_list(pibp_structp pibp,
                    const char *const *names,
                    size_t count)
{
    if (pibp == NULL || pibp->kind != PIBP_CONTEXT_READ) {
        if (pibp != NULL) {
            pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                           "context is not a read context");
        }
        return PIBP_INVALID_ARGUMENT;
    }
    if (count != 0 && names == NULL) {
        pibp_set_error(pibp, PIBP_INVALID_ARGUMENT, "null chunk list");
        return PIBP_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!pibp_valid_chunk_name(names[i])) {
            pibp_set_error(pibp, PIBP_INVALID_ARGUMENT,
                           "invalid or managed chunk name");
            return PIBP_INVALID_ARGUMENT;
        }
    }
    char (*list)[4] = NULL;
    if (count != 0) {
        if (count > (size_t)-1 / sizeof(*list)) {
            pibp_set_error(pibp, PIBP_OUT_OF_MEMORY, "chunk list is too large");
            return PIBP_OUT_OF_MEMORY;
        }
        pibp->allocations_started = 1;
        list = pibp_alloc_raw(&pibp->allocator, count * sizeof(*list),
                              sizeof(void *));
        if (list == NULL) {
            pibp_set_error(pibp, PIBP_OUT_OF_MEMORY,
                           "cannot allocate chunk list");
            return PIBP_OUT_OF_MEMORY;
        }
        for (size_t i = 0; i < count; ++i) {
            memcpy(list[i], names[i], 4);
        }
    }
    pibp_free_raw(pibp->chunk_list);
    pibp->chunk_list = list;
    pibp->chunk_list_count = count;
    pibp_set_error(pibp, PIBP_OK, "");
    return PIBP_OK;
}
