#include <opus.h>
#include <strings.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "ack_beep.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_phase.h"
#include "led_ring.h"
#include "main.h"
#include "nvs.h"
#if PIPECAT_XVF_ROUTE_CAL
#include "esp_system.h"
#include "xvf_route_cal.h"
#endif

#define WEBRTC_SAMPLE_RATE (16000)
#define BOARD_I2S_SAMPLE_RATE (48000)
#define UPSAMPLE_RATIO (BOARD_I2S_SAMPLE_RATE / WEBRTC_SAMPLE_RATE)

#define OPUS_BUFFER_SIZE 1276
#define PCM_SAMPLES_PER_FRAME 320
#define PCM_BUFFER_SIZE (PCM_SAMPLES_PER_FRAME * sizeof(int16_t))
#define BOARD_FRAME_SAMPLES (PCM_SAMPLES_PER_FRAME * UPSAMPLE_RATIO * 2)
#define BOARD_FRAME_BYTES (BOARD_FRAME_SAMPLES * sizeof(int32_t))

// Uplink (mic-direction) Opus encoder settings.
//
// 2026-09-18 (t_8757e3d4) — bitrate 30000 -> 64000 per lane. MEASURED, not
// assumed: encoding 30 real far-field command-tap captures through libopus and
// scoring the 4-8 kHz fricative band (the /s/,/f/ cues far-field STT loses
// first) against the encoder input, paired per-file, FEC held ON throughout:
//
//   30k/lane (was)  fricative segSNR   9.17 dB
//   48k/lane                          13.30 dB  (+4.13, sd 0.32, wins 30/30)
//   64k/lane (now)                    15.64 dB  (+6.47, sd 0.67, wins 30/30)
//
// 64k beats 48k on 30/30 files (mean +2.34 dB, sd 0.43) — unanimous, so this is
// signal, not sampling noise. The band is coded WIDEBAND (<=8 kHz) at every
// rate, so Opus was never DROPPING the band; it was under-ALLOCATING bits to
// it. Airtime cost is +0.09 percentage points of channel time per satellite
// (packet RATE is unchanged at 50 pps; only payload grows, 150 -> 320 B),
// against measured AP utilisation of 41-49% — noise. Server seam verified at
// the larger payload before flashing: uplink_loss_protection.py decodes 100/100
// frames plus both PLC and FEC concealment lanes; worst-case frame 274 B vs the
// 1276 B OPUS_BUFFER_SIZE.
//
// DELIBERATELY UNCHANGED, each against an explicit proposal to change it:
//   COMPLEXITY stays 0. Raising it to 5 measured WORSE on this audio for 2.4x
//     the encode CPU. Opus complexity buys rate-distortion search effort under
//     RATE PRESSURE; relieve the pressure and it has nothing left to buy. Fix
//     the rate, not the search effort.
//   INBAND_FEC stays ON / PACKET_LOSS_PERC stays 10. Live server counters
//     (:7860/health.uplink_loss) show gap_events=328 with fec=328 — in-band FEC
//     healed EVERY uplink gap observed in ~48 h. Those bits are not idle; they
//     are why the 0.004% gap rate is inaudible. All gains above are measured
//     WITH FEC on, so none of them are financed by dropping it.
//
// t_4f8fe707: 64k/lane is built, never flashed, needs its own card. Default
// build keeps the live 30k/lane; PIPECAT_UPLINK_64K=1 builds the measured 64k
// arm.
#if PIPECAT_UPLINK_64K
#define OPUS_ENCODER_BITRATE 64000
#else
#define OPUS_ENCODER_BITRATE 30000
#endif
#define OPUS_ENCODER_COMPLEXITY 0
#define OPUS_EXPECTED_PACKET_LOSS_PCT 10

// 2026-09-18 (t_109a4778) — in-band FEC is a CODEC-MODE switch, not a budget
// knob. LBRR (Opus in-band FEC) exists only in the SILK layer, so
// OPUS_SET_INBAND_FEC(1) pins the encoder to SILK-WB: TOC bytes of real packets
// (RFC 6716 s3.1, config = payload[0] >> 3) read SILK 100% with FEC on at 30k
// and 64k/lane, CELT 100% with it off. Measured at 64k/lane on 30 far-field
// captures: FEC-on 16.10 dB vs FEC-off 27.37 dB fricative segSNR (+11.27 dB,
// sd 0.91), while the PACKET_LOSS_PERC dial (10/5/2/1) moves < 0.4 dB — the
// dial is inert because no setting of it lets SILK become CELT.
//
// That is a proxy metric. The decision rule for shipping CELT is WER on the
// paired corpus (t_843a617e), so the mode is a BUILD-TIME arm, default = live
// behaviour (FEC on / SILK). PIPECAT_UPLINK_INBAND_FEC=0 at configure time
// builds the CELT arm (FEC off, plp 0). With FEC off, uplink gap healing falls
// to server-side PLC in uplink_loss_protection.py (the FEC lane there becomes
// a no-op: opus_decode(decode_fec=1) on a CELT packet yields PLC, not LBRR).
#ifndef PIPECAT_UPLINK_INBAND_FEC
#define PIPECAT_UPLINK_INBAND_FEC 1
#endif
#if PIPECAT_UPLINK_INBAND_FEC
#define OPUS_UPLINK_FEC_ENABLE 1
#define OPUS_UPLINK_PLP OPUS_EXPECTED_PACKET_LOSS_PCT
#else
#define OPUS_UPLINK_FEC_ENABLE 0
#define OPUS_UPLINK_PLP 0
#endif

// TRANSPORT-DIRECTION-SYMMETRY:
// | mechanism | server -> satellite | satellite -> server |
// | Opus FEC | server hint + firmware FEC decode | firmware hint + server FEC
// decode | | RFC 2198 | server wrap + firmware unwrap | firmware wrap + server
// unwrap | | seq gaps | firmware PLC | server PLC | | counters |
// /playback/stats | /health.uplink_loss |
#define I2S_WRITE_TIMEOUT_MS 200
#define XVF_CONTROL_TIMEOUT_MS 100
#define XVF_CONTROL_RETRIES 8
#define PLAYBACK_SILENCE_FRAMES 20

static constexpr gpio_num_t PIN_I2S_BCLK = GPIO_NUM_8;
static constexpr gpio_num_t PIN_I2S_WS = GPIO_NUM_7;
static constexpr gpio_num_t PIN_I2S_DOUT = GPIO_NUM_44;
static constexpr gpio_num_t PIN_I2S_DIN = GPIO_NUM_43;
static constexpr gpio_num_t PIN_I2C_SDA = GPIO_NUM_5;
static constexpr gpio_num_t PIN_I2C_SCL = GPIO_NUM_6;
static constexpr uint8_t AIC3104_ADDR = 0x18;
static constexpr uint8_t AIC3104_PAGE_CTRL = 0x00;
static constexpr uint8_t AIC3104_LEFT_DAC_VOLUME = 0x2B;
static constexpr uint8_t AIC3104_RIGHT_DAC_VOLUME = 0x2C;

// AIC3104 DAC digital volume register value (0x00 = 0 dB loudest,
// each increment = -0.5 dB). Overridable at build via -DPIPECAT_DAC_ATTEN=.
// 2026-07-09 crackle hunt: 0x00 (0dB wide open) overdrives the output stage
// on peaks — ESPHome always ran attenuated via the HA volume slider. 0x0C
// (−6 dB) = crackle-free by ear at full program level with ref_gain=1.0.
#ifndef PIPECAT_DAC_ATTEN
#define PIPECAT_DAC_ATTEN 0x0C
#endif

// XVF3800 control port. Pre-flashed via DFU; we just need to confirm it's
// alive on I2C and that it's clocking BCLK/WS as I2S master (otherwise our
// secondary-mode i2s_channel_read / i2s_channel_write will time out forever).
static constexpr uint8_t XVF3800_ADDR = 0x2C;
// Vendor control protocol: write {resid, cmd|READ_BIT, read_len+1}, then read
// read_len+1 bytes (leading status byte + payload) — see xvf_read_bytes().
// Firmware version: DFU controller servicer (resid 240) cmd 88 = GETVERSION,
// 3x uint8 MAJOR MINOR PATCH — the exact transaction the respeaker_xvf3800
// ESPHome component's read_dfu_version() uses, live-proven to return 1.0.7
// (formatBCE/Seeed I2S-master build) on this firmware over I2C.
// (xvf_host.py also documents an app-servicer VERSION at resid 48 cmd 0.)
// NOTE: an earlier mis-framed read here (bare 1-byte 0xB3 write, no cmd/len,
// no status byte) decoded garbage as "v6.34.4"; that number was an artifact,
// not a firmware version.
static constexpr uint8_t XVF_RESID_DFU_CONTROLLER = 240;
static constexpr uint8_t XVF_CMD_DFU_GETVERSION = 88;
static constexpr uint8_t XVF_READ_BIT = 0x80;
// Largest read payload: SPECIAL_CMD_AEC_FILTER_COEFFS is 15 floats = 60 bytes
// (+1 status byte on the wire). Was 31 before t_c1bfa4f6, and stays 31 while
// PIPECAT_XVF_AEC_FILTER is off (built, never flashed, needs its own card).
#if PIPECAT_XVF_AEC_FILTER
static constexpr size_t XVF_READ_MAX_PAYLOAD = 60;
#else
static constexpr size_t XVF_READ_MAX_PAYLOAD = 31;
#endif

static constexpr uint8_t XVF_RESID_PP = 17;
static constexpr uint8_t XVF_RESID_AEC = 33;
static constexpr uint8_t XVF_RESID_AUDIO_MGR = 35;
static constexpr uint8_t XVF_CMD_PP_AGCONOFF = 10;
static constexpr uint8_t XVF_CMD_PP_AGCMAXGAIN = 11;
static constexpr uint8_t XVF_CMD_PP_AGCDESIREDLEVEL = 12;
static constexpr uint8_t XVF_CMD_PP_AGCGAIN = 13;
static constexpr uint8_t XVF_CMD_PP_LIMITONOFF = 19;
static constexpr uint8_t XVF_CMD_PP_MIN_NS = 21;
static constexpr uint8_t XVF_CMD_PP_MIN_NN = 22;
static constexpr uint8_t XVF_CMD_PP_ECHOONOFF = 23;
static constexpr uint8_t XVF_CMD_PP_GAMMA_E = 24;
static constexpr uint8_t XVF_CMD_PP_NLATTENONOFF = 27;
static constexpr uint8_t XVF_CMD_PP_DTSENSITIVE = 31;
static constexpr uint8_t XVF_CMD_PP_ATTNS_MODE = 32;
static constexpr uint8_t XVF_CMD_PP_ATTNS_NOMINAL = 33;
static constexpr uint8_t XVF_CMD_PP_ATTNS_SLOPE = 34;

static constexpr uint8_t XVF_CMD_AEC_HPFONOFF = 1;
static constexpr uint8_t XVF_CMD_AEC_FAR_EXTGAIN = 5;
static constexpr uint8_t XVF_CMD_AEC_ASROUTONOFF = 35;
static constexpr uint8_t XVF_CMD_AEC_FIXEDBEAMSONOFF = 37;
// Two floats (radians): fixed beam 1, fixed beam 2. Live only while
// FIXEDBEAMSONOFF=1 (XMOS control map; ESPHome lock_beam() used the same pair).
static constexpr uint8_t XVF_CMD_AEC_FIXEDBEAMSAZIMUTH_VALUES = 81;
static constexpr uint8_t XVF_CMD_AEC_AZIMUTH_VALUES = 75;
static constexpr uint8_t XVF_CMD_AEC_SPENERGY_VALUES = 80;
// Read-only AEC diagnostics (XMOS XVF3800 control map, RESID 33).
static constexpr uint8_t XVF_CMD_AEC_AECPATHCHANGE = 0;
static constexpr uint8_t XVF_CMD_AEC_AECCONVERGED = 3;
static constexpr uint8_t XVF_CMD_AEC_RT60 = 9;
static constexpr uint8_t XVF_CMD_AEC_NUM_MICS = 71;
static constexpr uint8_t XVF_CMD_AEC_NUM_FARENDS = 72;
static constexpr uint8_t XVF_CMD_AEC_CURRENT_IDLE_TIME = 77;
static constexpr uint8_t XVF_CMD_AEC_MIN_IDLE_TIME = 78;
static constexpr uint8_t XVF_CMD_AEC_FILTER_LENGTH = 93;

// --- LED ring + mute (GPO servicer), ported from ESPHome respeaker_xvf3800 ---
// The 12-LED ring and the mute GPIO are driven by the XVF3800 (XMOS) chip over
// this same I2C control port. The ring takes a 48-byte payload = 12 x
// [B,G,R,0].
static constexpr uint8_t XVF_RESID_GPO = 20;
static constexpr uint8_t XVF_CMD_GPO_READ_VALUES = 0;
static constexpr uint8_t XVF_CMD_GPO_WRITE_VALUE = 1;
static constexpr uint8_t XVF_CMD_GPO_LED_RING_VALUE = 18;
// XMOS-side LED post-stage (GPO servicer, uint8 each). These sit AFTER the
// 48-byte ring payload the ESP32 pushes: the chip scales every LED by
// LED_BRIGHTNESS and, with LED_GAMMIFY=1, gamma-encodes the result before the
// WS2812 drive. Exposed over /xvf/tune as xmos_led_brightness /
// xmos_led_gammify (t_61530bca) so the post-stage can be measured and set
// without a reflash.
static constexpr uint8_t XVF_CMD_GPO_LED_EFFECT = 12;
static constexpr uint8_t XVF_CMD_GPO_LED_BRIGHTNESS = 13;
static constexpr uint8_t XVF_CMD_GPO_LED_GAMMIFY = 14;
static constexpr uint8_t XVF_GPO_MUTE_PIN = 30;        // GPIO 30 = mic mute
static constexpr uint8_t XVF_GPO_LED_POWER_PIN = 33;   // X0D33, high = on
static constexpr uint8_t XVF_GPO_LED_POWER_INDEX = 3;  // in GPO_READ_VALUES
static constexpr uint8_t XVF_LED_COUNT = 12;

// Master enable + one-shot self-test for the LED ring (both build-overridable).
// LED_SELFTEST lights the whole ring dim-white once at boot to confirm the ring
// is wired to XMOS on this board (the single hardware unknown).
#ifndef PIPECAT_LED_ENABLE
#define PIPECAT_LED_ENABLE 1
#endif
#ifndef PIPECAT_LED_SELFTEST
#define PIPECAT_LED_SELFTEST 0
#endif
#ifndef PIPECAT_LED_BRIGHTNESS
#define PIPECAT_LED_BRIGHTNESS \
  150  // 0-255 BAKED DEFAULT only; runtime value below
#endif
// Runtime master brightness for the ring (0..255). PIPECAT_LED_BRIGHTNESS is
// only the baked default: the live value is set over HTTP
// (POST /xvf/tune?param=led_brightness&value=N), persisted in its OWN NVS
// namespace ("led", key "brightness") and replayed at boot BEFORE the boot
// splash so a 2 AM reboot never lights a bedroom. It deliberately does NOT
// live in the xvf_dsp namespace: that namespace is the reconciler-owned DSP
// surface whose exact key-set the nightly golden guard asserts, and the LED
// value legitimately changes on a day/night schedule.
#define LED_NVS_NAMESPACE "led"
#define LED_NVS_BRIGHTNESS_KEY "brightness"
// led_idle_off (0/1, default 0): when 1 the connected IDLE ring renders dark
// and only WAITING/THINKING/SPEAKING/CONVERSATION light it. Same namespace and
// load-before-splash pattern as the brightness (t_cb8619f7).
#define LED_NVS_IDLE_OFF_KEY "idle_off"
// led_ring_mode (0/1/2, default 0): how often the ring is written (led_ring.h).
#define LED_NVS_RING_MODE_KEY "ring_mode"
#ifndef PIPECAT_LED_BOOT_SPLASH
#define PIPECAT_LED_BOOT_SPLASH \
  1  // flowing-rainbow splash at boot (visible "on")
#endif
// XVF3800 mic input gain. 90 (old default) clipped loud/near speech before the
// limiter -> peak pinned at 32768, degrading wake. 60 gives ~+9.5dB of
// headroom; AGC (maxgain 64) still boosts far-field back toward the wake
// threshold.
#ifndef PIPECAT_MIC_GAIN
#define PIPECAT_MIC_GAIN 60.0f
#endif

static constexpr uint8_t XVF_CMD_AUDIO_MGR_MIC_GAIN = 0;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_REF_GAIN = 1;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_CURRENT_IDLE_TIME = 2;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_MIN_IDLE_TIME = 3;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_MAX_CONTROL_TIME = 5;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_SELECTED_AZIMUTHS = 11;
#if PIPECAT_DUAL_STREAM
static constexpr uint8_t XVF_CMD_AUDIO_MGR_OP_UPSAMPLE = 14;
#endif
static constexpr uint8_t XVF_CMD_AUDIO_MGR_OP_L = 15;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_OP_R = 19;
static constexpr uint8_t XVF_CMD_AUDIO_MGR_SYS_DELAY = 26;

static constexpr uint8_t XVF_AUDIO_CATEGORY_PROCESSED = 6;
static constexpr uint8_t XVF_AUDIO_CATEGORY_ASR = 7;
static constexpr uint8_t XVF_AUDIO_SOURCE_AUTO_SELECT = 3;
static constexpr float PI_F = 3.14159265358979323846f;

enum XvfControlStatus : uint8_t {
  XVF_CTRL_DONE = 0,
  XVF_CTRL_WAIT = 1,
  XVF_SERVICER_COMMAND_RETRY = 0x40,
};

static i2c_master_bus_handle_t i2c_bus = nullptr;
static i2c_master_dev_handle_t aic3104 = nullptr;
static i2c_master_dev_handle_t xvf3800 = nullptr;
static i2s_chan_handle_t tx_handle = nullptr;
static i2s_chan_handle_t rx_handle = nullptr;
static bool xvf3800_present = false;
static bool xvf_beam_telemetry_supported = true;
// XVF application firmware version as read at boot (DFU controller resid 240
// cmd 88). "unknown" until the properly-framed version read succeeds.
static char s_xvf_version[16] = "unknown";

static std::atomic<bool> is_playing = false;
static unsigned int silence_count = 0;

// Live LED master brightness (0..255). Read by the LED task at ~20Hz and by the
// boot splash; written by pipecat_xvf_tune("led_brightness") and by the NVS
// replay at boot. Atomic because the writer is the HTTP task and the reader
// is the LED task on core 1.
static std::atomic<uint8_t> s_led_brightness{PIPECAT_LED_BRIGHTNESS};

uint8_t pipecat_led_brightness() {
  return s_led_brightness.load();
}

// Live idle-off knob (0/1). Written by pipecat_xvf_tune("led_idle_off") and the
// NVS replay at boot; read by pipecat_led_step() on core 1.
static std::atomic<uint8_t> s_led_idle_off{0};

// Live ring write mode. Written like led_idle_off, read by the LED task.
static std::atomic<uint8_t> s_led_ring_mode{0};

// Ring and control-bus diagnostics (t_c3651519), read by GET /led/diag.
static LedRingCounters s_ring_counters;
static LedEventLog s_ring_events;
static portMUX_TYPE s_ring_events_lock = portMUX_INITIALIZER_UNLOCKED;
static std::atomic<LedInject> s_ring_inject{LedInject::NONE};

static uint32_t uptime_ms() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

static void ring_event(LedEvent kind, uint8_t a, uint32_t want, uint32_t got) {
  const uint32_t now = uptime_ms();
  portENTER_CRITICAL(&s_ring_events_lock);
  s_ring_events.add(kind, a, want, got, now);
  portEXIT_CRITICAL(&s_ring_events_lock);
}

// The driver reports NACK, hardware timeout and lost arbitration as one class.
static void note_bus_error(uint8_t resid, uint8_t cmd, esp_err_t err) {
  if (err == ESP_ERR_TIMEOUT) {
    s_ring_counters.bus_timeouts++;
  } else {
    s_ring_counters.bus_failed++;
  }
  ring_event(LedEvent::BUS_ERROR, 0, static_cast<uint32_t>(resid) << 8 | cmd,
             static_cast<uint32_t>(err));
}

// What the ring is rendering now (PIPECAT_LED_STATE_*, main.h). Written by the
// boot splash and by pipecat_led_step() on core 1; read by GET /xvf/read
// ?param=led_state through pipecat_xvf_read_diag(). Read-only from outside.
static std::atomic<uint8_t> s_led_state{PIPECAT_LED_STATE_OFF};

uint8_t pipecat_led_state() {
  return s_led_state.load();
}

static esp_err_t led_brightness_save(uint8_t value) {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(LED_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_set_u8(nvs, LED_NVS_BRIGHTNESS_KEY, value);
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

// Called from init_audio_capture() BEFORE the boot splash, so the persisted
// night level governs the splash too. Absent key = keep the baked default.
static void led_brightness_load() {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(LED_NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (ret == ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGI(LOG_TAG, "led_brightness: no NVS value, baked default %u",
             (unsigned)s_led_brightness.load());
    return;
  }
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "led_brightness: NVS open failed: %s",
             esp_err_to_name(ret));
    return;
  }
  uint8_t stored = 0;
  ret = nvs_get_u8(nvs, LED_NVS_BRIGHTNESS_KEY, &stored);
  nvs_close(nvs);
  if (ret == ESP_OK) {
    s_led_brightness.store(stored);
    ESP_LOGI(LOG_TAG, "led_brightness: restored %u from NVS", (unsigned)stored);
  } else if (ret != ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGW(LOG_TAG, "led_brightness: NVS read failed: %s",
             esp_err_to_name(ret));
  }
}

static esp_err_t led_idle_off_save(uint8_t value) {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(LED_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_set_u8(nvs, LED_NVS_IDLE_OFF_KEY, value);
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

// Called next to led_brightness_load(), before the boot splash. Absent key =
// knob off (today's ring).
static void led_idle_off_load() {
  nvs_handle_t nvs;
  if (nvs_open(LED_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK)
    return;
  uint8_t stored = 0;
  esp_err_t ret = nvs_get_u8(nvs, LED_NVS_IDLE_OFF_KEY, &stored);
  nvs_close(nvs);
  if (ret == ESP_OK) {
    s_led_idle_off.store(stored ? 1 : 0);
    ESP_LOGI(LOG_TAG, "led_idle_off: restored %u from NVS",
             (unsigned)s_led_idle_off.load());
  }
}

static esp_err_t led_ring_mode_save(uint8_t value) {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(LED_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_set_u8(nvs, LED_NVS_RING_MODE_KEY, value);
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

// Absent key or a value from a newer image = mode 0.
static void led_ring_mode_load() {
  nvs_handle_t nvs;
  if (nvs_open(LED_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK)
    return;
  uint8_t stored = 0;
  esp_err_t ret = nvs_get_u8(nvs, LED_NVS_RING_MODE_KEY, &stored);
  nvs_close(nvs);
  if (ret == ESP_OK && stored <= LED_RING_MODE_MAX) {
    s_led_ring_mode.store(stored);
  }
}

static bool aic3104_write(uint8_t reg, uint8_t value) {
  if (aic3104 == nullptr) {
    return false;
  }

  uint8_t payload[2] = {reg, value};
  esp_err_t ret = i2c_master_transmit(aic3104, payload, sizeof(payload),
                                      pdMS_TO_TICKS(100));
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "AIC3104 write 0x%02x failed: %s", reg,
             esp_err_to_name(ret));
    return false;
  }
  return true;
}

static esp_err_t xvf_write_bytes(uint8_t resid, uint8_t cmd,
                                 const uint8_t *value, size_t value_len) {
  if (xvf3800 == nullptr) {
    return ESP_ERR_INVALID_STATE;
  }
  if (value_len > 29) {
    return ESP_ERR_INVALID_SIZE;
  }

  uint8_t payload[32] = {resid, cmd, static_cast<uint8_t>(value_len)};
  if (value_len > 0) {
    memcpy(&payload[3], value, value_len);
  }
  esp_err_t ret = i2c_master_transmit(xvf3800, payload, value_len + 3,
                                      pdMS_TO_TICKS(XVF_CONTROL_TIMEOUT_MS));
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "XVF3800 write resid=%u cmd=%u failed: %s", resid, cmd,
             esp_err_to_name(ret));
    note_bus_error(resid, cmd, ret);
  }
  return ret;
}

// resp holds the status byte + out_len payload bytes.
static esp_err_t xvf_read_into(uint8_t resid, uint8_t cmd, uint8_t *resp,
                               size_t out_len) {
  if (xvf3800 == nullptr) {
    return ESP_ERR_INVALID_STATE;
  }

  uint8_t req[3] = {resid, static_cast<uint8_t>(cmd | XVF_READ_BIT),
                    static_cast<uint8_t>(out_len + 1)};
  // ESP-IDF 5.5 serializes master operations with the I2C bus semaphore, so
  // this transaction is safe from both the HTTP and LED tasks.
  for (int attempt = 0; attempt < XVF_CONTROL_RETRIES; attempt++) {
    esp_err_t ret = i2c_master_transmit_receive(
        xvf3800, req, sizeof(req), resp, out_len + 1,
        pdMS_TO_TICKS(XVF_CONTROL_TIMEOUT_MS));
    if (ret != ESP_OK) {
      ESP_LOGW(LOG_TAG, "XVF3800 read resid=%u cmd=%u failed: %s", resid, cmd,
               esp_err_to_name(ret));
      note_bus_error(resid, cmd, ret);
      return ret;
    }

    uint8_t status = resp[0];
    if (status == XVF_CTRL_DONE) {
      return ESP_OK;
    }
    if (status != XVF_CTRL_WAIT && status != XVF_SERVICER_COMMAND_RETRY) {
      ESP_LOGW(LOG_TAG, "XVF3800 read resid=%u cmd=%u returned status 0x%02x",
               resid, cmd, status);
      s_ring_counters.read_refused++;
      return ESP_ERR_INVALID_RESPONSE;
    }
    s_ring_counters.read_waits++;
    vTaskDelay(pdMS_TO_TICKS(1));
  }
  s_ring_counters.read_gave_up++;
  return ESP_ERR_TIMEOUT;
}

static esp_err_t xvf_read_bytes(uint8_t resid, uint8_t cmd, uint8_t *out,
                                size_t out_len) {
  if (out_len > XVF_READ_MAX_PAYLOAD) {
    return ESP_ERR_INVALID_SIZE;
  }
  uint8_t resp[XVF_READ_MAX_PAYLOAD + 1] = {};
  esp_err_t ret = xvf_read_into(resid, cmd, resp, out_len);
  if (ret == ESP_OK) {
    memcpy(out, &resp[1], out_len);
  }
  return ret;
}

static void store_le32(uint8_t *out, uint32_t value) {
  out[0] = static_cast<uint8_t>(value & 0xff);
  out[1] = static_cast<uint8_t>((value >> 8) & 0xff);
  out[2] = static_cast<uint8_t>((value >> 16) & 0xff);
  out[3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

static uint32_t load_le32(const uint8_t *in) {
  return static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
         (static_cast<uint32_t>(in[2]) << 16) |
         (static_cast<uint32_t>(in[3]) << 24);
}

static esp_err_t xvf_write_int32(uint8_t resid, uint8_t cmd, int32_t value) {
  uint8_t payload[sizeof(value)];
  store_le32(payload, static_cast<uint32_t>(value));
  return xvf_write_bytes(resid, cmd, payload, sizeof(payload));
}

// One-byte XMOS register (TuneTarget::XVF_UINT8): write 1 byte, read 1 byte.
static esp_err_t xvf_write_uint8(uint8_t resid, uint8_t cmd, uint8_t value) {
  return xvf_write_bytes(resid, cmd, &value, 1);
}

static esp_err_t xvf_read_uint8(uint8_t resid, uint8_t cmd, float *value) {
  uint8_t byte = 0;
  esp_err_t ret = xvf_read_bytes(resid, cmd, &byte, 1);
  if (ret == ESP_OK) {
    *value = static_cast<float>(byte);
  }
  return ret;
}

static esp_err_t xvf_write_float(uint8_t resid, uint8_t cmd, float value) {
  uint8_t payload[sizeof(value)];
  uint32_t bits = 0;
  memcpy(&bits, &value, sizeof(bits));
  store_le32(payload, bits);
  return xvf_write_bytes(resid, cmd, payload, sizeof(payload));
}

static esp_err_t xvf_write_u8_pair(uint8_t resid, uint8_t cmd, uint8_t first,
                                   uint8_t second) {
  uint8_t payload[2] = {first, second};
  return xvf_write_bytes(resid, cmd, payload, sizeof(payload));
}

static esp_err_t xvf_read_floats(uint8_t resid, uint8_t cmd, float *values,
                                 size_t count);

// Read-modify-write one slot of a two-float register, then read the slot
// back. The other slot is preserved from the live chip value.
static esp_err_t xvf_write_float_pair_slot(uint8_t resid, uint8_t cmd,
                                           uint8_t slot, float value) {
  if (slot > 1) {
    return ESP_ERR_INVALID_ARG;
  }
  float pair[2] = {};
  esp_err_t ret = xvf_read_floats(resid, cmd, pair, 2);
  if (ret != ESP_OK) {
    return ret;
  }
  pair[slot] = value;
  uint8_t payload[2 * sizeof(float)];
  for (size_t i = 0; i < 2; i++) {
    uint32_t bits = 0;
    memcpy(&bits, &pair[i], sizeof(bits));
    store_le32(&payload[i * sizeof(float)], bits);
  }
  return xvf_write_bytes(resid, cmd, payload, sizeof(payload));
}

static esp_err_t xvf_read_float_pair_slot(uint8_t resid, uint8_t cmd,
                                          uint8_t slot, float *value) {
  if (slot > 1 || value == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  float pair[2] = {};
  esp_err_t ret = xvf_read_floats(resid, cmd, pair, 2);
  if (ret == ESP_OK) {
    *value = pair[slot];
  }
  return ret;
}

static esp_err_t xvf_read_scalar(uint8_t resid, uint8_t cmd, bool is_float,
                                 float *value) {
  uint8_t payload[sizeof(uint32_t)] = {};
  esp_err_t ret = xvf_read_bytes(resid, cmd, payload, sizeof(payload));
  if (ret != ESP_OK) {
    return ret;
  }

  uint32_t bits = load_le32(payload);
  if (is_float) {
    memcpy(value, &bits, sizeof(bits));
  } else {
    int32_t int_value = 0;
    memcpy(&int_value, &bits, sizeof(bits));
    *value = static_cast<float>(int_value);
  }
  return ESP_OK;
}

enum class TuneTarget : uint8_t {
  XVF_FLOAT,
  XVF_INT32,
  DAC_ATTEN,
  LED_BRIGHTNESS,  // ESP32-side ring scalar, own NVS namespace (not xvf_dsp)
  LED_IDLE_OFF,    // ESP32-side idle-ring-dark knob 0/1, same NVS namespace
  LED_RING_MODE,   // ESP32-side ring write mode 0/1/2, same NVS namespace
  // One-byte XMOS register (uint8 write, uint8 readback). Used for the GPO
  // LED post-stage (LED_BRIGHTNESS 20/13, LED_GAMMIFY 20/14).
  XVF_UINT8,
  // One slot of a two-float XVF register (fixed-beam azimuth pair 33/81):
  // read-modify-write of the pair, readback of the slot. pair_slot picks it.
  XVF_FLOAT_PAIR_SLOT,
};

struct TuneEntry {
  const char *name;
  uint8_t resid;
  uint8_t cmd;
  TuneTarget target;
  bool persistent;
  bool has_range;
  float min_value;
  float max_value;
  float default_value;
  bool dtsensitive_range;
  uint8_t pair_slot;  // XVF_FLOAT_PAIR_SLOT only (0 or 1); zero elsewhere
};

// Persistent entries are the reconciler-owned DSP surface. Legacy entries stay
// available for explicitly volatile experiments.
static const TuneEntry kTuneEntries[] = {
    {"far_extgain", XVF_RESID_AEC, XVF_CMD_AEC_FAR_EXTGAIN,
     TuneTarget::XVF_FLOAT, false, false, 0.0f, 0.0f,
     PIPECAT_AEC_FAR_EXTGAIN_DB, false},
    // XMOS XVF3800 v3.2.1 documented range: 0..1000 linear gain.
    {"asr_gain", XVF_RESID_AEC, 36, TuneTarget::XVF_FLOAT, true, true, 0.0f,
     1000.0f, 1.0f, false},
    {"ref_gain", XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_REF_GAIN,
     TuneTarget::XVF_FLOAT, false, false, 0.0f, 0.0f, 1.0f, false},
    {"mic_gain", XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_MIC_GAIN,
     TuneTarget::XVF_FLOAT, false, false, 0.0f, 0.0f, PIPECAT_MIC_GAIN, false},
    // Default -30 == the baked boot value in configure_xvf3800_dsp_profile()
    // (kept in lockstep by tests/host/test_xvf_nvs_source.py). Measured on the
    // kitchen 2026-10-04 (t_bfdf7151): at 12 the AEC never converged (0/64
    // playback polls, clean-lane echo p95 1329); at -30 it converged 62/62
    // with echo p95 200. -32 is the XMOS default; -30 is the measured minimum.
    {"sys_delay", XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_SYS_DELAY,
     TuneTarget::XVF_INT32, false, true, -64.0f, 256.0f, -30.0f, false},
    // AEC high-pass filter corner. XMOS XVF3800 v3.2.1 control appendix:
    // 0=Off, 1=70Hz, 2=125Hz, 3=150Hz, 4=180Hz; device default on125 == our
    // baked profile value 2 (configure_xvf3800_dsp_profile). Persistent so the
    // 150-vs-180 A/B can hold a corner across reboots; boot replay runs after
    // the baked write, so NVS overlays it rather than being overridden.
    {"hpf_onoff", XVF_RESID_AEC, XVF_CMD_AEC_HPFONOFF, TuneTarget::XVF_INT32,
     true, true, 0.0f, 4.0f, 2.0f, false},
    {"echo_onoff", XVF_RESID_PP, XVF_CMD_PP_ECHOONOFF, TuneTarget::XVF_INT32,
     false, true, 0.0f, 1.0f, 1.0f, false},
    {"nlatten_onoff", XVF_RESID_PP, XVF_CMD_PP_NLATTENONOFF,
     TuneTarget::XVF_INT32, false, true, 0.0f, 1.0f, 1.0f, false},
    // PP_ATTNS_MODE (t_5e4ffc35, Apollo ruling 2026-10-11 17:40: fleet = 1).
    // The baked boot write below is 1, yet the two August-2026 boards read 0
    // on the same image (/xvf/dump 2026-10-11), so the bake alone does not
    // hold it. Persistent: NVS replay re-asserts after boot and the reconciler
    // owns it like the other PP params. Default == the bake (lockstep test).
    {"attns_mode", XVF_RESID_PP, XVF_CMD_PP_ATTNS_MODE, TuneTarget::XVF_INT32,
     true, true, 0.0f, 1.0f, 1.0f, false},
    // XMOS-documented PP ranges/defaults. One table keeps HTTP, persistence,
    // boot replay, and introspection in lockstep.
    {"gamma_e", XVF_RESID_PP, XVF_CMD_PP_GAMMA_E, TuneTarget::XVF_FLOAT, true,
     true, 0.0f, 2.0f, 1.0f, false},
    {"dtsensitive", XVF_RESID_PP, XVF_CMD_PP_DTSENSITIVE, TuneTarget::XVF_INT32,
     true, true, 0.0f, 15.0f, 15.0f, true},
    {"agc_maxgain", XVF_RESID_PP, XVF_CMD_PP_AGCMAXGAIN, TuneTarget::XVF_FLOAT,
     true, true, 1.0f, 1000.0f, 64.0f, false},
    {"agc_desired", XVF_RESID_PP, XVF_CMD_PP_AGCDESIREDLEVEL,
     TuneTarget::XVF_FLOAT, true, true, 1.0e-8f, 1.0f,
     PIPECAT_AGC_DESIRED_LEVEL, false},
    {"min_nn", XVF_RESID_PP, XVF_CMD_PP_MIN_NN, TuneTarget::XVF_FLOAT, true,
     true, 0.0f, 1.0f, 0.51f, false},
    {"min_ns", XVF_RESID_PP, XVF_CMD_PP_MIN_NS, TuneTarget::XVF_FLOAT, true,
     true, 0.0f, 1.0f, 0.15f, false},
    // AIC3104 attenuation is ack-only: 0=0 dB, 128=mute.
    {"dac_atten", 0, 0, TuneTarget::DAC_ATTEN, true, true, 0.0f, 128.0f,
     static_cast<float>(PIPECAT_DAC_ATTEN), false},
    // LED ring master brightness 0..255 (0 = ring dark). NOT persistent in the
    // xvf_dsp sense (it has its own NVS namespace, see led_brightness_load);
    // readback is the live atomic, so applied==true means the next LED frame
    // (<=50ms) renders at the new level.
    {"led_brightness", 0, 0, TuneTarget::LED_BRIGHTNESS, false, true, 0.0f,
     255.0f, static_cast<float>(PIPECAT_LED_BRIGHTNESS), false},
    // 1 = connected idle ring dark (lit only in a conversation turn). Own NVS
    // key in the "led" namespace like led_brightness; default 0 = today's ring.
    {"led_idle_off", 0, 0, TuneTarget::LED_IDLE_OFF, false, true, 0.0f, 1.0f,
     0.0f, false},
    // How often the ring is written (led_ring.h); default 0 = every frame.
    {"led_ring_mode", 0, 0, TuneTarget::LED_RING_MODE, false, true, 0.0f,
     static_cast<float>(LED_RING_MODE_MAX), 0.0f, false},
    // XMOS LED post-stage (t_61530bca). The chip applies LED_BRIGHTNESS
    // (0..255, factory 127) and, when LED_GAMMIFY=1, a gamma curve to the
    // 48-byte ring payload AFTER the ESP32 scaler above. Measured 2026-10-11 on
    // the bench via the bedroom camera: with gammify on, every ESP32 level <=
    // ~30% rendered at the same floor as 0, which is why 60/15/5 looked alike
    // to Ace. VOLATILE (no NVS key, reconciler-free, xvf_dsp key-set
    // untouched): the XMOS resets to factory on power loss, and the hub
    // re-applies what it wants per room.
    {"xmos_led_brightness", XVF_RESID_GPO, XVF_CMD_GPO_LED_BRIGHTNESS,
     TuneTarget::XVF_UINT8, false, true, 0.0f, 255.0f, 127.0f, false},
    {"xmos_led_gammify", XVF_RESID_GPO, XVF_CMD_GPO_LED_GAMMIFY,
     TuneTarget::XVF_UINT8, false, true, 0.0f, 1.0f, 1.0f, false},
    // Fixed beams (t_a6061357, paired-capture #8): aim both beamformer beams
    // at known talker azimuths instead of auto-steering. VOLATILE on purpose:
    // the baked boot profile writes FIXEDBEAMSONOFF=0 (auto), so a reboot is
    // the fail-safe and the hub re-applies the room's registry row at every
    // connect (FIXED_BEAM_<room> in observer-map.env). Order of writes:
    // az1, az2, then fixed_beams_onoff=1; onoff=0 is the kill switch.
    {"fixed_beams_onoff", XVF_RESID_AEC, XVF_CMD_AEC_FIXEDBEAMSONOFF,
     TuneTarget::XVF_INT32, false, true, 0.0f, 1.0f, 0.0f, false},
    // Radians, same frame as AEC_AZIMUTH_VALUES / AUDIO_MGR_SELECTED_AZIMUTHS
    // (0..2pi as the chip reports them).
    {"fixed_beam_az1", XVF_RESID_AEC, XVF_CMD_AEC_FIXEDBEAMSAZIMUTH_VALUES,
     TuneTarget::XVF_FLOAT_PAIR_SLOT, false, true, 0.0f, 6.2831855f, 0.0f,
     false, 0},
    {"fixed_beam_az2", XVF_RESID_AEC, XVF_CMD_AEC_FIXEDBEAMSAZIMUTH_VALUES,
     TuneTarget::XVF_FLOAT_PAIR_SLOT, false, true, 0.0f, 6.2831855f, 0.0f,
     false, 1},
};

static const TuneEntry *find_tune_entry(const char *param) {
  if (param == nullptr) {
    return nullptr;
  }
  for (const auto &entry : kTuneEntries) {
    if (strcmp(param, entry.name) == 0) {
      return &entry;
    }
  }
  return nullptr;
}

static float clamp_dtsensitive(float value) {
  if (value > 5.0f && value < 10.0f) {
    return value < 7.5f ? 5.0f : 10.0f;
  }
  return value;
}

static bool normalize_tune_value(const TuneEntry &entry, float requested,
                                 float *applied_value, bool *clamped) {
  if (!std::isfinite(requested)) {
    return false;
  }
  float value = requested;
  if (entry.has_range) {
    value = fminf(entry.max_value, fmaxf(entry.min_value, value));
  }
  if (entry.dtsensitive_range) {
    value = clamp_dtsensitive(value);
  }
  if (entry.target != TuneTarget::XVF_FLOAT &&
      entry.target != TuneTarget::XVF_FLOAT_PAIR_SLOT) {
    value = static_cast<float>(static_cast<int32_t>(value));
  }
  *applied_value = value;
  *clamped = fabsf(value - requested) > 0.0001f;
  return true;
}

bool pipecat_xvf_param_persistent(const char *param) {
  const TuneEntry *entry = find_tune_entry(param);
  return entry != nullptr && entry->persistent;
}

size_t pipecat_xvf_persistent_param_count() {
  size_t count = 0;
  for (const auto &entry : kTuneEntries) {
    if (entry.persistent)
      count++;
  }
  return count;
}

const char *pipecat_xvf_persistent_param_name(size_t index) {
  for (const auto &entry : kTuneEntries) {
    if (entry.persistent && index-- == 0) {
      return entry.name;
    }
  }
  return nullptr;
}

bool pipecat_xvf_param_default(const char *param, float *value) {
  const TuneEntry *entry = find_tune_entry(param);
  if (entry == nullptr || !entry->persistent || value == nullptr) {
    return false;
  }
  *value = entry->default_value;
  return true;
}

// Params that persist OUTSIDE the xvf_dsp namespace (currently led_brightness).
// Returns true if the param owns its own persistence; *ret carries the NVS
// result. False = not a self-persisting param (caller falls through to the
// xvf_dsp path or no persistence).
bool pipecat_xvf_param_self_persist(const char *param, float applied_value,
                                    esp_err_t *ret) {
  const TuneEntry *entry = find_tune_entry(param);
  if (entry == nullptr || ret == nullptr) {
    return false;
  }
  if (entry->target == TuneTarget::LED_IDLE_OFF) {
    *ret = led_idle_off_save(static_cast<uint8_t>(applied_value));
    return true;
  }
  if (entry->target == TuneTarget::LED_RING_MODE) {
    *ret = led_ring_mode_save(static_cast<uint8_t>(applied_value));
    return true;
  }
  if (entry->target != TuneTarget::LED_BRIGHTNESS) {
    return false;
  }
  *ret = led_brightness_save(static_cast<uint8_t>(applied_value));
  return true;
}

esp_err_t pipecat_xvf_read_param(const char *param, float *readback,
                                 bool *readback_valid) {
  if (readback == nullptr || readback_valid == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  *readback = 0.0f;
  *readback_valid = false;
  const TuneEntry *entry = find_tune_entry(param);
  if (entry == nullptr) {
    return ESP_ERR_NOT_FOUND;
  }
  if (entry->target == TuneTarget::DAC_ATTEN) {
    return ESP_OK;
  }
  if (entry->target == TuneTarget::LED_BRIGHTNESS) {
    *readback = static_cast<float>(s_led_brightness.load());
    *readback_valid = true;
    return ESP_OK;
  }
  if (entry->target == TuneTarget::LED_IDLE_OFF) {
    *readback = static_cast<float>(s_led_idle_off.load());
    *readback_valid = true;
    return ESP_OK;
  }
  if (entry->target == TuneTarget::LED_RING_MODE) {
    *readback = static_cast<float>(s_led_ring_mode.load());
    *readback_valid = true;
    return ESP_OK;
  }
  if (entry->target == TuneTarget::XVF_UINT8) {
    esp_err_t u8_ret = xvf_read_uint8(entry->resid, entry->cmd, readback);
    *readback_valid = u8_ret == ESP_OK;
    return u8_ret;
  }
  if (entry->target == TuneTarget::XVF_FLOAT_PAIR_SLOT) {
    esp_err_t pair_ret = xvf_read_float_pair_slot(entry->resid, entry->cmd,
                                                  entry->pair_slot, readback);
    *readback_valid = pair_ret == ESP_OK;
    return pair_ret;
  }
  bool is_float = entry->target == TuneTarget::XVF_FLOAT;
  esp_err_t ret = xvf_read_scalar(entry->resid, entry->cmd, is_float, readback);
  *readback_valid = ret == ESP_OK;
  return ret;
}

// Apply one named tune and verify typed XVF registers by readback. DAC
// attenuation is the sole ack-only target because the codec path has no
// independent reader.
esp_err_t pipecat_xvf_tune(const char *param, float value,
                           PipecatXvfTuneResult *result) {
  if (result == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  *result = {};
  result->requested = value;

  const TuneEntry *entry = find_tune_entry(param);
  if (entry == nullptr) {
    return ESP_ERR_NOT_FOUND;
  }
  float applied_value = 0.0f;
  if (!normalize_tune_value(*entry, value, &applied_value, &result->clamped)) {
    return ESP_ERR_INVALID_ARG;
  }
  result->applied_value = applied_value;

  if (entry->target == TuneTarget::DAC_ATTEN) {
    int atten = static_cast<int>(applied_value);
    bool ok =
        aic3104_write(AIC3104_PAGE_CTRL, 0x00) &&
        aic3104_write(AIC3104_LEFT_DAC_VOLUME, static_cast<uint8_t>(atten)) &&
        aic3104_write(AIC3104_RIGHT_DAC_VOLUME, static_cast<uint8_t>(atten));
    result->ack_only = true;
    result->applied = ok;
    ESP_LOGI(LOG_TAG,
             "dac tune: dac_atten requested=%.4f applied=%d (-%.1f dB) "
             "clamped=%d -> %s",
             (double)value, atten, atten * 0.5, result->clamped,
             ok ? "ESP_OK" : "ESP_FAIL");
    return ok ? ESP_OK : ESP_FAIL;
  }

  if (entry->target == TuneTarget::LED_IDLE_OFF) {
    // Range-clamped 0..1 (int-cast). pipecat_led_step() reads it on the next
    // 50ms frame; persistence is the handler's call, like led_brightness.
    uint8_t on = applied_value >= 1.0f ? 1 : 0;
    s_led_idle_off.store(on);
    result->readback = static_cast<float>(on);
    result->readback_valid = true;
    result->applied = true;
    ESP_LOGI(LOG_TAG, "led tune: led_idle_off=%u", (unsigned)on);
    return ESP_OK;
  }

  if (entry->target == TuneTarget::LED_RING_MODE) {
    s_led_ring_mode.store(static_cast<uint8_t>(applied_value));
    result->readback = applied_value;
    result->readback_valid = true;
    result->applied = true;
    ESP_LOGI(LOG_TAG, "led tune: led_ring_mode=%d", (int)applied_value);
    return ESP_OK;
  }

  if (entry->target == TuneTarget::LED_BRIGHTNESS) {
    // Range-clamped 0..255 by normalize_tune_value (int-cast). The LED task
    // picks the new scalar up on its next 50ms frame. Persistence is the HTTP
    // handler's call (persist=0 keeps a preview volatile) via
    // pipecat_xvf_param_self_persist(), into the LED NVS namespace -- not the
    // xvf_dsp save path -- so a reboot (and its boot splash) comes back here.
    uint8_t level = static_cast<uint8_t>(applied_value);
    s_led_brightness.store(level);
    result->readback = static_cast<float>(level);
    result->readback_valid = true;
    result->applied = true;
    ESP_LOGI(LOG_TAG,
             "led tune: led_brightness requested=%.1f applied=%u (%.0f%%) "
             "clamped=%d",
             (double)value, (unsigned)level, level * 100.0 / 255.0,
             result->clamped);
    return ESP_OK;
  }
  bool is_float = entry->target == TuneTarget::XVF_FLOAT;
  bool is_pair_slot = entry->target == TuneTarget::XVF_FLOAT_PAIR_SLOT;
  bool is_uint8 = entry->target == TuneTarget::XVF_UINT8;
  esp_err_t ret;
  if (is_pair_slot) {
    ret = xvf_write_float_pair_slot(entry->resid, entry->cmd, entry->pair_slot,
                                    applied_value);
  } else if (is_float) {
    ret = xvf_write_float(entry->resid, entry->cmd, applied_value);
  } else if (is_uint8) {
    ret = xvf_write_uint8(entry->resid, entry->cmd,
                          static_cast<uint8_t>(applied_value));
  } else {
    ret = xvf_write_int32(entry->resid, entry->cmd,
                          static_cast<int32_t>(applied_value));
  }
  if (ret == ESP_OK) {
    if (is_pair_slot) {
      ret = xvf_read_float_pair_slot(entry->resid, entry->cmd, entry->pair_slot,
                                     &result->readback);
    } else if (is_uint8) {
      ret = xvf_read_uint8(entry->resid, entry->cmd, &result->readback);
    } else {
      ret = xvf_read_scalar(entry->resid, entry->cmd, is_float,
                            &result->readback);
    }
  }
  if (ret == ESP_OK) {
    result->readback_valid = true;
    result->applied = fabsf(result->readback - applied_value) <= 0.0001f;
    if (!result->applied) {
      ret = ESP_ERR_INVALID_RESPONSE;
    }
  }
  ESP_LOGI(LOG_TAG,
           "xvf tune: %s requested=%.4f applied_value=%.4f readback=%s%.4f "
           "applied=%d clamped=%d (resid=%u cmd=%u) -> %s",
           entry->name, (double)value, (double)applied_value,
           result->readback_valid ? "" : "n/a:", (double)result->readback,
           result->applied, result->clamped, entry->resid, entry->cmd,
           esp_err_to_name(ret));
  return ret;
}

static esp_err_t xvf_read_floats(uint8_t resid, uint8_t cmd, float *values,
                                 size_t count) {
  uint8_t payload[sizeof(float) * 7] = {};
  if (values == nullptr || count == 0 ||
      count > sizeof(payload) / sizeof(float)) {
    return ESP_ERR_INVALID_ARG;
  }
  esp_err_t ret = xvf_read_bytes(resid, cmd, payload, count * sizeof(float));
  if (ret != ESP_OK) {
    return ret;
  }
  for (size_t i = 0; i < count; i++) {
    uint32_t bits = load_le32(&payload[i * sizeof(float)]);
    memcpy(&values[i], &bits, sizeof(bits));
  }
  return ESP_OK;
}

esp_err_t pipecat_xvf_read_beam(PipecatXvfBeamTelemetry *telemetry) {
  if (telemetry == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!xvf3800_present || !xvf_beam_telemetry_supported) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  *telemetry = {};
  // Do not short-circuit: every endpoint poll attempts all three registers.
  esp_err_t azimuth_ret = xvf_read_floats(
      XVF_RESID_AEC, XVF_CMD_AEC_AZIMUTH_VALUES, telemetry->azimuth, 4);
  esp_err_t selected_ret =
      xvf_read_floats(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_SELECTED_AZIMUTHS,
                      telemetry->selected_azimuth, 2);
  esp_err_t spenergy_ret = xvf_read_floats(
      XVF_RESID_AEC, XVF_CMD_AEC_SPENERGY_VALUES, telemetry->spenergy, 4);
  // AEC health scalars are best-effort: a failed read is JSON null, never a
  // 503, so the long-standing 4/2/4 beam contract cannot regress on them.
  telemetry->rt60_s = NAN;
  telemetry->aec_converged = NAN;
  float scalar = 0.0f;
  if (xvf_read_scalar(XVF_RESID_AEC, XVF_CMD_AEC_RT60, true, &scalar) ==
      ESP_OK) {
    telemetry->rt60_s = scalar;
  }
  if (xvf_read_scalar(XVF_RESID_AEC, XVF_CMD_AEC_AECCONVERGED, false,
                      &scalar) == ESP_OK) {
    telemetry->aec_converged = scalar;
  }
  if (azimuth_ret != ESP_OK) {
    return azimuth_ret;
  }
  if (selected_ret != ESP_OK) {
    return selected_ret;
  }
  return spenergy_ret;
}

// READ-ONLY diagnostic registers, served by GET /xvf/read when the name is not
// a tune param. This table has no write path, no NVS key and no boot replay:
// pipecat_xvf_read_diag() only ever issues xvf_read_* transactions. Names are
// the XMOS control-map names (matched case-insensitively). Source of truth:
// Obsidian "XVF3800 - Complete Device Reference" control rows (all RO rows).
enum class DiagType : uint8_t { FLOAT, INT32, UINT32 };

struct DiagEntry {
  const char *name;
  uint8_t resid;
  uint8_t cmd;
  DiagType type;
  uint8_t count;
};

static const DiagEntry kDiagEntries[] = {
    {"AEC_AECPATHCHANGE", XVF_RESID_AEC, XVF_CMD_AEC_AECPATHCHANGE,
     DiagType::INT32, 1},
    {"AEC_AECCONVERGED", XVF_RESID_AEC, XVF_CMD_AEC_AECCONVERGED,
     DiagType::INT32, 1},
    {"AEC_RT60", XVF_RESID_AEC, XVF_CMD_AEC_RT60, DiagType::FLOAT, 1},
    {"AEC_NUM_MICS", XVF_RESID_AEC, XVF_CMD_AEC_NUM_MICS, DiagType::INT32, 1},
    {"AEC_NUM_FARENDS", XVF_RESID_AEC, XVF_CMD_AEC_NUM_FARENDS, DiagType::INT32,
     1},
    {"AEC_AZIMUTH_VALUES", XVF_RESID_AEC, XVF_CMD_AEC_AZIMUTH_VALUES,
     DiagType::FLOAT, 4},
    {"AEC_CURRENT_IDLE_TIME", XVF_RESID_AEC, XVF_CMD_AEC_CURRENT_IDLE_TIME,
     DiagType::UINT32, 1},
    {"AEC_MIN_IDLE_TIME", XVF_RESID_AEC, XVF_CMD_AEC_MIN_IDLE_TIME,
     DiagType::UINT32, 1},
    {"AEC_SPENERGY_VALUES", XVF_RESID_AEC, XVF_CMD_AEC_SPENERGY_VALUES,
     DiagType::FLOAT, 4},
    {"SPECIAL_CMD_AEC_FILTER_LENGTH", XVF_RESID_AEC, XVF_CMD_AEC_FILTER_LENGTH,
     DiagType::INT32, 1},
    {"AUDIO_MGR_CURRENT_IDLE_TIME", XVF_RESID_AUDIO_MGR,
     XVF_CMD_AUDIO_MGR_CURRENT_IDLE_TIME, DiagType::INT32, 1},
    {"AUDIO_MGR_MIN_IDLE_TIME", XVF_RESID_AUDIO_MGR,
     XVF_CMD_AUDIO_MGR_MIN_IDLE_TIME, DiagType::INT32, 1},
    {"MAX_CONTROL_TIME", XVF_RESID_AUDIO_MGR,
     XVF_CMD_AUDIO_MGR_MAX_CONTROL_TIME, DiagType::INT32, 1},
    {"AUDIO_MGR_SELECTED_AZIMUTHS", XVF_RESID_AUDIO_MGR,
     XVF_CMD_AUDIO_MGR_SELECTED_AZIMUTHS, DiagType::FLOAT, 2},
};

esp_err_t pipecat_xvf_read_diag(const char *param, float *values,
                                size_t max_values, size_t *count) {
  if (param == nullptr || values == nullptr || count == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  *count = 0;
  // led_state (t_f629abdd): ESP32-side, not an XMOS register; a load of the
  // atomic the LED step writes. No write path and no NVS, like the table.
  if (strcasecmp(param, "led_state") == 0) {
    if (max_values < 1) {
      return ESP_ERR_INVALID_SIZE;
    }
    values[0] = static_cast<float>(s_led_state.load());
    *count = 1;
    return ESP_OK;
  }
  const DiagEntry *entry = nullptr;
  for (const auto &candidate : kDiagEntries) {
    if (strcasecmp(param, candidate.name) == 0) {
      entry = &candidate;
      break;
    }
  }
  if (entry == nullptr) {
    return ESP_ERR_NOT_FOUND;
  }
  if (entry->count > max_values) {
    return ESP_ERR_INVALID_SIZE;
  }
  if (!xvf3800_present) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  esp_err_t ret = ESP_OK;
  if (entry->type == DiagType::FLOAT) {
    ret = xvf_read_floats(entry->resid, entry->cmd, values, entry->count);
  } else {
    uint8_t payload[sizeof(uint32_t)] = {};
    if (entry->count != 1) {
      return ESP_ERR_INVALID_SIZE;
    }
    ret = xvf_read_bytes(entry->resid, entry->cmd, payload, sizeof(payload));
    if (ret == ESP_OK) {
      uint32_t bits = load_le32(payload);
      values[0] = entry->type == DiagType::UINT32
                      ? static_cast<float>(bits)
                      : static_cast<float>(static_cast<int32_t>(bits));
    }
  }
  if (ret == ESP_OK) {
    *count = entry->count;
  }
  return ret;
}

#if PIPECAT_XVF_ROUTE_CAL
// Temporary output routing for mic calibration (t_3565803e). Policy and the
// production pair are in xvf_route_cal.h. Volatile on the chip, never in NVS.
// Restored: when the TTL ends (esp_timer), on request, on any failed write or
// readback, and on reboot (configure_xvf3800_dsp_profile rewrites both slots).
// A restore that still reads back wrong after 3 tries reboots the ESP32, whose
// boot profile writes the production pair again.
static SemaphoreHandle_t s_route_lock = nullptr;
static esp_timer_handle_t s_route_timer = nullptr;
static bool s_route_active = false;
static int64_t s_route_until_us = 0;
static uint32_t s_route_sets = 0;
static uint32_t s_route_restores = 0;
static uint32_t s_route_restore_failures = 0;
static const char *s_route_last_restore = "none";

static uint8_t route_prod_r_cat() {
#if PIPECAT_DUAL_STREAM
  return XVF_ROUTE_PROD_R_CAT_DUAL;
#else
  return XVF_ROUTE_PROD_R_CAT_MONO;
#endif
}

static esp_err_t route_read(uint8_t l[2], uint8_t r[2]) {
  esp_err_t ret =
      xvf_read_bytes(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_L, l, 2);
  if (ret == ESP_OK) {
    ret = xvf_read_bytes(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_R, r, 2);
  }
  return ret;
}

// Write both slots and require the readback to match. Lock held by caller.
static esp_err_t route_write_verified(uint8_t lc, uint8_t ls, uint8_t rc,
                                      uint8_t rs) {
  esp_err_t ret =
      xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_L, lc, ls);
  if (ret == ESP_OK) {
    ret =
        xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_R, rc, rs);
  }
  if (ret != ESP_OK)
    return ret;
  uint8_t l[2] = {}, r[2] = {};
  ret = route_read(l, r);
  if (ret != ESP_OK)
    return ret;
  if (l[0] != lc || l[1] != ls || r[0] != rc || r[1] != rs) {
    ESP_LOGW(LOG_TAG, "xvf route: wrote L=%u,%u R=%u,%u, reads L=%u,%u R=%u,%u",
             lc, ls, rc, rs, l[0], l[1], r[0], r[1]);
    return ESP_ERR_INVALID_RESPONSE;
  }
  return ESP_OK;
}

// Lock held by caller.
static esp_err_t route_restore_locked(const char *why) {
  if (s_route_timer != nullptr)
    esp_timer_stop(s_route_timer);
  esp_err_t ret = ESP_FAIL;
  for (int attempt = 0; attempt < 3 && ret != ESP_OK; attempt++) {
    ret = route_write_verified(XVF_ROUTE_PROD_L_CAT, XVF_ROUTE_PROD_L_SRC,
                               route_prod_r_cat(), XVF_ROUTE_PROD_R_SRC);
    if (ret != ESP_OK)
      vTaskDelay(pdMS_TO_TICKS(20));
  }
  s_route_active = false;
  s_route_until_us = 0;
  s_route_last_restore = why;
  if (ret == ESP_OK) {
    s_route_restores++;
    ESP_LOGI(LOG_TAG, "xvf route: production routing restored (%s)", why);
  } else {
    s_route_restore_failures++;
    ESP_LOGE(LOG_TAG,
             "xvf route: restore (%s) failed: %s; rebooting so the boot "
             "profile rewrites the routing",
             why, esp_err_to_name(ret));
    esp_restart();
  }
  return ret;
}

static void route_timer_cb(void *) {
  if (s_route_lock == nullptr)
    return;
  xSemaphoreTake(s_route_lock, portMAX_DELAY);
  // A set that re-armed the timer while this callback waited for the lock
  // moved the expiry: only restore once the CURRENT expiry has passed.
  if (s_route_active && esp_timer_get_time() >= s_route_until_us) {
    route_restore_locked("ttl");
  }
  xSemaphoreGive(s_route_lock);
}

static bool route_init() {
  if (s_route_lock == nullptr) {
    s_route_lock = xSemaphoreCreateMutex();
    if (s_route_lock == nullptr)
      return false;
  }
  if (s_route_timer == nullptr) {
    esp_timer_create_args_t args = {};
    args.callback = route_timer_cb;
    args.name = "xvf_route_ttl";
    if (esp_timer_create(&args, &s_route_timer) != ESP_OK)
      return false;
  }
  return true;
}

static void route_fill_state_locked(PipecatXvfRouteState *out) {
  if (out == nullptr)
    return;
  memset(out, 0, sizeof(*out));
  out->active = s_route_active;
  out->readback_valid = route_read(out->l, out->r) == ESP_OK;
  int64_t left = s_route_until_us - esp_timer_get_time();
  out->remaining_ms = s_route_active && left > 0 ? (uint32_t)(left / 1000) : 0;
  out->sets = s_route_sets;
  out->restores = s_route_restores;
  out->restore_failures = s_route_restore_failures;
  out->last_restore = s_route_last_restore;
}

esp_err_t pipecat_xvf_route_set(uint8_t l_cat, uint8_t l_src, uint8_t r_cat,
                                uint8_t r_src, uint32_t ttl_ms,
                                PipecatXvfRouteState *out) {
  if (!xvf_route_cal_pair_ok(l_cat, l_src, r_cat, r_src,
                             PIPECAT_DUAL_STREAM != 0)) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!xvf3800_present)
    return ESP_ERR_NOT_SUPPORTED;
  if (!route_init())
    return ESP_ERR_NO_MEM;
  const uint32_t ttl = xvf_route_cal_ttl(ttl_ms);
  xSemaphoreTake(s_route_lock, portMAX_DELAY);
  esp_timer_stop(s_route_timer);
  esp_err_t ret = route_write_verified(l_cat, l_src, r_cat, r_src);
  if (ret == ESP_OK) {
    s_route_active = true;
    s_route_sets++;
    s_route_until_us = esp_timer_get_time() + (int64_t)ttl * 1000;
    ret = esp_timer_start_once(s_route_timer, (uint64_t)ttl * 1000);
    ESP_LOGI(LOG_TAG, "xvf route: L=%u,%u R=%u,%u for %lu ms", l_cat, l_src,
             r_cat, r_src, (unsigned long)ttl);
  }
  if (ret != ESP_OK) {
    route_restore_locked("set_failed");
    if (ret != ESP_ERR_INVALID_RESPONSE)
      ret = ESP_FAIL;
  }
  route_fill_state_locked(out);
  xSemaphoreGive(s_route_lock);
  return ret;
}

esp_err_t pipecat_xvf_route_restore(PipecatXvfRouteState *out) {
  if (!xvf3800_present)
    return ESP_ERR_NOT_SUPPORTED;
  if (!route_init())
    return ESP_ERR_NO_MEM;
  xSemaphoreTake(s_route_lock, portMAX_DELAY);
  esp_err_t ret = route_restore_locked("request");
  route_fill_state_locked(out);
  xSemaphoreGive(s_route_lock);
  return ret;
}

void pipecat_xvf_route_state(PipecatXvfRouteState *out) {
  if (out == nullptr)
    return;
  if (!xvf3800_present || !route_init()) {
    memset(out, 0, sizeof(*out));
    out->last_restore = "none";
    return;
  }
  xSemaphoreTake(s_route_lock, portMAX_DELAY);
  route_fill_state_locked(out);
  xSemaphoreGive(s_route_lock);
}
#endif  // PIPECAT_XVF_ROUTE_CAL

// FULL register dump (t_a527ebfa). Every READABLE row of the XVF3800 host
// control map (Obsidian "XVF3800 - Complete Device Reference", 150 rows / 11
// RESIDs) whose payload fits one I2C read (<= XVF_READ_MAX_PAYLOAD bytes).
// Read-only: pipecat_xvf_dump_row() only issues xvf_read_bytes(). Rows the
// running 1.0.7 image does not implement return a non-OK status and are
// reported as {"err":...} rather than aborting the dump. Excluded on purpose:
// WO rows, the 60-byte TEST_CONTROL block, DFU_UPLOAD (130 B), the paged
// AEC/NL-model/EQ coefficient reads (SPECIAL_CMD_*_COEFFS need a selector
// write first) and AEC_MIC_ARRAY_GEO (48 B > one read).
enum class DumpType : uint8_t { FLOAT, INT32, UINT32, UINT8, UINT16, CHAR };

struct DumpEntry {
  const char *name;
  uint8_t resid;
  uint8_t cmd;
  DumpType type;
  uint8_t count;
};

#define XVF_DUMP_PP(n, c, t, k) \
  { "PP_" #n, XVF_RESID_PP, c, DumpType::t, k }
#define XVF_DUMP_AEC(n, c, t, k) \
  { "AEC_" #n, XVF_RESID_AEC, c, DumpType::t, k }
#define XVF_DUMP_AM(n, c, t, k) \
  { n, XVF_RESID_AUDIO_MGR, c, DumpType::t, k }

static const DumpEntry kDumpEntries[] = {
    // RESID 17 post-processor
    XVF_DUMP_PP(AGCONOFF, 10, INT32, 1),
    XVF_DUMP_PP(AGCMAXGAIN, 11, FLOAT, 1),
    XVF_DUMP_PP(AGCDESIREDLEVEL, 12, FLOAT, 1),
    XVF_DUMP_PP(AGCGAIN, 13, FLOAT, 1),
    XVF_DUMP_PP(AGCTIME, 14, FLOAT, 1),
    XVF_DUMP_PP(AGCFASTTIME, 15, FLOAT, 1),
    XVF_DUMP_PP(AGCALPHAFASTGAIN, 16, FLOAT, 1),
    XVF_DUMP_PP(AGCALPHASLOW, 17, FLOAT, 1),
    XVF_DUMP_PP(AGCALPHAFAST, 18, FLOAT, 1),
    XVF_DUMP_PP(LIMITONOFF, 19, INT32, 1),
    XVF_DUMP_PP(LIMITPLIMIT, 20, FLOAT, 1),
    XVF_DUMP_PP(MIN_NS, 21, FLOAT, 1),
    XVF_DUMP_PP(MIN_NN, 22, FLOAT, 1),
    XVF_DUMP_PP(ECHOONOFF, 23, INT32, 1),
    XVF_DUMP_PP(GAMMA_E, 24, FLOAT, 1),
    XVF_DUMP_PP(GAMMA_ETAIL, 25, FLOAT, 1),
    XVF_DUMP_PP(GAMMA_ENL, 26, FLOAT, 1),
    XVF_DUMP_PP(NLATTENONOFF, 27, INT32, 1),
    XVF_DUMP_PP(NLAEC_MODE, 28, INT32, 1),
    XVF_DUMP_PP(MGSCALE, 29, FLOAT, 3),
    XVF_DUMP_PP(FMIN_SPEINDEX, 30, FLOAT, 1),
    XVF_DUMP_PP(DTSENSITIVE, 31, INT32, 1),
    XVF_DUMP_PP(ATTNS_MODE, 32, INT32, 1),
    XVF_DUMP_PP(ATTNS_NOMINAL, 33, FLOAT, 1),
    XVF_DUMP_PP(ATTNS_SLOPE, 34, FLOAT, 1),
    XVF_DUMP_PP(CURRENT_IDLE_TIME, 70, UINT32, 1),
    XVF_DUMP_PP(MIN_IDLE_TIME, 71, UINT32, 1),
    XVF_DUMP_PP(NLMODEL_NROW_NCOL, 90, INT32, 2),
    XVF_DUMP_PP(NLMODEL_BAND, 95, UINT8, 1),
    XVF_DUMP_PP(EQUALIZATION_NUM_BANDS, 96, INT32, 1),
    // RESID 20 GPO / board
    {"GPO_READ_VALUES", XVF_RESID_GPO, 0, DumpType::UINT8, 5},
    {"GPO_PIN_ACTIVE_LEVEL", XVF_RESID_GPO, 4, DumpType::UINT32, 1},
    {"GPO_PIN_PWM_DUTY", XVF_RESID_GPO, 5, DumpType::UINT8, 1},
    {"GPO_PIN_FLASH_MASK", XVF_RESID_GPO, 6, DumpType::UINT32, 1},
    {"LED_EFFECT", XVF_RESID_GPO, 12, DumpType::UINT8, 1},
    {"LED_BRIGHTNESS", XVF_RESID_GPO, 13, DumpType::UINT8, 1},
    {"LED_GAMMIFY", XVF_RESID_GPO, 14, DumpType::UINT8, 1},
    {"LED_SPEED", XVF_RESID_GPO, 15, DumpType::UINT8, 1},
    {"LED_COLOR", XVF_RESID_GPO, 16, DumpType::UINT32, 1},
    {"LED_DOA_COLOR", XVF_RESID_GPO, 17, DumpType::UINT32, 2},
    {"DOA_VALUE", XVF_RESID_GPO, 18, DumpType::UINT16, 2},
    // RESID 21 USB diag
    {"USB_D2H_BUFFER_STABLE", 21, 5, DumpType::UINT8, 1},
    {"USB_H2D_BUFFER_STABLE", 21, 6, DumpType::UINT8, 1},
    // RESID 33 AEC / SHF
    XVF_DUMP_AEC(AECPATHCHANGE, 0, INT32, 1),
    XVF_DUMP_AEC(HPFONOFF, 1, INT32, 1),
    XVF_DUMP_AEC(AECSILENCELEVEL, 2, FLOAT, 2),
    XVF_DUMP_AEC(AECCONVERGED, 3, INT32, 1),
    XVF_DUMP_AEC(AECEMPHASISONOFF, 4, INT32, 1),
    XVF_DUMP_AEC(FAR_EXTGAIN, 5, FLOAT, 1),
    XVF_DUMP_AEC(PCD_COUPLINGI, 6, FLOAT, 1),
    XVF_DUMP_AEC(PCD_MINTHR, 7, FLOAT, 1),
    XVF_DUMP_AEC(PCD_MAXTHR, 8, FLOAT, 1),
    XVF_DUMP_AEC(RT60, 9, FLOAT, 1),
    XVF_DUMP_AEC(ASROUTONOFF, 35, INT32, 1),
    XVF_DUMP_AEC(ASROUTGAIN, 36, FLOAT, 1),
    XVF_DUMP_AEC(FIXEDBEAMSONOFF, 37, INT32, 1),
    XVF_DUMP_AEC(FIXEDBEAMNOISETHR, 38, FLOAT, 2),
    {"SHF_BYPASS", XVF_RESID_AEC, 70, DumpType::UINT8, 1},
    XVF_DUMP_AEC(NUM_MICS, 71, INT32, 1),
    XVF_DUMP_AEC(NUM_FARENDS, 72, INT32, 1),
    XVF_DUMP_AEC(MIC_ARRAY_TYPE, 73, INT32, 1),
    XVF_DUMP_AEC(AZIMUTH_VALUES, 75, FLOAT, 4),
    XVF_DUMP_AEC(CURRENT_IDLE_TIME, 77, UINT32, 1),
    XVF_DUMP_AEC(MIN_IDLE_TIME, 78, UINT32, 1),
    XVF_DUMP_AEC(SPENERGY_VALUES, 80, FLOAT, 4),
    XVF_DUMP_AEC(FIXEDBEAMSAZIMUTH_VALUES, 81, FLOAT, 2),
    XVF_DUMP_AEC(FIXEDBEAMSELEVATION_VALUES, 82, FLOAT, 2),
    XVF_DUMP_AEC(FIXEDBEAMSGATING, 83, UINT8, 1),
    {"SPECIAL_CMD_AEC_FILTER_LENGTH", XVF_RESID_AEC, 93, DumpType::INT32, 1},
    // RESID 35 audio manager / I2S
    XVF_DUMP_AM("AUDIO_MGR_MIC_GAIN", 0, FLOAT, 1),
    XVF_DUMP_AM("AUDIO_MGR_REF_GAIN", 1, FLOAT, 1),
    XVF_DUMP_AM("AUDIO_MGR_CURRENT_IDLE_TIME", 2, INT32, 1),
    XVF_DUMP_AM("AUDIO_MGR_MIN_IDLE_TIME", 3, INT32, 1),
    XVF_DUMP_AM("MAX_CONTROL_TIME", 5, INT32, 1),
    XVF_DUMP_AM("I2S_CURRENT_IDLE_TIME", 7, INT32, 1),
    XVF_DUMP_AM("I2S_MIN_IDLE_TIME", 8, INT32, 1),
    XVF_DUMP_AM("I2S_INPUT_PACKED", 10, UINT8, 1),
    XVF_DUMP_AM("AUDIO_MGR_SELECTED_AZIMUTHS", 11, FLOAT, 2),
    XVF_DUMP_AM("AUDIO_MGR_SELECTED_CHANNELS", 12, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_PACKED", 13, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_UPSAMPLE", 14, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_L", 15, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_L_PK0", 16, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_L_PK1", 17, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_L_PK2", 18, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_R", 19, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_R_PK0", 20, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_R_PK1", 21, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_R_PK2", 22, UINT8, 2),
    XVF_DUMP_AM("AUDIO_MGR_OP_ALL", 23, UINT8, 12),
    XVF_DUMP_AM("I2S_INACTIVE", 24, UINT8, 1),
    XVF_DUMP_AM("AUDIO_MGR_FAR_END_DSP_ENABLE", 25, UINT8, 1),
    XVF_DUMP_AM("AUDIO_MGR_SYS_DELAY", 26, INT32, 1),
    XVF_DUMP_AM("I2S_DAC_DSP_ENABLE", 27, UINT8, 1),
    // RESID 36 GPI
    {"GPI_READ_VALUES", 36, 0, DumpType::UINT8, 3},
    {"GPI_INDEX", 36, 1, DumpType::UINT8, 1},
    {"GPI_EVENT_CONFIG", 36, 2, DumpType::UINT8, 1},
    {"GPI_ACTIVE_LEVEL", 36, 3, DumpType::UINT8, 1},
    {"GPI_VALUE", 36, 4, DumpType::UINT8, 1},
    {"GPI_EVENT_PENDING", 36, 5, DumpType::UINT8, 1},
    {"GPI_VALUE_ALL", 36, 6, DumpType::UINT32, 1},
    {"GPI_EVENT_PENDING_ALL", 36, 7, DumpType::UINT32, 1},
    // RESID 48 application / build metadata (CHAR rows capped at 30 B)
    {"VERSION", 48, 0, DumpType::UINT8, 3},
    {"BLD_MSG", 48, 1, DumpType::CHAR, 30},
    {"BLD_HOST", 48, 2, DumpType::CHAR, 30},
    {"BLD_REPO_HASH", 48, 3, DumpType::CHAR, 30},
    {"BLD_MODIFIED", 48, 4, DumpType::CHAR, 6},
    {"BOOT_STATUS", 48, 5, DumpType::CHAR, 3},
    {"TEST_CORE_BURN", 48, 6, DumpType::UINT8, 1},
    {"USB_BIT_DEPTH", 48, 8, DumpType::UINT8, 2},
    // RESID 49 PLL
    {"PLL_LOCK_STATUS", 49, 0, DumpType::INT32, 1},
    // RESID 240 DFU
    {"DFU_GETSTATUS", XVF_RESID_DFU_CONTROLLER, 3, DumpType::UINT8, 5},
    {"DFU_GETSTATE", XVF_RESID_DFU_CONTROLLER, 5, DumpType::UINT8, 1},
    {"DFU_TRANSFERBLOCK", XVF_RESID_DFU_CONTROLLER, 65, DumpType::UINT8, 2},
    {"DFU_GETVERSION", XVF_RESID_DFU_CONTROLLER, XVF_CMD_DFU_GETVERSION,
     DumpType::UINT8, 3},
    // RESID 241 configuration telemetry
    {"CONFIGURATION_VNR_VALUE", 241, 0, DumpType::UINT8, 1},
};

size_t pipecat_xvf_dump_count() {
  return sizeof(kDumpEntries) / sizeof(kDumpEntries[0]);
}

// Live telemetry rows (t_d355a513): values that move on their own between two
// back-to-back dumps of an untouched chip (measured: 3 dumps 12 s apart on
// bench + theater, 10-10 02:30). /xvf/dump lists them under "volatile" and
// keeps them OUT of dsp_fingerprint, so the fingerprint names the chip's
// CONFIGURATION state.
static const char *const kDumpVolatile[] = {
    "PP_AGCGAIN",
    "PP_CURRENT_IDLE_TIME",
    "PP_MIN_IDLE_TIME",
    "AEC_AECPATHCHANGE",
    "AEC_AECCONVERGED",
    "AEC_RT60",
    "AEC_AZIMUTH_VALUES",
    "AEC_CURRENT_IDLE_TIME",
    "AEC_MIN_IDLE_TIME",
    "AEC_SPENERGY_VALUES",
    "AUDIO_MGR_CURRENT_IDLE_TIME",
    "AUDIO_MGR_MIN_IDLE_TIME",
    "MAX_CONTROL_TIME",
    "I2S_CURRENT_IDLE_TIME",
    "I2S_MIN_IDLE_TIME",
    "AUDIO_MGR_SELECTED_AZIMUTHS",
    "DOA_VALUE",
    "GPI_READ_VALUES",
    "GPI_VALUE",
    "GPI_EVENT_PENDING",
    "GPI_VALUE_ALL",
    "GPI_EVENT_PENDING_ALL",
};

bool pipecat_xvf_dump_row_volatile(size_t index) {
  if (index >= pipecat_xvf_dump_count()) {
    return false;
  }
  for (const char *name : kDumpVolatile) {
    if (strcmp(name, kDumpEntries[index].name) == 0) {
      return true;
    }
  }
  return false;
}

const char *pipecat_xvf_dump_row_name(size_t index) {
  return index < pipecat_xvf_dump_count() ? kDumpEntries[index].name : nullptr;
}

// Render row `index` as `"NAME":{"resid":R,"cmd":C,"v":<value|[..]>}` or
// `"NAME":{"resid":R,"cmd":C,"err":"<esp err>"}` into out. Returns false when
// index is out of range or out is too small.
bool pipecat_xvf_dump_row(size_t index, char *out, size_t out_len) {
  if (index >= pipecat_xvf_dump_count() || out == nullptr || out_len == 0) {
    return false;
  }
  const DumpEntry &e = kDumpEntries[index];
  size_t elem = 1;
  switch (e.type) {
    case DumpType::FLOAT:
    case DumpType::INT32:
    case DumpType::UINT32:
      elem = 4;
      break;
    case DumpType::UINT16:
      elem = 2;
      break;
    default:
      elem = 1;
      break;
  }
  const size_t len = elem * e.count;
  uint8_t payload[XVF_READ_MAX_PAYLOAD] = {};
  esp_err_t ret = len > sizeof(payload) ? ESP_ERR_INVALID_SIZE
                  : !xvf3800_present
                      ? ESP_ERR_NOT_SUPPORTED
                      : xvf_read_bytes(e.resid, e.cmd, payload, len);
  // One retry on a bus timeout (t_d355a513): 3 dumps 12 s apart showed 1-2
  // random rows/dump timing out (LED-task contention on the shared bus), which
  // would flip dsp_fingerprint on noise. A real unsupported row is not a
  // timeout and is reported on the first try.
  if (ret == ESP_ERR_TIMEOUT) {
    vTaskDelay(pdMS_TO_TICKS(5));
    ret = xvf_read_bytes(e.resid, e.cmd, payload, len);
  }
  int used = snprintf(out, out_len, "\"%s\":{\"resid\":%u,\"cmd\":%u,", e.name,
                      (unsigned)e.resid, (unsigned)e.cmd);
  if (used < 0 || static_cast<size_t>(used) >= out_len) {
    return false;
  }
  if (ret != ESP_OK) {
    used += snprintf(out + used, out_len - used, "\"err\":\"%s\"}",
                     esp_err_to_name(ret));
    return used > 0 && static_cast<size_t>(used) < out_len;
  }
  if (e.type == DumpType::CHAR) {
    // Build strings are NUL-padded ASCII; stop at the first NUL and escape
    // anything that would break JSON.
    used += snprintf(out + used, out_len - used, "\"v\":\"");
    for (size_t i = 0; i < len && payload[i] != 0 && used > 0 &&
                       static_cast<size_t>(used) + 2 < out_len;
         i++) {
      char c = static_cast<char>(payload[i]);
      if (c == '"' || c == '\\') {
        out[used++] = '\\';
        out[used++] = c;
      } else if (c < 0x20 || c > 0x7e) {
        out[used++] = '?';
      } else {
        out[used++] = c;
      }
    }
    if (static_cast<size_t>(used) + 3 >= out_len) {
      return false;
    }
    out[used++] = '"';
    out[used++] = '}';
    out[used] = 0;
    return true;
  }
  used +=
      snprintf(out + used, out_len - used, "\"v\":%s", e.count > 1 ? "[" : "");
  for (size_t i = 0;
       i < e.count && used > 0 && static_cast<size_t>(used) < out_len; i++) {
    const char *sep = i + 1 < e.count ? "," : "";
    const uint8_t *p = payload + i * elem;
    switch (e.type) {
      case DumpType::FLOAT: {
        uint32_t bits = load_le32(p);
        float f = 0.0f;
        memcpy(&f, &bits, sizeof(f));
        used +=
            std::isfinite(f)
                ? snprintf(out + used, out_len - used, "%.9g%s", (double)f, sep)
                : snprintf(out + used, out_len - used, "null%s", sep);
        break;
      }
      case DumpType::INT32:
        used += snprintf(out + used, out_len - used, "%ld%s",
                         (long)static_cast<int32_t>(load_le32(p)), sep);
        break;
      case DumpType::UINT32:
        used += snprintf(out + used, out_len - used, "%lu%s",
                         (unsigned long)load_le32(p), sep);
        break;
      case DumpType::UINT16:
        used += snprintf(out + used, out_len - used, "%u%s",
                         (unsigned)(p[0] | (p[1] << 8)), sep);
        break;
      default:
        used +=
            snprintf(out + used, out_len - used, "%u%s", (unsigned)p[0], sep);
        break;
    }
  }
  if (used > 0 && static_cast<size_t>(used) < out_len) {
    used += snprintf(out + used, out_len - used, "%s}", e.count > 1 ? "]" : "");
  }
  return used > 0 && static_cast<size_t>(used) < out_len;
}

#if PIPECAT_XVF_AEC_FILTER
// AEC filter-coefficient read (t_c1bfa4f6). Sequence + rationale live in
// xvf_aec_filter.h. The ONLY writes are the XMOS read-sequence selectors
// (FAR_MIC_INDEX, COEFF_START_OFFSET) and the ABORT reset; no coefficient,
// tune param or NVS key is ever written.
static int aec_filter_write_i32(void *, uint8_t cmd, const int32_t *values,
                                size_t count) {
  uint8_t payload[2 * sizeof(int32_t)] = {};
  if (count == 0 || count > 2) {
    return ESP_ERR_INVALID_ARG;
  }
  for (size_t i = 0; i < count; i++) {
    store_le32(&payload[i * sizeof(int32_t)], static_cast<uint32_t>(values[i]));
  }
  return xvf_write_bytes(XVF_RESID_AEC, cmd, payload, count * sizeof(int32_t));
}

static int aec_filter_read_bytes(void *, uint8_t cmd, uint8_t *out,
                                 size_t len) {
  return xvf_read_bytes(XVF_RESID_AEC, cmd, out, len);
}

static int64_t aec_filter_now_us(void *) {
  return esp_timer_get_time();
}

static void aec_filter_yield(void *) {
  vTaskDelay(1);
}

esp_err_t pipecat_xvf_read_aec_filter(int32_t far, int32_t mic, float *out,
                                      size_t out_capacity,
                                      XvfAecFilterResult *result) {
  if (out == nullptr || result == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  if (!xvf3800_present) {
    return ESP_ERR_NOT_SUPPORTED;
  }
  static const XvfAecFilterOps ops = {nullptr, aec_filter_write_i32,
                                      aec_filter_read_bytes, aec_filter_now_us,
                                      aec_filter_yield};
  *result = xvf_aec_filter_read(&ops, far, mic, out, out_capacity,
                                PIPECAT_XVF_AEC_FILTER_BUDGET_US);
  ESP_LOGI(LOG_TAG,
           "XVF AEC filter read far=%ld mic=%ld: %s len=%lu pages=%lu%s",
           (long)far, (long)mic, xvf_aec_filter_status_name(result->status),
           (unsigned long)result->length, (unsigned long)result->pages,
           result->aborted ? " (aborted)" : "");
  return ESP_OK;
}
#endif  // PIPECAT_XVF_AEC_FILTER

static int azimuth_to_led(float radians) {
  float degrees = radians * 180.0f / PI_F;
  int led = static_cast<int>(roundf(degrees / 30.0f));
  if (led < 0) {
    led += 12;
  }
  return led % 12;
}

// Write all 12 LEDs in one GPO transaction. rgb[i] is 0x00RRGGBB; the ring
// wants per-LED [B, G, R, 0x00]. This needs a 51-byte I2C write (3 header + 48
// payload), which exceeds xvf_write_bytes()'s 29-byte cap, so it has its own
// buffer. Ported from ESPHome respeaker_xvf3800::set_led_ring (GPO resid 20,
// cmd 18).
static esp_err_t xvf_write_led_ring(const uint32_t rgb[XVF_LED_COUNT]) {
  if (xvf3800 == nullptr) {
    return ESP_ERR_INVALID_STATE;
  }
  uint8_t payload[3 + XVF_LED_COUNT * 4];
  payload[0] = XVF_RESID_GPO;
  payload[1] = XVF_CMD_GPO_LED_RING_VALUE;
  payload[2] = XVF_LED_COUNT * 4;  // 48 data bytes
  for (int i = 0; i < XVF_LED_COUNT; i++) {
    uint32_t c = rgb[i];
    payload[3 + i * 4 + 0] = static_cast<uint8_t>(c & 0xFF);          // B
    payload[3 + i * 4 + 1] = static_cast<uint8_t>((c >> 8) & 0xFF);   // G
    payload[3 + i * 4 + 2] = static_cast<uint8_t>((c >> 16) & 0xFF);  // R
    payload[3 + i * 4 + 3] = 0x00;  // W/unused
  }
  esp_err_t ret = i2c_master_transmit(xvf3800, payload, sizeof(payload),
                                      pdMS_TO_TICKS(XVF_CONTROL_TIMEOUT_MS));
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "LED ring write failed: %s", esp_err_to_name(ret));
    note_bus_error(XVF_RESID_GPO, XVF_CMD_GPO_LED_RING_VALUE, ret);
  }
  return ret;
}

// Fill the whole ring with one packed 0x00RRGGBB color.
static esp_err_t xvf_led_fill(uint32_t rgb) {
  uint32_t ring[XVF_LED_COUNT];
  for (int i = 0; i < XVF_LED_COUNT; i++) {
    ring[i] = rgb;
  }
  return xvf_write_led_ring(ring);
}

// The chip side of LedRing (led_ring.h).
struct XvfRingIo {
  bool write_ring(const uint32_t *rgb) {
    return xvf_write_led_ring(rgb) == ESP_OK;
  }
  bool read_ring(uint32_t *rgb) {
    uint8_t resp[1 + XVF_LED_COUNT * 4] = {};
    if (xvf_read_into(XVF_RESID_GPO, XVF_CMD_GPO_LED_RING_VALUE, resp,
                      sizeof(resp) - 1) != ESP_OK) {
      return false;
    }
    for (int i = 0; i < XVF_LED_COUNT; i++) {
      rgb[i] = load_le32(&resp[1 + i * 4]);  // [B, G, R, 0] = 0x00RRGGBB
    }
    return true;
  }
  bool read_effect(uint8_t *effect) {
    return xvf_read_bytes(XVF_RESID_GPO, XVF_CMD_GPO_LED_EFFECT, effect, 1) ==
           ESP_OK;
  }
  bool write_effect(uint8_t effect) {
    return xvf_write_uint8(XVF_RESID_GPO, XVF_CMD_GPO_LED_EFFECT, effect) ==
           ESP_OK;
  }
  bool write_power(bool on) {
    return xvf_write_u8_pair(XVF_RESID_GPO, XVF_CMD_GPO_WRITE_VALUE,
                             XVF_GPO_LED_POWER_PIN, on ? 1 : 0) == ESP_OK;
  }
  bool read_power(bool *on) {
    uint8_t pins[5] = {};
    if (xvf_read_bytes(XVF_RESID_GPO, XVF_CMD_GPO_READ_VALUES, pins,
                       sizeof(pins)) != ESP_OK) {
      return false;
    }
    *on = pins[XVF_GPO_LED_POWER_INDEX] != 0;
    return true;
  }
  void event(LedEvent kind, uint8_t a, uint32_t want, uint32_t got) {
    ring_event(kind, a, want, got);
  }
};
static XvfRingIo s_ring_io;
static LedRing<XvfRingIo> s_ring(s_ring_io, s_ring_counters);
static bool s_ring_verify_due = false;  // LED task only

static void led_ring_submit(const uint32_t rgb[XVF_LED_COUNT]) {
  s_ring_verify_due = s_ring.step(s_led_ring_mode.load(), rgb, uptime_ms(),
                                  s_ring_inject.exchange(LedInject::NONE));
}

// --- LED state machine (ported behavior from ESPHome respeaker_xvf3800)
// -------- Drives the ring from the device's own state signals. Wake is
// SERVER-side in Track-B, so "listening" here is inferred from mic activity +
// the server's wake-ack sound arriving; "speaking" from is_playing. Colors
// follow the HA Voice PE convention. All scaled by s_led_brightness (runtime,
// NVS-persisted).
enum LedState {
  LED_OFF = 0,    // no WebRTC peer -> ring dark
  LED_IDLE,       // connected, quiet -> dim cyan breathing
  LED_LISTENING,  // recent mic energy -> solid cyan
  LED_SPEAKING,   // reply audio playing -> green breathing
  LED_THINKING,   // server processing the command -> flowing rainbow
  LED_WAITING,    // wake fired, waiting for command -> purple beam at talker
  // conversation mode, mic streaming -> white breathing
  LED_CONVERSATION,
};

static LedState g_led_state = LED_OFF;

// LedState -> the documented led_state readback code (main.h). LISTENING is
// rendered like WAITING and is never chosen by pipecat_led_step() today.
static uint8_t led_state_code(LedState st) {
  switch (st) {
    case LED_IDLE:
      return PIPECAT_LED_STATE_IDLE;
    case LED_LISTENING:
    case LED_WAITING:
      return PIPECAT_LED_STATE_WAITING;
    case LED_THINKING:
      return PIPECAT_LED_STATE_THINKING;
    case LED_SPEAKING:
      return PIPECAT_LED_STATE_SPEAKING;
    case LED_CONVERSATION:
      return PIPECAT_LED_STATE_CONVERSATION;
    case LED_OFF:
    default:
      return PIPECAT_LED_STATE_OFF;
  }
}

// --- Server-driven LED phase (Stage 2b) --------------------------------------
// The server (ACE-AI) sends the authoritative voice-assistant phase over the
// RTVI data channel (wake fired / thinking / speaking / idle), exactly like the
// old ESPHome firmware used voice_assistant_phase. This is the source of truth;
// mic-energy inference is only a fallback when no server phase has arrived.
// A phase is honored for LED_PHASE_TTL_MS after it's received, then we fall
// back to device-local inference (so a dropped "idle" message can't stick
// forever).
enum ServerPhase {
  PHASE_NONE = 0,  // no server signal -> device-local inference
  PHASE_IDLE,      // server says idle (waiting for wake) -> rainbow, no flicker
  PHASE_WAITING,   // wake fired -> purple beam at the wake direction
  PHASE_THINKING,  // processing -> flowing rainbow
  PHASE_SPEAKING,  // replying -> green comet
  // conversation mode -> white breathing (no TTL)
  PHASE_CONVERSATION,
};
static_assert(PHASE_IDLE == PIPECAT_LED_PHASE_IDLE &&
                  PHASE_WAITING == PIPECAT_LED_PHASE_WAITING &&
                  PHASE_THINKING == PIPECAT_LED_PHASE_THINKING &&
                  PHASE_SPEAKING == PIPECAT_LED_PHASE_SPEAKING &&
                  PHASE_CONVERSATION == PIPECAT_LED_PHASE_CONVERSATION,
              "ServerPhase must match PipecatLedPhase");
static_assert(PHASE_IDLE == LED_PH_IDLE && PHASE_WAITING == LED_PH_WAITING &&
                  PHASE_THINKING == LED_PH_THINKING &&
                  PHASE_SPEAKING == LED_PH_SPEAKING &&
                  PHASE_CONVERSATION == LED_PH_CONVERSATION,
              "ServerPhase must match led_phase.h");
static std::atomic<int> g_server_phase{PHASE_NONE};
static std::atomic<uint32_t> g_server_phase_ms{
    0};  // millis() of last phase msg
// TTL (LED_PHASE_TTL_MS, led_phase.h): server sends idle explicitly, so a long
// TTL is safe; the fallback only matters if the data channel dies mid-turn.

// Called from the RTVI data-channel callbacks (rtvi_callbacks.cpp) to set the
// authoritative phase. Thread-safe (atomics); the LED render loop reads it.
extern "C" void pipecat_led_set_phase(int phase) {
  g_server_phase.store(phase);
  g_server_phase_ms.store((uint32_t)(esp_timer_get_time() / 1000));
  ESP_LOGI(LOG_TAG, "LED phase <- server: %d", phase);
}

// Standard RTVI bot-speaking events (rtvi_callbacks.cpp): same as
// pipecat_led_set_phase, except they never overwrite CONVERSATION.
extern "C" void pipecat_led_set_bot_phase(int phase) {
  int cur = g_server_phase.load();
  int next = led_phase_on_bot_event(cur, phase);
  if (next == cur && cur == PHASE_CONVERSATION)
    return;
  pipecat_led_set_phase(next);
}

// HSV->RGB (h in [0,360), s/v in [0,1]) -> packed 0x00RRGGBB. Ported from the
// ESPHome firmware's hsv_to_rgb used by the flowing-rainbow effect.
static uint32_t led_hsv(float h, float s, float v) {
  float c = v * s;
  float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
  float m = v - c;
  float r = 0, g = 0, b = 0;
  if (h < 60) {
    r = c;
    g = x;
    b = 0;
  } else if (h < 120) {
    r = x;
    g = c;
    b = 0;
  } else if (h < 180) {
    r = 0;
    g = c;
    b = x;
  } else if (h < 240) {
    r = 0;
    g = x;
    b = c;
  } else if (h < 300) {
    r = x;
    g = 0;
    b = c;
  } else {
    r = c;
    g = 0;
    b = x;
  }
  uint8_t rr = static_cast<uint8_t>((r + m) * 255.0f);
  uint8_t gg = static_cast<uint8_t>((g + m) * 255.0f);
  uint8_t bb = static_cast<uint8_t>((b + m) * 255.0f);
  return (static_cast<uint32_t>(rr) << 16) | (static_cast<uint32_t>(gg) << 8) |
         bb;
}

// Render the current LED state to the ring, using the ESPHome effect set:
//   IDLE      -> flowing rainbow (each LED hue-offset, whole ring rotating)
//   LISTENING -> led_beam (a smooth bright dot pointing at the talker) + cyan
//   base SPEAKING  -> comet_ccw (a bright head with a fading tail, rotating)
//   OFF       -> dark
// beam_led = -1 for none, else the LED index (0..11) at the active talker.
static void led_render(LedState state, int beam_led) {
#if !PIPECAT_LED_ENABLE
  (void)state;
  (void)beam_led;
  return;
#else
  if (!xvf3800_present) {
    return;
  }
  const float bmax =
      s_led_brightness.load() / 255.0f;  // 0..1 master brightness (runtime)
  static float rainbow_hue = 0.0f;       // rotating rainbow offset
  static float comet_pos = 0.0f;         // rotating comet head

  uint32_t ring[XVF_LED_COUNT] = {0};
  switch (state) {
    case LED_OFF:
      // all zero
      break;
    case LED_THINKING:
    case LED_IDLE: {
      // Flowing rainbow: 12 evenly-spaced hues, whole wheel rotating.
      // THINKING spins faster than IDLE for a more "working" feel.
      rainbow_hue += (state == LED_THINKING) ? 9.0f : 3.0f;  // deg per tick
      if (rainbow_hue >= 360.0f)
        rainbow_hue -= 360.0f;
      const float step = 360.0f / XVF_LED_COUNT;
      float h = rainbow_hue;
      for (int i = 0; i < XVF_LED_COUNT; i++) {
        ring[i] = led_hsv(h, 1.0f, bmax);  // rainbow at full brightness
        h += step;
        if (h >= 360.0f)
          h -= 360.0f;
      }
      break;
    }
    case LED_WAITING:
    case LED_LISTENING: {
      // Smooth beam dot (led_beam): bright at the talker LED, linear falloff,
      // over a dim purple base so the ring is clearly "awake". The center is
      // EASED toward the target LED (not snapped) so the purple dot floats
      // around the ring the way the ESPHome led_beam effect did, instead of
      // abruptly jumping to the new direction.
      const int fade = 3;
      static float beam_center = -1.0f;  // persists across ticks for easing
      if (beam_led >= 0) {
        float target = (float)((beam_led + 5) % XVF_LED_COUNT);
        if (beam_center < 0.0f) {
          beam_center = target;  // first acquisition: snap (no prior position)
        } else {
          // Ease toward target along the SHORTEST path around the 12-LED ring.
          float d = target - beam_center;
          if (d > XVF_LED_COUNT / 2.0f)
            d -= XVF_LED_COUNT;
          if (d < -XVF_LED_COUNT / 2.0f)
            d += XVF_LED_COUNT;
          beam_center += d * 0.25f;  // 25% per tick -> smooth float, ~5 ticks
          if (beam_center < 0.0f)
            beam_center += XVF_LED_COUNT;
          if (beam_center >= XVF_LED_COUNT)
            beam_center -= XVF_LED_COUNT;
        }
      }
      float center = (beam_led >= 0) ? beam_center : 0.0f;
      for (int i = 0; i < XVF_LED_COUNT; i++) {
        uint32_t base = led_hsv(275.0f, 1.0f, bmax * 0.25f);  // dim purple base
        if (beam_led >= 0) {
          float dist = fabsf(i - center);
          if (dist > XVF_LED_COUNT / 2.0f)
            dist = XVF_LED_COUNT - dist;
          float f = 1.0f - (dist / (fade + 1.0f));
          if (f > 0.0f) {
            uint32_t dot =
                led_hsv(275.0f, 1.0f, bmax * f);  // purple beam at talker
            base = dot;
          }
        }
        ring[i] = base;
      }
      break;
    }
    case LED_CONVERSATION: {
      // Soft white ring, slow breath: the "mic is streaming" signal.
      static uint32_t breath_tick = 0;
      uint32_t white =
          led_hsv(0.0f, 0.0f, bmax * led_conversation_level(breath_tick++));
      for (int i = 0; i < XVF_LED_COUNT; i++) {
        ring[i] = white;
      }
      break;
    }
    case LED_SPEAKING: {
      // comet_ccw: a bright green head with a fading tail sweeping the ring.
      comet_pos += 0.6f;  // LEDs per tick
      if (comet_pos >= XVF_LED_COUNT)
        comet_pos -= XVF_LED_COUNT;
      int head = (int)comet_pos;
      const int tail = 4;
      ring[head % XVF_LED_COUNT] = led_hsv(140.0f, 1.0f, bmax);  // green head
      for (int i = 1; i <= tail; i++) {
        float tf = 1.0f - (float)i / (tail + 1);
        int idx = (head + i) % XVF_LED_COUNT;  // ccw tail
        ring[idx] = led_hsv(140.0f, 1.0f, bmax * tf);
      }
      break;
    }
  }
  led_ring_submit(ring);
#endif
}

static void configure_xvf3800_dsp_profile() {
  if (!xvf3800_present) {
    return;
  }

  uint32_t ok = 0;
  uint32_t total = 0;
  auto record = [&ok, &total](esp_err_t ret) {
    total++;
    if (ret == ESP_OK) {
      ok++;
    }
  };

  // ASR audio routing (ported from ESPHome respeaker_xvf3800 "Phase 2c
  // PERMANENT FIX", proven 2026-06-09 with a 6/6-vs-0/4 word-recall A/B). The
  // ESP32 mono path reads I2S channel 0 (LEFT slot). The XVF3800 has two
  // relevant output categories:
  //   category 6 (PROCESSED / voice-comm) -> runs the conferencing
  //   post-processor
  //     (aggressive NS + de-reverb) which SPECTRALLY GUTS speech for ASR. This
  //     is what we shipped before, and it garbled STT ("what time is it" -> "a
  //     20").
  //   category 7 (ASR)  -> the clean post-beamformer autoselect output, no
  //     suppression, which is what Parakeet/Riva is trained on.
  // Put category-7 (ASR) auto-select on the LEFT slot so STT gets the clean
  // beam, and engage AEC ASR-mode. XVF params are volatile (reset on XMOS
  // power-cycle / DFU), so this re-applies on every boot, exactly like the
  // ESPHome component.
#if PIPECAT_DUAL_STREAM
  // Both independent 16 kHz lanes must be upsampled onto the 48 kHz I2S slots.
  record(xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_UPSAMPLE,
                           1, 1));
#endif
  record(xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_L,
                           XVF_AUDIO_CATEGORY_ASR,
                           XVF_AUDIO_SOURCE_AUTO_SELECT));
#if PIPECAT_DUAL_STREAM
  record(xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_R,
                           XVF_AUDIO_CATEGORY_PROCESSED,
                           XVF_AUDIO_SOURCE_AUTO_SELECT));
#else
  record(xvf_write_u8_pair(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_OP_R,
                           XVF_AUDIO_CATEGORY_ASR,
                           XVF_AUDIO_SOURCE_AUTO_SELECT));
#endif

  // Speaker/far-end reference gain. Seeed's sample default is 8.0 (linear,
  // ≈ +18 dB) which OVERDRIVES the analog output stage — the 2026-07-09
  // crackle hunt proved it by ear + stats (delivery clean, crackle scaled
  // with level, gone at ref_gain=1.0 + DAC −6dB). Keep at 1.0.
  record(
      xvf_write_float(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_REF_GAIN, 1.0f));
  record(xvf_write_float(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_MIC_GAIN,
                         PIPECAT_MIC_GAIN));
  // AEC far-end/mic alignment. 12 (the old value) was never measured; the
  // 2026-10-04 kitchen sweep (t_bfdf7151, golden cd45607) found the AEC
  // never converged at 12 (AECCONVERGED 0/64 playback polls, clean-lane echo
  // RMS p50/p95 144/1329) and converged 62/62 at -30 (echo 30/200, 6.6x lower
  // p95). -32 is the XMOS default; -30 is the measured minimum. Same value as
  // the kTuneEntries sys_delay default above (test-pinned lockstep).
  record(
      xvf_write_int32(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_SYS_DELAY, -30));

  // Keep adaptive beamforming/AEC active and align the far-end reference gain
  // with the host playback path. Per-build override is useful when speaker
  // attenuation changes between bench and kitchen enclosures.
  // ASROUTONOFF=1: engage ASR-mode output (bypass the conferencing post-proc),
  // the mate to the category-7 LEFT-slot routing above. Was 0 (OFF) before,
  // which fed suppressed audio to STT and caused the garbling.
  record(xvf_write_int32(XVF_RESID_AEC, XVF_CMD_AEC_ASROUTONOFF, 1));
  record(xvf_write_int32(XVF_RESID_AEC, XVF_CMD_AEC_FIXEDBEAMSONOFF, 0));
  record(xvf_write_int32(XVF_RESID_AEC, XVF_CMD_AEC_HPFONOFF, 2));
  record(xvf_write_float(XVF_RESID_AEC, XVF_CMD_AEC_FAR_EXTGAIN,
                         PIPECAT_AEC_FAR_EXTGAIN_DB));

  // Enable the production post-processor: AGC, limiter, echo suppression,
  // non-linear echo attenuation, and conservative noise floors from XMOS docs.
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_AGCGAIN, 2.0f));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_AGCMAXGAIN, 64.0f));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_AGCDESIREDLEVEL,
                         PIPECAT_AGC_DESIRED_LEVEL));
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_AGCONOFF, 1));
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_LIMITONOFF, 1));
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_ECHOONOFF, 1));
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_NLATTENONOFF, 1));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_MIN_NS, 0.15f));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_MIN_NN, 0.51f));
  // The official XVF3800 range is 0..5 or 10..15. Keep the baked fallback at
  // the highest valid double-talk preference; NVS/reconciler state overlays it.
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_DTSENSITIVE, 15));
  record(xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_ATTNS_MODE, 1));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_ATTNS_NOMINAL, 1.0f));
  record(xvf_write_float(XVF_RESID_PP, XVF_CMD_PP_ATTNS_SLOPE, 1.0f));

  ESP_LOGI(LOG_TAG,
           "XVF3800 DSP profile: %lu/%lu control writes acked "
           "(processed auto-beam, AEC, AGC on, limiter, no Wi-Fi PS; "
           "far_extgain=%.1fdB agc_desired_level=%.5f)",
           (unsigned long)ok, (unsigned long)total,
           (double)PIPECAT_AEC_FAR_EXTGAIN_DB,
           (double)PIPECAT_AGC_DESIRED_LEVEL);

#if PIPECAT_LED_ENABLE && PIPECAT_LED_BOOT_SPLASH
  // Boot rainbow splash: run the flowing-rainbow effect for a few seconds at
  // startup so "turning on" is clearly visible (matches ESPHome boot behavior).
  if (xvf3800_present) {
    s_led_state.store(PIPECAT_LED_STATE_BOOT);
    // The chip keeps its pins over an ESP32 restart, so led_ring_mode 2 may
    // have left the ring without power.
    s_ring_io.write_power(true);
    const float bmax =
        s_led_brightness.load() / 255.0f;  // persisted level, loaded above
    const float step = 360.0f / XVF_LED_COUNT;
    float hue = 0.0f;
    for (int frame = 0; frame < 90; frame++) {  // ~90 * 40ms = 3.6s
      uint32_t ring[XVF_LED_COUNT] = {0};
      float h = hue;
      for (int i = 0; i < XVF_LED_COUNT; i++) {
        ring[i] = led_hsv(h, 1.0f, bmax);
        h += step;
        if (h >= 360.0f)
          h -= 360.0f;
      }
      xvf_write_led_ring(ring);
      hue += 6.0f;
      if (hue >= 360.0f)
        hue -= 360.0f;
      vTaskDelay(pdMS_TO_TICKS(40));
    }
    xvf_led_fill(0x000000);
    s_led_state.store(PIPECAT_LED_STATE_OFF);
    ESP_LOGI(LOG_TAG, "LED boot splash: rainbow done");
  }
#endif

#if PIPECAT_LED_SELFTEST
  // One-shot (or looping) LED-ring confirmation: cycle R -> G -> B -> dim-white
  // so we can (a) confirm the ring is XMOS-wired on this board and (b) verify
  // the byte->channel mapping visually. Gated OFF by default;
  // -DPIPECAT_LED_SELFTEST=1 runs one cycle, =2 loops forever (easy for a human
  // to eyeball), then boots on.
  {
    const uint8_t b = s_led_brightness.load();
    const uint32_t seq[] = {
        (uint32_t)b << 16,                             // red
        (uint32_t)b << 8,                              // green
        (uint32_t)b,                                   // blue
        ((uint32_t)b << 16) | ((uint32_t)b << 8) | b,  // white
    };
    const char *names[] = {"RED", "GREEN", "BLUE", "WHITE"};
    int loops = (PIPECAT_LED_SELFTEST >= 2) ? 6 : 1;
    for (int rep = 0; rep < loops; rep++) {
      for (int i = 0; i < 4; i++) {
        esp_err_t r = xvf_led_fill(seq[i]);
        ESP_LOGI(LOG_TAG, "LED selftest: fill %s (0x%06lX) -> %s", names[i],
                 (unsigned long)seq[i], esp_err_to_name(r));
        vTaskDelay(pdMS_TO_TICKS(600));
      }
    }
    xvf_led_fill(0x000000);
    ESP_LOGI(LOG_TAG, "LED selftest: done (ring cleared)");
  }
#endif
}

static constexpr int XVF_BOOT_PROBE_ATTEMPTS = 40;
static constexpr int XVF_BOOT_PROBE_INTERVAL_MS = 250;

static void init_i2c_and_codec() {
  i2c_master_bus_config_t bus_cfg = {
      .i2c_port = I2C_NUM_0,
      .sda_io_num = PIN_I2C_SDA,
      .scl_io_num = PIN_I2C_SCL,
      .clk_source = I2C_CLK_SRC_DEFAULT,
      .glitch_ignore_cnt = 7,
      .intr_priority = 0,
      .trans_queue_depth = 0,
      .flags =
          {
              .enable_internal_pullup = 1,
          },
  };
  ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &i2c_bus));

  i2c_device_config_t codec_cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = AIC3104_ADDR,
      .scl_speed_hz = 100 * 1000,
      .scl_wait_us = 0,
      .flags =
          {
              .disable_ack_check = 0,
          },
  };
  ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &codec_cfg, &aic3104));

  // ESPHome's AIC3104 component uses these DAC volume registers for unmute.
  // The XMOS firmware owns the deeper codec clocking/routing setup.
  // DAC digital volume: 0x00 = 0 dB (loudest), each step = -0.5 dB attenuation.
  // Was 0x10 (-8 dB); 0x00 = 0 dB, ~8 dB louder. Env-tunable so speaker
  // loudness can be adjusted without a code change (PIPECAT_DAC_ATTEN =
  // register value).
  aic3104_write(AIC3104_PAGE_CTRL, 0x00);
  aic3104_write(AIC3104_LEFT_DAC_VOLUME, PIPECAT_DAC_ATTEN);
  aic3104_write(AIC3104_RIGHT_DAC_VOLUME, PIPECAT_DAC_ATTEN);

  // XVF3800 control port. If this probe fails, the XMOS DFU firmware is
  // missing -- no I2S clocks will ever appear and our slave-mode reads/writes
  // will hang at the watchdog timeout. Refusing to advance saves debugging
  // time.
  i2c_device_config_t xvf_cfg = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = XVF3800_ADDR,
      .scl_speed_hz = 100 * 1000,
      .scl_wait_us = 0,
      .flags =
          {
              .disable_ack_check = 0,
          },
  };
  ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &xvf_cfg, &xvf3800));

  // The XVF3800 boots its own firmware after power-up and can come up after
  // the ESP32 on a cold start (power-outage recovery, t_2e80e072). Retry the
  // probe for ~10 s instead of declaring it absent on the first miss. If it is
  // still absent the boot continues (OTA stays reachable) and the network
  // watchdog in main.cpp counts "XVF absent" as unhealthy and reboots.
  esp_err_t probe = ESP_FAIL;
  for (int attempt = 0; attempt < XVF_BOOT_PROBE_ATTEMPTS; attempt++) {
    probe = i2c_master_probe(i2c_bus, XVF3800_ADDR, pdMS_TO_TICKS(100));
    if (probe == ESP_OK) {
      if (attempt > 0) {
        ESP_LOGW(LOG_TAG, "XVF3800 answered on probe attempt %d", attempt + 1);
      }
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(XVF_BOOT_PROBE_INTERVAL_MS));
  }
  if (probe != ESP_OK) {
    ESP_LOGE(LOG_TAG,
             "XVF3800 not responding at 0x%02x: %s. "
             "DFU firmware likely not flashed -- I2S clocks will be absent.",
             XVF3800_ADDR, esp_err_to_name(probe));
    xvf3800_present = false;
    return;
  }
  xvf3800_present = true;

  // Read the XVF firmware version: DFU controller servicer resid 240 cmd 88
  // (GETVERSION), 3x uint8 MAJOR MINOR PATCH — the same properly-framed
  // transaction (write {resid, cmd|0x80, len+1}, read status byte + payload)
  // that the respeaker_xvf3800 ESPHome component uses, live-proven to report
  // 1.0.7 (formatBCE/Seeed I2S-master build) on the theater/kitchen boards.
  uint8_t ver[3] = {0, 0, 0};
  esp_err_t ver_ret = xvf_read_bytes(XVF_RESID_DFU_CONTROLLER,
                                     XVF_CMD_DFU_GETVERSION, ver, sizeof(ver));
  if (ver_ret == ESP_OK) {
    snprintf(s_xvf_version, sizeof(s_xvf_version), "%u.%u.%u", ver[0], ver[1],
             ver[2]);
    ESP_LOGI(LOG_TAG, "XVF3800 alive at 0x%02x, app firmware v%s", XVF3800_ADDR,
             s_xvf_version);
  } else {
    ESP_LOGW(LOG_TAG,
             "XVF3800 ack'd at 0x%02x but version read failed: %s. "
             "Continuing -- maybe vendor protocol mismatch.",
             XVF3800_ADDR, esp_err_to_name(ver_ret));
  }

  configure_xvf3800_dsp_profile();
}

static void init_i2s() {
  // The XVF3800 firmware (formatBCE/Seeed I2S-master v1.0.7) on the
  // theater/kitchen boards is the XMOS build that
  // acts as the I2S **MASTER** (it drives BCLK/WS off its own audio pipeline) —
  // exactly what the working respeaker_xvf3800 ESPHome component assumes
  // (`i2s_mode: secondary`, i.e. the ESP32 is the I2S secondary/slave). If the
  // ESP32 also drives the clock (ROLE_MASTER) both ends fight the bus and the
  // captured words come back bit-smeared/rail-pinned (28 shared bits between
  // consecutive samples, constant peak=0x8000) — NOT real mic audio. So the
  // ESP32 must be the I2S SLAVE and clock its reads off the XVF's BCLK/WS.
  i2s_chan_config_t chan_cfg = {
      .id = I2S_NUM_0,
      .role = I2S_ROLE_SLAVE,
      // Jitter headroom (2026-07-08): 12 descriptors x 511 frames ≈ 128ms of
      // DMA at 48k (was 8x240 ≈ 40ms). WebRTC delivers 20ms opus packets with
      // real network jitter; a 40ms ring ran dry on every late packet -> gaps
      // -> the "raspy streaming" Ace kept hearing. ESPHome ran buffer_duration
      // 100ms on this exact path. Paired with the silence pre-roll in
      // pipecat_audio_decode() which fills this ring before speech starts.
      .dma_desc_num = 12,
      .dma_frame_num = 511,
      .auto_clear_after_cb = true,
      .auto_clear_before_cb = false,
      .intr_priority = 0,
  };
  ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle, &rx_handle));

  i2s_std_config_t std_cfg = {
      .clk_cfg =
          {
              .sample_rate_hz = BOARD_I2S_SAMPLE_RATE,
              .clk_src = I2S_CLK_SRC_DEFAULT,
              .ext_clk_freq_hz = 0,
              .mclk_multiple = I2S_MCLK_MULTIPLE_256,
          },
      .slot_cfg =
          {
              .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
              .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
              .slot_mode = I2S_SLOT_MODE_STEREO,
              .slot_mask = I2S_STD_SLOT_BOTH,
              .ws_width = I2S_DATA_BIT_WIDTH_32BIT,
              .ws_pol = false,
              .bit_shift = true,
              .left_align = true,
              .big_endian = false,
              .bit_order_lsb = false,
          },
      .gpio_cfg =
          {
              .mclk = GPIO_NUM_NC,
              .bclk = PIN_I2S_BCLK,
              .ws = PIN_I2S_WS,
              .dout = PIN_I2S_DOUT,
              .din = PIN_I2S_DIN,
              .invert_flags =
                  {
                      .mclk_inv = false,
                      .bclk_inv = false,
                      .ws_inv = false,
                  },
          },
  };

  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_enable(tx_handle));
  ESP_ERROR_CHECK(i2s_channel_enable(rx_handle));
}

void pipecat_init_audio_capture() {
  // Restore the persisted LED level FIRST: init_i2c_and_codec() runs the boot
  // rainbow splash, and a 2 AM reboot must splash at the night level.
  led_brightness_load();
  led_ring_mode_load();
  led_idle_off_load();
  init_i2c_and_codec();
  init_i2s();
}

bool pipecat_xvf3800_present() {
  return xvf3800_present;
}

const char *pipecat_xvf3800_version() {
  return s_xvf_version;
}

static void update_is_playing(int16_t *in_buf, size_t in_samples) {
  bool any_set = false;
  for (size_t i = 0; i < in_samples; i++) {
    if (in_buf[i] != -1 && in_buf[i] != 0 && in_buf[i] != 1) {
      any_set = true;
      break;
    }
  }

  if (any_set) {
    silence_count = 0;
  } else {
    silence_count++;
  }

  if (silence_count >= PLAYBACK_SILENCE_FRAMES && is_playing) {
    is_playing = false;
  } else if (any_set && !is_playing) {
    is_playing = true;
  }
}

// --- Polyphase windowed-sinc 16k->48k interpolator (2026-07-08) -------------
// 24-tap Hamming-windowed sinc, fc=7kHz, polyphase 3x8. HEADROOM-SCALED
// (2026-07-09): the unity-gain taps had worst-case |sum| 49022 -> intersample
// peaks up to 36052 on 32767 input = hard CLIPPING on loud audio (the wake
// beep rasped worse after the FIR landed). Taps scaled by 0.668 (-3.5dB):
// worst-case now 32763 = mathematically clip-free. The -3.5dB is made up at
// the DAC (we run 0dB atten with headroom to spare).
static const int16_t kInterpFir[24] = {-130,  -38,   213,  555,  509,   -462,
                                       -2057, -2682, -315, 5640, 13153, 18419,
                                       18419, 13153, 5640, -315, -2682, -2057,
                                       -462,  509,   555,  213,  -38,   -130};

static void mono_16k_to_stereo_48k_32bit(int16_t *src, size_t src_samples,
                                         int32_t *dst) {
  // 8-sample input history carried across chunks so streaming boundaries are
  // seamless. hist[0] = oldest, hist[7] = newest.
  static int16_t hist[8] = {0};
  size_t out = 0;
  for (size_t i = 0; i < src_samples; i++) {
    // shift in the new sample
    for (int k = 0; k < 7; k++)
      hist[k] = hist[k + 1];
    hist[7] = src[i];
    for (int p = 0; p < UPSAMPLE_RATIO; p++) {
      int32_t acc = 0;
      // t indexes backwards in time: x[i-t] = hist[7-t]
      for (int t = 0; t < 8; t++) {
        acc += (int32_t)kInterpFir[3 * t + p] * (int32_t)hist[7 - t];
      }
      int32_t sample16 = acc >> 15;
      if (sample16 > 32767)
        sample16 = 32767;
      if (sample16 < -32768)
        sample16 = -32768;
      int32_t sample = sample16 << 16;
      dst[out++] = sample;
      dst[out++] = sample;
    }
  }
}

#if PIPECAT_DUAL_STREAM
static void stereo_48k_32bit_to_stereo_16k(int32_t *src, size_t src_samples,
                                           int16_t *dst) {
  size_t out = 0;
  for (size_t i = 0; i + 5 < src_samples && out < PCM_SAMPLES_PER_FRAME * 2;
       i += UPSAMPLE_RATIO * 2) {
    int32_t left = (src[i + 0] >> 16) + (src[i + 2] >> 16) + (src[i + 4] >> 16);
    int32_t right =
        (src[i + 1] >> 16) + (src[i + 3] >> 16) + (src[i + 5] >> 16);
    left /= UPSAMPLE_RATIO;
    right /= UPSAMPLE_RATIO;
    if (left > 32767)
      left = 32767;
    if (left < -32768)
      left = -32768;
    if (right > 32767)
      right = 32767;
    if (right < -32768)
      right = -32768;
    dst[out++] = static_cast<int16_t>(left);
    dst[out++] = static_cast<int16_t>(right);
  }
  while (out < PCM_SAMPLES_PER_FRAME * 2) {
    dst[out++] = 0;
  }
}
#endif

static void stereo_48k_32bit_to_mono_16k(int32_t *src, size_t src_frames,
                                         int16_t *dst) {
  // ANTI-ALIASED decimator (2026-07-08). The previous max-of-6 peak-picker
  // was a nonlinear envelope follower with ZERO anti-aliasing — it folded HF
  // energy into the voice band and smeared formants (far-field STT garble:
  // 'Egg clanker', 'out from one to 30'). Proper decimation: average the two
  // stereo slots per frame (the XVF ASR beam is on both), then a 6-tap boxcar
  // across the 3 input frames per output sample — a crude but LINEAR low-pass
  // at ~8kHz. 24-bit headroom: XVF samples are 32-bit with audio in the top
  // 16, so >>16 per sample then sum 6 and >>im into range.
  size_t out = 0;
  for (size_t i = 0;
       i + (UPSAMPLE_RATIO * 2 - 1) < src_frames && out < PCM_SAMPLES_PER_FRAME;
       i += UPSAMPLE_RATIO * 2) {
    int32_t acc = 0;
    for (size_t j = 0; j < UPSAMPLE_RATIO * 2; j++) {
      acc += src[i + j] >> 16;
    }
    int32_t avg = acc / (int32_t)(UPSAMPLE_RATIO * 2);
    if (avg > 32767)
      avg = 32767;
    if (avg < -32768)
      avg = -32768;
    dst[out++] = (int16_t)avg;
  }
  while (out < PCM_SAMPLES_PER_FRAME) {
    dst[out++] = 0;
  }
}

// ── 48->16 kHz decimator droop compensation (t_1ce88efe) ──────────────────
// Build-gated so the flash can be A/B'd against the same image with the knob
// off, and so a regression is one rebuild away from reverted. DEFAULT OFF
// (t_4f8fe707: built, never flashed, needs its own card); PIPECAT_DECIM_COMP=1
// builds it. Off = the live capture path, counters and /playback/stats body
// included.
#if PIPECAT_DECIM_COMP
#include "decim_comp.h"
// One state per CHANNEL: the dual-stream lane carries two DIFFERENT XVF
// categories (cat-7 clean on left, cat-6 suppressed on right, D-41), so a
// shared history would cross-talk them. The mono build uses _l only.
static decim_comp s_decim_comp_l;
static decim_comp s_decim_comp_r;
#endif
// Per-frame cost instrumentation. The audio publisher task does ONLY
// i2s_read + opus_encode + RTP send; anything added here can starve the RTP
// publisher (that exact failure caused server-side "No audio frame" timeouts
// and peer churn — see the NOTE at the opus_encode call). These counters make
// the cost a measured fact on /playback/stats instead of an assumption.
#if PIPECAT_DECIM_COMP
volatile uint32_t g_decim_comp_last_us = 0;
volatile uint32_t g_decim_comp_max_us = 0;
volatile uint32_t g_decim_comp_frames = 0;
volatile uint64_t g_decim_comp_total_us = 0;
#endif

static void fill_bench_tone(int16_t *dst, size_t samples) {
  static uint32_t phase = 0;
  for (size_t i = 0; i < samples; i++) {
    dst[i] = (phase < 18) ? 6000 : -6000;
    phase = (phase + 1) % 36;
  }
}

#if PIPECAT_DUAL_STREAM
static void fill_bench_stereo_tone(int16_t *dst, size_t frames) {
  static uint32_t phase = 0;
  for (size_t i = 0; i < frames; i++) {
    int16_t sample = (phase < 18) ? 6000 : -6000;
    dst[i * 2] = sample;
    dst[i * 2 + 1] = sample;
    phase = (phase + 1) % 36;
  }
}
#endif

static int16_t *decoder_buffer = nullptr;
static int32_t *i2s_play_buffer = nullptr;
static OpusDecoder *opus_decoder = nullptr;

// ===== Ring-buffered playback (2026-07-09) =====
// ROOT CAUSE of the "raspy streaming" saga: pipecat_audio_decode() ran on the
// webrtc loop thread and wrote straight into i2s_channel_write — every I2S
// write's timing was slaved to network packet arrival + whatever else that
// loop was doing (keepalive, RTVI, ICE). Any hiccup = DMA starve = micro-gap
// = rasp on real speech. A perfectly-paced /test-tone measured clean (THD
// -46dBc) while streamed TTS rasped: static-clean, dynamic-dirty = timing.
// ESPHome (A/B "super clean", same hardware 2026-07-09) decouples via a
// ~100ms buffered speaker component with its own task. This is that port:
//   producer (webrtc thread): opus decode -> push 16k mono PCM into ring
//   consumer (playback_task, core 1 prio 6): PREBUFFER 100ms -> pop 20ms
//     frames -> sinc upsample -> blocking i2s write (DMA paces the task)
// Prebuffer keys off RING OCCUPANCY, never is_playing edges — the mid-speech
// pre-roll trap (see NOTE below) structurally can't recur: an intra-utterance
// pause just drains the ring and re-arms PREBUFFER.
#define PLAY_RING_SAMPLES 32768  // power of two; ~2.05s @16k mono; 64KB PSRAM
#define PLAY_RING_MASK (PLAY_RING_SAMPLES - 1)
static int16_t *play_ring = nullptr;
static volatile uint32_t play_ring_head = 0;  // free-running; producer-owned
static volatile uint32_t play_ring_tail = 0;  // free-running; consumer-owned
static volatile uint32_t play_ring_drops = 0;

static inline uint32_t play_ring_count() {
  return play_ring_head - play_ring_tail;  // free-running counters
}

// Cumulative playback stats, queryable via GET /playback/stats (ota.cpp).
// Theater has no USB serial, so crackle diagnosis needs these over HTTP:
// crackle + underruns>0 = delivery timing (raise prebuffer); crackle with
// clean counters = corruption below the ring (XVF/codec register layer).
volatile uint32_t g_play_stat_frames = 0;
volatile uint32_t g_play_stat_write_fail = 0;
volatile uint32_t g_play_stat_underruns = 0;
volatile uint32_t g_play_stat_plc =
    0;  // opus PLC frames (lost RTP packets concealed)

// Underrun BLIND-SPOT fix (2026-07-11, ladder instrumentation): a FULL ring
// drain re-arms the prebuffer as "normal end of utterance" and was NOT
// counted — only partial-frame strands incremented underruns. Ace HEARD
// mid-speech syllable gaps while underruns=0. When the ring fully drains and
// NEW audio arrives within the resume window (default 750ms, build env
// PIPECAT_GAP_RESUME_MS), that IS a mid-speech gap -> gap_resumes. A genuine
// end of utterance won't refill within the window (TTS turn gaps are
// seconds). Pure counting — zero behavior change.
volatile uint32_t g_play_stat_gap_resumes = 0;

// Phase 6 adaptive prebuffer (NetEQ-lite) observability: current effective
// prebuffer + cumulative step transitions. With PIPECAT_ADAPTIVE_PREBUFFER
// off (default), effective == prebuffer_ms and steps stays 0.
volatile uint32_t g_play_prebuffer_effective_ms = 0;
volatile uint32_t g_play_prebuffer_steps = 0;

// Gap accounting + adaptive prebuffer controller (host-testable pure C —
// tests/host/test_prebuffer_ctl.c).
#if PIPECAT_FEC_LBRR
#include "opus_gapfill.h"
#endif
#include "prebuffer_ctl.h"
#if PIPECAT_ARRIVAL_TRACE
#include "arrival_trace.h"
#define AT_TRACE_RECORDS 16384  // ~5 min of 50 pps downlink; 192 KB PSRAM
#endif
#ifndef PIPECAT_ADAPTIVE_PREBUFFER
#define PIPECAT_ADAPTIVE_PREBUFFER 0  // Phase 6 dark by default
#endif
#ifndef PIPECAT_GAP_RESUME_MS
#define PIPECAT_GAP_RESUME_MS \
  750  // full-drain -> refill window = mid-speech gap
#endif
// Max audio kept queued in the I2S TX DMA (t_a57274a4). The DMA itself holds
// ~117 ms, so without a cap one write burst emptied the ring into DMA and the
// prebuffer re-armed every 80 ms (gap_resumes sawtooth, ack chime missed).
// 40 ms covers the 20 ms frame + task wake jitter; the ring keeps the rest.
#ifndef PIPECAT_PLAY_DMA_LEAD_MS
#define PIPECAT_PLAY_DMA_LEAD_MS 40
#endif
// Recovery-event inputs to the adaptive controller. g_play_stat_fec is
// defined further down this file; g_red_recovered lives in the vendored
// components/peer/rtp.c.
extern volatile uint32_t g_play_stat_fec;
extern "C" {
extern volatile uint32_t g_red_recovered;
// Downlink last-arrival ms (components/peer/peer_connection.c, U1d).
extern volatile uint32_t g_rtp_last_arrival_ms;
}

// Prebuffer depth: runtime-adjustable via /playback/stats?prebuffer_ms=N so
// the experiment needs no rebuild. Default 120ms (t_a57274a4, Apollo
// 2026-10-02): with DMA-lead pacing, bench soaks gave gap_resumes +25/10 min
// at 80, +11/~7 min at 120, +3/5 min at 160 (residual wifi jitter); 120 buys
// margin for +40ms reply onset. History: 80ms (2026-07-11: 40ms cannot cover
// RED N-2 recovery latency); 100ms was ESPHome's default; 40ms was the
// 2026-07-10 wake-ack-latency experiment.
#ifndef PIPECAT_PLAY_PREBUFFER_MS
#define PIPECAT_PLAY_PREBUFFER_MS 120
#endif
volatile uint32_t g_play_prebuffer_samples = PIPECAT_PLAY_PREBUFFER_MS * 16;

// Flash-embedded selftest clip (16k mono s16le, -6dB headroom). Playing it
// via pipecat_play_selftest_clip() exercises ring->FIR->I2S->DAC->speaker
// with NO opus and NO network — the definitive opus-vs-analog splitter for
// crackle triage: embedded clean + streamed crackly => opus/transport;
// embedded crackly too => DAC/analog/speaker.
extern const uint8_t selftest_clip_start[] asm(
    "_binary_selftest_clip_pcm_start");
extern const uint8_t selftest_clip_end[] asm("_binary_selftest_clip_pcm_end");

void pipecat_play_selftest_clip() {
  const int16_t *pcm = (const int16_t *)selftest_clip_start;
  size_t total = (selftest_clip_end - selftest_clip_start) / sizeof(int16_t);
  size_t pushed = 0;
  while (pushed < total) {
    uint32_t free_space = PLAY_RING_SAMPLES - play_ring_count();
    if (free_space == 0) {
      vTaskDelay(pdMS_TO_TICKS(20));
      continue;
    }
    size_t n = total - pushed;
    if (n > free_space)
      n = free_space;
    for (size_t i = 0; i < n; i++) {
      play_ring[(play_ring_head + i) & PLAY_RING_MASK] = pcm[pushed + i];
    }
    __sync_synchronize();
    play_ring_head += n;
    pushed += n;
  }
  ESP_LOGI(LOG_TAG, "selftest clip queued: %u samples (no opus, no network)",
           (unsigned)total);
}

// --- Wake-ACK beep playback telemetry (t_69ffa409) ---------------------------
// The hub's ack chime is plain downlink audio; the hub sends an RTVI
// "ack_beep" marker with its fingerprint first. The playback task feeds every
// frame i2s_channel_write accepted into ack_beep.c, which counts the beep as
// PLAYED only on a fingerprint match. Read-only on GET /playback/stats.
#define ACK_BEEP_HIST_SAMPLES 9600  // 600 ms lookback (marker may trail RTP)
static ack_beep_state s_ack_beep;
static SemaphoreHandle_t s_ack_beep_lock = nullptr;

static void ack_beep_glue_init() {
  int16_t *hist = (int16_t *)heap_caps_malloc(
      ACK_BEEP_HIST_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
  if (hist == nullptr) {
    hist = (int16_t *)heap_caps_malloc(ACK_BEEP_HIST_SAMPLES * sizeof(int16_t),
                                       MALLOC_CAP_8BIT);
  }
  s_ack_beep_lock = xSemaphoreCreateMutex();
  ack_beep_init(&s_ack_beep, hist, hist != nullptr ? ACK_BEEP_HIST_SAMPLES : 0);
}

static uint32_t ack_beep_now_ms() {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

extern "C" void pipecat_ack_beep_arm(const ack_beep_marker *m) {
  if (s_ack_beep_lock == nullptr)
    return;
  xSemaphoreTake(s_ack_beep_lock, portMAX_DELAY);
  ack_beep_arm_result r = ack_beep_arm(&s_ack_beep, m, ack_beep_now_ms());
  xSemaphoreGive(s_ack_beep_lock);
  ESP_LOGI(LOG_TAG, "ack_beep marker id=%s %s", m->id,
           r == ACK_BEEP_ARMED ? "armed" : "REJECTED");
}

extern "C" bool pipecat_ack_beep_snapshot(ack_beep_telemetry *out) {
  if (s_ack_beep_lock == nullptr)
    return false;
  xSemaphoreTake(s_ack_beep_lock, portMAX_DELAY);
  ack_beep_get_telemetry(&s_ack_beep, out);
  xSemaphoreGive(s_ack_beep_lock);
  return true;
}

static void ack_beep_played_frame(const int16_t *pcm, uint32_t n) {
  if (s_ack_beep_lock == nullptr)
    return;
  xSemaphoreTake(s_ack_beep_lock, portMAX_DELAY);
  uint32_t played_before = s_ack_beep.played;
  ack_beep_feed(&s_ack_beep, pcm, n, ack_beep_now_ms());
  bool played = s_ack_beep.played != played_before;
  char id[ACK_BEEP_ID_LEN];
  memcpy(id, s_ack_beep.last_id, sizeof(id));
  long corr = (long)s_ack_beep.last_corr_milli;
  long tonal = (long)s_ack_beep.last_tonal_milli;
  xSemaphoreGive(s_ack_beep_lock);
  if (played) {
    ESP_LOGI(LOG_TAG, "ack_beep PLAYED id=%s corr=%ld tonal=%ld", id, corr,
             tonal);
  }
}

static void ack_beep_idle_tick() {
  if (s_ack_beep_lock == nullptr || !s_ack_beep.armed)
    return;
  xSemaphoreTake(s_ack_beep_lock, portMAX_DELAY);
  ack_beep_tick(&s_ack_beep, ack_beep_now_ms());
  xSemaphoreGive(s_ack_beep_lock);
}

static void pipecat_playback_task(void *arg) {
  (void)arg;
  static int16_t pop_buf[PCM_SAMPLES_PER_FRAME];
  bool prebuffering = true;
  uint32_t frames = 0, ok = 0, underruns = 0;

  // Gap accounting + Phase 6 adaptive prebuffer (NetEQ-lite). Both env-gated
  // at BUILD time; adaptive defaults OFF (dark), gap_resumes counting is
  // always on (pure instrumentation, no behavior change).
  prebuffer_ctl pbc;
  pbc_init(&pbc, PIPECAT_ADAPTIVE_PREBUFFER, PIPECAT_GAP_RESUME_MS);
  g_play_prebuffer_effective_ms =
      pbc_effective_ms(&pbc, g_play_prebuffer_samples / 16);

  for (;;) {
    uint32_t avail = play_ring_count();
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    ack_beep_idle_tick();

    // Feed cumulative recovery events (PLC + FEC + RED) to the adaptive
    // controller; a no-op unless PIPECAT_ADAPTIVE_PREBUFFER=1 was baked in.
    pbc_track_recoveries(
        &pbc, g_play_stat_plc + g_play_stat_fec + g_red_recovered, now_ms);
    // Arrival-stall input (U1d): a >PBC_STALL_MS downlink hold that ends
    // while playback is live grows one step. Live = playing, or drained with
    // the resume window still open. Counts only when adaptive is dark.
    pbc_track_arrival(&pbc, g_rtp_last_arrival_ms,
                      !prebuffering || pbc.drain_pending, now_ms);
    uint32_t effective_ms =
        pbc_effective_ms(&pbc, g_play_prebuffer_samples / 16);
    g_play_prebuffer_effective_ms = effective_ms;
    g_play_prebuffer_steps = pbc.transitions;

    if (prebuffering) {
      if (avail < effective_ms * 16) {  // 16 samples/ms @16k
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
      }
      // Ring refilled: if a FULL drain happened within the resume window,
      // that drain was a mid-speech gap, not end of utterance.
#if PIPECAT_ARRIVAL_TRACE
      int at_drained = pbc.drain_pending;
      int at_resumed = pbc_on_refill(&pbc, now_ms);
      if (at_drained) {
        at_push(now_ms, 0, AT_REFILL, at_resumed ? 1 : 0);
      }
      if (at_resumed) {
#else
      if (pbc_on_refill(&pbc, now_ms)) {
#endif
        g_play_stat_gap_resumes = pbc.gap_resumes;
        ESP_LOGW(LOG_TAG,
                 "gap resume: ring refilled %lums after full drain "
                 "(mid-speech gap, total %lu)",
                 (unsigned long)(now_ms - pbc.drain_at_ms),
                 (unsigned long)pbc.gap_resumes);
      }
      prebuffering = false;
    }
    uint32_t lead_ms = pbc_dma_lead_ms(&pbc, now_ms);
    if (avail < PCM_SAMPLES_PER_FRAME) {
      if (lead_ms > 0) {
        // Ring empty but the DMA is still playing earlier frames: not a
        // drain yet (t_a57274a4). Wait for the next packet or the lead.
        vTaskDelay(pdMS_TO_TICKS(2));
        continue;
      }
      // Ring drained: end of utterance (normal) or a network gap. A partial
      // frame stranded = definite mid-speech gap (counted immediately). A
      // FULL drain is ambiguous — arm the resume window; if new audio
      // arrives within it, pbc_on_refill counts it as gap_resumes.
      if (avail > 0) {
        underruns++;  // partial frame stranded = mid-speech gap
        g_play_stat_underruns++;
      } else {
        pbc_on_full_drain(&pbc, now_ms);
#if PIPECAT_ARRIVAL_TRACE
        at_push(now_ms, 0, AT_DRAIN, 0);
#endif
      }
      prebuffering = true;
      continue;
    }
    if (lead_ms > PIPECAT_PLAY_DMA_LEAD_MS) {
      // Pace to real time: keep the jitter cushion in the ring, not in DMA.
      vTaskDelay(pdMS_TO_TICKS(lead_ms - PIPECAT_PLAY_DMA_LEAD_MS));
      continue;
    }
    for (size_t i = 0; i < PCM_SAMPLES_PER_FRAME; i++) {
      pop_buf[i] = play_ring[(play_ring_tail + i) & PLAY_RING_MASK];
    }
    __sync_synchronize();
    play_ring_tail += PCM_SAMPLES_PER_FRAME;

    mono_16k_to_stereo_48k_32bit(pop_buf, PCM_SAMPLES_PER_FRAME,
                                 i2s_play_buffer);
    size_t bytes_written = 0;
    size_t bytes_to_write =
        PCM_SAMPLES_PER_FRAME * UPSAMPLE_RATIO * 2 * sizeof(int32_t);
    esp_err_t ret =
        i2s_channel_write(tx_handle, i2s_play_buffer, bytes_to_write,
                          &bytes_written, pdMS_TO_TICKS(I2S_WRITE_TIMEOUT_MS));
    frames++;
    g_play_stat_frames++;
    if (ret == ESP_OK) {
      ok++;
      pbc_on_frame_written(&pbc, (uint32_t)(esp_timer_get_time() / 1000),
                           PCM_SAMPLES_PER_FRAME / 16);
      ack_beep_played_frame(pop_buf, PCM_SAMPLES_PER_FRAME);
    } else {
      g_play_stat_write_fail++;
      ESP_LOGW(LOG_TAG, "i2s write failed: %s (%lu/%lu bytes)",
               esp_err_to_name(ret), (unsigned long)bytes_written,
               (unsigned long)bytes_to_write);
    }
    if (frames >= 50) {
      ESP_LOGI(LOG_TAG,
               "i2s playback: %lu/%lu frames ok, %lu underruns, %lu drops%s",
               (unsigned long)ok, (unsigned long)frames,
               (unsigned long)underruns, (unsigned long)play_ring_drops,
               xvf3800_present ? "" : " [XVF3800 ABSENT]");
      frames = 0;
      ok = 0;
      underruns = 0;
    }
  }
}

void pipecat_init_audio_decoder() {
  int decoder_error = 0;
  opus_decoder = opus_decoder_create(WEBRTC_SAMPLE_RATE, 1, &decoder_error);
  if (decoder_error != OPUS_OK) {
    ESP_LOGE(LOG_TAG, "Failed to create OPUS decoder: %d", decoder_error);
    return;
  }

  decoder_buffer =
      (int16_t *)heap_caps_malloc(PCM_BUFFER_SIZE, MALLOC_CAP_8BIT);
  i2s_play_buffer =
      (int32_t *)heap_caps_malloc(BOARD_FRAME_BYTES, MALLOC_CAP_DMA);
  play_ring = (int16_t *)heap_caps_malloc(PLAY_RING_SAMPLES * sizeof(int16_t),
                                          MALLOC_CAP_SPIRAM);
  if (play_ring == nullptr) {  // PSRAM unavailable? fall back to internal
    play_ring = (int16_t *)heap_caps_malloc(PLAY_RING_SAMPLES * sizeof(int16_t),
                                            MALLOC_CAP_8BIT);
  }
  if (decoder_buffer == nullptr || i2s_play_buffer == nullptr ||
      play_ring == nullptr) {
    ESP_LOGE(LOG_TAG, "Failed to allocate playback buffers");
    return;
  }
  ack_beep_glue_init();
#if PIPECAT_ARRIVAL_TRACE
  at_rec *at_buf = (at_rec *)heap_caps_malloc(AT_TRACE_RECORDS * sizeof(at_rec),
                                              MALLOC_CAP_SPIRAM);
  at_init(at_buf, AT_TRACE_RECORDS);
  ESP_LOGI(LOG_TAG, "arrival trace: %s (%d records)",
           at_buf ? "on" : "ALLOC FAILED", AT_TRACE_RECORDS);
#endif
  // Consumer task: core 1 (away from audio_publisher on core 0 prio 7),
  // prio 6 (above led_ring prio 2). Blocking i2s_channel_write paces it.
  xTaskCreatePinnedToCore(pipecat_playback_task, "playback", 4096, NULL, 6,
                          NULL, 1);
}

// Shared producer push: gate on is_playing and push PCM into the play ring.
// Factored out (2026-07-09b) so the FEC/PLC gap-fill path uses the identical
// gating + ring semantics as the normal decode path.
static void push_decoded_to_ring(int16_t *pcm, int nsamples) {
  update_is_playing(pcm, nsamples);
  if (!is_playing) {
    return;
  }
  uint32_t free_space = PLAY_RING_SAMPLES - play_ring_count();
  if (free_space < (uint32_t)nsamples) {
    play_ring_tail += (uint32_t)nsamples - free_space;
    play_ring_drops++;
  }
  for (int i = 0; i < nsamples; i++) {
    play_ring[(play_ring_head + i) & PLAY_RING_MASK] = pcm[i];
  }
  __sync_synchronize();
  play_ring_head += nsamples;
}

// Reset the opus decoder to a clean state at utterance start (escalation §2,
// 2026-07-09): after PLC-heavy idle (concealing background packet loss for
// minutes), the decoder's predictive state is polluted with synthetic frames —
// suspected cause of the "first syllable of a reply crackles" report. RTVI
// bot-started-speaking (rtvi_callbacks.cpp) calls this so each reply decodes
// from a fresh state. Cheap (CTL reset, no realloc), safe on the webrtc thread.
void pipecat_reset_audio_decoder() {
  // GATED (2026-07-09b): the RTVI bot-started-speaking message rides the data
  // channel and can arrive AFTER the first audio packets — resetting the
  // decoder mid-stream discards live predictive state and STUTTERS the first
  // syllable (observed). Only reset when playback is idle (ring empty), i.e.
  // the reset genuinely precedes the utterance's audio.
  if (opus_decoder != nullptr && play_ring_count() == 0 && !is_playing) {
    opus_decoder_ctl(opus_decoder, OPUS_RESET_STATE);
    ESP_LOGI(LOG_TAG, "opus decoder state reset (utterance start, idle)");
  }
}

static uint32_t s_pending_gap = 0;  // gaps signaled but not yet filled
// gaps recovered via in-band FEC (real audio; only when the next packet
// carries LBRR)
volatile uint32_t g_play_stat_fec = 0;

void pipecat_audio_decode(uint8_t *data, size_t size) {
  // NULL data = gap signal from the vendored libpeer rtp.c: one RTP packet
  // (20ms opus frame) was lost in transit. Recovery ladder (2026-07-09b):
  //   1. single gap + NEXT packet carries LBRR -> decode the redundant copy
  //      embedded in it (opus in-band FEC): REAL audio.
  //   2. multi-gap / no next packet / next packet has no LBRR ->
  //      opus_decode(NULL) PLC synthesis.
  // The server encoder ships fec=1,packet_loss=10 (aiortc monkey-patch in
  // webrtc_server.py) — 94% of measured gap events are single-packet, the
  // exact profile in-band FEC exists for.
  if (data == NULL) {
    s_pending_gap++;
    return;  // defer: the NEXT packet decides FEC vs PLC
  }

  if (s_pending_gap > 0) {
    // Fill the most recent missing frame from THIS packet's FEC payload if
    // it was a single gap; synthesize PLC for anything deeper.
    while (s_pending_gap > 1) {
      int plc_size = opus_decode(opus_decoder, NULL, 0, decoder_buffer,
                                 PCM_SAMPLES_PER_FRAME, 0);
      g_play_stat_plc++;
      s_pending_gap--;
      if (plc_size > 0) {
        push_decoded_to_ring(decoder_buffer, plc_size);
      }
    }
    // FEC vs PLC is decided by whether THIS packet carries LBRR, not by the
    // opus_decode return value: with decode_fec=1 libopus runs PLC internally
    // for a no-LBRR packet and still returns a positive count (measured: 62%
    // of live downlink packets carry no LBRR — t_5730dda1). The routing +
    // counter attribution live in opus_gapfill.c so the host test
    // (tests/host/run_gapfill_tests.sh) exercises the exact code path
    // against the vendored esp-libopus. PIPECAT_FEC_LBRR=1 only: it is
    // built, never flashed, needs its own card (t_4f8fe707); the default is the
    // live path below.
#if PIPECAT_FEC_LBRR
    s_pending_gap = 0;
    int fill_size = opus_gapfill_recover_one(
        opus_decoder, data, size, decoder_buffer, PCM_SAMPLES_PER_FRAME,
        &g_play_stat_fec, &g_play_stat_plc);
    if (fill_size > 0) {
      push_decoded_to_ring(decoder_buffer, fill_size);
    }
#else
    int fec_size = opus_decode(opus_decoder, data, size, decoder_buffer,
                               PCM_SAMPLES_PER_FRAME, 1 /* decode_fec */);
    s_pending_gap = 0;
    if (fec_size > 0) {
      g_play_stat_fec++;
      push_decoded_to_ring(decoder_buffer, fec_size);
    } else {
      // Encoder had no FEC data — fall back to PLC for the lost frame.
      int plc_size = opus_decode(opus_decoder, NULL, 0, decoder_buffer,
                                 PCM_SAMPLES_PER_FRAME, 0);
      g_play_stat_plc++;
      if (plc_size > 0) {
        push_decoded_to_ring(decoder_buffer, plc_size);
      }
    }
#endif
  }

  int decoded_size = opus_decode(opus_decoder, data, size, decoder_buffer,
                                 PCM_SAMPLES_PER_FRAME, 0);

  if (decoded_size <= 0) {
    return;
  }

  // NOTE (2026-07-08): pre-roll on is_playing edges was tried and REVERTED
  // (injected silence mid-speech). PRODUCER ONLY: all I2S writes live in the
  // playback task; this thread only decodes and pushes to the ring.
  push_decoded_to_ring(decoder_buffer, decoded_size);
}

static OpusEncoder *opus_encoder = nullptr;
static uint8_t *encoder_output_buffer = nullptr;
static int16_t *read_buffer = nullptr;
static int32_t *i2s_capture_buffer = nullptr;

void pipecat_init_audio_encoder() {
  int encoder_error;
#if PIPECAT_DUAL_STREAM
  opus_encoder = opus_encoder_create(WEBRTC_SAMPLE_RATE, 2,
                                     OPUS_APPLICATION_VOIP, &encoder_error);
#else
  opus_encoder = opus_encoder_create(WEBRTC_SAMPLE_RATE, 1,
                                     OPUS_APPLICATION_VOIP, &encoder_error);
#endif
  if (encoder_error != OPUS_OK) {
    ESP_LOGE(LOG_TAG, "Failed to create OPUS encoder: %d", encoder_error);
    return;
  }

#if PIPECAT_DUAL_STREAM
  opus_encoder_ctl(opus_encoder, OPUS_SET_BITRATE(OPUS_ENCODER_BITRATE * 2));
#else
  opus_encoder_ctl(opus_encoder, OPUS_SET_BITRATE(OPUS_ENCODER_BITRATE));
#endif
  opus_encoder_ctl(opus_encoder, OPUS_SET_COMPLEXITY(OPUS_ENCODER_COMPLEXITY));
  opus_encoder_ctl(opus_encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
  opus_encoder_ctl(opus_encoder, OPUS_SET_INBAND_FEC(OPUS_UPLINK_FEC_ENABLE));
  opus_encoder_ctl(opus_encoder, OPUS_SET_PACKET_LOSS_PERC(OPUS_UPLINK_PLP));
#if PIPECAT_UPLINK_64K || !PIPECAT_UPLINK_INBAND_FEC
  ESP_LOGI(LOG_TAG,
           "uplink opus: bitrate=%d/lane complexity=%d inband_fec=%d plp=%d "
           "(mode=%s)",
           OPUS_ENCODER_BITRATE, OPUS_ENCODER_COMPLEXITY,
           OPUS_UPLINK_FEC_ENABLE, OPUS_UPLINK_PLP,
           OPUS_UPLINK_FEC_ENABLE ? "SILK-locked" : "CELT-eligible");
#endif

#if PIPECAT_DUAL_STREAM
  read_buffer =
      (int16_t *)heap_caps_malloc(PCM_BUFFER_SIZE * 2, MALLOC_CAP_8BIT);
#else
  read_buffer = (int16_t *)heap_caps_malloc(PCM_BUFFER_SIZE, MALLOC_CAP_8BIT);
#endif
#if PIPECAT_DECIM_COMP
  // Zero the compensator histories before the first frame. Both are init'd
  // regardless of build variant so a later mono/dual flip cannot leave stale
  // state behind.
  decim_comp_init(&s_decim_comp_l);
  decim_comp_init(&s_decim_comp_r);
#endif
  i2s_capture_buffer =
      (int32_t *)heap_caps_malloc(BOARD_FRAME_BYTES, MALLOC_CAP_DMA);
  encoder_output_buffer = (uint8_t *)malloc(OPUS_BUFFER_SIZE);
  if (read_buffer == nullptr || i2s_capture_buffer == nullptr ||
      encoder_output_buffer == nullptr) {
    ESP_LOGE(LOG_TAG, "Failed to allocate capture buffers");
  }
}

void pipecat_send_audio(PeerConnection *peer_connection) {
#ifdef PIPECAT_BENCH_SEND_TONE
#if PIPECAT_DUAL_STREAM
  fill_bench_stereo_tone(read_buffer, PCM_SAMPLES_PER_FRAME);
#else
  fill_bench_tone(read_buffer, PCM_SAMPLES_PER_FRAME);
#endif
#else
  size_t bytes_read = 0;
  esp_err_t ret =
      i2s_channel_read(rx_handle, i2s_capture_buffer, BOARD_FRAME_BYTES,
                       &bytes_read, pdMS_TO_TICKS(200));
  // Throttled diagnostic: report mic capture health once per second.
  // Helps the bench operator see whether XVF3800 is actually clocking I2S
  // and what audio level the mic array is delivering.
  static uint32_t diag_frames = 0;
  static uint32_t diag_ok = 0;
  static uint32_t diag_zero_bytes = 0;
  static esp_err_t diag_last_err = ESP_OK;
  static int32_t diag_peak = 0;
  static int32_t diag_mono_peak = 0;
  diag_frames++;
  if (ret != ESP_OK) {
    diag_last_err = ret;
  } else if (bytes_read == 0) {
    diag_zero_bytes++;
  }
  static uint32_t diag_raw_peak = 0;
  if (ret == ESP_OK && bytes_read > 0) {
    diag_ok++;
    size_t samples = bytes_read / sizeof(int32_t);
    for (size_t i = 0; i < samples; i++) {
      int32_t raw = i2s_capture_buffer[i];
      uint32_t rawmag = raw < 0 ? static_cast<uint32_t>(-(int64_t)raw)
                                : static_cast<uint32_t>(raw);
      if (rawmag > diag_raw_peak)
        diag_raw_peak = rawmag;
      int32_t s = raw >> 16;
      if (s < 0)
        s = -s;
      if (s > diag_peak)
        diag_peak = s;
    }
#if PIPECAT_DUAL_STREAM
    stereo_48k_32bit_to_stereo_16k(i2s_capture_buffer,
                                   bytes_read / sizeof(int32_t), read_buffer);
#else
    stereo_48k_32bit_to_mono_16k(i2s_capture_buffer,
                                 bytes_read / sizeof(int32_t), read_buffer);
#endif
#if PIPECAT_DECIM_COMP
    // Undo the 3-tap boxcar's passband droop (-0.81/-1.89/-3.05 dB at
    // 4/6/7.5 kHz) at 16 kHz, where it costs a third of the arithmetic it
    // would cost at 48 kHz and the boxcar's exact 16k/32k anti-imaging nulls
    // stay structurally intact. See decim_comp.h for why the decimator itself
    // is NOT replaced. Timed below and reported on /playback/stats.
    {
      int64_t t0 = esp_timer_get_time();
#if PIPECAT_DUAL_STREAM
      decim_comp_run_stereo(&s_decim_comp_l, &s_decim_comp_r, read_buffer,
                            PCM_SAMPLES_PER_FRAME);
#else
      decim_comp_run(&s_decim_comp_l, read_buffer, PCM_SAMPLES_PER_FRAME);
#endif
      uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
      g_decim_comp_last_us = dt;
      g_decim_comp_total_us += dt;
      g_decim_comp_frames++;
      if (dt > g_decim_comp_max_us)
        g_decim_comp_max_us = dt;
    }
#endif
#if PIPECAT_DUAL_STREAM
    for (size_t i = 0; i < PCM_SAMPLES_PER_FRAME * 2; i++) {
#else
    for (size_t i = 0; i < PCM_SAMPLES_PER_FRAME; i++) {
#endif
      int32_t s = read_buffer[i];
      if (s < 0)
        s = -s;
      if (s > diag_mono_peak)
        diag_mono_peak = s;
    }
  } else {
#if PIPECAT_DUAL_STREAM
    memset(read_buffer, 0, PCM_BUFFER_SIZE * 2);
#else
    memset(read_buffer, 0, PCM_BUFFER_SIZE);
#endif
  }
  // PCM frames are 20ms => 50 per second.
  if (diag_frames >= 50) {
    // Dump first 8 raw int32 samples each second to confirm we're seeing
    // real I2S data and not all-zero garbage. Helps diagnose silent stream
    // vs unsynced framing.
    ESP_LOGI(LOG_TAG,
             "mic capture: %lu/%lu ok, %lu zero-byte, last_err=%s, peak "
             "|s16|=%ld mono=%ld raw=%lu full_duplex=%d%s",
             (unsigned long)diag_ok, (unsigned long)diag_frames,
             (unsigned long)diag_zero_bytes, esp_err_to_name(diag_last_err),
             (long)diag_peak, (long)diag_mono_peak,
             (unsigned long)diag_raw_peak, is_playing ? 1 : 0,
             xvf3800_present ? "" : " [XVF3800 ABSENT]");
    if (diag_ok > 0) {
      ESP_LOGI(LOG_TAG, "raw: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx",
               (unsigned long)i2s_capture_buffer[0],
               (unsigned long)i2s_capture_buffer[1],
               (unsigned long)i2s_capture_buffer[2],
               (unsigned long)i2s_capture_buffer[3],
               (unsigned long)i2s_capture_buffer[4],
               (unsigned long)i2s_capture_buffer[5],
               (unsigned long)i2s_capture_buffer[6],
               (unsigned long)i2s_capture_buffer[7]);
    }
    // NOTE: beam-telemetry I2C reads (azimuth/spenergy) used to run here on the
    // audio-send task. They can block up to ~800ms (8 retries x 100ms) and were
    // starving the RTP publisher -> "no audio frame" churn. Beam direction is
    // now polled in pipecat_led_task() (core 1, low prio) instead.
    diag_frames = 0;
    diag_ok = 0;
    diag_zero_bytes = 0;
    diag_last_err = ESP_OK;
    diag_peak = 0;
    diag_mono_peak = 0;
    diag_raw_peak = 0;
  }
#endif

  auto encoded_size = opus_encode(opus_encoder, (const opus_int16 *)read_buffer,
                                  PCM_SAMPLES_PER_FRAME, encoder_output_buffer,
                                  OPUS_BUFFER_SIZE);
  // peer_connection is NULL between re-dial attempts (PIPECAT_REDIAL): keep
  // the I2S drain + encoder warm, skip only the RTP send.
  if (encoded_size > 0 && peer_connection != NULL) {
    peer_connection_send_audio(peer_connection, encoder_output_buffer,
                               encoded_size);
  }
  // NOTE: LED rendering + beam telemetry moved OFF this task into led_task()
  // (see below). Those do XVF control-I2C reads/writes that can block up to
  // ~800ms (8 retries x 100ms), which was starving this RTP publisher and
  // causing "No audio frame" server-side timeouts -> peer churn. The audio
  // publisher now does ONLY i2s_read + opus_encode + RTP send.
}

// ---------------------------------------------------------------------------
// LED task: owns ALL XVF control-I2C for the ring (state decision, beam
// telemetry read, and the 48-byte ring write). Runs on its own low-priority
// task so a slow/contended XVF control transaction can never stall the audio
// publisher. ~20Hz tick; LED effects animate here, beam direction is polled
// at ~4Hz and eased toward the target for a smooth "float", matching ESPHome.
// ---------------------------------------------------------------------------
static void pipecat_led_step() {
#if !PIPECAT_LED_ENABLE
  return;
#else
  static int led_beam = -1;            // target beam LED (-1 = none)
  static uint32_t beam_poll_tick = 0;  // throttles the (blocking) az read
  LedState st;

  uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
  int phase =
      led_phase_effective(g_server_phase.load(),
                          now_ms - g_server_phase_ms.load(), is_playing.load());

  if (!pipecat_webrtc_connected) {
    st = LED_OFF;
    led_beam = -1;
    // Conversation has no TTL; a lost peer ends it, so a reconnect does not
    // come back white unless the server says so again.
    int conv = PHASE_CONVERSATION;
    g_server_phase.compare_exchange_strong(conv, PHASE_NONE);
  } else if (phase != PHASE_NONE) {
    switch (phase) {
      case PHASE_CONVERSATION:
        st = LED_CONVERSATION;
        led_beam = -1;
        break;
      case PHASE_SPEAKING:
        st = LED_SPEAKING;
        led_beam = -1;
        break;
      case PHASE_THINKING:
        st = LED_THINKING;
        led_beam = -1;
        break;
      case PHASE_WAITING:
        st = LED_WAITING;
        // Point the purple beam at whoever triggered the wake. Poll ~4Hz
        // (every 5th 20ms tick) so the blocking az read is infrequent, and
        // only while we're actually in WAITING.
        if (xvf3800_present && xvf_beam_telemetry_supported &&
            (++beam_poll_tick % 5 == 0)) {
          float az[4] = {};
          if (xvf_read_floats(XVF_RESID_AEC, XVF_CMD_AEC_AZIMUTH_VALUES, az,
                              4) == ESP_OK) {
            led_beam = azimuth_to_led(az[3]);
          }
        }
        break;
      case PHASE_IDLE:
      default:
        st = LED_IDLE;
        led_beam = -1;
        break;
    }
  } else if (is_playing) {
    st = LED_SPEAKING;
    led_beam = -1;
  } else {
    st = LED_IDLE;
    led_beam = -1;
  }
  // led_idle_off: the connected idle ring (server idle, or the TTL/no-phase
  // fallback with nothing playing) goes dark. Every other state is unchanged.
  if (st == LED_IDLE && s_led_idle_off.load()) {
    st = LED_OFF;
  }
  g_led_state = st;
  s_led_state.store(led_state_code(st));
  led_render(st, led_beam);
#endif
}

#ifndef LINUX_BUILD
// Once a second: stamp what could explain a supply dip or a busy bus.
static void ring_diag_sample() {
  static uint32_t last_ms = 0;
  static uint32_t drops = 0;
  static uint32_t heap_low = UINT32_MAX;
  static bool peer_up = false;
  const uint32_t now = uptime_ms();
  if (now - last_ms < 1000) {
    return;
  }
  last_ms = now;
  const uint32_t d = pipecat_wifi_disconnects();
  if (d != drops) {
    drops = d;
    ring_event(LedEvent::WIFI_DROP, 0, 0, d);
  }
  const bool up = pipecat_webrtc_connected;
  if (up != peer_up) {
    peer_up = up;
    ring_event(up ? LedEvent::PEER_UP : LedEvent::PEER_DOWN, 0, 0, 0);
  }
  const uint32_t low = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
  if (heap_low == UINT32_MAX || low + 1024 <= heap_low) {
    heap_low = low;
    ring_event(LedEvent::HEAP_LOW, 0, 0, low);
  }
}

void pipecat_led_task(void *arg) {
  (void)arg;
  constexpr int kPeriodMs = 50;  // ~20Hz
  constexpr int kVerifyMs = 20;
  while (1) {
    pipecat_led_step();
    int left = kPeriodMs;
    if (s_ring_verify_due) {
      s_ring_verify_due = false;
      const uint32_t t0 = uptime_ms();
      vTaskDelay(pdMS_TO_TICKS(kVerifyMs));
      s_ring.verify();
      left -= static_cast<int>(uptime_ms() - t0);
    }
    ring_diag_sample();
    vTaskDelay(pdMS_TO_TICKS(left > 10 ? left : 10));
  }
}

bool pipecat_led_diag_json(char *out, size_t capacity) {
  LedEventLog *log = static_cast<LedEventLog *>(malloc(sizeof(LedEventLog)));
  if (log == nullptr) {
    return false;
  }
  portENTER_CRITICAL(&s_ring_events_lock);
  *log = s_ring_events;
  portEXIT_CRITICAL(&s_ring_events_lock);
  char head[256];
  snprintf(head, sizeof(head),
           "\"ok\":true,\"mac\":\"%s\",\"uptime_ms\":%lld,"
           "\"reset_reason\":\"%s\",\"led_ring_mode\":%u,\"led_state\":%u,"
           "\"ring_power\":%d,\"wifi_disconnects\":%lu",
           pipecat_sta_mac_str(), (long long)(esp_timer_get_time() / 1000),
           pipecat_reset_reason_name(), (unsigned)s_led_ring_mode.load(),
           (unsigned)s_led_state.load(), s_ring.power(),
           (unsigned long)pipecat_wifi_disconnects());
  const bool ok = led_ring_diag_json(out, capacity, head, s_ring_counters, *log,
                                     uptime_ms());
  free(log);
  return ok;
}

bool pipecat_led_inject(const char *what) {
  LedInject inject;
  if (strcmp(what, "write") == 0) {
    inject = LedInject::WRITE;
  } else if (strcmp(what, "effect") == 0) {
    inject = LedInject::EFFECT;
  } else if (strcmp(what, "power") == 0) {
    inject = LedInject::POWER;
  } else {
    return false;
  }
  if (!led_inject_allowed(s_led_ring_mode.load(), inject)) {
    return false;
  }
  s_ring_inject.store(inject);
  return true;
}

// RAM only: the LED task powers the ring on its next step.
void pipecat_led_ring_release() {
  s_led_ring_mode.store(0);
}
#endif
