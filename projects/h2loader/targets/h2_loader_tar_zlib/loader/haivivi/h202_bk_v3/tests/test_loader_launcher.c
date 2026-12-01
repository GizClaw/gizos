#include "h2_loader_stage.h"
#include "h2_runtime.h"
#include "h2_bk7258_board.h"
#include "h2_h202_board_config.h"
#include "h2_pal_unsupported.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
static int board_result;
static bool fail_stage_alloc;
int h2_bk7258_board_init(void) { return board_result; }
static void* stage_alloc(void* user, size_t size) {
  (void)user;
  return fail_stage_alloc ? NULL : malloc(size);
}
static void stage_free(void* user, void* ptr) {
  (void)user;
  free(ptr);
}
static const h2_pal_mem_vtable_t stage_allocator_vtable = {.alloc = stage_alloc,
                                                           .free = stage_free};
static const h2_pal_mem_api_t stage_allocator = {.vtable =
                                                     &stage_allocator_vtable};
#define h2_bk_platform_psram_allocator() (&stage_allocator)
const char* h2_bk7258_board_ble_local_name(void) { return "h202-ABCDEF"; }
#define h2_bk_platform_firmware_info_api() NULL
#define h2_bk_platform_default_allocator() NULL
#define h2_bk_platform_log_api() NULL
#define h2_bk_platform_time_api() NULL
#define h2_bk_platform_task_api() NULL
#define h2_bk_platform_queue_api() NULL
#define h2_bk_platform_sync_api() NULL
#define h2_bk_platform_pref_api() NULL
#define h2_bk_platform_crypto_api() NULL
#define h2_bk_platform_ble() NULL
#define h2_bk_platform_system_event_api() NULL
#define h2_bk_platform_power_api() NULL
#define h2_bk_platform_device_identity_api() NULL
#define h2_bk_platform_image_api() NULL
#define h2_bk_platform_io_stream_api() NULL
#define h2_bk_platform_boot_startup() H2_PAL_OK
#include "h2_loader_boot.h"

static int startup_result, unlock_result, saved_result, save_calls,
    unlock_calls;
static h2_loader_startup_action_t next_action;
static int fake_startup(h2_loader_t* loader,
                        h2_loader_startup_action_t* action) {
  (void)loader;
  *action = next_action;
  return startup_result;
}
static int fake_set_last_result(h2_loader_t* loader, int result) {
  (void)loader;
  saved_result = result;
  save_calls++;
  return H2_PAL_OK;
}
static int fake_unlock(void* user, h2_pal_mutex_t* mutex) {
  (void)user;
  (void)mutex;
  unlock_calls++;
  return unlock_result;
}
#define h2_loader_startup fake_startup
#define h2_loader_set_last_result fake_set_last_result
#include "../ap/ap_main.c"

static void test_startup(void) {
  const h2_pal_sync_vtable_t vtable = {.unlock_mutex = fake_unlock};
  const h2_pal_sync_api_t sync = {.vtable = &vtable};
  int mutex_storage;
  h2_pal_mutex_t* mutex = (h2_pal_mutex_t*)&mutex_storage;
  h2_loader_t loader = {0};
  h2_loader_startup_action_t action;
  int result;
  bool ready;

  saved_result = H2_PAL_ERR_UNSUPPORTED;
  next_action = H2_LOADER_STARTUP_ACTION_COMMAND_MODE;
  assert(loader_startup_attempt(&loader, &sync, mutex, &action, &result,
                                &ready) == H2_PAL_OK);
  assert(result == H2_PAL_OK && ready && save_calls == 0);
  assert(saved_result == H2_PAL_ERR_UNSUPPORTED && unlock_calls == 1);

  startup_result = H2_PAL_ERR_UNSUPPORTED;
  assert(loader_startup_attempt(&loader, &sync, mutex, &action, &result,
                                &ready) == H2_PAL_OK);
  assert(ready && result == startup_result && save_calls == 1);
  assert(saved_result == startup_result && unlock_calls == 2);

  next_action = H2_LOADER_STARTUP_ACTION_REBOOTING_APP;
  assert(loader_startup_attempt(&loader, &sync, mutex, &action, &result,
                                &ready) == H2_PAL_OK);
  assert(!ready);

  unlock_result = H2_PAL_ERR_IO;
  assert(loader_startup_attempt(&loader, &sync, mutex, &action, &result,
                                &ready) == H2_PAL_ERR_IO);
  assert(!ready);
  startup_result = H2_PAL_OK;
  next_action = H2_LOADER_STARTUP_ACTION_COMMAND_MODE;
  assert(loader_startup_attempt(&loader, &sync, mutex, &action, &result,
                                &ready) == H2_PAL_ERR_IO);
  assert(!ready);
}

static void test_memory_stage_growth_preserves_received_bytes(void) {
  h2_h202_memory_stage_t* memory = NULL;
  assert(h2_h202_memory_stage_create(&stage_allocator, 8192u, &memory) ==
         H2_PAL_OK);
  const h2_pal_fs_api_t* fs = h2_h202_memory_stage_fs(memory);
  h2_pal_fs_file_t* file = NULL;
  uint8_t first[4096];
  memset(first, 0x5a, sizeof(first));
  static const uint8_t second[] = {1u, 2u, 3u};
  size_t count = 0u;
  assert(h2_pal_fs_open(fs, H2_LOADER_STAGE_TMP_PATH,
                        H2_PAL_FS_OPEN_WRITE_TRUNCATE, &file) == H2_PAL_OK);
  assert(h2_pal_fs_write(fs, file, first, sizeof(first), &count) == H2_PAL_OK);
  assert(count == sizeof(first));
  assert(h2_pal_fs_write(fs, file, second, sizeof(second), &count) ==
         H2_PAL_OK);
  assert(count == sizeof(second));
  assert(h2_pal_fs_write(fs, file, first, sizeof(first), &count) ==
         H2_PAL_ERR_NO_SPACE);
  assert(h2_pal_fs_close(fs, file) == H2_PAL_OK);
  assert(h2_pal_fs_open(fs, H2_LOADER_STAGE_TMP_PATH, H2_PAL_FS_OPEN_READ,
                        &file) == H2_PAL_OK);
  assert(h2_pal_fs_read(fs, file, first, sizeof(first), &count) == H2_PAL_OK);
  assert(count == sizeof(first));
  for (size_t i = 0; i < count; ++i) assert(first[i] == 0x5a);
  assert(h2_pal_fs_read(fs, file, first, sizeof(first), &count) == H2_PAL_OK);
  assert(count == sizeof(second) && memcmp(first, second, count) == 0);
  assert(h2_pal_fs_close(fs, file) == H2_PAL_OK);
  h2_h202_memory_stage_destroy(memory);
}

int main(void) {
  test_startup();
  test_memory_stage_growth_preserves_received_bytes();
  h2_runtime_config_t config = {0};
  h2_h202_memory_stage_t* stage = NULL;
  board_result = H2_PAL_ERR_IO;
  assert(loader_runtime_config(&config, &stage) == H2_PAL_ERR_IO);
  assert(stage == NULL);
  board_result = H2_PAL_OK;
  fail_stage_alloc = true;
  assert(loader_runtime_config(&config, &stage) == H2_PAL_ERR_NO_MEMORY);
  assert(stage == NULL);
  fail_stage_alloc = false;
  assert(loader_runtime_config(&config, &stage) == H2_PAL_OK);
  assert(strcmp(config.board, "h202_bk_v3") == 0 &&
         strcmp(config.target, "bk7258") == 0);
  assert(stage != NULL && config.fs == h2_h202_memory_stage_fs(stage));
  h2_pal_fs_file_t* file = NULL;
  assert(h2_pal_fs_open(config.fs, H2_LOADER_DEFAULT_PACKAGE_PATH,
                        H2_PAL_FS_OPEN_WRITE_TRUNCATE, &file) == H2_PAL_OK);
  assert(h2_pal_fs_close(config.fs, file) == H2_PAL_OK);
  assert(strcmp(config.ble_local_name, "h202-ABCDEF") == 0);
  assert(config.audio == h2_pal_unsupported_audio_api());
  assert(config.nfc == h2_pal_unsupported_nfc_api());
  assert(config.modem == h2_pal_unsupported_modem_api());
  assert(config.display == h2_pal_unsupported_display_api());
  assert(config.wifi_sta == h2_pal_unsupported_wifi_sta_api());
  h2_h202_memory_stage_destroy(stage);
  return 0;
}
