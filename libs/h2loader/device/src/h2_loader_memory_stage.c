#include "h2_loader_memory_stage.h"
#include "h2_loader_stage.h"

#include <stdbool.h>
#include <string.h>

#define INITIAL_CAPACITY 4096u

typedef struct stage_file {
  uint8_t* data;
  size_t capacity;
  size_t size;
  size_t position;
  h2_pal_fs_open_mode_t mode;
  bool present;
} stage_file_t;

struct h2_loader_memory_stage {
  h2_pal_fs_api_t fs;
  const h2_pal_mem_api_t* allocator;
  size_t limit;
  size_t reserved;
  stage_file_t files[3];
};

static stage_file_t* find_path(h2_loader_memory_stage_t* stage,
                               const char* path) {
  static const char* const paths[] = {H2_LOADER_STAGE_TMP_PATH,
                                      H2_LOADER_DEFAULT_PACKAGE_PATH,
                                      H2_LOADER_STAGE_PREV_PATH};
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
    if (strcmp(path, paths[i]) == 0) return &stage->files[i];
  }
  return NULL;
}

static stage_file_t* open_handle(h2_loader_memory_stage_t* stage,
                                 h2_pal_fs_file_t* handle) {
  for (size_t i = 0; i < sizeof(stage->files) / sizeof(stage->files[0]); ++i) {
    if ((void*)handle == &stage->files[i] && stage->files[i].mode != 0)
      return &stage->files[i];
  }
  return NULL;
}

static void release(h2_loader_memory_stage_t* stage, stage_file_t* file) {
  stage->reserved -= file->capacity;
  h2_pal_mem_free(stage->allocator, file->data);
  memset(file, 0, sizeof(*file));
}

static int stage_open(void* user, const char* path, h2_pal_fs_open_mode_t mode,
                      h2_pal_fs_file_t** out) {
  h2_loader_memory_stage_t* stage = user;
  *out = NULL;
  if (mode != H2_PAL_FS_OPEN_READ && mode != H2_PAL_FS_OPEN_WRITE_TRUNCATE)
    return H2_PAL_ERR_INVALID_ARG;
  stage_file_t* file = find_path(stage, path);
  if (file == NULL)
    return mode == H2_PAL_FS_OPEN_READ ? H2_PAL_ERR_NOT_FOUND
                                       : H2_PAL_ERR_UNSUPPORTED;
  if (file->mode != 0) return H2_PAL_ERR_BUSY;
  if (mode == H2_PAL_FS_OPEN_READ && !file->present)
    return H2_PAL_ERR_NOT_FOUND;
  if (mode == H2_PAL_FS_OPEN_WRITE_TRUNCATE) release(stage, file);
  file->present = true;
  file->position = 0u;
  file->mode = mode;
  *out = (h2_pal_fs_file_t*)file;
  return H2_PAL_OK;
}

static int stage_read(void* user, h2_pal_fs_file_t* handle, void* data,
                      size_t len, size_t* out) {
  stage_file_t* file = open_handle(user, handle);
  *out = 0u;
  if (file == NULL || file->mode != H2_PAL_FS_OPEN_READ)
    return H2_PAL_ERR_INVALID_STATE;
  size_t count = file->size - file->position;
  if (count > len) count = len;
  if (count != 0u) memcpy(data, file->data + file->position, count);
  file->position += count;
  *out = count;
  return H2_PAL_OK;
}

static int stage_seek(void* user, h2_pal_fs_file_t* handle, uint64_t offset) {
  stage_file_t* file = open_handle(user, handle);
  if (file == NULL || offset > file->size) return H2_PAL_ERR_INVALID_ARG;
  file->position = (size_t)offset;
  return H2_PAL_OK;
}

static int reserve(h2_loader_memory_stage_t* stage, stage_file_t* file,
                   size_t size) {
  if (size <= file->capacity) return H2_PAL_OK;
  size_t limit = stage->limit - (stage->reserved - file->capacity);
  if (size > limit) return H2_PAL_ERR_NO_SPACE;
  size_t capacity = file->capacity == 0u ? INITIAL_CAPACITY : file->capacity;
  if (capacity > limit) capacity = limit;
  while (capacity < size)
    capacity = capacity > limit / 2u ? limit : capacity * 2u;
  uint8_t* data = h2_pal_mem_alloc(stage->allocator, capacity);
  if (data == NULL) return H2_PAL_ERR_NO_MEMORY;
  /* Copy only initialized bytes. The BK SDK realloc uses the new size. */
  if (file->size != 0u) memcpy(data, file->data, file->size);
  h2_pal_mem_free(stage->allocator, file->data);
  stage->reserved += capacity - file->capacity;
  file->data = data;
  file->capacity = capacity;
  return H2_PAL_OK;
}

static int stage_write(void* user, h2_pal_fs_file_t* handle, const void* data,
                       size_t len, size_t* out) {
  h2_loader_memory_stage_t* stage = user;
  stage_file_t* file = open_handle(stage, handle);
  *out = 0u;
  if (file == NULL || file->mode != H2_PAL_FS_OPEN_WRITE_TRUNCATE)
    return H2_PAL_ERR_INVALID_STATE;
  if (len > stage->limit - file->position) return H2_PAL_ERR_NO_SPACE;
  int rc = reserve(stage, file, file->position + len);
  if (rc != H2_PAL_OK) return rc;
  if (len != 0u) memcpy(file->data + file->position, data, len);
  file->position += len;
  if (file->size < file->position) file->size = file->position;
  *out = len;
  return H2_PAL_OK;
}

static int stage_close(void* user, h2_pal_fs_file_t* handle) {
  stage_file_t* file = open_handle(user, handle);
  if (file == NULL) return H2_PAL_ERR_INVALID_STATE;
  file->mode = 0;
  return H2_PAL_OK;
}

static int stage_sync(void* user, h2_pal_fs_file_t* handle) {
  return open_handle(user, handle) != NULL ? H2_PAL_OK
                                           : H2_PAL_ERR_INVALID_STATE;
}

static int stage_stat(void* user, const char* path, h2_pal_fs_stat_t* out) {
  const stage_file_t* file = find_path(user, path);
  if (file == NULL || !file->present) return H2_PAL_ERR_NOT_FOUND;
  *out = (h2_pal_fs_stat_t){.size = file->size};
  return H2_PAL_OK;
}

static int stage_remove(void* user, const char* path) {
  h2_loader_memory_stage_t* stage = user;
  stage_file_t* file = find_path(stage, path);
  if (file == NULL || !file->present) return H2_PAL_ERR_NOT_FOUND;
  if (file->mode != 0) return H2_PAL_ERR_BUSY;
  release(stage, file);
  return H2_PAL_OK;
}

static int stage_rename(void* user, const char* from, const char* to) {
  stage_file_t* source = find_path(user, from);
  stage_file_t* target = find_path(user, to);
  if (source == NULL || !source->present) return H2_PAL_ERR_NOT_FOUND;
  if (target == NULL) return H2_PAL_ERR_UNSUPPORTED;
  if (source->mode != 0 || target->mode != 0) return H2_PAL_ERR_BUSY;
  if (source == target) return H2_PAL_OK;
  if (target->present) return H2_PAL_ERR_INVALID_STATE;
  *target = *source;
  memset(source, 0, sizeof(*source));
  return H2_PAL_OK;
}

static const h2_pal_fs_vtable_t stage_vtable = {
    .open = stage_open,
    .read = stage_read,
    .seek = stage_seek,
    .write = stage_write,
    .sync = stage_sync,
    .close = stage_close,
    .stat = stage_stat,
    .remove = stage_remove,
    .rename = stage_rename,
};

int h2_loader_memory_stage_create(const h2_pal_mem_api_t* allocator,
                                  size_t byte_limit,
                                  h2_loader_memory_stage_t** out_stage) {
  if (out_stage == NULL) return H2_PAL_ERR_INVALID_ARG;
  *out_stage = NULL;
  if (allocator == NULL || allocator->vtable == NULL ||
      allocator->vtable->alloc == NULL || allocator->vtable->free == NULL ||
      byte_limit == 0u)
    return H2_PAL_ERR_INVALID_ARG;
  h2_loader_memory_stage_t* stage = h2_pal_mem_alloc(allocator, sizeof(*stage));
  if (stage == NULL) return H2_PAL_ERR_NO_MEMORY;
  *stage =
      (h2_loader_memory_stage_t){.fs = {.user = stage, .vtable = &stage_vtable},
                                 .allocator = allocator,
                                 .limit = byte_limit};
  *out_stage = stage;
  return H2_PAL_OK;
}

const h2_pal_fs_api_t* h2_loader_memory_stage_fs(
    h2_loader_memory_stage_t* stage) {
  return stage == NULL ? NULL : &stage->fs;
}

void h2_loader_memory_stage_destroy(h2_loader_memory_stage_t* stage) {
  if (stage == NULL) return;
  for (size_t i = 0; i < sizeof(stage->files) / sizeof(stage->files[0]); ++i)
    release(stage, &stage->files[i]);
  h2_pal_mem_free(stage->allocator, stage);
}
