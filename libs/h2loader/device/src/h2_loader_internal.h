#ifndef H2_LOADER_INTERNAL_H
#define H2_LOADER_INTERNAL_H

#include "h2_loader_stage.h"

#include <stdbool.h>

int h2_loader_package_init_image_only(h2_loader_package_t* package,
                                      const h2_loader_package_config_t* config);

static inline bool h2_loader_package_is_image_only(
    const h2_loader_package_t* package) {
  /* A normally initialized package always has a data checksum path. */
  return package->config.fs != NULL &&
         package->config.installed_checksum_path == NULL;
}

/** Build Stage metadata from already verified bytes without persisting it. */
int h2_loader_stage_metadata_from_inspection(
    uint64_t package_size, const char* package_checksum,
    const h2_loader_package_inspection_t* inspection,
    h2_loader_metadata_t* out_stage);

#endif
