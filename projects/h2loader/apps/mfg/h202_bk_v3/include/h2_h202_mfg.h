#ifndef H2_H202_MFG_H
#define H2_H202_MFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "h2_loader_boot.h"
#include "h2_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @file
 * Private H202 voice-guided MFG, not a shared h2_mfg_* session.
 *
 * Three layers, all portable (PAL IDs only, no SDK or board types):
 * - The controller is a synchronous state machine. It never blocks,
 *   owns no task and talks to hardware only through begin/cancel/light.
 * - Pure helpers: progress through h2_loader_mfg_*, charge indication, the
 *   stage 06 capture check and 8 kHz prompt playback.
 * - The service owns one controller task plus one worker task per operation
 *   and maps workers onto the Runtime PAL providers.
 */

enum {
  H2_H202_MFG_KEY_POWER = 1u,
  H2_H202_MFG_KEY_RECORD = 2u,
  H2_H202_MFG_KEY_PLUS = 4u,
  H2_H202_MFG_KEY_MINUS = 8u,
  H2_H202_MFG_KEY_MASK = 15u,
};

/** The eleven results, in the order stored through h2_loader_mfg_*. */
typedef enum h2_h202_mfg_item {
  H2_H202_MFG_CHARGER,
  H2_H202_MFG_NFC,
  H2_H202_MFG_WIFI,
  H2_H202_MFG_LEFT_MIC,
  H2_H202_MFG_RIGHT_MIC,
  H2_H202_MFG_LISTEN,
  H2_H202_MFG_POWER,
  H2_H202_MFG_PLUS,
  H2_H202_MFG_MINUS,
  H2_H202_MFG_AGING,
  H2_H202_MFG_SD, /**< Qualified at startup before the controller runs. */
  H2_H202_MFG_ITEM_COUNT,
} h2_h202_mfg_item_t;

/** Values equal h2_loader_mfg_step_status_t. */
typedef enum h2_h202_mfg_result {
  H2_H202_MFG_UNTESTED = 0,
  H2_H202_MFG_PASSED = 1,
  H2_H202_MFG_SKIPPED = 2,
  H2_H202_MFG_FAILED = 3,
} h2_h202_mfg_result_t;

typedef enum h2_h202_mfg_prompt {
  H2_H202_MFG_PROMPT_NONE = -1,
  H2_H202_MFG_PROMPT_CHARGE_INSERT = 0,
  H2_H202_MFG_PROMPT_CHARGE_REMOVE,
  H2_H202_MFG_PROMPT_CHARGE_PASSED,
  H2_H202_MFG_PROMPT_NFC,
  H2_H202_MFG_PROMPT_NFC_PASSED,
  H2_H202_MFG_PROMPT_WIFI_PASSED,
  H2_H202_MFG_PROMPT_MIC_LEFT,
  H2_H202_MFG_PROMPT_MIC_RIGHT,
  H2_H202_MFG_PROMPT_LISTEN,
  H2_H202_MFG_PROMPT_POWER,
  H2_H202_MFG_PROMPT_PLUS,
  H2_H202_MFG_PROMPT_MINUS,
  H2_H202_MFG_PROMPT_AGING,
  H2_H202_MFG_PROMPT_WAITING,
  H2_H202_MFG_PROMPT_CHARGE_FAILED,
  H2_H202_MFG_PROMPT_NFC_FAILED,
  H2_H202_MFG_PROMPT_WIFI_FAILED,
  H2_H202_MFG_PROMPT_MIC_FAILED,
  H2_H202_MFG_PROMPT_AGING_FAILED,
  H2_H202_MFG_PROMPT_INCOMPLETE,
  H2_H202_MFG_PROMPT_UNSAVED,
  H2_H202_MFG_PROMPT_POWEROFF_FAILED,
  H2_H202_MFG_PROMPT_NETWORK, /**< Stage 05 while a result is pending. */
  H2_H202_MFG_PROMPT_BOOT,    /**< Boot accepted, before management starts. */
  /** Shared tails: the player appends RETRY after each *_FAILED test prompt
   * and RETRY_POWEROFF after UNSAVED and POWEROFF_FAILED. */
  H2_H202_MFG_PROMPT_RETRY,
  H2_H202_MFG_PROMPT_RETRY_POWEROFF,
  H2_H202_MFG_PROMPT_BATTERY_FAILED, /**< Stage 03: no battery reading. */
  H2_H202_MFG_PROMPT_SD_INSERT,
  H2_H202_MFG_PROMPT_SD_PASSED,
  H2_H202_MFG_PROMPT_SD_FAILED,
  H2_H202_MFG_PROMPT_COUNT,
} h2_h202_mfg_prompt_t;

typedef enum h2_h202_mfg_color {
  H2_H202_MFG_COLOR_OFF,
  H2_H202_MFG_COLOR_AMBER,
  H2_H202_MFG_COLOR_PURPLE,
  H2_H202_MFG_COLOR_CYAN,
  H2_H202_MFG_COLOR_BLUE,
  H2_H202_MFG_COLOR_BLUE_LEFT,
  H2_H202_MFG_COLOR_BLUE_RIGHT,
  H2_H202_MFG_COLOR_GREEN,
  H2_H202_MFG_COLOR_YELLOW,
  H2_H202_MFG_COLOR_RED,
  H2_H202_MFG_COLOR_WHITE, /**< Boot feedback until stage 03 lights. */
  H2_H202_MFG_COLOR_COUNT,
} h2_h202_mfg_color_t;

/** One worker task per operation; a new begin preempts the running job. */
typedef enum h2_h202_mfg_operation {
  H2_H202_MFG_OP_AUDIO,
  H2_H202_MFG_OP_SENSOR,
  H2_H202_MFG_OP_WIFI,
  H2_H202_MFG_OP_POWER,
  H2_H202_MFG_OP_COUNT,
} h2_h202_mfg_operation_t;

typedef enum h2_h202_mfg_job {
  H2_H202_MFG_JOB_PROMPT,   /**< AUDIO: play prompts[0..prompt_count). */
  H2_H202_MFG_JOB_MIC,      /**< AUDIO: instruction prompt, then measure. */
  H2_H202_MFG_JOB_AGING,    /**< AUDIO: prompt, then the melody only. */
  H2_H202_MFG_JOB_CHARGER,  /**< SENSOR: report USB_INSERT state changes. */
  H2_H202_MFG_JOB_NFC,      /**< SENSOR: wait for any ISO14443A UID. */
  H2_H202_MFG_JOB_RAINBOW,  /**< SENSOR: aging eye rainbow until canceled. */
  H2_H202_MFG_JOB_CHECK,    /**< WIFI: one qualification attempt. */
  H2_H202_MFG_JOB_MAINTAIN, /**< WIFI: restart, keep reconnecting. */
  H2_H202_MFG_JOB_SHUTDOWN, /**< POWER: commit results, then power off. */
  H2_H202_MFG_JOB_RESET,    /**< POWER: clear saved progress, then reboot. */
  /** POWER: stage 11 with all eleven PASSED, save them before announcing so
   * Loader Core's MFG gate admits the App on the next boot (for example after
   * an upgrade). */
  H2_H202_MFG_JOB_ACCEPT,
} h2_h202_mfg_job_t;

typedef struct h2_h202_mfg_request {
  h2_h202_mfg_operation_t operation;
  uint32_t generation; /**< Nonzero; completions echo it. */
  h2_h202_mfg_job_t job;
  h2_h202_mfg_item_t item;
  h2_h202_mfg_prompt_t prompts[2];
  unsigned prompt_count;
  uint8_t results[H2_H202_MFG_ITEM_COUNT]; /**< SHUTDOWN only. */
} h2_h202_mfg_request_t;

typedef enum h2_h202_mfg_event {
  H2_H202_MFG_EVENT_DONE,    /**< Terminal: the job has released all. */
  H2_H202_MFG_EVENT_CHARGER, /**< value: 1 inserted, 0 removed. */
  /** CHARGER job, before its first CHARGER event: value 1 when a battery
   * reads present; result is the read error. */
  H2_H202_MFG_EVENT_BATTERY,
  H2_H202_MFG_EVENT_COMMITTED,   /**< SHUTDOWN progress write result. */
  H2_H202_MFG_EVENT_POWER_ERROR, /**< SHUTDOWN/RESET did not power off. */
} h2_h202_mfg_event_t;

/** MIC DONE value: h2_h202_mfg_aec_verdict_t. */
typedef struct h2_h202_mfg_completion {
  h2_h202_mfg_operation_t operation;
  uint32_t generation;
  h2_h202_mfg_event_t event;
  h2_pal_result_t result;
  int32_t value;
} h2_h202_mfg_completion_t;

/** All callbacks run on the controller owner. begin copies the request and
 * returns without waiting. cancel asks the job with that generation to stop;
 * it still reports DONE (aging uses this as its clean stop). light errors are
 * logged only. */
typedef struct h2_h202_mfg_callbacks {
  void* user;
  h2_pal_result_t (*begin)(void* user, const h2_h202_mfg_request_t* request);
  void (*cancel)(void* user, h2_h202_mfg_operation_t operation,
                 uint32_t generation);
  h2_pal_result_t (*light)(void* user, h2_h202_mfg_color_t color);
  /** Optional nonblocking request, active aging only; clamp to 0..100%. */
  void (*aging_volume)(void* user, int delta_percent);
  /** Optional diagnostics line, borrowed for the call. */
  void (*log)(void* user, const char* line);
} h2_h202_mfg_callbacks_t;

typedef struct h2_h202_mfg_config {
  uint32_t charger_timeout_ms;
  uint32_t nfc_timeout_ms;
  uint32_t wifi_timeout_ms;
  uint32_t power_hold_ms;
  h2_h202_mfg_callbacks_t callbacks;
} h2_h202_mfg_config_t;

typedef enum h2_h202_mfg_phase {
  H2_H202_MFG_PHASE_IDLE,
  H2_H202_MFG_PHASE_ACTIVE,   /**< Current item is running. */
  H2_H202_MFG_PHASE_ANNOUNCE, /**< Success prompt, then the next item. */
  H2_H202_MFG_PHASE_FAILED,   /**< Red; Record retries, skip records SKIPPED. */
  H2_H202_MFG_PHASE_STOPPING, /**< Aging stop requested, awaiting clean DONE. */
  H2_H202_MFG_PHASE_WAITING,  /**< Stage 11; Volume - goes back to aging. */
  H2_H202_MFG_PHASE_SAVING,
  H2_H202_MFG_PHASE_UNSAVED,
  H2_H202_MFG_PHASE_POWEROFF_FAILED,
  H2_H202_MFG_PHASE_RESETTING,    /**< Record + power: clear and reboot. */
  H2_H202_MFG_PHASE_RESET_FAILED, /**< Red; Record retries the reset. */
  /** Stage 11 with all eleven PASSED: saving them before green and the prompt.
   */
  H2_H202_MFG_PHASE_ACCEPTING,
  H2_H202_MFG_PHASE_ACCEPT_FAILED, /**< Red; Record retries the save. */
} h2_h202_mfg_phase_t;

typedef enum h2_h202_mfg_net_state {
  H2_H202_MFG_NET_IDLE,
  H2_H202_MFG_NET_RUNNING,
  H2_H202_MFG_NET_PASSED,
  H2_H202_MFG_NET_FAILED,
} h2_h202_mfg_net_state_t;

typedef struct h2_h202_mfg_net {
  h2_h202_mfg_net_state_t state;
  uint32_t generation;
  uint64_t deadline_ms;
  h2_pal_result_t error;
} h2_h202_mfg_net_t;

/** Restored one-shot progress; only PASSED entries are honored. */
typedef struct h2_h202_mfg_restore {
  h2_pal_result_t error; /**< Non-OK: results discarded, start at stage 03. */
  bool present;
  uint8_t results[H2_H202_MFG_ITEM_COUNT];
} h2_h202_mfg_restore_t;

/** Controller state. Fields are private to h2_h202_mfg.c; read status. */
typedef struct h2_h202_mfg {
  h2_h202_mfg_config_t config;
  h2_h202_mfg_phase_t phase;
  h2_h202_mfg_item_t item;
  uint8_t results[H2_H202_MFG_ITEM_COUNT];
  uint32_t next_generation;
  uint32_t current[H2_H202_MFG_OP_COUNT];
  h2_h202_mfg_job_t audio_job;
  bool maintaining;
  h2_h202_mfg_net_t net; /**< Wi-Fi background check. */
  uint64_t now_ms;
  uint64_t deadline_ms;
  bool deadline_set;
  unsigned keys;
  unsigned pressed_since_entry;
  bool record_chord;
  bool plus_chord;
  bool power_held;
  uint64_t power_down_ms;
  int charger_initial;
  unsigned charger_edges;
  bool battery_present; /**< Stage 03 battery read succeeded and present. */
  bool committed;
  h2_pal_result_t error;
  h2_pal_result_t restore_error;
  h2_h202_mfg_color_t color;
  h2_h202_mfg_prompt_t prompt;
} h2_h202_mfg_t;

typedef struct h2_h202_mfg_status {
  h2_h202_mfg_phase_t phase;
  unsigned stage; /**< 1..11 as in the product flow. */
  h2_h202_mfg_item_t item;
  uint8_t results[H2_H202_MFG_ITEM_COUNT];
  h2_h202_mfg_net_state_t wifi;
  h2_pal_result_t error;         /**< Last item or audio failure. */
  h2_pal_result_t restore_error; /**< Progress read/clear failure. */
  h2_h202_mfg_color_t color;     /**< Last requested eye color. */
  h2_h202_mfg_prompt_t prompt;   /**< Last requested prompt. */
  bool committed;
} h2_h202_mfg_status_t;

/** Copies config; starts nothing. Missing begin/cancel/light: INVALID_ARG. */
h2_pal_result_t h2_h202_mfg_init(h2_h202_mfg_t* app,
                                 const h2_h202_mfg_config_t* config);
/** Stage 01: start background networks not PASSED, then resume at the first
 * item not PASSED. keys is the current stable mask; held keys need a new
 * press. restore may be NULL. The entry must qualify the SD card first. */
h2_pal_result_t h2_h202_mfg_start(h2_h202_mfg_t* app,
                                  const h2_h202_mfg_restore_t* restore,
                                  uint64_t now_ms, unsigned keys);
/** One owner step: keys first, then completions (old generations ignored),
 * then deadlines. now_ms must not go backwards. */
h2_pal_result_t h2_h202_mfg_update(h2_h202_mfg_t* app, uint64_t now_ms,
                                   unsigned keys,
                                   const h2_h202_mfg_completion_t* completions,
                                   size_t count);
h2_pal_result_t h2_h202_mfg_status(const h2_h202_mfg_t* app,
                                   h2_h202_mfg_status_t* out);
/** Stage of an item (02..10). */
unsigned h2_h202_mfg_stage_of(h2_h202_mfg_item_t item);

/** Revision bound to the eleven results by
 * h2_loader_mfg_ensure_acceptance_revision. Change it with the criteria. */
#define H2_H202_MFG_REVISION 0x20300002u

/** Read or record the SD pass in the current acceptance record. The caller
 * holds the Loader operation mutex. Record only after the board check passes.
 */
h2_pal_result_t h2_h202_mfg_read_sd_pass(const h2_pal_pref_api_t* pref,
                                         const h2_pal_mem_api_t* mem,
                                         bool* out_passed);
h2_pal_result_t h2_h202_mfg_record_sd_pass(const h2_pal_pref_api_t* pref,
                                           const h2_pal_mem_api_t* mem);

/** Boot: bind revision, read, and consume the one-shot results, retaining
 * a passed stage 02. The caller holds the Loader operation mutex. Storage
 * errors are reported in out->error with restored results discarded. */
void h2_h202_mfg_progress_load(const h2_pal_pref_api_t* pref,
                               const h2_pal_mem_api_t* mem,
                               h2_h202_mfg_restore_t* out);
/** Power-hold shutdown only. The caller holds the operation mutex. */
/** Before each Loader Core startup, which gates the App on the stored
 * results alone: reset a record saved under other acceptance criteria. Until
 * that succeeds, keep Core in command mode and the reboot-app command closed;
 * Loader recovery stays available. The caller holds the operation mutex. */
h2_pal_result_t h2_h202_mfg_acceptance_gate(h2_loader_t* loader,
                                            const h2_pal_pref_api_t* pref);
/** Invalidate the entire saved acceptance record, including stage 02. */
h2_pal_result_t h2_h202_mfg_progress_clear(const h2_pal_pref_api_t* pref);
h2_pal_result_t h2_h202_mfg_progress_commit(
    const h2_pal_pref_api_t* pref,
    const uint8_t results[H2_H202_MFG_ITEM_COUNT]);

/** Background white-LED charge indicator, from raw asserted levels. */
typedef struct h2_h202_mfg_charge {
  uint32_t window_ms;         /**< CHRG toggle detection window (2000). */
  unsigned toggles;           /**< Changes within window that mean toggling. */
  uint32_t blink_period_ms;   /**< 500 for 2 Hz. */
  uint32_t breathe_period_ms; /**< Full charging cycle (2000). */
  bool have_chrg;
  bool chrg;
  uint64_t changes[8];
  unsigned change_count;
} h2_h202_mfg_charge_t;

typedef enum h2_h202_mfg_charge_mode {
  H2_H202_MFG_CHARGE_OFF,
  H2_H202_MFG_CHARGE_ON,
  H2_H202_MFG_CHARGE_BLINK,
  H2_H202_MFG_CHARGE_BREATHE,
} h2_h202_mfg_charge_mode_t;

void h2_h202_mfg_charge_init(h2_h202_mfg_charge_t* charge, uint32_t window_ms,
                             unsigned toggles, uint32_t blink_period_ms,
                             uint32_t breathe_period_ms);
/** Feed one sample; returns the mode and PAL PWM duty (0..10000) now. */
h2_h202_mfg_charge_mode_t h2_h202_mfg_charge_update(
    h2_h202_mfg_charge_t* charge, uint64_t now_ms, bool usb_insert,
    bool charging, bool done, uint16_t* duty_x100);

/** Stage 06 capture check parameters; values live in profile.c. There is no
 * test tone: the check proves a live raw lane and AEC output, and the operator
 * judges the loopback audio. */
typedef struct h2_h202_mfg_aec_config {
  uint32_t sample_rate_hz;
  uint32_t convergence_ms;
  uint32_t measure_ms;
  uint32_t block_ms; /**< At least 100. */
} h2_h202_mfg_aec_config_t;

typedef enum h2_h202_mfg_aec_verdict {
  H2_H202_MFG_AEC_PASS = 0,
  H2_H202_MFG_AEC_NO_SIGNAL = 1,  /**< No lane frame, or all zero in window. */
  H2_H202_MFG_AEC_INCOMPLETE = 2, /**< Window not finished yet. */
} h2_h202_mfg_aec_verdict_t;

enum { H2_H202_MFG_AEC_MAX_BLOCKS = 128 };

typedef struct h2_h202_mfg_aec_meter {
  h2_h202_mfg_aec_config_t config;
  uint8_t lane;
  uint32_t block_samples;
  uint64_t lane_samples;
  uint32_t lane_frames;
  bool nonzero;
  bool processed_nonzero;
  float raw, reference, processed; /**< Block sums of squares. */
  uint32_t in_block;
  unsigned blocks;
  int16_t raw_db_x10[H2_H202_MFG_AEC_MAX_BLOCKS];
  int16_t reference_db_x10[H2_H202_MFG_AEC_MAX_BLOCKS];
  int16_t processed_db_x10[H2_H202_MFG_AEC_MAX_BLOCKS];
} h2_h202_mfg_aec_meter_t;

typedef struct h2_h202_mfg_aec_result {
  h2_h202_mfg_aec_verdict_t verdict;
  unsigned blocks;
  int32_t raw_dbfs_x10;       /**< Median broadband level, raw lane. */
  int32_t reference_dbfs_x10; /**< Median broadband level, reference. */
  int32_t processed_dbfs_x10; /**< Median broadband level, AEC output. */
} h2_h202_mfg_aec_result_t;

h2_pal_result_t h2_h202_mfg_aec_meter_init(
    h2_h202_mfg_aec_meter_t* meter, const h2_h202_mfg_aec_config_t* config,
    uint8_t lane);
/** Observer on_capture body: accepts only this lane's well-formed frames. */
void h2_h202_mfg_aec_meter_capture(h2_h202_mfg_aec_meter_t* meter,
                                   const h2_audio_aec_frame_t* frame);
bool h2_h202_mfg_aec_meter_done(const h2_h202_mfg_aec_meter_t* meter);
h2_h202_mfg_aec_verdict_t h2_h202_mfg_aec_meter_result(
    const h2_h202_mfg_aec_meter_t* meter, h2_h202_mfg_aec_result_t* out);

/** Aging melody: notes_hz played in turn, each for note_ms and followed by
 * gap_ms of silence, repeating. With a gap each note fades in and out over a
 * few milliseconds so its edges do not click; without one the phase runs on
 * across notes, as the H106 Zero BK aging melody does. */
#define H2_H202_MFG_SCALE_NOTES 8u
typedef struct h2_h202_mfg_scale_config {
  uint32_t sample_rate_hz;
  uint16_t notes_hz[H2_H202_MFG_SCALE_NOTES];
  uint32_t note_ms;
  uint32_t gap_ms;
  int16_t amplitude;
} h2_h202_mfg_scale_config_t;

/** Generator state; fields are private to h2_h202_mfg.c. */
typedef struct h2_h202_mfg_scale {
  h2_h202_mfg_scale_config_t config;
  uint32_t note_samples;
  uint32_t slot_samples;
  uint32_t ramp_samples;
  uint32_t position; /**< Sample within the current note + gap slot. */
  unsigned note;
  float phase; /**< Cycles, 0..1. */
} h2_h202_mfg_scale_t;

/** INVALID_ARG for a zero rate, note length or note frequency, or a note at
 * or above Nyquist. Starts at the first note. */
h2_pal_result_t h2_h202_mfg_scale_init(
    h2_h202_mfg_scale_t* scale, const h2_h202_mfg_scale_config_t* config);
/** Next output sample; 0 during gaps. */
int16_t h2_h202_mfg_scale_next(h2_h202_mfg_scale_t* scale);

/** Embedded 8 kHz mono 4-bit IMA ADPCM prompt, two samples per byte (low
 * nibble first), decoded from a zero state; see prompts/ima_adpcm.py. */
typedef struct h2_h202_mfg_adpcm {
  const unsigned char* data;
  const size_t* size;
} h2_h202_mfg_adpcm_t;

/** IMA ADPCM decoder; zero-initialize before each prompt. */
typedef struct h2_h202_mfg_adpcm_state {
  int32_t predictor;
  int32_t index;
} h2_h202_mfg_adpcm_state_t;

/** Decode one 4-bit code into the next sample. */
int16_t h2_h202_mfg_adpcm_next(h2_h202_mfg_adpcm_state_t* state,
                               unsigned nibble);

/** 8 kHz to 16 kHz: two outputs per input, linear interpolation from the
 * previous sample (*state, start at 0). out must hold 2*count samples. */
void h2_h202_mfg_upsample(const int16_t* in, size_t count, int16_t* out,
                          int16_t* state);
/** Decode a whole ADPCM prompt and write it as 320-sample 16 kHz frames,
 * zero-padding the final partial frame, then drain. canceled may be NULL; a
 * canceled play returns CLOSED; write errors are returned. */
h2_pal_result_t h2_h202_mfg_play_adpcm8k(h2_pal_audio_track_t* track,
                                         const unsigned char* adpcm,
                                         size_t bytes,
                                         bool (*canceled)(void* user),
                                         void* user);

typedef struct h2_h202_mfg_profile {
  h2_h202_mfg_config_t controller; /**< callbacks are set by the service. */
  h2_pal_periph_id_t keys[4];      /**< Power, Record, +, -. */
  h2_pal_periph_id_t usb_insert;
  h2_pal_periph_id_t charging;
  h2_pal_periph_id_t charge_done;
  h2_pal_periph_id_t battery; /**< Read through runtime->input. */
  h2_pal_periph_id_t white;
  h2_pal_periph_id_t nfc;
  h2_pal_led_id_t eyes;
  uint16_t eye_count;
  uint32_t left_eye_mask; /**< Pixels lit for the left microphone. */
  h2_pal_led_color_t colors[H2_H202_MFG_COLOR_COUNT];
  uint32_t tick_ms;
  uint32_t key_debounce_ms;
  uint32_t charger_debounce_ms;
  uint32_t charge_window_ms;
  unsigned charge_toggles;
  uint32_t charge_blink_period_ms;
  uint32_t charge_breathe_period_ms; /**< 0 defaults to a 2000 ms cycle. */
  uint32_t sample_rate_hz;
  uint16_t frame_samples;
  uint32_t volume_percent;
  h2_h202_mfg_scale_config_t aging_scale; /**< Stage 10 sound. */
  uint16_t monitor_gain_q15;              /**< Stage 06 AEC loopback gain. */
  h2_h202_mfg_aec_config_t aec;
  uint32_t aging_frame_ms; /**< Rainbow update interval. */
  const char* wifi_ssid;
  const char* wifi_password;
  const char* ntp_host;
  h2_h202_mfg_adpcm_t prompts[H2_H202_MFG_PROMPT_COUNT];
} h2_h202_mfg_profile_t;

/** Entry-owned startup audio. Zero-initialize before use and keep the Runtime
 * alive until cleanup succeeds. Only the entry task uses this state. */
typedef struct h2_h202_mfg_startup_audio {
  const h2_pal_audio_api_t* audio;
  h2_pal_audio_track_t* track;
} h2_h202_mfg_startup_audio_t;

/** Close the track, then stop the speaker. On failure, retain the pending
 * cleanup state for a retry before starting MFG workers or releasing Runtime.
 */
h2_pal_result_t h2_h202_mfg_startup_audio_release(
    h2_h202_mfg_startup_audio_t* state);

/** Play a startup clip using the profile's speaker settings. Retries pending
 * audio cleanup before playback. Only the entry task uses this state. */
h2_pal_result_t h2_h202_mfg_startup_audio_play(
    h2_h202_mfg_startup_audio_t* state, h2_runtime_t* runtime,
    const h2_h202_mfg_profile_t* profile, const h2_h202_mfg_adpcm_t* clip);

/** Set the eyes and play a startup prompt on the entry task. Retries pending
 * audio cleanup before starting playback. Playback errors do not block UART. */
h2_pal_result_t h2_h202_mfg_startup_feedback(
    h2_h202_mfg_startup_audio_t* state, h2_runtime_t* runtime,
    const h2_h202_mfg_profile_t* profile, h2_h202_mfg_color_t color,
    h2_h202_mfg_prompt_t prompt);

typedef struct h2_h202_mfg_service h2_h202_mfg_service_t;

typedef struct h2_h202_mfg_service_config {
  h2_runtime_t* runtime;
  const h2_h202_mfg_profile_t* profile;
  /** The Loader operation mutex shared with management; Stage-sensitive work,
   * progress and power-off are serialized with it. */
  const h2_pal_sync_api_t* operation_sync;
  h2_pal_mutex_t* operation_mutex;
  /** Optional owner hook to refresh the live Loader gate after progress is
   * saved or cleared. Called under operation_mutex with a borrowed summary;
   * must copy it before returning. Callback context stays borrowed until stop.
   */
  h2_pal_result_t (*progress_changed)(void* user,
                                      const h2_loader_mfg_summary_t* summary);
  void* progress_user;
  /** Discard queued Runtime events so producers never see a full queue. */
  bool drain_runtime_events;
} h2_h202_mfg_service_config_t;

/** Loads one-shot progress on the calling task, then starts the workers and
 * the controller. Runtime, profile and mutex stay borrowed until stop.
 * On failure, *out may retain a stopped/partially started service if cleanup
 * failed; retry stop before releasing any borrowed dependencies. */
h2_pal_result_t h2_h202_mfg_service_start(
    const h2_h202_mfg_service_config_t* config, h2_h202_mfg_service_t** out);
/** Copy controller status. */
h2_pal_result_t h2_h202_mfg_service_status(h2_h202_mfg_service_t* service,
                                           h2_h202_mfg_status_t* out);
/** Stop and join every task without saving, then release audio; frees on
 * success only. On join/audio cleanup failure, *service and its borrowed
 * dependencies must remain alive for a later stop retry. On the device a
 * management reboot ends MFG. */
h2_pal_result_t h2_h202_mfg_service_stop(h2_h202_mfg_service_t** service);

#ifdef __cplusplus
}
#endif
#endif
