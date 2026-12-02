/* Exercise the actual startup entry, initialization lock, UART publication and
 * retry loop. Only native platform setup and the MFG worker service are faked.
 */
#include "h2_h202_mfg.h"
#include "h2_app_test_fs.h"
#include "h2_device_boot_policy.h"
#include "h2_h2loader_host_package.h"
#include "h2_loader_command.h"
#include "h2_loader_metadata.h"
#include "h2_loader_sha256.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_runtime_init(const h2_runtime_config_t*, h2_runtime_t**);
static int test_identity(h2_device_boot_policy_t*, h2_loader_image_role_t,
                         const char*, const char*, const char*,
                         h2_loader_image_identity_t*);
static int test_firmware(const h2_pal_firmware_info_api_t*,
                         h2_pal_firmware_info_t*);
static int test_loader_init(h2_loader_t*, const h2_loader_config_t*);
static h2_pal_result_t test_service_start(const h2_h202_mfg_service_config_t*,
                                          h2_h202_mfg_service_t**);
static int test_boot_init(h2_device_boot_policy_t*,
                          const h2_device_boot_policy_config_t*);
static h2_pal_result_t test_uid(const h2_pal_device_identity_api_t*,
                                char out[H2_LOADER_DEVICE_UID_MAX]);
#define h2_runtime_init test_runtime_init
#define h2_device_boot_policy_current_identity test_identity
#define h2_device_boot_policy_init test_boot_init
#define h2_loader_pal_device_uid test_uid
#define h2_pal_firmware_info_get_current test_firmware
#define h2_loader_init_image_only test_loader_init
#define h2_h202_mfg_service_start test_service_start
static h2_pal_result_t test_sd_feedback(h2_h202_mfg_startup_audio_t*,
                                        h2_runtime_t*,
                                        const h2_h202_mfg_profile_t*,
                                        h2_h202_mfg_color_t,
                                        h2_h202_mfg_prompt_t);
#define h2_h202_mfg_startup_feedback test_sd_feedback
static h2_pal_result_t test_tf_remove_prompt(h2_h202_mfg_startup_audio_t*,
                                             h2_runtime_t*,
                                             const h2_h202_mfg_profile_t*,
                                             const h2_h202_mfg_adpcm_t*);
#define h2_h202_mfg_startup_audio_play test_tf_remove_prompt
static h2_pal_result_t test_read_sd_pass(const h2_pal_pref_api_t*,
                                         const h2_pal_mem_api_t*, bool*);
static h2_pal_result_t test_record_sd_pass(const h2_pal_pref_api_t*,
                                           const h2_pal_mem_api_t*);
#define h2_h202_mfg_read_sd_pass test_read_sd_pass
#define h2_h202_mfg_record_sd_pass test_record_sd_pass
#define main native_launcher_main
#include "../ap_main.c"
#undef main
#undef h2_loader_init_image_only
#undef h2_h202_mfg_read_sd_pass
#undef h2_h202_mfg_record_sd_pass
#undef h2_h202_mfg_startup_audio_play

const h2_h202_mfg_profile_t h2_h202_mfg_profile = {0};
const h2_h202_mfg_adpcm_t h2_h202_mfg_tf_remove_prompt = {0};
static jmp_buf stopped;
static struct {
  unsigned locked, locks, unlocks, uart, service, retries, validations;
  unsigned mounts, publish_stats, identities, storage_calls;
  unsigned sd_insert, tf_remove, sd_passed, sd_failed, polls, insertions;
  unsigned sd_reads, sd_writes, sd_pref_retries, reboots, app_installs;
  uint32_t now_ms;
  bool sd_present, sd_verified, sd_changed, sd_removed, stage_upgrade;
  bool sd_already_passed, sd_write_pending, fail_sd_read, fail_sd_commit;
  bool fail_tf_remove_prompt, timeout_first_sd_edge;
  bool active, fail_reset, fail_validation, fail_dl, fail_publish;
  bool initial_failure, app_allowed, sd_pref_access, writing_sd;
} f;
static bool fail_storage_once, start_without_card;
static h2_app_test_fs_t flash;
static h2_pal_fs_api_t fs;
static h2_pal_fs_vtable_t fs_vtable;
static uint32_t next_partition;
static const uint8_t app_image[] = "H202 test App image";
static uint8_t partition_2[sizeof(app_image)];
static size_t image_written, payload_size, payload_read;
static uint8_t payload[16384];

typedef struct entry {
  char key[40];
  unsigned char data[1024];
  size_t len;
  uint32_t value;
  bool used, scalar;
} entry_t;
static entry_t store[16], pending_mfg;
static h2_pal_pref_namespace_t ns;

static entry_t* find(const char* key, bool create) {
  for (size_t i = 0; i < 16u; ++i)
    if (store[i].used && strcmp(store[i].key, key) == 0) return &store[i];
  if (!create) return NULL;
  for (size_t i = 0; i < 16u; ++i) {
    if (store[i].used) continue;
    store[i].used = true;
    snprintf(store[i].key, sizeof(store[i].key), "%s", key);
    return &store[i];
  }
  abort();
}

static int close_ns(h2_pal_pref_namespace_t* n) {
  (void)n;
  f.sd_write_pending = false;
  return H2_PAL_OK;
}
static int commit_pref(h2_pal_pref_namespace_t* n) {
  (void)n;
  if (f.sd_write_pending) {
    if (f.fail_sd_commit) return H2_PAL_ERR_IO;
    entry_t* e = find("mfg", true);
    memcpy(e->data, pending_mfg.data, pending_mfg.len);
    e->len = pending_mfg.len;
    e->scalar = false;
    f.sd_write_pending = false;
  }
  return H2_PAL_OK;
}
static int get_blob(h2_pal_pref_namespace_t* n, const h2_pal_mem_api_t* mem,
                    const char* key, void** out, size_t* len) {
  (void)n;
  if (f.sd_pref_access && f.fail_sd_read && strcmp(key, "mfg") == 0)
    return H2_PAL_ERR_IO;
  entry_t* e = find(key, false);
  if (e == NULL || e->scalar) return H2_PAL_ERR_NOT_FOUND;
  *out = h2_pal_mem_alloc(mem, e->len);
  assert(*out != NULL);
  memcpy(*out, e->data, e->len);
  *len = e->len;
  return H2_PAL_OK;
}
static int set_blob(h2_pal_pref_namespace_t* n, const char* key,
                    const void* data, size_t len) {
  (void)n;
  const bool mfg_record = strcmp(key, "mfg") == 0;
  if (f.active && f.fail_reset && mfg_record) return H2_PAL_ERR_IO;
  entry_t* e = find(key, true);
  if (f.writing_sd && mfg_record) {
    assert(!f.sd_write_pending);
    f.sd_write_pending = true;
    e = &pending_mfg;
  }
  assert(len <= sizeof(e->data));
  memcpy(e->data, data, len);
  e->len = len;
  e->scalar = false;
  return H2_PAL_OK;
}
static int get_u32(h2_pal_pref_namespace_t* n, const char* key, uint32_t* out) {
  (void)n;
  if (f.active && strcmp(key, "mfg_acceptance_revision") == 0) {
    assert(f.locked == 1u);
    if (!f.sd_pref_access && f.service == 0u) ++f.validations;
    if (f.fail_validation) return H2_PAL_ERR_IO;
  }
  entry_t* e = find(key, false);
  if (e == NULL || !e->scalar) return H2_PAL_ERR_NOT_FOUND;
  *out = e->value;
  return H2_PAL_OK;
}
static int set_u32(h2_pal_pref_namespace_t* n, const char* key,
                   uint32_t value) {
  (void)n;
  entry_t* e = find(key, true);
  e->scalar = true;
  e->value = value;
  return H2_PAL_OK;
}
static int set_i32(h2_pal_pref_namespace_t* n, const char* key, int32_t value) {
  return set_u32(n, key, (uint32_t)value);
}
static int erase_key(h2_pal_pref_namespace_t* n, const char* key) {
  (void)n;
  entry_t* e = find(key, false);
  if (e == NULL) return H2_PAL_ERR_NOT_FOUND;
  memset(e, 0, sizeof(*e));
  return H2_PAL_OK;
}
static int open_pref(void* user, const char* name, h2_pal_pref_open_mode_t mode,
                     h2_pal_pref_namespace_t** out) {
  (void)user;
  (void)mode;
  assert(strcmp(name, "h2loader") == 0);
  if (f.active) assert(f.locked == 1u);
  *out = &ns;
  return H2_PAL_OK;
}
static const h2_pal_pref_vtable_t pref_vtable = {.open = open_pref};
static const h2_pal_pref_api_t pref = {.vtable = &pref_vtable};
static void* allocate(void* user, size_t len) {
  (void)user;
  return malloc(len);
}
static void release(void* user, void* p) {
  (void)user;
  free(p);
}
static const h2_pal_mem_vtable_t mem_vtable = {.alloc = allocate,
                                               .free = release};
static h2_pal_mem_api_t mem = {.vtable = &mem_vtable};

static int mutex_storage;
static int create_mutex(void* user, const h2_pal_mutex_config_t* config,
                        h2_pal_mutex_t** out) {
  (void)user;
  assert(config->flags == H2_PAL_MUTEX_FLAG_RECURSIVE);
  *out = (h2_pal_mutex_t*)&mutex_storage;
  return H2_PAL_OK;
}
static int lock_mutex(void* user, h2_pal_mutex_t* mutex) {
  (void)user;
  assert(mutex == (h2_pal_mutex_t*)&mutex_storage);
  ++f.locked;
  ++f.locks;
  return H2_PAL_OK;
}
static int unlock_mutex(void* user, h2_pal_mutex_t* mutex) {
  (void)user;
  assert(mutex == (h2_pal_mutex_t*)&mutex_storage && f.locked != 0u);
  --f.locked;
  ++f.unlocks;
  return H2_PAL_OK;
}
static const h2_pal_sync_vtable_t sync_vtable = {.create_mutex = create_mutex,
                                                 .lock_mutex = lock_mutex,
                                                 .unlock_mutex = unlock_mutex};
static const h2_pal_sync_api_t sync = {.vtable = &sync_vtable};

static int prepare_flash(void* user, const char* path) {
  (void)user;
  assert(f.locked == 1u && f.validations >= 2u && f.uart == 1u);
  assert(strcmp(path, "/dl") == 0);
  ++f.mounts;
  return f.fail_dl ? H2_PAL_ERR_IO : H2_PAL_OK;
}
static int stat_fs(void* user, const char* path, h2_pal_fs_stat_t* out) {
  assert(f.locked == 1u && f.validations >= 2u);
  assert(strncmp(path, "/dl/", 4u) == 0);
  ++f.publish_stats;
  return f.fail_publish ? H2_PAL_ERR_IO
                        : flash.api.vtable->stat(user, path, out);
}
static int open_flash(void* user, const char* path, h2_pal_fs_open_mode_t mode,
                      h2_pal_fs_file_t** file) {
  assert(strncmp(path, "/dl/", 4u) == 0);
  return flash.api.vtable->open(user, path, mode, file);
}
static int running_partition(void* user, h2_pal_power_boot_partition_t* out) {
  (void)user;
  *out = (h2_pal_power_boot_partition_t){.id = 1u};
  return H2_PAL_OK;
}
static int get_next(void* user, h2_pal_power_boot_partition_t* out) {
  (void)user;
  *out = (h2_pal_power_boot_partition_t){.id = next_partition};
  return H2_PAL_OK;
}
static int select_next(void* user, uint32_t id) {
  (void)user;
  next_partition = id;
  return H2_PAL_OK;
}
static int reboot(void* user, uint32_t reason) {
  (void)user;
  (void)reason;
  ++f.reboots;
  return H2_PAL_OK;
}
static int confirm(void* user, const h2_pal_power_native_evidence_t* evidence,
                   h2_pal_power_image_confirmation_t* out) {
  (void)user;
  assert(evidence == NULL);
  *out = (h2_pal_power_image_confirmation_t){0};
  return H2_PAL_OK;
}
static const h2_pal_power_vtable_t power_vtable = {
    .get_running_boot_partition = running_partition,
    .get_next_boot_partition = get_next,
    .set_next_boot_partition = select_next,
    .reboot = reboot,
    .confirm_running_image = confirm};
static const h2_pal_power_api_t power = {.vtable = &power_vtable};
static h2_runtime_t runtime;

static int image_capacity(void* user, uint32_t id, uint64_t* out) {
  (void)user;
  assert(id == 2u);
  *out = 4096u;
  return H2_PAL_OK;
}
static int image_read(void* user, uint32_t id, uint64_t offset, void* out,
                      size_t len) {
  (void)user;
  assert(id == 2u && offset <= sizeof(partition_2) &&
         len <= sizeof(partition_2) - offset);
  memcpy(out, partition_2 + offset, len);
  return H2_PAL_OK;
}
static int image_begin(void* user, uint32_t id,
                       const h2_loader_image_identity_t* identity) {
  (void)user;
  assert(id == 2u && identity->image_size == sizeof(app_image));
  image_written = 0u;
  return H2_PAL_OK;
}
static int image_write(void* user, const void* data, size_t len) {
  (void)user;
  assert(len <= sizeof(partition_2) - image_written);
  memcpy(partition_2 + image_written, data, len);
  image_written += len;
  return H2_PAL_OK;
}
static int image_finish(void* user,
                        const h2_loader_image_identity_t* identity) {
  (void)user;
  assert(image_written == identity->image_size);
  ++f.app_installs;
  return H2_PAL_OK;
}
static void image_abort(void* user) {
  (void)user;
  abort();
}
static const h2_loader_image_reader_vtable_t image_reader = {
    .get_capacity = image_capacity, .read = image_read};
static const h2_loader_image_writer_vtable_t image_writer = {
    .get_capacity = image_capacity,
    .begin = image_begin,
    .write = image_write,
    .finish = image_finish,
    .abort = image_abort};

static h2_pal_result_t test_read_sd_pass(const h2_pal_pref_api_t* pref_arg,
                                         const h2_pal_mem_api_t* mem_arg,
                                         bool* passed) {
  assert(f.uart == 1u && f.locked == 1u && f.storage_calls == 0u);
  ++f.sd_reads;
  f.sd_pref_access = true;
  const h2_pal_result_t rc =
      h2_h202_mfg_read_sd_pass(pref_arg, mem_arg, passed);
  f.sd_pref_access = false;
  return rc;
}

static h2_pal_result_t test_record_sd_pass(const h2_pal_pref_api_t* pref_arg,
                                           const h2_pal_mem_api_t* mem_arg) {
  assert(f.uart == 1u && f.locked == 1u && f.sd_passed == 0u);
  assert(f.sd_verified && f.sd_changed);
  assert(f.storage_calls > (unsigned)fail_storage_once);
  ++f.sd_writes;
  f.sd_pref_access = f.writing_sd = true;
  const h2_pal_result_t rc = h2_h202_mfg_record_sd_pass(pref_arg, mem_arg);
  f.writing_sd = f.sd_pref_access = false;
  return rc;
}

static void assert_stored_sd_pass(bool expected) {
  assert(h2_pal_mutex_lock(&sync, s_operation) == H2_PAL_OK);
  h2_loader_mfg_summary_t summary;
  int present = 0;
  assert(h2_loader_mfg_read(&pref, &mem, &summary, &present) == H2_PAL_OK);
  assert(present && summary.total == H2_H202_MFG_ITEM_COUNT);
  assert((summary.step_status[H2_H202_MFG_SD] == H2_H202_MFG_PASSED) ==
         expected);
  assert(h2_pal_mutex_unlock(&sync, s_operation) == H2_PAL_OK);
}

h2_pal_mem_api_t* h2_bk_platform_psram_allocator(void) { return &mem; }
const h2_pal_power_api_t* h2_bk_platform_power_api(void) { return &power; }
const h2_pal_task_api_t* h2_bk_platform_task_api(void) { return NULL; }
int h2_bk_target_task_policy_install(void) { return H2_PAL_OK; }
void bk_init(void) {}
int h2_bk7258_board_wait_for_wakeup(uint32_t hold_ms) {
  (void)hold_ms;
  return H2_PAL_OK;
}
int h2_h202_board_runtime_config_with_stage(h2_runtime_config_t* config,
                                            const char* mount_path) {
  assert(strcmp(mount_path, "/dl") == 0);
  memset(config, 0, sizeof(*config));
  config->fs = &fs;
  return H2_PAL_OK;
}
bool h2_bk7258_board_sd_present(void) { return f.sd_present; }
int h2_bk7258_board_sd_check(void) {
  assert(f.uart == 1u && f.locked == 1u && f.sd_present);
  ++f.storage_calls;
  if (fail_storage_once && f.storage_calls == 1u) return H2_PAL_ERR_IO;
  f.sd_verified = true;
  return H2_PAL_OK;
}
static h2_pal_result_t test_tf_remove_prompt(
    h2_h202_mfg_startup_audio_t* state, h2_runtime_t* runtime_arg,
    const h2_h202_mfg_profile_t* profile, const h2_h202_mfg_adpcm_t* clip) {
  assert(state == &s_startup_audio && runtime_arg == &runtime &&
         profile == &h2_h202_mfg_profile &&
         clip == &h2_h202_mfg_tf_remove_prompt);
  assert(f.uart == 1u && f.locked == 0u && f.sd_verified && f.sd_present);
  assert(!f.sd_changed && f.tf_remove == 0u && f.sd_writes == 0u &&
         f.sd_passed == 0u);
  ++f.tf_remove;
  return f.fail_tf_remove_prompt ? H2_PAL_ERR_IO : H2_PAL_OK;
}
static h2_pal_result_t test_sd_feedback(h2_h202_mfg_startup_audio_t* state,
                                        h2_runtime_t* runtime_arg,
                                        const h2_h202_mfg_profile_t* profile,
                                        h2_h202_mfg_color_t color,
                                        h2_h202_mfg_prompt_t prompt) {
  assert(state == &s_startup_audio && runtime_arg == &runtime &&
         profile == &h2_h202_mfg_profile);
  if (prompt == H2_H202_MFG_PROMPT_BOOT) {
    assert(color == H2_H202_MFG_COLOR_WHITE && f.uart == 0u);
    return H2_PAL_OK;
  }
  assert(f.uart == 1u && f.locked == 0u && f.service == 0u);
  if (prompt == H2_H202_MFG_PROMPT_SD_INSERT) {
    assert(color == H2_H202_MFG_COLOR_YELLOW && !f.sd_present);
    ++f.sd_insert;
  } else if (prompt == H2_H202_MFG_PROMPT_SD_FAILED) {
    assert(color == H2_H202_MFG_COLOR_RED && (!f.sd_verified || !f.sd_changed));
    assert_stored_sd_pass(false);
    ++f.sd_failed;
  } else {
    assert(prompt == H2_H202_MFG_PROMPT_SD_PASSED &&
           color == H2_H202_MFG_COLOR_GREEN && f.sd_verified && f.sd_changed);
    assert(f.sd_present == (f.tf_remove == 0u));
    assert_stored_sd_pass(true);
    ++f.sd_passed;
  }
  return H2_PAL_OK;
}
static h2_pal_result_t test_uid(const h2_pal_device_identity_api_t* api,
                                char out[H2_LOADER_DEVICE_UID_MAX]) {
  assert(api == runtime.device_identity);
  memcpy(out, "123456abcdef", 13u);
  return H2_PAL_OK;
}
static int test_boot_init(h2_device_boot_policy_t* state,
                          const h2_device_boot_policy_config_t* config) {
  assert(f.locked == 1u && f.uart == 0u && state == &s_boot);
  state->config = *config;
  state->power = *config->power;
  state->pal.image_reader.vtable = &image_reader;
  state->pal.image_writer.vtable = &image_writer;
  return H2_PAL_OK;
}
static int test_runtime_init(const h2_runtime_config_t* config,
                             h2_runtime_t** out) {
  assert(config->fs == &fs);
  *out = &runtime;
  return H2_PAL_OK;
}
static int test_firmware(const h2_pal_firmware_info_api_t* api,
                         h2_pal_firmware_info_t* out) {
  (void)api;
  snprintf(out->version, sizeof(out->version), "test-loader");
  return H2_PAL_OK;
}
static int test_identity(h2_device_boot_policy_t* boot,
                         h2_loader_image_role_t role, const char* board,
                         const char* target, const char* version,
                         h2_loader_image_identity_t* out) {
  assert(f.locked == 1u);
  ++f.identities;
  assert(boot == &s_boot);
  *out = (h2_loader_image_identity_t){.format = 1u, .role = role};
  snprintf(out->board, sizeof(out->board), "%s", board);
  snprintf(out->target, sizeof(out->target), "%s", target);
  snprintf(out->version, sizeof(out->version), "%s", version);
  memset(out->image_sha256, 'a', 64u);
  out->image_sha256[64] = '\0';
  out->image_size = 4096u;
  return H2_PAL_OK;
}
static int test_loader_init(h2_loader_t* loader,
                            const h2_loader_config_t* config) {
  assert(config->package.clear_data == NULL);
  int rc = h2_loader_init_image_only(loader, config);
  assert(rc == H2_PAL_OK);
  assert(loader->status.partition_2.valid);
  assert(loader->package.config.data_root == NULL);
  return rc;
}

static void assert_recovery_available(bool app_allowed) {
  uint32_t available =
      h2_loader_get_command_availability(&s_loader, &s_loader.status);
  assert(((available & H2_LOADER_COMMAND_AVAILABLE_REBOOT_APP) != 0u) ==
         app_allowed);
  assert((available & H2_LOADER_COMMAND_AVAILABLE_REBOOT_LOADER) != 0u);
  assert((available & H2_LOADER_COMMAND_AVAILABLE_REBOOT_UPGRADE) != 0u);
  assert((available & H2_LOADER_COMMAND_AVAILABLE_STAGE_PAYLOAD) != 0u);
}
static int command_write(void* user, const void* data, size_t len,
                         size_t* written, uint32_t timeout_ms) {
  (void)user;
  (void)data;
  (void)timeout_ms;
  *written = len;
  return H2_PAL_OK;
}
static int command_read(void* user, void* data, size_t len, size_t* read,
                        uint32_t timeout_ms) {
  (void)user;
  (void)timeout_ms;
  const size_t remaining = payload_size - payload_read;
  *read = len < remaining ? len : remaining;
  if (*read == 0u) return H2_PAL_ERR_TIMEOUT;
  memcpy(data, payload + payload_read, *read);
  payload_read += *read;
  return H2_PAL_OK;
}
static int command_flush(void* user) {
  (void)user;
  return H2_PAL_OK;
}
static const h2_command_io_vtable_t command_io = {
    .read = command_read, .write = command_write, .flush = command_flush};
static void assert_reboot_app_rejected(void) {
  const char* const argv[] = {"h2loader", "reboot", "app"};
  assert(h2_loader_command_execute(&s_command, 3u, argv) ==
         H2_PAL_ERR_INVALID_STATE);
}

static int read_fixture(void* user, uint64_t offset, uint8_t* dst, size_t len,
                        size_t* read) {
  (void)user;
  assert(offset <= sizeof(app_image));
  const size_t remaining = sizeof(app_image) - (size_t)offset;
  *read = len < remaining ? len : remaining;
  memcpy(dst, app_image + offset, *read);
  return H2_PAL_OK;
}

static int write_package(void* user, const uint8_t* data, size_t len) {
  (void)user;
  assert(len <= sizeof(payload) - payload_size);
  memcpy(payload + payload_size, data, len);
  payload_size += len;
  return H2_PAL_OK;
}

static void stage_and_reboot(void) {
  const h2_h2loader_host_package_writer_config_t config = {
      .allocator = &mem,
      .role = "app",
      .board = H2_H202_BOARD_NAME,
      .target = "bk7258",
      .version = "2.0.0",
      .app = {.name = "app/bk/app_ab_crc.rbl",
              .size = sizeof(app_image),
              .read = read_fixture},
      .write = write_package};
  h2_h2loader_host_package_writer_result_t result;
  assert(h2_h2loader_host_package_write(&config, &result) == H2_PAL_OK);
  char length[20], hex[65];
  uint8_t digest[32];
  h2_loader_sha256_t hash;
  h2_loader_sha256_init(&hash);
  h2_loader_sha256_update(&hash, payload, payload_size);
  h2_loader_sha256_finish(&hash, digest);
  h2_loader_sha256_hex(digest, hex);
  snprintf(length, sizeof(length), "%zu", payload_size);
  const char* const stage[] = {"h2loader", "stage", length, hex};
  const char* const upgrade[] = {"h2loader", "reboot", "upgrade"};
  assert(h2_loader_command_execute(&s_command, 4u, stage) == H2_PAL_OK);
  assert(payload_read == payload_size && s_loader.status.stage.valid);
  assert(h2_loader_command_execute(&s_command, 3u, upgrade) == H2_PAL_OK);
  assert(f.reboots == 1u && next_partition == 1u && f.app_installs == 0u);
}

int h2_h202_loader_uart_start(h2_runtime_t* r, h2_loader_command_t* command,
                              const h2_loader_command_config_t* config) {
  assert(r == &runtime && config->loader == &s_loader);
  assert(config->operation_sync == &sync &&
         config->operation_mutex == s_operation);
  assert(f.locked == 1u && f.unlocks == 0u && f.validations == 1u);
  assert(f.mounts == 0u && f.publish_stats == 0u);
  h2_loader_command_config_t commands = *config;
  commands.io.vtable = &command_io;
  assert(h2_loader_command_init(command, &commands) == H2_PAL_OK);
  assert_recovery_available(false);
  assert((s_loader.force_command_mode != 0) == f.initial_failure);
  ++f.uart;
  return H2_PAL_OK;
}
uint32_t rtos_get_time(void) { return f.now_ms; }

void rtos_delay_milliseconds(uint32_t delay_ms) {
  assert(f.locked == 0u);
  f.now_ms += delay_ms;
  if (delay_ms == H2_H202_MFG_SD_POLL_MS) {
    assert(f.mounts == 0u && f.publish_stats == 0u && f.service == 0u);
    assert_recovery_available(false);
    ++f.polls;
    assert(f.polls <= H2_H202_MFG_SD_EDGE_TIMEOUT_MS / delay_ms + 10u);
    if (f.timeout_first_sd_edge && f.sd_failed == 0u) return;
    if (f.sd_present && !f.sd_removed &&
        (f.tf_remove != 0u || (f.storage_calls != 0u && !f.sd_verified))) {
      f.sd_present = false;
      f.sd_removed = true;
      f.sd_changed = true;
    } else if (!f.sd_present && f.sd_insert > f.insertions) {
      ++f.insertions;
      f.sd_present = true;
      f.sd_changed = true;
    }
    return;
  }
  if (delay_ms == H2_H202_MFG_RETRY_DELAY_MS) {
    if (f.fail_sd_read || f.fail_sd_commit || f.fail_reset ||
        f.fail_validation) {
      assert(f.uart == 1u && f.service == 0u && f.sd_passed == 0u);
      assert(f.mounts == 0u && f.sd_pref_retries == 0u);
      assert_recovery_available(false);
      if (!f.fail_sd_commit) assert(f.storage_calls == 0u && f.polls == 0u);
      if (f.fail_sd_commit) {
        assert(f.storage_calls == 1u && !f.sd_write_pending);
        assert_stored_sd_pass(false);
      }
      f.fail_sd_read = f.fail_sd_commit = f.fail_reset = f.fail_validation =
          false;
      ++f.sd_pref_retries;
      return;
    }
    assert(f.service == 0u && f.retries == 0u && f.validations == 2u);
    assert_recovery_available(f.app_allowed);
    if (!f.app_allowed) assert_reboot_app_rejected();
    assert(!s_loader.force_command_mode);
    if (f.fail_dl) assert(f.publish_stats == 0u);
    if (f.fail_publish) assert(f.publish_stats != 0u);
    ++f.retries;
    f.fail_reset = f.fail_validation = f.fail_dl = f.fail_publish = false;
    return;
  }
  assert(delay_ms == 1000u && f.service == 1u);
  longjmp(stopped, 1);
}
static h2_pal_result_t test_service_start(
    const h2_h202_mfg_service_config_t* config, h2_h202_mfg_service_t** out) {
  (void)out;
  assert(f.locked == 0u && f.uart == 1u && !s_loader.force_command_mode);
  assert(f.sd_passed == (unsigned)!f.sd_already_passed);
  assert_recovery_available(f.app_allowed);
  assert(config->progress_changed != NULL && config->progress_user == NULL);
  assert(h2_pal_mutex_lock(config->operation_sync, config->operation_mutex) ==
         H2_PAL_OK);
  ++f.service;
  h2_h202_mfg_restore_t restore;
  h2_h202_mfg_progress_load(&pref, &mem, &restore);
  assert(restore.error == H2_PAL_OK && restore.present);
  assert(restore.results[H2_H202_MFG_SD] == H2_H202_MFG_PASSED);
  h2_loader_mfg_summary_t summary;
  int present = 0;
  assert(h2_loader_mfg_read(&pref, &mem, &summary, &present) == H2_PAL_OK);
  assert(present && summary.total == H2_H202_MFG_ITEM_COUNT);
  for (unsigned i = 0; i < H2_H202_MFG_ITEM_COUNT; ++i)
    assert(summary.step_status[i] ==
           (i == H2_H202_MFG_SD ? H2_H202_MFG_PASSED : H2_H202_MFG_UNTESTED));
  assert(config->progress_changed(config->progress_user, &summary) ==
         H2_PAL_OK);
  assert_recovery_available(false);
  memset(summary.step_status, H2_H202_MFG_PASSED, H2_H202_MFG_ITEM_COUNT);
  assert(config->progress_changed(config->progress_user, &summary) ==
         H2_PAL_OK);
  assert_recovery_available(true);
  assert(h2_pal_mutex_unlock(config->operation_sync, config->operation_mutex) ==
         H2_PAL_OK);
  if (f.stage_upgrade) stage_and_reboot();
  return H2_PAL_OK;
}

static void prepare_case(bool current_revision, bool prior_progress) {
  memset(&f, 0, sizeof(f));
  memset(store, 0, sizeof(store));
  memset(partition_2, 0, sizeof(partition_2));
  next_partition = 1u;
  payload_size = payload_read = 0u;
  assert(h2_app_test_fs_deinit(&flash) == H2_PAL_OK);
  assert(h2_app_test_fs_init(&flash, &mem) == H2_PAL_OK);
  fs_vtable = *flash.api.vtable;
  fs_vtable.prepare = prepare_flash;
  fs_vtable.stat = stat_fs;
  fs_vtable.open = open_flash;
  fs = (h2_pal_fs_api_t){.user = flash.api.user, .vtable = &fs_vtable};
  ns = (h2_pal_pref_namespace_t){.close = close_ns,
                                 .commit = commit_pref,
                                 .get_blob = get_blob,
                                 .set_blob = set_blob,
                                 .get_u32 = get_u32,
                                 .set_u32 = set_u32,
                                 .set_i32 = set_i32,
                                 .remove = erase_key};
  static const h2_pal_http_api_t http = {0};
  static const h2_pal_wifi_sta_api_t wifi = {0};
  runtime = (h2_runtime_t){.mem = &mem,
                           .sync = &sync,
                           .pref = &pref,
                           .fs = &fs,
                           .http = &http,
                           .wifi_sta = &wifi};
  assert(h2_loader_mfg_ensure_acceptance_revision(
             &pref, H2_H202_MFG_ITEM_COUNT,
             current_revision ? H2_H202_MFG_REVISION
                              : H2_H202_MFG_REVISION - 1u) == H2_PAL_OK);
  h2_loader_mfg_summary_t summary = {.total = H2_H202_MFG_ITEM_COUNT};
  /* Old any-step acceptance can be loaded by Core before the revision gate. */
  if (prior_progress) {
    memset(summary.step_status, H2_H202_MFG_PASSED, H2_H202_MFG_ITEM_COUNT);
    if (current_revision)
      summary.step_status[H2_H202_MFG_SD] = H2_H202_MFG_UNTESTED;
  }
  assert(h2_loader_mfg_write(&pref, &summary) == H2_PAL_OK);
  h2_loader_metadata_t app = {.valid = 1,
                              .role = H2_LOADER_IMAGE_ROLE_APP,
                              .image_size = 4096u,
                              .version = "1.0.0",
                              .board = H2_H202_BOARD_NAME,
                              .target = "bk7258"};
  memset(app.image_checksum, 'b', 64u);
  assert(h2_loader_metadata_write(&pref, H2_LOADER_METADATA_SLOT_PARTITION_2,
                                  &app) == H2_PAL_OK);
  if (!current_revision)
    assert(set_u32(&ns, "boot_intent", H2_LOADER_BOOT_INTENT_AUTO) ==
           H2_PAL_OK);
}

static void boot(void) {
  s_runtime = NULL;
  s_boot = (h2_device_boot_policy_t){0};
  s_command = (h2_loader_command_t){0};
  s_operation = NULL;
  s_service = NULL;
  s_startup_audio = (h2_h202_mfg_startup_audio_t){0};
  f.active = true;
  if (setjmp(stopped) == 0) mfg_entry(NULL);
  assert(f.identities == 1u);
  assert(f.uart == 1u && f.service == 1u && f.locked == 0u);
  assert(f.locks == f.unlocks);
  assert(f.validations == 2u + f.retries);
  h2_loader_deinit(&s_loader);
}

static void run_case(bool dl, bool publish, bool reset, bool validation,
                     bool current_revision) {
  prepare_case(current_revision, true);
  f.fail_dl = dl;
  f.fail_publish = publish;
  f.fail_reset = reset;
  f.fail_validation = validation;
  f.initial_failure = reset || validation;
  f.app_allowed = current_revision;
  f.sd_present = !start_without_card;
  boot();
  assert(f.retries == (unsigned)(dl || publish));
  assert(f.sd_pref_retries == (unsigned)(reset || validation));
  assert(f.storage_calls == 1u + (unsigned)fail_storage_once);
  assert(f.sd_insert ==
         (unsigned)start_without_card + (unsigned)fail_storage_once);
  assert(f.tf_remove == (unsigned)(!start_without_card && !fail_storage_once));
  assert(f.sd_passed == 1u && f.sd_failed == (unsigned)fail_storage_once);
  assert(f.sd_reads == 1u + f.sd_pref_retries && f.sd_writes == 1u);
}

static void test_sd_check_persistence(void) {
  prepare_case(true, false);
  f.sd_present = true;
  f.fail_sd_commit = true;
  f.fail_tf_remove_prompt = true;
  boot();
  assert(f.storage_calls == 1u && f.tf_remove == 1u && f.sd_passed == 1u);
  assert(f.sd_pref_retries == 1u && f.sd_writes == 2u);

  /* Reset volatile state and keep the same committed preference store. */
  memset(&f, 0, sizeof(f));
  f.sd_already_passed = true;
  f.fail_sd_read = true;
  f.stage_upgrade = true;
  boot();
  assert(f.sd_reads == 2u && f.sd_pref_retries == 1u);
  assert(f.storage_calls == 0u && f.polls == 0u && f.sd_writes == 0u);
  assert(f.sd_insert == 0u && f.sd_failed == 0u && f.sd_passed == 0u);
  assert(f.tf_remove == 0u);
  assert(!f.sd_present && f.retries == 0u && f.mounts >= 2u);
  assert(f.publish_stats != 0u && f.reboots == 1u);

  /* Power-cycle with the Stage and preference store retained and no host
   * payload or TF card. The real Core must now write and verify P2. */
  memset(&f, 0, sizeof(f));
  f.sd_already_passed = true;
  boot();
  assert(f.sd_reads == 1u && f.sd_writes == 0u);
  assert(f.storage_calls == 0u && f.polls == 0u && f.sd_passed == 0u);
  assert(f.tf_remove == 0u);
  assert(!f.sd_present && f.retries == 0u && f.mounts >= 2u);
  assert(f.publish_stats != 0u && f.app_installs == 1u);
  assert(memcmp(partition_2, app_image, sizeof(app_image)) == 0);
}

static void test_sd_edge_timeout(bool card_present) {
  prepare_case(true, false);
  f.sd_present = card_present;
  f.timeout_first_sd_edge = true;
  boot();
  assert(f.polls >= H2_H202_MFG_SD_EDGE_TIMEOUT_MS / H2_H202_MFG_SD_POLL_MS);
  assert(f.sd_failed == 1u && f.storage_calls == 1u);
  assert(f.sd_insert == (unsigned)!card_present);
  assert(f.tf_remove == (unsigned)card_present);
  assert(f.sd_writes == 1u && f.sd_passed == 1u);
}

int main(void) {
  run_case(true, false, false, false, false);
  run_case(false, true, false, false, false);
  run_case(true, false, true, false, false);
  run_case(false, true, true, false, false);
  run_case(false, false, true, false, false);
  run_case(false, false, false, true, false);
  run_case(false, false, false, false, true);
  start_without_card = true;
  run_case(false, false, false, false, true);
  start_without_card = false;
  fail_storage_once = true;
  run_case(false, false, false, false, false);
  start_without_card = true;
  run_case(false, false, false, false, false);
  start_without_card = false;
  fail_storage_once = false;
  test_sd_edge_timeout(false);
  test_sd_edge_timeout(true);
  test_sd_check_persistence();
  assert(h2_app_test_fs_deinit(&flash) == H2_PAL_OK);
  puts("H202 MFG launcher startup regression passed");
  return 0;
}
