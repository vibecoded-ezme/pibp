#ifndef PIBP_PRIVATE_H
#define PIBP_PRIVATE_H

#include "pibp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIBP_DEFAULT_BLOCK_SIZE (128U * 1024U)
#define PIBP_DEFAULT_COMPRESSION_LEVEL 6
#define PIBP_DEFAULT_FILTER 14 /* auto */
#define PIBP_ERROR_MESSAGE_SIZE 256

typedef enum pibp_context_kind {
    PIBP_CONTEXT_READ = 1,
    PIBP_CONTEXT_WRITE = 2
} pibp_context_kind;

typedef enum pibp_io_kind {
    PIBP_IO_NONE = 0,
    PIBP_IO_FILE = 1,
    PIBP_IO_MEMORY = 2,
    PIBP_IO_CALLBACK = 3
} pibp_io_kind;

typedef struct pibp_read_state pibp_read_state;
typedef struct pibp_write_state pibp_write_state;

typedef struct pibp_metadata {
    int has_info;
    uint32_t width;
    uint32_t height;
    uint32_t animation_frames;
    uint32_t animation_plays;
    size_t row_bytes;
    size_t pibp_chunks;
    size_t output_bytes;
    size_t output_chunks;
    size_t filter_candidates;
    size_t palette_entries;
    int selected_filter;
    int palette_reduced;
    uint8_t bit_depth;
    uint8_t color_type;
    uint8_t compression;
    uint8_t filter_method;
    uint8_t interlace;
    uint8_t channels;
    uint8_t deinterlaced;
    uint8_t animated;
} pibp_metadata;

struct pibp_info_struct {
    pibp_structp owner;
    pibp_infop next;
    /* 0 means not populated; otherwise the context image generation this
       handle was populated for. */
    uint64_t generation;
};

struct pibp_struct {
    pibp_context_kind kind;
    pibp_infop info_head;
    pibp_error error;
    char error_message[PIBP_ERROR_MESSAGE_SIZE];

    /* Active image state generation and metadata shared by attached infos. */
    uint64_t generation;
    pibp_metadata meta;

    /* Per-context operation settings; zero threads means automatic. */
    size_t threads;
    size_t block_size;
    size_t cutoff;
    int compression_level;
    int filter;
    int *filter_list;
    size_t filter_list_count;
    int interlace;
    int palette_reduction;
    int pibp_output;
    pibp_chunk_mode chunk_mode;
    char (*chunk_list)[4];
    size_t chunk_list_count;
    pibp_io_kind io_kind;
    pibp_read_fn read_fn;
    pibp_read_fn_ex read_fn_ex;
    pibp_stream_read_fn read_fn_stream;
    pibp_write_fn write_fn;
    pibp_write_fn_ex write_fn_ex;
    pibp_stream_write_fn write_fn_stream;
    void *io_ptr;
    const uint8_t *read_memory;
    size_t read_memory_size;
    pibp_read_state *read_state;
    pibp_write_state *write_state;
    pibp_allocator allocator;
    int allocations_started;
};

void pibp_set_error(pibp_structp pibp, pibp_error error, const char *message);
void pibp_init_allocator_callbacks(pibp_allocator *allocator);
void *pibp_alloc_raw(const pibp_allocator *allocator,
                     size_t size,
                     size_t alignment);
void pibp_free_raw(void *pointer);

void pibp_read_state_destroy(pibp_read_state *state);
void pibp_write_state_destroy(pibp_write_state *state);
pibp_error pibp_write_init_io(pibp_structp pibp, const char *filename);

/* Image-state validity helpers.  Begin/advance a state generation to
   invalidate previously populated attached info handles; the operation that
   replaces or updates the active image populates the passed info handle with
   the new generation. */
void pibp_clear_metadata(pibp_structp pibp);
void pibp_begin_image_state(pibp_structp pibp);
void pibp_advance_generation(pibp_structp pibp);
void pibp_mark_info_current(pibp_structp pibp, pibp_infop info);
const pibp_metadata *pibp_info_metadata(pibp_infop info);

#ifdef __cplusplus
}
#endif

#endif /* PIBP_PRIVATE_H */
