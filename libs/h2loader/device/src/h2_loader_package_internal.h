#ifndef H2_LOADER_PACKAGE_INTERNAL_H
#define H2_LOADER_PACKAGE_INTERNAL_H

#include "h2_loader_package.h"

typedef enum h2_loader_data_policy {
  H2_LOADER_DATA_INSTALL = 0,
  H2_LOADER_DATA_IMAGE_ONLY,
} h2_loader_data_policy_t;

static inline int h2_loader_package_init_with_data_policy(
    h2_loader_package_t* package, const h2_loader_package_config_t* config,
    h2_loader_data_policy_t policy) {
  int rc = h2_loader_package_init(package, config);
  if (rc == H2_PAL_OK && policy == H2_LOADER_DATA_IMAGE_ONLY) {
    /* The public initializer always supplies data paths. Only an explicitly
     * image-only context has no effective data mount. */
    package->config.data_root = NULL;
    package->config.installed_checksum_path = NULL;
  }
  return rc;
}

static inline h2_loader_data_policy_t h2_loader_package_data_policy(
    const h2_loader_package_t* package) {
  return package->config.data_root == NULL ? H2_LOADER_DATA_IMAGE_ONLY
                                           : H2_LOADER_DATA_INSTALL;
}

#endif
