#include "bk_private/bk_init.h"
#include "h2_bk7258_board.h"
#include "h2_bk_platform_bt_audio_sink.h"
#include "h2_bk_target_task_policy.h"
#include "h2_device_service.h"
#include "h2_pal_bt_audio_sink_app.h"

#include <stdio.h>

static h2_device_app_commands_t management = {
    .config =
        {
            .active_name = "app",
            .hardware_capabilities =
                H2_LOADER_CAPABILITY_UART | H2_LOADER_CAPABILITY_BLE,
            .h2loader_partition_id = 1u,
            .app_partition_id = 2u,
            .coredump_partition_id = 0x7a0000u,
            .app_entry_path = "app/bk/app_ab_crc.rbl",
            .boot_policy_flags = H2_DEVICE_BOOT_PREPARE_SELECTION |
                                 H2_DEVICE_BOOT_PREPARE_APP_RESTART,
            .identity_policy = H2_DEVICE_IDENTITY_PADDED_WINDOW,
            .serial_post_write_poll_ms = 1u,
            .command_stack_size = 32768u,
            .ble_start_attempts = 1u,
            .ble_advertising_mode = H2_LOADER_BLE_ADVERTISING_LEGACY,
        },
};

static void report(const char* phase, const h2_bt_sink_evidence_t* evidence) {
  if (evidence == NULL) {
    printf("H2_BT_SINK phase=%s action=pair_and_play name=GizOS-Sink\n", phase);
  } else {
    printf(
        "H2_BT_SINK phase=%s rc=%d source_hz=%lu source_channels=%u samples=%lu frames=%lu l_peak=%lu r_peak=%lu l_digest=%08lx r_digest=%08lx\n",
        phase, evidence->result, (unsigned long)evidence->source_rate_hz,
        (unsigned)evidence->source_channels,
        (unsigned long)evidence->delivered_samples,
        (unsigned long)evidence->speaker_frames,
        (unsigned long)evidence->channel_peak[0],
        (unsigned long)evidence->channel_peak[1],
        (unsigned long)evidence->channel_digest[0],
        (unsigned long)evidence->channel_digest[1]);
  }
  fflush(stdout);
}

static void entry(void* user) {
  (void)user;
  h2_runtime_config_t config = {0};
  h2_runtime_t* runtime = NULL;
  h2_pal_result_t rc = h2_bk7258_board_runtime_config(&config);
  config.bt_audio_sink = h2_bk_platform_bt_audio_sink();
  if (rc == H2_PAL_OK) rc = h2_runtime_init(&config, &runtime);
  if (rc == H2_PAL_OK)
    rc = h2_device_app_commands_start_serial_named(
        &management, runtime, "pal-bt-audio-sink", H2_LOADER_CAPABILITY_UART);
  if (rc == H2_PAL_OK) rc = h2_device_app_confirm(&management, runtime);
  if (rc == H2_PAL_OK) {
    const h2_bt_sink_app_config_t app = {.device_name = "GizOS-Sink",
                                         .phase_timeout_ms = 120000u,
                                         .report = report};
    rc = h2_pal_bt_audio_sink_app_run(runtime, &app);
  }
  printf("H2_BT_SINK result=%s rc=%d\n", rc == H2_PAL_OK ? "PASS" : "FAIL", rc);
  fflush(stdout);
  /* The management task still borrows Runtime for Loader handoff. */
}

int main(void) {
  const h2_pal_result_t rc = h2_bk_target_task_policy_install();
  if (rc != H2_PAL_OK) return -1;
  bk_init();
  return h2_bk7258_board_start_entry_task("bk/pal-bt-sink", entry, NULL);
}
