#include <peer.h>
#include <stddef.h>

#include "esp_err.h"
#include "pipecat_build_config.h"
#include "xvf_aec_filter.h"
#include "xvf_beam_json.h"

#define LOG_TAG "pipecat"
#define MAX_HTTP_OUTPUT_BUFFER 4096
#define HTTP_TIMEOUT_MS 10000
#define TICK_INTERVAL 15

// Wifi
extern void pipecat_init_wifi();
extern bool pipecat_wifi_connected();
// Fleet identity (t_54916498 P4): lowercase colon MAC of the STA interface
// (valid after pipecat_init_wifi) and the effective hostname
// (PIPECAT_MDNS_HOSTNAME when baked, else xvf3800-<last 3 MAC bytes>).
extern const char *pipecat_sta_mac_str();
extern const char *pipecat_hostname();
// The running image sha as /ota/status reports it (cached after the first
// call).
extern const char *pipecat_ota_running_sha();
// Re-join instrumentation (t_2a5f2312): link losses since boot, how the last
// re-join happened (pinned fast path vs all-channel), and its DISCONNECTED ->
// GOT_IP wall time in ms. Read on /ota/status.
extern uint32_t pipecat_wifi_disconnects();
extern uint32_t pipecat_wifi_fast_rejoins();
extern uint32_t pipecat_wifi_fallback_rejoins();
extern uint32_t pipecat_wifi_rejoin_last_ms();
extern bool pipecat_wifi_fast_rejoin_enabled();

// WebRTC / Media
extern void pipecat_init_audio_capture();
extern void pipecat_init_audio_decoder();
extern void pipecat_init_audio_encoder();
extern void pipecat_send_audio(PeerConnection *peer_connection);
extern void pipecat_led_task(void *arg);
extern void pipecat_audio_decode(uint8_t *data, size_t size);
extern void pipecat_reset_audio_decoder();
extern bool pipecat_xvf3800_present();
// XVF application firmware version (DFU controller resid 240 cmd 88, e.g.
// "1.0.7"), or "unknown" if the boot-time read failed. Stable; safe to cache.
extern const char *pipecat_xvf3800_version();
struct PipecatXvfTuneResult {
  float requested;
  float applied_value;
  float readback;
  bool readback_valid;
  bool applied;
  bool clamped;
  bool ack_only;
};
extern esp_err_t pipecat_xvf_tune(const char *param, float value,
                                  PipecatXvfTuneResult *result);
extern esp_err_t pipecat_xvf_read_param(const char *param, float *readback,
                                        bool *readback_valid);
extern esp_err_t pipecat_xvf_read_beam(PipecatXvfBeamTelemetry *telemetry);
// Read-only XVF diagnostic register by XMOS control name (case-insensitive).
// No write path, no NVS. ESP_ERR_NOT_FOUND = not a diag register.
extern esp_err_t pipecat_xvf_read_diag(const char *param, float *values,
                                       size_t max_values, size_t *count);
// Full read-only register dump (t_a527ebfa): row count and one rendered
// JSON member per row (`"NAME":{...}`, no trailing comma). Read-only.
extern size_t pipecat_xvf_dump_count();
extern bool pipecat_xvf_dump_row(size_t index, char *out, size_t out_len);
// Live-telemetry row (idle times, azimuths, AGC gain...): excluded from the
// dump's dsp_fingerprint (t_d355a513).
extern bool pipecat_xvf_dump_row_volatile(size_t index);
extern const char *pipecat_xvf_dump_row_name(size_t index);
// AEC filter coefficients for one (far, mic) pair (t_c1bfa4f6). Returns
// ESP_OK when the sequence ran; result->status says whether it succeeded.
// ESP_ERR_NOT_SUPPORTED = no XVF3800. See xvf_aec_filter.h.
#define PIPECAT_XVF_AEC_FILTER_BUDGET_US (5 * 1000 * 1000)
extern esp_err_t pipecat_xvf_read_aec_filter(int32_t far, int32_t mic,
                                             float *out, size_t out_capacity,
                                             XvfAecFilterResult *result);
#if PIPECAT_XVF_ROUTE_CAL
// Temporary output routing for mic calibration (t_3565803e, xvf_route_cal.h).
// l/r = live (category, source) read back from the chip.
struct PipecatXvfRouteState {
  bool active;
  bool readback_valid;
  uint8_t l[2];
  uint8_t r[2];
  uint32_t remaining_ms;
  uint32_t sets;
  uint32_t restores;
  uint32_t restore_failures;
  const char *last_restore;  // "none" | "request" | "ttl" | "set_failed"
};
// ESP_ERR_INVALID_ARG = not a calibration route; ESP_ERR_INVALID_RESPONSE =
// readback mismatch (production restored before returning).
extern esp_err_t pipecat_xvf_route_set(uint8_t l_cat, uint8_t l_src,
                                       uint8_t r_cat, uint8_t r_src,
                                       uint32_t ttl_ms,
                                       PipecatXvfRouteState *out);
extern esp_err_t pipecat_xvf_route_restore(PipecatXvfRouteState *out);
extern void pipecat_xvf_route_state(PipecatXvfRouteState *out);
#endif
extern bool pipecat_xvf_param_persistent(const char *param);
extern size_t pipecat_xvf_persistent_param_count();
extern const char *pipecat_xvf_persistent_param_name(size_t index);
extern bool pipecat_xvf_param_default(const char *param, float *value);
// Params that own their persistence outside the xvf_dsp namespace
// (led_brightness, led_idle_off, led_ring_mode). true = handled, *ret is the
// NVS result.
extern bool pipecat_xvf_param_self_persist(const char *param,
                                           float applied_value, esp_err_t *ret);
// Live LED ring master brightness 0..255 (runtime, NVS-persisted).
extern uint8_t pipecat_led_brightness();
// led_state (t_f629abdd): READ-ONLY, GET /xvf/read?param=led_state. The state
// the ring is rendering right now, as chosen by pipecat_led_step() AFTER the
// led_idle_off mapping (so an idle ring with the knob at 1 reads OFF). Not a
// tune param: POST /xvf/tune?param=led_state answers 404 unknown param.
#define PIPECAT_LED_STATE_OFF 0           // dark (no peer, or idle + idle_off)
#define PIPECAT_LED_STATE_IDLE 1          // connected idle rainbow
#define PIPECAT_LED_STATE_WAITING 2       // wake fired, purple beam
#define PIPECAT_LED_STATE_THINKING 3      // fast rainbow
#define PIPECAT_LED_STATE_SPEAKING 4      // green comet
#define PIPECAT_LED_STATE_CONVERSATION 5  // white breathing
#define PIPECAT_LED_STATE_BOOT 6          // boot splash running
extern uint8_t pipecat_led_state();
// Ring diagnostics (t_c3651519, led_ring.h): GET /led/diag. false = no memory
// or it did not fit.
#define PIPECAT_LED_DIAG_CAPACITY 6144
extern bool pipecat_led_diag_json(char *out, size_t capacity);
// One test fault ("write" | "effect" | "power"). false = unknown name, or
// effect/power in led_ring_mode 0.
extern bool pipecat_led_inject(const char *what);
// Call >= 100 ms before a reboot: an image without led_ring_mode never powers
// the ring back on.
extern void pipecat_led_ring_release();
extern void pipecat_replay_xvf_params();

// Unattended recovery / boot guard (main.cpp, t_2e80e072)
extern const char *pipecat_reset_reason_name();
extern uint32_t pipecat_boot_fault_count();
extern uint32_t pipecat_boots_since_poweron();
extern uint32_t pipecat_netwdt_restarts();
extern uint32_t pipecat_crash_boots();   // consecutive fault boots, no health
extern uint32_t pipecat_slot_flipped();  // 1 = auto slot fallback used
extern uint32_t pipecat_net_watchdog_deadline_s();

// OTA / mDNS
extern void pipecat_init_mdns();
extern void pipecat_init_ota_server();
extern void pipecat_start_ota_validation_watchdog();
extern void pipecat_validate_ota_if_healthy();
extern bool pipecat_mdns_started();
extern bool pipecat_ota_server_started();
#if PIPECAT_BLE_PROXY
// Passive BLE scanner served as an ESPHome Bluetooth proxy (t_6215e36e).
#include <esp_http_server.h>
extern void pipecat_ble_proxy_start();
extern esp_err_t pipecat_ble_proxy_register_http(httpd_handle_t server);
#endif

// WebRTC / Signalling
extern void pipecat_init_webrtc();
extern void pipecat_webrtc_loop();
extern volatile bool pipecat_webrtc_connected;
#if PIPECAT_REDIAL
// Re-offer without esp_restart() (t_db77e56b). See webrtc_redial.h.
#include <esp_http_server.h>

#include "webrtc_redial.h"
extern bool pipecat_webrtc_redial_tick(bool watchdog_expired);
extern void pipecat_webrtc_note_attempt_failed(PipecatRedialTrigger why);
extern void pipecat_webrtc_request_redial();
extern esp_err_t pipecat_webrtc_register_http(httpd_handle_t server);
extern size_t pipecat_webrtc_redial_json(char *out, size_t capacity);
extern void pipecat_rtvi_detach();
#endif
extern void pipecat_webrtc_note_server_ping();
extern void pipecat_webrtc_note_server_media();
extern bool pipecat_webrtc_server_heartbeat_fresh();
// Server-liveness telemetry for /ota/status (t_56a17737).
extern void pipecat_webrtc_server_liveness_stats(uint32_t *ping_rx,
                                                 uint32_t *ping_gap_max_ms,
                                                 uint32_t *ping_age_ms,
                                                 uint32_t *media_holds);
extern uint32_t pipecat_audio_publisher_stack_free();  // bytes, 0 = no task
extern uint32_t pipecat_uplink_frames_sent();  // audio_publisher loop count
extern void pipecat_http_request(char *offer, char *answer);

// RTVI
typedef struct {
  void (*on_bot_started_speaking)();
  void (*on_bot_stopped_speaking)();
  void (*on_bot_tts_text)(const char *text);
} rtvi_callbacks_t;

extern rtvi_callbacks_t pipecat_rtvi_callbacks;

// LED phase (Stage 2b): server -> device authoritative voice-assistant state.
// Values MUST match the ServerPhase enum in media.cpp.
enum PipecatLedPhase {
  PIPECAT_LED_PHASE_NONE = 0,
  PIPECAT_LED_PHASE_IDLE = 1,
  PIPECAT_LED_PHASE_WAITING = 2,   // wake fired
  PIPECAT_LED_PHASE_THINKING = 3,  // processing
  PIPECAT_LED_PHASE_SPEAKING = 4,  // replying
  // conversation mode, mic streaming
  PIPECAT_LED_PHASE_CONVERSATION = 5,
};
extern "C" void pipecat_led_set_phase(int phase);
extern "C" void pipecat_led_set_bot_phase(int phase);

extern void pipecat_init_rtvi(PeerConnection *peer_connection,
                              rtvi_callbacks_t *callbacks);
extern void pipecat_rtvi_send_client_ready();
extern bool pipecat_rtvi_handle_heartbeat(const char *msg, uint16_t sid);
extern void pipecat_rtvi_send_pending_heartbeat();
extern void pipecat_rtvi_handle_message(const char *msg);

// Wake-ACK beep playback telemetry (media.cpp + ack_beep.c, t_69ffa409).
#include "ack_beep.h"
extern "C" void pipecat_ack_beep_arm(const ack_beep_marker *m);
extern "C" bool pipecat_ack_beep_snapshot(ack_beep_telemetry *out);

// Screen
extern void pipecat_init_screen();
extern void pipecat_screen_system_log(const char *text);
extern void pipecat_screen_new_log();
extern void pipecat_screen_log(const char *text);
