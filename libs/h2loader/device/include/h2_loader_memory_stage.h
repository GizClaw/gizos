#ifndef H2_LOADER_MEMORY_STAGE_H
#define H2_LOADER_MEMORY_STAGE_H

#include "os/h2_pal_fs.h"
#include "os/h2_pal_mem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct h2_loader_memory_stage h2_loader_memory_stage_t;

/** Create a volatile filesystem for the three standard H2Loader Stage files.
 * The allocator must provide alloc and free and outlive the Stage.
 * byte_limit bounds the combined retained capacities. Growth may briefly
 * hold both the old and replacement buffers. The caller serializes
 * operations and closes every file before destroying the Stage. */
int h2_loader_memory_stage_create(const h2_pal_mem_api_t* allocator,
                                  size_t byte_limit,
                                  h2_loader_memory_stage_t** out_stage);
const h2_pal_fs_api_t* h2_loader_memory_stage_fs(
    h2_loader_memory_stage_t* stage);
void h2_loader_memory_stage_destroy(h2_loader_memory_stage_t* stage);

#ifdef __cplusplus
}
#endif

#endif
