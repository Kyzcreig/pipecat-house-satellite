#include <cJSON.h>
#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>

#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "fleet_identity.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hub_dns.h"
#include "hub_url.h"
#include "link_health.h"
#include "main.h"
#if PIPECAT_XVF_ROUTE_CAL
#include "xvf_route_cal.h"
#endif
#include "mbedtls/sha256.h"
#include "mdns.h"
#include "nvs.h"

#define OTA_HTTP_PORT 80
#define OTA_REBOOT_DELAY_MS 1000
// Pending image must reach WebRTC + uplink health within this window (boot,
// Wi-Fi join, offer and ICE took 8-38 s in the 09-30 drill; 2x margin).
#define OTA_ROLLBACK_TIMEOUT_MS 120000
#define OTA_VALIDATION_MIN_UPLINK_FRAMES 250  // 5 s of 20 ms uplink frames
#define OTA_CHUNK_SIZE 4096
#define OTA_NVS_NAMESPACE "ota"
#define OTA_NVS_SHA_KEY "last_sha"
#define OTA_NVS_LABEL_KEY "last_label"
// Human label set by satellitectl (PRD §5.3); reported on /ota/status.label,
// never trusted.
#define OTA_NVS_SAT_LABEL_KEY "sat_label"
#define DSP_NVS_NAMESPACE "xvf_dsp"

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

static httpd_handle_t g_ota_server = nullptr;
static bool g_mdns_started = false;
static bool g_validation_confirmed = false;

static const char *ota_state_name(esp_ota_img_states_t state) {
  switch (state) {
    case ESP_OTA_IMG_NEW:
      return "new";
    case ESP_OTA_IMG_PENDING_VERIFY:
      return "pending_verify";
    case ESP_OTA_IMG_VALID:
      return "valid";
    case ESP_OTA_IMG_INVALID:
      return "invalid";
    case ESP_OTA_IMG_ABORTED:
      return "aborted";
    case ESP_OTA_IMG_UNDEFINED:
      return "undefined";
    default:
      return "unknown";
  }
}

static void bytes_to_hex(const uint8_t *bytes, size_t len, char *out,
                         size_t out_len) {
  static const char hex[] = "0123456789abcdef";
  if (out_len < (len * 2 + 1)) {
    if (out_len > 0)
      out[0] = '\0';
    return;
  }
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = hex[(bytes[i] >> 4) & 0x0f];
    out[i * 2 + 1] = hex[bytes[i] & 0x0f];
  }
  out[len * 2] = '\0';
}

static bool get_running_ota_state(esp_ota_img_states_t *state) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_err_t ret = esp_ota_get_state_partition(running, state);
  if (ret == ESP_ERR_NOT_SUPPORTED || ret == ESP_ERR_NOT_FOUND) {
    *state = ESP_OTA_IMG_UNDEFINED;
    return true;
  }
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "Unable to read OTA state: %s", esp_err_to_name(ret));
    *state = ESP_OTA_IMG_UNDEFINED;
    return false;
  }
  return true;
}

static bool ota_state_is_valid_for_status(esp_ota_img_states_t state) {
  return state == ESP_OTA_IMG_VALID || state == ESP_OTA_IMG_UNDEFINED ||
         state == ESP_OTA_IMG_NEW;
}

// t_6ec97d6b: a new image is only valid once it has done its job, not once it
// joined Wi-Fi. Codec arm C joined Wi-Fi, passed the old wifi/mdns/http/xvf
// check, was marked valid, and then panicked on its first uplink encode after
// WebRTC CONNECTED, every boot. Requiring a connected peer, a fresh server
// heartbeat and OTA_VALIDATION_MIN_UPLINK_FRAMES published uplink frames means
// such an image stays PENDING_VERIFY: the bootloader reverts it on the next
// reset, and ota_validation_watchdog_task reverts it after the timeout.
static bool health_check_passes() {
  const uint32_t uplink_frames = pipecat_uplink_frames_sent();
  bool healthy = pipecat_wifi_connected() && pipecat_mdns_started() &&
                 pipecat_ota_server_started() && pipecat_xvf3800_present() &&
                 pipecat_webrtc_connected &&
                 pipecat_webrtc_server_heartbeat_fresh() &&
                 uplink_frames >= OTA_VALIDATION_MIN_UPLINK_FRAMES;
  if (!healthy) {
    static int64_t last_log_us = 0;
    int64_t now_us = esp_timer_get_time();
    if (now_us - last_log_us > 5000000LL) {
      last_log_us = now_us;
      ESP_LOGW(LOG_TAG,
               "OTA validation health failed: wifi=%d mdns=%d ota_http=%d "
               "xvf3800=%d peer=%d hb=%d uplink_frames=%lu",
               pipecat_wifi_connected(), pipecat_mdns_started(),
               pipecat_ota_server_started(), pipecat_xvf3800_present(),
               pipecat_webrtc_connected,
               pipecat_webrtc_server_heartbeat_fresh(),
               (unsigned long)uplink_frames);
    }
  }
  return healthy;
}

static esp_err_t save_uploaded_sha(const char *sha_hex, const char *label) {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(OTA_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_set_str(nvs, OTA_NVS_SHA_KEY, sha_hex);
  if (ret == ESP_OK)
    ret = nvs_set_str(nvs, OTA_NVS_LABEL_KEY, label);
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

static bool load_uploaded_sha_for_running(char *sha_hex, size_t sha_hex_len) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  char label[17] = {};
  char saved_sha[65] = {};
  size_t label_len = sizeof(label);
  size_t sha_len = sizeof(saved_sha);
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (ret != ESP_OK)
    return false;
  ret = nvs_get_str(nvs, OTA_NVS_LABEL_KEY, label, &label_len);
  if (ret == ESP_OK)
    ret = nvs_get_str(nvs, OTA_NVS_SHA_KEY, saved_sha, &sha_len);
  nvs_close(nvs);
  if (ret != ESP_OK || strncmp(label, running->label, sizeof(label)) != 0) {
    return false;
  }
  strlcpy(sha_hex, saved_sha, sha_hex_len);
  return true;
}

static esp_err_t save_dsp_param(const char *param, float value) {
  if (!pipecat_xvf_param_persistent(param) || !isfinite(value)) {
    return ESP_ERR_INVALID_ARG;
  }
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(DSP_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_set_blob(nvs, param, &value, sizeof(value));
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

static esp_err_t load_dsp_param(nvs_handle_t nvs, const char *param,
                                float *value) {
  size_t value_size = sizeof(*value);
  esp_err_t ret = nvs_get_blob(nvs, param, value, &value_size);
  if (ret == ESP_OK && value_size != sizeof(*value)) {
    return ESP_ERR_INVALID_SIZE;
  }
  return ret;
}

static esp_err_t clear_dsp_params() {
  nvs_handle_t nvs;
  esp_err_t ret = nvs_open(DSP_NVS_NAMESPACE, NVS_READWRITE, &nvs);
  if (ret != ESP_OK)
    return ret;
  ret = nvs_erase_all(nvs);
  if (ret == ESP_OK)
    ret = nvs_commit(nvs);
  nvs_close(nvs);
  return ret;
}

static void restore_dsp_default(const char *param) {
  float default_value = 0.0f;
  if (!pipecat_xvf_param_default(param, &default_value)) {
    ESP_LOGE(LOG_TAG, "nvs_dsp: %s has no baked fallback", param);
    return;
  }
  PipecatXvfTuneResult fallback = {};
  esp_err_t ret = pipecat_xvf_tune(param, default_value, &fallback);
  if (ret != ESP_OK || !fallback.applied) {
    ESP_LOGE(LOG_TAG, "nvs_dsp: %s baked fallback %.6g FAILED: %s applied=%d",
             param, (double)default_value, esp_err_to_name(ret),
             fallback.applied);
  } else {
    ESP_LOGW(LOG_TAG, "nvs_dsp: %s restored baked fallback %.6g", param,
             (double)fallback.applied_value);
  }
}

// Boot replay of one stored value with retries (t_24b971e7). An XVF control
// read gives up after XVF_CONTROL_RETRIES x 1 ms of CTRL_WAIT, and right after
// boot about 1 read in 20 does (bench, 2026-10-10). The write itself usually
// landed, but tune() reports applied=0. The old code then wrote the BAKED
// default over the stored value, so the unit ran asr_gain 1 / dtsensitive 15
// until the 15-min reconciler re-asserted NVS (seen on kitchen, theater and
// bench). A transient failure therefore retries the STORED value. The baked
// fallback stays only for a stored value that is itself invalid.
static constexpr int kReplayAttempts = 5;
static constexpr int kReplayRetryDelayMs = 20;

static esp_err_t replay_dsp_param(const char *param, float stored_value,
                                  PipecatXvfTuneResult *result) {
  esp_err_t ret = ESP_FAIL;
  for (int attempt = 1; attempt <= kReplayAttempts; attempt++) {
    ret = pipecat_xvf_tune(param, stored_value, result);
    if (ret == ESP_OK && result->applied) {
      if (attempt > 1) {
        ESP_LOGW(LOG_TAG, "nvs_dsp: %s replay applied on attempt %d/%d", param,
                 attempt, kReplayAttempts);
      }
      return ESP_OK;
    }
    if (ret == ESP_ERR_INVALID_ARG || ret == ESP_ERR_NOT_FOUND) {
      return ret;  // not transient: retrying cannot help
    }
    ESP_LOGW(LOG_TAG, "nvs_dsp: %s replay attempt %d/%d: %s applied=%d", param,
             attempt, kReplayAttempts, esp_err_to_name(ret), result->applied);
    vTaskDelay(pdMS_TO_TICKS(kReplayRetryDelayMs));
  }
  return ret == ESP_OK ? ESP_ERR_INVALID_RESPONSE : ret;
}

void pipecat_replay_xvf_params() {
  uint32_t applied = 0;
  nvs_handle_t nvs;
  esp_err_t open_ret = nvs_open(DSP_NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (open_ret == ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGI(LOG_TAG, "nvs_dsp: %lu params applied", (unsigned long)applied);
    return;
  }
  if (open_ret != ESP_OK) {
    ESP_LOGE(LOG_TAG, "nvs_dsp: namespace open failed: %s",
             esp_err_to_name(open_ret));
    ESP_LOGI(LOG_TAG, "nvs_dsp: %lu params applied", (unsigned long)applied);
    return;
  }

  for (size_t i = 0; i < pipecat_xvf_persistent_param_count(); i++) {
    const char *param = pipecat_xvf_persistent_param_name(i);
    float stored_value = 0.0f;
    esp_err_t load_ret = load_dsp_param(nvs, param, &stored_value);
    if (load_ret == ESP_ERR_NVS_NOT_FOUND) {
      continue;
    }
    if (load_ret != ESP_OK || !isfinite(stored_value)) {
      ESP_LOGE(LOG_TAG,
               "nvs_dsp: %s stored value invalid (%s); restoring baked default",
               param, esp_err_to_name(load_ret));
      restore_dsp_default(param);
      continue;
    }

    PipecatXvfTuneResult result = {};
    esp_err_t tune_ret = replay_dsp_param(param, stored_value, &result);
    if (tune_ret != ESP_OK) {
      // Never overwrite a valid stored value with the bake: the chip may well
      // hold the stored value already (write landed, readback timed out), and
      // the reconciler re-asserts NVS either way.
      ESP_LOGE(LOG_TAG,
               "nvs_dsp: %s replay %.6g FAILED after %d attempts: %s "
               "applied=%d; live value unverified",
               param, (double)stored_value, kReplayAttempts,
               esp_err_to_name(tune_ret), result.applied);
      continue;
    }

    applied++;
    ESP_LOGI(LOG_TAG,
             "nvs_dsp: %s stored=%.6g applied=%.6g readback=%s%.6g "
             "clamped=%d",
             param, (double)stored_value, (double)result.applied_value,
             result.readback_valid ? "" : "ack-only:", (double)result.readback,
             result.clamped);
    if (result.clamped) {
      esp_err_t save_ret = save_dsp_param(param, result.applied_value);
      if (save_ret != ESP_OK) {
        ESP_LOGE(LOG_TAG, "nvs_dsp: %s normalized-value persist failed: %s",
                 param, esp_err_to_name(save_ret));
      }
    }
  }
  nvs_close(nvs);
  ESP_LOGI(LOG_TAG, "nvs_dsp: %lu params applied", (unsigned long)applied);
}

static void running_partition_sha(char *sha_hex, size_t sha_hex_len) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  uint8_t sha[32] = {};
  esp_err_t ret = esp_partition_get_sha256(running, sha);
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "Unable to hash running partition: %s",
             esp_err_to_name(ret));
    strlcpy(sha_hex, "unknown", sha_hex_len);
    return;
  }
  bytes_to_hex(sha, sizeof(sha), sha_hex, sha_hex_len);
}

static void reboot_task(void *arg) {
  pipecat_led_ring_release();
  vTaskDelay(pdMS_TO_TICKS(OTA_REBOOT_DELAY_MS));
  ESP_LOGI(LOG_TAG, "Rebooting into OTA image");
  esp_restart();
}

// The running image's sha as /ota/status reports it (upload sha when the NVS
// binding is for this slot, else the partition validation hash). Computed once:
// hashing the partition takes ~1 s and the offer path must not pay it.
static char s_running_sha[65] = {};

const char *pipecat_ota_running_sha() {
  if (s_running_sha[0] == '\0') {
    if (!load_uploaded_sha_for_running(s_running_sha, sizeof(s_running_sha))) {
      running_partition_sha(s_running_sha, sizeof(s_running_sha));
    }
  }
  return s_running_sha;
}

// /ota/status.label: the optional NVS human label (§5.3). "" when unset.
static void load_sat_label(char *out, size_t capacity) {
  out[0] = '\0';
  nvs_handle_t nvs;
  if (nvs_open(OTA_NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK)
    return;
  size_t len = capacity;
  if (nvs_get_str(nvs, OTA_NVS_SAT_LABEL_KEY, out, &len) != ESP_OK)
    out[0] = '\0';
  nvs_close(nvs);
}

static esp_err_t ota_status_handler(httpd_req_t *req) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  get_running_ota_state(&state);

  char sha_hex[65] = {};
  strlcpy(sha_hex, pipecat_ota_running_sha(), sizeof(sha_hex));
  char label[33] = {};
  load_sat_label(label, sizeof(label));
  char label_json[80];
  pipecat_json_escape(label, label_json, sizeof(label_json));

  const esp_app_desc_t *app = esp_app_get_description();
  int64_t uptime_s = esp_timer_get_time() / 1000000LL;
  bool app_valid = ota_state_is_valid_for_status(state);
  // Server-liveness telemetry (t_56a17737): server_ping_gap_max_ms is the
  // longest gap between hub pings seen this boot (hub interval 30 s; the old
  // 35 s reboot threshold is what the kitchen tripped), media_liveness_holds
  // counts the episodes where a stale ping was outlived by downlink media.
  uint32_t ping_rx = 0, ping_gap_max_ms = 0, ping_age_ms = 0, media_holds = 0;
  pipecat_webrtc_server_liveness_stats(&ping_rx, &ping_gap_max_ms, &ping_age_ms,
                                       &media_holds);
  // Link health (GADGET-1, t_7b0aa1d9): rssi_dbm + heap on the status line
  // the hub already polls. ~110 bytes; body 896 (wifi fields) -> 1024 for it.
  char link_json[128];
  pipecat_link_health_json(link_json, sizeof(link_json));
  // Hub URL discovery (t_056748fb, spec §7 item 5): hub_url_source,
  // url_failures, resolver_timeouts, dns_servers (R5). ~110 bytes.
  char hub_json[160];
  pipecat_hub_url_status_json(hub_json, sizeof(hub_json));
  // Fleet identity (t_54916498 P4, §5.3): mac is THE identity (the hub asserts
  // it), offer_url is the EFFECTIVE hub address the next dial uses (nvs while
  // the policy dials it, else baked) so `check` compares it to hub_host;
  // baked_url beside it is the build-time name for the golden guard (Apollo r1
  // on PR #41, t_056748fb). label is the optional NVS human name. satellite_id
  // stays through the migration window: the baked id when one was built in,
  // else the label, else "fleet".
  const char *sat_id = PIPECAT_SATELLITE_ID[0] ? PIPECAT_SATELLITE_ID
                       : label[0]              ? label
                                               : "fleet";
  // Heap, not stack: the httpd task runs on 4 KB and the hub fields pushed
  // the stack body over it (bench panic 2026-10-13 04:13Z, t_056748fb).
  // +(2*HUB_URL_MAX_LEN+4) for the escaped effective URL, then the body.
  constexpr size_t kOfferJson = HUB_URL_MAX_LEN * 2 + 4;
  constexpr size_t kStatusBodyCapacity = 1536;
  char *offer_json = (char *)calloc(1, kOfferJson + kStatusBodyCapacity);
  if (offer_json == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    return ESP_FAIL;
  }
  char *body = offer_json + kOfferJson;
  pipecat_json_escape(pipecat_hub_url_effective(), offer_json, kOfferJson);
  snprintf(body, kStatusBodyCapacity,
           "{\"booted_slot\":\"%s\",\"app_valid\":%s,"
           "\"ota_state\":\"%s\",\"sha256\":\"%s\",\"uptime_s\":%" PRId64
           ",\"firmware_version\":\"%s\",\"xvf_version\":\"%s\","
           "\"satellite_id\":\"%s\",\"mac\":\"%s\",\"label\":\"%s\","
           "\"offer_url\":\"%s\",\"baked_url\":\"%s\","
           "\"mdns_hostname\":\"%s.local\","
           "\"reset_reason\":\"%s\",\"boot_fault_count\":%u,"
           "\"boots_since_poweron\":%u,\"net_watchdog_s\":%u,"
           "\"crash_boots\":%u,\"slot_flipped\":%u,"
           "\"audio_stack_free\":%lu,\"uplink_frames\":%lu,"
           "\"server_ping_rx\":%lu,\"server_ping_gap_max_ms\":%lu,"
           "\"server_ping_age_ms\":%lu,\"media_liveness_holds\":%lu,"
           "\"wifi_fast_rejoin\":%s,\"wifi_disconnects\":%u,"
           "\"wifi_fast_rejoins\":%u,\"wifi_fallback_rejoins\":%u,"
           "\"wifi_rejoin_last_ms\":%u,%s,%s}",
           running->label, app_valid ? "true" : "false", ota_state_name(state),
           sha_hex, uptime_s, app->version, pipecat_xvf3800_version(), sat_id,
           pipecat_sta_mac_str(), label_json, offer_json,
           PIPECAT_SMALLWEBRTC_URL, pipecat_hostname(),
           pipecat_reset_reason_name(), (unsigned)pipecat_boot_fault_count(),
           (unsigned)pipecat_boots_since_poweron(),
           (unsigned)pipecat_net_watchdog_deadline_s(),
           (unsigned)pipecat_crash_boots(), (unsigned)pipecat_slot_flipped(),
           (unsigned long)pipecat_audio_publisher_stack_free(),
           (unsigned long)pipecat_uplink_frames_sent(), (unsigned long)ping_rx,
           (unsigned long)ping_gap_max_ms, (unsigned long)ping_age_ms,
           (unsigned long)media_holds,
           pipecat_wifi_fast_rejoin_enabled() ? "true" : "false",
           (unsigned)pipecat_wifi_disconnects(),
           (unsigned)pipecat_wifi_fast_rejoins(),
           (unsigned)pipecat_wifi_fallback_rejoins(),
           (unsigned)pipecat_wifi_rejoin_last_ms(), link_json, hub_json);

  httpd_resp_set_type(req, "application/json");
  esp_err_t ret = httpd_resp_sendstr(req, body);
  free(offer_json);  // the one block; `body` is an interior pointer
  return ret;
}

// GET/POST/DELETE /hub/url (t_056748fb, spec §4.2 B-2). POST body
// {"url":"http://host[:port]/path"} (<= HUB_URL_MAX_LEN bytes, http only) ->
// NVS + redial; {"url":""} or DELETE erases -> baked + redial. Non-JSON,
// https, an oversize or malformed URL -> 400. Reply mirrors GET.
static esp_err_t hub_url_reply(httpd_req_t *req) {
  // One heap block for every buffer (4 KB httpd stack, see ota_status_handler).
  constexpr size_t kNvsJson = HUB_URL_MAX_LEN * 2 + 4;
  constexpr size_t kDns = 40;
  constexpr size_t kBody = 768;
  char *scratch = (char *)calloc(1, kNvsJson * 2 + kDns + kBody);
  if (scratch == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    return ESP_FAIL;
  }
  char *nvs_json = scratch;
  char *url_json = scratch + kNvsJson;
  char *dns = url_json + kNvsJson;
  char *body = dns + kDns;
  pipecat_json_escape(pipecat_hub_url_nvs(), nvs_json, kNvsJson);
  // `url` is the EFFECTIVE URL (the next dial's), the same value /ota/status
  // reports as offer_url: nvs while the policy dials it, else baked.
  pipecat_json_escape(pipecat_hub_url_effective(), url_json, kNvsJson);
  pipecat_dns_servers_str(dns, kDns);
  snprintf(body, kBody,
           "{\"url\":\"%s\",\"source\":\"%s\",\"hub_url_source\":\"%s\","
           "\"baked_url\":\"%s\",\"nvs_url\":\"%s\",\"url_failures\":%u,"
           "\"resolver_timeouts\":%u,\"cutovers_failed\":%u,"
           "\"dns_servers\":\"%s\"}",
           url_json, pipecat_hub_url_source_name(),
           pipecat_hub_url_source_name(), pipecat_hub_url_baked(), nvs_json,
           (unsigned)pipecat_hub_url_failures(),
           (unsigned)pipecat_hub_url_resolver_timeouts(),
           (unsigned)pipecat_hub_url_cutovers_failed(), dns);
  httpd_resp_set_type(req, "application/json");
  esp_err_t ret = httpd_resp_sendstr(req, body);
  free(scratch);
  return ret;
}

static esp_err_t hub_url_get_handler(httpd_req_t *req) {
  return hub_url_reply(req);
}

static esp_err_t hub_url_post_handler(httpd_req_t *req) {
  // The JSON wrapper around a 200-byte URL stays well under 512. Heap, not
  // stack (4 KB httpd task).
  constexpr int kRawCap = 512;
  if (req->content_len <= 0 || req->content_len >= kRawCap) {
    httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST,
        "{\"error\":\"body must be JSON {\\\"url\\\":...} under 512 bytes\"}");
    return ESP_FAIL;
  }
  char *raw = (char *)calloc(1, kRawCap);
  if (raw == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
    return ESP_FAIL;
  }
  int got = 0;
  while (got < req->content_len) {
    int n = httpd_req_recv(req, raw + got, req->content_len - got);
    if (n <= 0) {
      free(raw);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "{\"error\":\"short body\"}");
      return ESP_FAIL;
    }
    got += n;
  }
  raw[got] = '\0';
  cJSON *j = cJSON_Parse(raw);
  free(raw);
  const cJSON *j_url = j ? cJSON_GetObjectItem(j, "url") : nullptr;
  if (j == nullptr || j_url == nullptr || !cJSON_IsString(j_url) ||
      j_url->valuestring == nullptr) {
    cJSON_Delete(j);
    httpd_resp_send_err(
        req, HTTPD_400_BAD_REQUEST,
        "{\"error\":\"expected JSON {\\\"url\\\":\\\"http://...\\\"}\"}");
    return ESP_FAIL;
  }
  esp_err_t ret;
  if (j_url->valuestring[0] == '\0') {
    ret = pipecat_hub_url_erase();
  } else {
    ret = pipecat_hub_url_set(j_url->valuestring);
  }
  cJSON_Delete(j);
  if (ret == ESP_ERR_INVALID_ARG) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "{\"error\":\"url must be http://host[:port]/path, "
                        "<= 200 bytes, no https\"}");
    return ESP_FAIL;
  }
  if (ret != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "{\"error\":\"nvs write failed\"}");
    return ESP_FAIL;
  }
  return hub_url_reply(req);
}

static esp_err_t hub_url_delete_handler(httpd_req_t *req) {
  if (pipecat_hub_url_erase() != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "{\"error\":\"nvs erase failed\"}");
    return ESP_FAIL;
  }
  return hub_url_reply(req);
}

static esp_err_t ota_rollback_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  esp_err_t ret = httpd_resp_sendstr(req, "{\"status\":\"rollback_pending\"}");
  ESP_LOGW(LOG_TAG, "Manual OTA rollback requested");
  pipecat_led_ring_release();
  vTaskDelay(pdMS_TO_TICKS(150));
  esp_ota_mark_app_invalid_rollback_and_reboot();
  return ret;
}

static esp_err_t ota_upload_handler(httpd_req_t *req) {
  if (req->content_len <= 0) {
    httpd_resp_send_err(req, HTTPD_411_LENGTH_REQUIRED,
                        "Content-Length is required");
    return ESP_FAIL;
  }

  const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
  if (update == nullptr) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "No OTA update partition available");
    return ESP_FAIL;
  }

  ESP_LOGI(LOG_TAG, "OTA upload starting: %d bytes -> %s", req->content_len,
           update->label);

  esp_ota_handle_t ota_handle = 0;
  esp_err_t ret = esp_ota_begin(update, OTA_SIZE_UNKNOWN, &ota_handle);
  if (ret != ESP_OK) {
    ESP_LOGE(LOG_TAG, "esp_ota_begin failed: %s", esp_err_to_name(ret));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "OTA begin failed");
    return ESP_FAIL;
  }

  uint8_t *buf = (uint8_t *)malloc(OTA_CHUNK_SIZE);
  if (buf == nullptr) {
    esp_ota_abort(ota_handle);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "Unable to allocate OTA buffer");
    return ESP_FAIL;
  }

  mbedtls_sha256_context sha_ctx;
  mbedtls_sha256_init(&sha_ctx);
  mbedtls_sha256_starts(&sha_ctx, false);

  int remaining = req->content_len;
  int written = 0;
  while (remaining > 0) {
    int recv_len =
        httpd_req_recv(req, (char *)buf, MIN(remaining, OTA_CHUNK_SIZE));
    if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
      continue;
    }
    if (recv_len <= 0) {
      ESP_LOGE(LOG_TAG, "OTA upload recv failed: %d", recv_len);
      free(buf);
      mbedtls_sha256_free(&sha_ctx);
      esp_ota_abort(ota_handle);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                          "OTA upload receive failed");
      return ESP_FAIL;
    }

    ret = esp_ota_write(ota_handle, buf, recv_len);
    if (ret != ESP_OK) {
      ESP_LOGE(LOG_TAG, "esp_ota_write failed: %s", esp_err_to_name(ret));
      free(buf);
      mbedtls_sha256_free(&sha_ctx);
      esp_ota_abort(ota_handle);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                          "OTA write failed");
      return ESP_FAIL;
    }
    mbedtls_sha256_update(&sha_ctx, buf, recv_len);
    remaining -= recv_len;
    written += recv_len;
    if ((written % (256 * 1024)) < recv_len || remaining == 0) {
      ESP_LOGI(LOG_TAG, "OTA upload progress: %d/%d bytes", written,
               req->content_len);
    }
  }
  free(buf);

  uint8_t raw_sha[32] = {};
  char sha_hex[65] = {};
  mbedtls_sha256_finish(&sha_ctx, raw_sha);
  mbedtls_sha256_free(&sha_ctx);
  bytes_to_hex(raw_sha, sizeof(raw_sha), sha_hex, sizeof(sha_hex));

  ret = esp_ota_end(ota_handle);
  if (ret != ESP_OK) {
    ESP_LOGE(LOG_TAG, "esp_ota_end failed: %s", esp_err_to_name(ret));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA end failed");
    return ESP_FAIL;
  }

  ret = save_uploaded_sha(sha_hex, update->label);
  if (ret != ESP_OK) {
    ESP_LOGW(LOG_TAG, "Unable to persist uploaded SHA: %s",
             esp_err_to_name(ret));
  }

  ret = esp_ota_set_boot_partition(update);
  if (ret != ESP_OK) {
    ESP_LOGE(LOG_TAG, "esp_ota_set_boot_partition failed: %s",
             esp_err_to_name(ret));
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "OTA boot partition switch failed");
    return ESP_FAIL;
  }

  char body[128];
  snprintf(
      body, sizeof(body),
      "{\"status\":\"reboot_pending\",\"boot_slot\":\"%s\",\"sha256\":\"%s\"}",
      update->label, sha_hex);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req, body);
  xTaskCreate(reboot_task, "ota_reboot", 2048, NULL, 5, NULL);
  return ESP_OK;
}

void pipecat_init_mdns() {
  ESP_ERROR_CHECK(mdns_init());
  // Fleet identity (t_54916498 P4): hostname = baked PIPECAT_MDNS_HOSTNAME when
  // a per-room build set one, else xvf3800-<last 3 MAC bytes> (§5.3). Human
  // names live in AGH, generated from the manifest; the hub never trusts mDNS.
  const char *host = pipecat_hostname();
  static char instance[96];
  if (PIPECAT_MDNS_INSTANCE[0]) {
    strlcpy(instance, PIPECAT_MDNS_INSTANCE, sizeof(instance));
  } else {
    snprintf(instance, sizeof(instance), "XVF3800 Voice Satellite %s",
             pipecat_sta_mac_str());
  }
  ESP_ERROR_CHECK(mdns_hostname_set(host));
  ESP_ERROR_CHECK(mdns_instance_name_set(instance));
  mdns_txt_item_t service_txt[] = {
      {"mac", pipecat_sta_mac_str()},
      {"fw", "pipecat-house-satellite"},
      {"role", "xvf3800"},
  };
  // clang-format off
  ESP_ERROR_CHECK(mdns_service_add(instance, "_http", "_tcp",
                                   OTA_HTTP_PORT, service_txt,
                                   sizeof(service_txt) / sizeof(service_txt[0])));
  // clang-format on
  g_mdns_started = true;
  ESP_LOGI(LOG_TAG, "mDNS registered: %s.local (%s)", host, instance);
}

// POST /xvf/tune?param=<name>&value=<float>[&persist=0]. Persistent allowlisted
// params are committed to NVS only after typed write/readback succeeds.
// dac_atten is ack-only. persist=0 keeps one-off experiments volatile.
static esp_err_t xvf_tune_handler(httpd_req_t *req) {
  char query[128] = {0};
  char param[32] = {0};
  char value_s[32] = {0};
  char persist_s[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "param", param, sizeof(param)) != ESP_OK ||
      httpd_query_key_value(query, "value", value_s, sizeof(value_s)) !=
          ESP_OK) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"error\":\"need ?param=<name>&value=<float>\"}");
    return ESP_OK;
  }
  bool persist = httpd_query_key_value(query, "persist", persist_s,
                                       sizeof(persist_s)) != ESP_OK ||
                 strcmp(persist_s, "0") != 0;
  char *value_end = nullptr;
  float value = strtof(value_s, &value_end);
  if (value_end == value_s || *value_end != '\0' || !isfinite(value)) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_sendstr(req, "{\"error\":\"value must be a finite number\"}");
    return ESP_OK;
  }

  PipecatXvfTuneResult result = {};
  esp_err_t ret = pipecat_xvf_tune(param, value, &result);
  bool persisted = false;
  if (ret == ESP_OK && result.applied && persist &&
      pipecat_xvf_param_persistent(param)) {
    ret = save_dsp_param(param, result.applied_value);
    if (ret == ESP_OK) {
      persisted = true;
    }
  } else if (ret == ESP_OK && result.applied && persist) {
    // Self-persisting params (led_brightness) store outside xvf_dsp.
    esp_err_t self_ret = ESP_OK;
    if (pipecat_xvf_param_self_persist(param, result.applied_value,
                                       &self_ret)) {
      ret = self_ret;
      persisted = ret == ESP_OK;
    }
  }

  char body[320];
  if (ret == ESP_OK) {
    if (result.readback_valid) {
      snprintf(body, sizeof(body),
               "{\"ok\":true,\"param\":\"%s\",\"requested\":%.6g,"
               "\"value\":%.6g,\"readback\":%.6g,\"applied\":true,"
               "\"clamped\":%s,\"persisted\":%s}",
               param, (double)value, (double)result.applied_value,
               (double)result.readback, result.clamped ? "true" : "false",
               persisted ? "true" : "false");
    } else {
      snprintf(body, sizeof(body),
               "{\"ok\":true,\"param\":\"%s\",\"requested\":%.6g,"
               "\"value\":%.6g,\"readback\":null,\"applied\":null,"
               "\"clamped\":%s,\"persisted\":%s}",
               param, (double)value, (double)result.applied_value,
               result.clamped ? "true" : "false", persisted ? "true" : "false");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, body);
  } else if (ret == ESP_ERR_NOT_FOUND) {
    httpd_resp_set_status(req, "404 Not Found");
    snprintf(body, sizeof(body), "{\"error\":\"unknown param '%s'\"}", param);
    httpd_resp_sendstr(req, body);
  } else if (ret == ESP_ERR_INVALID_ARG) {
    httpd_resp_set_status(req, "400 Bad Request");
    snprintf(body, sizeof(body), "{\"error\":\"invalid value for '%s'\"}",
             param);
    httpd_resp_sendstr(req, body);
  } else {
    httpd_resp_set_status(req, "500 Internal Server Error");
    snprintf(body, sizeof(body), "{\"error\":\"tune/persist failed: %s\"}",
             esp_err_to_name(ret));
    httpd_resp_sendstr(req, body);
  }
  return ESP_OK;
}

#if PIPECAT_XVF_ROUTE_CAL
// /xvf/route (t_3565803e): temporary raw-mic / reference output routing for
// microphone calibration. Bench calibration build only. See xvf_route_cal.h.
//   GET  /xvf/route                                  live routing + state
//   POST /xvf/route?l=<cat>,<src>&r=<cat>,<src>[&ttl_ms=N]   set (TTL clamped)
//   POST /xvf/route?op=restore                       production routing now
static esp_err_t xvf_route_send(httpd_req_t *req, esp_err_t ret,
                                const PipecatXvfRouteState &st) {
  char body[320];
  snprintf(body, sizeof(body),
           "{\"ok\":%s,\"error\":\"%s\",\"active\":%s,\"readback_valid\":%s,"
           "\"l\":[%u,%u],\"r\":[%u,%u],\"remaining_ms\":%lu,\"sets\":%lu,"
           "\"restores\":%lu,\"restore_failures\":%lu,\"last_restore\":\"%s\"}",
           ret == ESP_OK ? "true" : "false",
           ret == ESP_OK ? "" : esp_err_to_name(ret),
           st.active ? "true" : "false", st.readback_valid ? "true" : "false",
           st.l[0], st.l[1], st.r[0], st.r[1], (unsigned long)st.remaining_ms,
           (unsigned long)st.sets, (unsigned long)st.restores,
           (unsigned long)st.restore_failures,
           st.last_restore ? st.last_restore : "none");
  if (ret == ESP_ERR_INVALID_ARG) {
    httpd_resp_set_status(req, "400 Bad Request");
  } else if (ret != ESP_OK) {
    httpd_resp_set_status(req, "500 Internal Server Error");
  }
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, body);
}

static esp_err_t xvf_route_get_handler(httpd_req_t *req) {
  PipecatXvfRouteState st = {};
  pipecat_xvf_route_state(&st);
  return xvf_route_send(req, ESP_OK, st);
}

static esp_err_t xvf_route_post_handler(httpd_req_t *req) {
  char query[96] = {0};
  char op[16] = {0};
  char l_s[8] = {0};
  char r_s[8] = {0};
  char ttl_s[12] = {0};
  PipecatXvfRouteState st = {};
  st.last_restore = "none";
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return xvf_route_send(req, ESP_ERR_INVALID_ARG, st);
  }
  if (httpd_query_key_value(query, "op", op, sizeof(op)) == ESP_OK) {
    if (strcmp(op, "restore") != 0) {
      return xvf_route_send(req, ESP_ERR_INVALID_ARG, st);
    }
    esp_err_t ret = pipecat_xvf_route_restore(&st);
    return xvf_route_send(req, ret, st);
  }
  uint8_t lc = 0, ls = 0, rc = 0, rs = 0;
  if (httpd_query_key_value(query, "l", l_s, sizeof(l_s)) != ESP_OK ||
      httpd_query_key_value(query, "r", r_s, sizeof(r_s)) != ESP_OK ||
      !xvf_route_cal_parse(l_s, &lc, &ls) ||
      !xvf_route_cal_parse(r_s, &rc, &rs)) {
    return xvf_route_send(req, ESP_ERR_INVALID_ARG, st);
  }
  uint32_t ttl = 0;
  if (httpd_query_key_value(query, "ttl_ms", ttl_s, sizeof(ttl_s)) == ESP_OK) {
    char *end = nullptr;
    unsigned long v = strtoul(ttl_s, &end, 10);
    if (end == ttl_s || *end != '\0') {
      return xvf_route_send(req, ESP_ERR_INVALID_ARG, st);
    }
    ttl = v > 0xFFFFFFFFul ? 0xFFFFFFFFu : (uint32_t)v;
  }
  esp_err_t ret = pipecat_xvf_route_set(lc, ls, rc, rs, ttl, &st);
  return xvf_route_send(req, ret, st);
}
#endif  // PIPECAT_XVF_ROUTE_CAL

// GET /xvf/params[?reset=1] — report the durable device-owned source of truth.
static esp_err_t xvf_params_handler(httpd_req_t *req) {
  char query[64] = {0};
  char reset[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "reset", reset, sizeof(reset)) == ESP_OK &&
      strcmp(reset, "1") == 0) {
    esp_err_t ret = clear_dsp_params();
    if (ret != ESP_OK) {
      httpd_resp_set_status(req, "500 Internal Server Error");
      char error_body[96];
      snprintf(error_body, sizeof(error_body),
               "{\"error\":\"NVS reset failed: %s\"}", esp_err_to_name(ret));
      return httpd_resp_sendstr(req, error_body);
    }
    ESP_LOGW(LOG_TAG, "nvs_dsp: namespace cleared by /xvf/params?reset=1");
    httpd_resp_set_type(req, "application/json");
    char reset_body[128];
    snprintf(reset_body, sizeof(reset_body),
             "{\"ok\":true,\"reset\":true,\"xvf_version\":\"%s\","
             "\"params\":{},\"count\":0}",
             pipecat_xvf3800_version());
    return httpd_resp_sendstr(req, reset_body);
  }

  // Heap, not the 4 KB httpd task stack (same rule as playback_stats).
  // +512 for the `redial` object (t_db77e56b); the live body is ~500 B.
  static constexpr size_t kParamsBodyCapacity = PIPECAT_REDIAL ? 1536 : 1024;
  char *body = static_cast<char *>(calloc(1, kParamsBodyCapacity));
  if (body == nullptr) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(
        req, "{\"error\":\"Unable to allocate params response\"}");
  }
  size_t used = static_cast<size_t>(snprintf(
      body, kParamsBodyCapacity, "{\"xvf_version\":\"%s\",\"params\":{",
      pipecat_xvf3800_version()));
  uint32_t count = 0;
  nvs_handle_t nvs;
  esp_err_t open_ret = nvs_open(DSP_NVS_NAMESPACE, NVS_READONLY, &nvs);
  if (open_ret == ESP_OK) {
    for (size_t i = 0; i < pipecat_xvf_persistent_param_count(); i++) {
      const char *param = pipecat_xvf_persistent_param_name(i);
      float value = 0.0f;
      esp_err_t load_ret = load_dsp_param(nvs, param, &value);
      if (load_ret == ESP_ERR_NVS_NOT_FOUND)
        continue;
      if (load_ret != ESP_OK) {
        ESP_LOGE(LOG_TAG, "nvs_dsp: introspection read %s failed: %s", param,
                 esp_err_to_name(load_ret));
        continue;
      }
      int written = isfinite(value)
                        ? snprintf(body + used, kParamsBodyCapacity - used,
                                   "%s\"%s\":%.9g", count ? "," : "", param,
                                   (double)value)
                        : snprintf(body + used, kParamsBodyCapacity - used,
                                   "%s\"%s\":null", count ? "," : "", param);
      if (written < 0 ||
          static_cast<size_t>(written) >= kParamsBodyCapacity - used) {
        nvs_close(nvs);
        free(body);
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req,
                                  "{\"error\":\"params response overflow\"}");
      }
      used += static_cast<size_t>(written);
      count++;
    }
    nvs_close(nvs);
  } else if (open_ret != ESP_ERR_NVS_NOT_FOUND) {
    free(body);
    httpd_resp_set_status(req, "500 Internal Server Error");
    char error_body[96];
    snprintf(error_body, sizeof(error_body),
             "{\"error\":\"NVS open failed: %s\"}", esp_err_to_name(open_ret));
    return httpd_resp_sendstr(req, error_body);
  }

  // Read-only firmware build identity + unattended-recovery state
  // (t_9d8fad45): which source commit is live, when it was compiled, and
  // where the boot guard / network watchdog ladder stands.
  const esp_app_desc_t *app = esp_app_get_description();
  int tail = snprintf(
      body + used, kParamsBodyCapacity - used,
      "},\"count\":%lu,"
      "\"build\":{\"git_sha\":\"%s\",\"dirty\":%s,\"version\":\"%s\","
      "\"built\":\"%s %s\",\"idf\":\"%s\"},"
      "\"boot_guard\":{\"reset_reason\":\"%s\",\"fault_boots\":%u,"
      "\"boots_since_poweron\":%u,\"netwdt_restarts\":%u,"
      "\"crash_boots\":%u,\"slot_flipped\":%u,"
      "\"net_watchdog_s\":%u,\"uptime_s\":%lld}",
      (unsigned long)count, PIPECAT_BUILD_GIT_SHA,
      PIPECAT_BUILD_GIT_DIRTY ? "true" : "false", app->version, app->date,
      app->time, app->idf_ver, pipecat_reset_reason_name(),
      (unsigned)pipecat_boot_fault_count(),
      (unsigned)pipecat_boots_since_poweron(),
      (unsigned)pipecat_netwdt_restarts(), (unsigned)pipecat_crash_boots(),
      (unsigned)pipecat_slot_flipped(),
      (unsigned)pipecat_net_watchdog_deadline_s(),
      (long long)(esp_timer_get_time() / 1000000LL));
  if (tail < 0 || static_cast<size_t>(tail) >= kParamsBodyCapacity - used) {
    free(body);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"params response overflow\"}");
  }
  used += static_cast<size_t>(tail);
#if PIPECAT_REDIAL
  // Re-offer-without-restart telemetry (t_db77e56b): sits next to boot_guard
  // because fault_boots/netwdt_restarts above are the pass-criterion
  // counters it is measured against. Owned by webrtc.cpp.
  if (used + 1 < kParamsBodyCapacity) {
    body[used++] = ',';
    used += pipecat_webrtc_redial_json(body + used, kParamsBodyCapacity - used);
  }
#endif
  if (used + 2 > kParamsBodyCapacity) {
    free(body);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"params response overflow\"}");
  }
  body[used++] = '}';
  body[used] = '\0';
  httpd_resp_set_type(req, "application/json");
  esp_err_t sent = httpd_resp_sendstr(req, body);
  free(body);
  return sent;
}

// GET /xvf/read?param=<name> — non-mutating typed register read for exact
// pre-change baselines. Ack-only codec controls report null.
static esp_err_t xvf_read_handler(httpd_req_t *req) {
  char query[64] = {0};
  char param[32] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "param", param, sizeof(param)) != ESP_OK) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"need ?param=<name>\"}");
  }

  float readback = 0.0f;
  bool readback_valid = false;
  esp_err_t ret = pipecat_xvf_read_param(param, &readback, &readback_valid);
  char body[256];
  if (ret == ESP_OK) {
    if (readback_valid) {
      snprintf(body, sizeof(body),
               "{\"ok\":true,\"param\":\"%s\",\"readback\":%.9g}", param,
               (double)readback);
    } else {
      snprintf(body, sizeof(body),
               "{\"ok\":true,\"param\":\"%s\",\"readback\":null}", param);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
  }
  if (ret == ESP_ERR_NOT_FOUND) {
    // Not a tune param: try the READ-ONLY diagnostic register table.
    float values[4] = {};
    size_t count = 0;
    ret = pipecat_xvf_read_diag(param, values, 4, &count);
    if (ret == ESP_OK) {
      int used = snprintf(body, sizeof(body),
                          "{\"ok\":true,\"param\":\"%s\",\"readonly\":true,"
                          "\"readback\":%s",
                          param, count > 1 ? "[" : "");
      for (size_t i = 0;
           i < count && used > 0 && static_cast<size_t>(used) < sizeof(body);
           i++) {
        const char *sep = i + 1 < count ? "," : "";
        used += isfinite(values[i])
                    ? snprintf(body + used, sizeof(body) - used, "%.9g%s",
                               (double)values[i], sep)
                    : snprintf(body + used, sizeof(body) - used, "null%s", sep);
      }
      if (used > 0 && static_cast<size_t>(used) < sizeof(body)) {
        used += snprintf(body + used, sizeof(body) - used, "%s}",
                         count > 1 ? "]" : "");
      }
      if (used <= 0 || static_cast<size_t>(used) >= sizeof(body)) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req,
                                  "{\"error\":\"read response overflow\"}");
      }
      httpd_resp_set_type(req, "application/json");
      return httpd_resp_sendstr(req, body);
    }
  }
  if (ret == ESP_ERR_NOT_FOUND) {
    httpd_resp_set_status(req, "404 Not Found");
    snprintf(body, sizeof(body), "{\"error\":\"unknown param '%s'\"}", param);
  } else {
    httpd_resp_set_status(req, "500 Internal Server Error");
    snprintf(body, sizeof(body), "{\"error\":\"read failed: %s\"}",
             esp_err_to_name(ret));
  }
  return httpd_resp_sendstr(req, body);
}

// GET /xvf/dump — FULL read-only register dump (t_a527ebfa): every readable
// row of the XVF3800 host control map that fits one I2C read, streamed as one
// JSON object {"xvf_version":..,"satellite_id":..,"count":N,"regs":{...}}.
// Rows the image does not implement carry "err" instead of "v". ~120 I2C
// reads, well under a second; nothing is written.
//
// t_d355a513 additions:
//  - "volatile":[names] lists the live-telemetry rows (idle times, azimuths,
//    AGC gain); "dsp_fingerprint" = sha256 hex of the CANONICAL serialisation
//    of every OTHER row: '{' + those rows' rendered members (byte-identical to
//    what "regs" carries) joined by ',' + '}'. Two chips with the same
//    configuration state produce the same fingerprint; the hub recomputes it
//    from the dump (pcv satellitectl xvf-diff) to prove the contract.
//  - Rate limit: one dump in flight, 10 s cooldown after the previous one
//    finished -> 429 + Retry-After. Bounds the I2C load a polling loop can put
//    on the shared control bus (the LED task and /xvf/* use the same bus).
static constexpr int64_t kXvfDumpCooldownUs = 10LL * 1000 * 1000;
static std::atomic<bool> g_xvf_dump_busy{false};
static std::atomic<int64_t> g_xvf_dump_done_us{0};

static esp_err_t xvf_dump_stream(httpd_req_t *req) {
  char line[256];
  httpd_resp_set_type(req, "application/json");
  const size_t n = pipecat_xvf_dump_count();
  int used = snprintf(line, sizeof(line),
                      "{\"ok\":true,\"mac\":\"%s\",\"hostname\":\"%s\","
                      "\"xvf_version\":\"%s\",\"count\":%u,\"regs\":{",
                      pipecat_sta_mac_str(), pipecat_hostname(),
                      pipecat_xvf3800_version(), (unsigned)n);
  if (used <= 0 || static_cast<size_t>(used) >= sizeof(line) ||
      httpd_resp_send_chunk(req, line, used) != ESP_OK) {
    return ESP_FAIL;
  }
  mbedtls_sha256_context fp;
  mbedtls_sha256_init(&fp);
  mbedtls_sha256_starts(&fp, false);
  mbedtls_sha256_update(&fp, reinterpret_cast<const unsigned char *>("{"), 1);
  unsigned fp_rows = 0;
  for (size_t i = 0; i < n; i++) {
    if (!pipecat_xvf_dump_row(i, line, sizeof(line) - 1)) {
      snprintf(line, sizeof(line), "\"row%u\":{\"err\":\"render\"}",
               (unsigned)i);
    }
    if (!pipecat_xvf_dump_row_volatile(i)) {
      if (fp_rows++ > 0) {
        mbedtls_sha256_update(&fp, reinterpret_cast<const unsigned char *>(","),
                              1);
      }
      mbedtls_sha256_update(&fp, reinterpret_cast<const unsigned char *>(line),
                            strlen(line));
    }
    if (i + 1 < n) {
      strlcat(line, ",", sizeof(line));
    }
    if (httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN) != ESP_OK) {
      mbedtls_sha256_free(&fp);
      return ESP_FAIL;
    }
  }
  mbedtls_sha256_update(&fp, reinterpret_cast<const unsigned char *>("}"), 1);
  unsigned char digest[32];
  mbedtls_sha256_finish(&fp, digest);
  mbedtls_sha256_free(&fp);
  if (httpd_resp_send_chunk(req, "},\"volatile\":[", HTTPD_RESP_USE_STRLEN) !=
      ESP_OK) {
    return ESP_FAIL;
  }
  bool first = true;
  for (size_t i = 0; i < n; i++) {
    if (!pipecat_xvf_dump_row_volatile(i)) {
      continue;
    }
    const char *name = pipecat_xvf_dump_row_name(i);
    used = snprintf(line, sizeof(line), "%s\"%s\"", first ? "" : ",",
                    name ? name : "?");
    first = false;
    if (used <= 0 || static_cast<size_t>(used) >= sizeof(line) ||
        httpd_resp_send_chunk(req, line, used) != ESP_OK) {
      return ESP_FAIL;
    }
  }
  char hex[65];
  for (size_t i = 0; i < sizeof(digest); i++) {
    snprintf(hex + 2 * i, 3, "%02x", digest[i]);
  }
  used = snprintf(line, sizeof(line),
                  "],\"fingerprint_rows\":%u,\"dsp_fingerprint\":\"%s\"}",
                  fp_rows, hex);
  if (used <= 0 || static_cast<size_t>(used) >= sizeof(line) ||
      httpd_resp_send_chunk(req, line, used) != ESP_OK) {
    return ESP_FAIL;
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t xvf_dump_handler(httpd_req_t *req) {
  const int64_t now = esp_timer_get_time();
  const int64_t done = g_xvf_dump_done_us.load();
  bool expected = false;
  if ((done != 0 && now - done < kXvfDumpCooldownUs) ||
      !g_xvf_dump_busy.compare_exchange_strong(expected, true)) {
    const int64_t wait_us = done != 0 && now - done < kXvfDumpCooldownUs
                                ? kXvfDumpCooldownUs - (now - done)
                                : kXvfDumpCooldownUs;
    char retry[8];
    snprintf(retry, sizeof(retry), "%lld",
             (long long)((wait_us + 999999) / 1000000));
    httpd_resp_set_status(req, "429 Too Many Requests");
    httpd_resp_set_hdr(req, "Retry-After", retry);
    httpd_resp_set_type(req, "application/json");
    char body[96];
    snprintf(body, sizeof(body),
             "{\"ok\":false,\"error\":\"rate_limited\",\"retry_after_s\":%s}",
             retry);
    return httpd_resp_sendstr(req, body);
  }
  esp_err_t ret = xvf_dump_stream(req);
  g_xvf_dump_done_us.store(esp_timer_get_time());
  g_xvf_dump_busy.store(false);
  return ret;
}

// GET /xvf/beam — phase-independent, point-in-time XVF beam telemetry.
static esp_err_t xvf_beam_handler(httpd_req_t *req) {
  PipecatXvfBeamTelemetry telemetry = {};
  esp_err_t ret = pipecat_xvf_read_beam(&telemetry);
  httpd_resp_set_type(req, "application/json");
  if (ret != ESP_OK) {
    char error_body[96];
    httpd_resp_set_status(req, "503 Service Unavailable");
    snprintf(error_body, sizeof(error_body),
             "{\"ok\":false,\"error\":\"XVF beam read failed: %s\"}",
             esp_err_to_name(ret));
    return httpd_resp_sendstr(req, error_body);
  }

  char body[384];
  if (!pipecat_xvf_beam_json(&telemetry, body, sizeof(body))) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(
        req, "{\"ok\":false,\"error\":\"beam response overflow\"}");
  }
  return httpd_resp_sendstr(req, body);
}

#if PIPECAT_XVF_AEC_FILTER
// GET /xvf/aec_filter?mic=N[&far=0] — AEC filter coefficients for one
// (far, mic) pair (t_c1bfa4f6), as raw little-endian float32, the exact byte
// format of `xvf_host --get-aec-filter` <file>.f<far>.m<mic>, so XMOS
// `xvf_tools.py read_aec_filter` computes the peak/mean dB criterion from it.
// One pair per request keeps each read bounded (~205 pages, 5 s budget); the
// reader yields per page and never bypasses the AEC. No state persists.
static esp_err_t xvf_aec_filter_handler(httpd_req_t *req) {
  char query[48] = {0};
  char mic_arg[8] = {0};
  char far_arg[8] = {0};
  char body[160];
  httpd_resp_set_type(req, "application/json");
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "mic", mic_arg, sizeof(mic_arg)) != ESP_OK) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"need ?mic=<n>[&far=<n>]\"}");
  }
  if (httpd_query_key_value(query, "far", far_arg, sizeof(far_arg)) != ESP_OK) {
    strcpy(far_arg, "0");
  }
  char *mic_end = nullptr;
  char *far_end = nullptr;
  long mic = strtol(mic_arg, &mic_end, 10);
  long far = strtol(far_arg, &far_end, 10);
  if (mic_end == mic_arg || *mic_end != '\0' || far_end == far_arg ||
      *far_end != '\0') {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, "{\"error\":\"mic/far must be integers\"}");
  }

  float *coeffs = static_cast<float *>(
      heap_caps_malloc(XVF_AEC_FILTER_MAX_COEFFS * sizeof(float),
                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (coeffs == nullptr) {
    coeffs =
        static_cast<float *>(malloc(XVF_AEC_FILTER_MAX_COEFFS * sizeof(float)));
  }
  if (coeffs == nullptr) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"no memory\"}");
  }

  XvfAecFilterResult result = {};
  int64_t started_us = esp_timer_get_time();
  esp_err_t ret = pipecat_xvf_read_aec_filter(
      static_cast<int32_t>(far), static_cast<int32_t>(mic), coeffs,
      XVF_AEC_FILTER_MAX_COEFFS, &result);
  long read_ms = static_cast<long>((esp_timer_get_time() - started_us) / 1000);
  if (ret != ESP_OK) {
    free(coeffs);
    httpd_resp_set_status(req, "503 Service Unavailable");
    snprintf(body, sizeof(body), "{\"error\":\"aec filter read: %s\"}",
             esp_err_to_name(ret));
    return httpd_resp_sendstr(req, body);
  }
  if (result.status != XvfAecFilterStatus::OK) {
    free(coeffs);
    const char *status_line = "502 Bad Gateway";
    if (result.status == XvfAecFilterStatus::BAD_INDEX) {
      status_line = "400 Bad Request";
    } else if (result.status == XvfAecFilterStatus::TIMEOUT) {
      status_line = "504 Gateway Timeout";
    }
    httpd_resp_set_status(req, status_line);
    snprintf(body, sizeof(body),
             "{\"ok\":false,\"status\":\"%s\",\"io_error\":\"%s\","
             "\"num_mics\":%ld,\"num_farends\":%ld,\"pages\":%lu,"
             "\"aborted\":%s,\"read_ms\":%ld}",
             xvf_aec_filter_status_name(result.status),
             result.io_error ? esp_err_to_name(result.io_error) : "",
             (long)result.num_mics, (long)result.num_farends,
             (unsigned long)result.pages, result.aborted ? "true" : "false",
             read_ms);
    return httpd_resp_sendstr(req, body);
  }

  // httpd keeps header pointers until the response is sent.
  char hdr_length[12];
  char hdr_far[12];
  char hdr_mic[12];
  char hdr_read_ms[12];
  snprintf(hdr_length, sizeof(hdr_length), "%lu", (unsigned long)result.length);
  snprintf(hdr_far, sizeof(hdr_far), "%ld", far);
  snprintf(hdr_mic, sizeof(hdr_mic), "%ld", mic);
  snprintf(hdr_read_ms, sizeof(hdr_read_ms), "%ld", read_ms);
  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "X-AEC-Filter-Length", hdr_length);
  httpd_resp_set_hdr(req, "X-AEC-Far", hdr_far);
  httpd_resp_set_hdr(req, "X-AEC-Mic", hdr_mic);
  httpd_resp_set_hdr(req, "X-AEC-Read-Ms", hdr_read_ms);
  // ESP32-S3 is little-endian: the float array is already the file format.
  esp_err_t sent = httpd_resp_send(req, reinterpret_cast<const char *>(coeffs),
                                   result.length * sizeof(float));
  free(coeffs);
  return sent;
}
#endif  // PIPECAT_XVF_AEC_FILTER

// GET /playback/stats[?prebuffer_ms=N] — cumulative ring/playback counters.
// Crackle triage: underruns>0 during crackle = delivery timing (raise
// prebuffer_ms); clean counters during crackle = look below the ring
// (XVF/codec registers). prebuffer_ms is volatile (default 120, media.cpp).
extern volatile uint32_t g_play_stat_frames;
extern volatile uint32_t g_play_stat_write_fail;
extern volatile uint32_t g_play_stat_underruns;
extern volatile uint32_t g_play_stat_plc;
extern volatile uint32_t g_play_stat_fec;
// gap_resumes: full-ring-drain followed by refill within the resume window
// (default 750ms) = a mid-speech gap the old underruns counter missed
// (blind spot proven 2026-07-11: audible gaps with underruns=0).
extern volatile uint32_t g_play_stat_gap_resumes;
extern volatile uint32_t g_play_prebuffer_samples;
// Phase 6 adaptive prebuffer (NetEQ-lite, dark unless
// PIPECAT_ADAPTIVE_PREBUFFER=1): effective prebuffer actually in force +
// cumulative step transitions. Adaptive off => effective==prebuffer_ms,
// steps=0.
extern volatile uint32_t g_play_prebuffer_effective_ms;
extern volatile uint32_t g_play_prebuffer_steps;
// Decimator droop compensator (t_1ce88efe) cost accounting. This filter runs
// ON the audio publisher task, which the RTP publisher shares; the "No audio
// frame" peer-churn scar came from exactly that task being starved. These are
// the numbers that make the cost a fact instead of an assumption. Only with
// PIPECAT_DECIM_COMP=1 (t_4f8fe707: built, never flashed, needs its own card);
// the default /playback/stats body is the live one, without decim_comp_*
// fields.
#if PIPECAT_DECIM_COMP
extern volatile uint32_t g_decim_comp_last_us;
extern volatile uint32_t g_decim_comp_max_us;
extern volatile uint32_t g_decim_comp_frames;
extern volatile uint64_t g_decim_comp_total_us;
#define DECIM_COMP_STATS_FMT                             \
  "\"decim_comp\":%u,\"decim_comp_last_us\":%lu,"        \
  "\"decim_comp_max_us\":%lu,\"decim_comp_frames\":%lu," \
  "\"decim_comp_total_us\":%llu,"
#define DECIM_COMP_STATS_ARGS                                                 \
  , (unsigned)PIPECAT_DECIM_COMP, (unsigned long)g_decim_comp_last_us,        \
      (unsigned long)g_decim_comp_max_us, (unsigned long)g_decim_comp_frames, \
      (unsigned long long)g_decim_comp_total_us
#else
#define DECIM_COMP_STATS_FMT ""
#define DECIM_COMP_STATS_ARGS
#endif
// From vendored components/peer/rtp.c — splits reordering from true loss.
extern "C" {
extern volatile uint32_t g_rtp_late_drops;
extern volatile uint32_t g_rtp_gap_events;
// RED / RFC 2198 counters (audio-resilience ladder Phase 3, 2026-07-11).
// packets_received is the frozen loss_burden denominator (ladder spec REV 3):
//   loss_burden = (plc + fec + red_recovered + nack_recovered) /
//   packets_received
extern volatile uint32_t g_rtp_packets_received;
extern volatile uint32_t g_red_recovered;
extern volatile uint32_t g_red_dup_drops;
// NACK retransmit counters (audio-resilience ladder Phase 5, 2026-07-12).
// Always linked (rtp.c defines them unconditionally); they stay 0 unless the
// firmware was built with PIPECAT_NACK=1 AND the server lane is enabled.
extern volatile uint32_t g_nack_sent;
extern volatile uint32_t g_nack_recovered;
extern volatile uint32_t g_nack_late;
extern volatile uint32_t g_nack_last_rtt_ms;
extern volatile uint32_t g_nack_max_rtt_ms;
extern volatile uint32_t g_nack_rtt_sample_total;
extern volatile uint32_t g_nack_rtx_arrived;
extern volatile uint32_t g_nack_auto_dark;
extern volatile uint32_t g_rtx_malformed;
extern size_t rtp_nack_format_rtt_samples(char *out, size_t capacity);
extern volatile uint32_t g_rtvi_rx_total;
extern volatile uint32_t g_rtvi_rx_server_msg;
extern volatile uint32_t g_rtvi_rx_rtx;
extern volatile uint32_t g_rtvi_rx_parse_fail;
extern volatile uint32_t g_rtvi_rx_dropped;
#ifdef PIPECAT_NACK
extern volatile uint32_t g_sctp_dcep_open_rx_sid0;
extern volatile uint32_t g_sctp_dcep_open_rx_sid2;
extern volatile uint32_t g_sctp_dcep_ack_tx_sid0;
extern volatile uint32_t g_sctp_dcep_ack_tx_sid2;
extern volatile uint32_t g_sctp_dcep_ack_rx_sid0;
extern volatile uint32_t g_sctp_dcep_ack_rx_sid2;
extern volatile uint32_t g_sctp_reconfig_rx;
extern volatile uint32_t g_sctp_reconfig_tx;
extern volatile uint32_t g_sctp_abort_tx;
#else
static constexpr uint32_t g_sctp_dcep_open_rx_sid0 = 0;
static constexpr uint32_t g_sctp_dcep_open_rx_sid2 = 0;
static constexpr uint32_t g_sctp_dcep_ack_tx_sid0 = 0;
static constexpr uint32_t g_sctp_dcep_ack_tx_sid2 = 0;
static constexpr uint32_t g_sctp_dcep_ack_rx_sid0 = 0;
static constexpr uint32_t g_sctp_dcep_ack_rx_sid2 = 0;
static constexpr uint32_t g_sctp_reconfig_rx = 0;
static constexpr uint32_t g_sctp_reconfig_tx = 0;
static constexpr uint32_t g_sctp_abort_tx = 0;
#endif
}
void pipecat_play_selftest_clip();

// POST /playback/selftest — play the flash-embedded clip straight into the
// playback ring: NO opus, NO network. Splits opus/transport vs DAC/analog.
static esp_err_t playback_selftest_handler(httpd_req_t *req) {
  pipecat_play_selftest_clip();
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(
      req,
      "{\"ok\":true,\"path\":\"flash->ring->FIR->I2S (no opus/network)\"}");
  return ESP_OK;
}

#if PIPECAT_ARRIVAL_TRACE
#include "arrival_trace.h"
// GET /playback/stats?trace_from=N (t_5faf78b4): text dump of trace records
// [max(N, head-cap), min(head, N+1024)). First line "head <H> first <F>";
// then "<idx> <t_ms> <kind> <seq> <aux>" per record still in the ring.
static esp_err_t playback_trace_send(httpd_req_t *req, uint32_t from) {
  uint32_t head = at_head();
  uint32_t end = head - from > 1024 ? from + 1024 : head;
  if ((int32_t)(head - from) < 0)
    end = from = head;
  char line[64];
  httpd_resp_set_type(req, "text/plain");
  snprintf(line, sizeof(line), "head %lu first %lu\n", (unsigned long)head,
           (unsigned long)from);
  httpd_resp_send_chunk(req, line, HTTPD_RESP_USE_STRLEN);
  for (uint32_t i = from; i < end; i++) {
    at_rec r;
    if (!at_get(i, &r))
      continue;
    int n = snprintf(line, sizeof(line), "%lu %lu %u %u %u\n", (unsigned long)i,
                     (unsigned long)r.t_ms, r.kind, r.seq, r.aux);
    if (httpd_resp_send_chunk(req, line, n) != ESP_OK)
      return ESP_FAIL;
  }
  return httpd_resp_send_chunk(req, NULL, 0);
}
#endif

static esp_err_t playback_stats_handler(httpd_req_t *req) {
  char query[64] = {0};
  char val[16] = {0};
#if PIPECAT_ARRIVAL_TRACE
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "trace_from", val, sizeof(val)) == ESP_OK) {
    return playback_trace_send(req, (uint32_t)strtoul(val, nullptr, 10));
  }
#endif
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "prebuffer_ms", val, sizeof(val)) ==
          ESP_OK) {
    int ms = atoi(val);
    if (ms >= 20 && ms <= 1000) {
      g_play_prebuffer_samples = (uint32_t)(ms * 16);  // 16 samples/ms @16k
    }
  }
  constexpr size_t kRttSamplesCapacity = 800;
  // Link health fragment (GADGET-1, t_1910d632): rssi_dbm + 4 heap fields,
  // ~110 bytes, formatted into its own scratch after the ack-beep fragment.
  constexpr size_t kLinkHealthCapacity = 128;
#if PIPECAT_DECIM_COMP
  constexpr size_t kBodyCapacity = 2400;  // +decim_comp_* fields (t_1ce88efe)
#else
  constexpr size_t kBodyCapacity = 2200;
#endif
  // Wake-ACK beep fragment (t_69ffa409): the response body grows by
  // kAckBeepCapacity, and the fragment is formatted into its own
  // kAckBeepCapacity scratch after the body. Same shape for link health.
  constexpr size_t kAckBeepCapacity = 400;
  constexpr size_t kBodyTotal =
      kBodyCapacity + kAckBeepCapacity + kLinkHealthCapacity;
  char *scratch = (char *)malloc(kRttSamplesCapacity + kBodyTotal +
                                 kAckBeepCapacity + kLinkHealthCapacity);
  if (scratch == nullptr) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "Unable to allocate playback stats response");
  }
  char *rtt_samples = scratch;
  char *body = scratch + kRttSamplesCapacity;
  char *link_json = body + kBodyTotal + kAckBeepCapacity;
  pipecat_link_health_json(link_json, kLinkHealthCapacity);
  rtp_nack_format_rtt_samples(rtt_samples, kRttSamplesCapacity);
  // Wake-ACK beep playback telemetry (t_69ffa409). ack_beep_played counts a
  // hub beep REQUEST (RTVI marker) whose fingerprint matched audio that
  // i2s_channel_write accepted; an unrequested chime never counts.
  char *ack_beep_json = body + kBodyTotal;
  ack_beep_telemetry ab;
  if (pipecat_ack_beep_snapshot(&ab)) {
    snprintf(ack_beep_json, kAckBeepCapacity,
             "\"ack_beep_marks\":%lu,\"ack_beeps_played\":%lu,"
             "\"ack_beep_missed\":%lu,\"ack_beep_rejected\":%lu,"
             "\"ack_beep_superseded\":%lu,\"ack_beep_pending\":%d,"
             "\"ack_beep_last_id\":\"%s\",\"ack_beep_last_ms\":%lu,"
             "\"ack_beep_last_corr_milli\":%ld,"
             "\"ack_beep_last_tonal_milli\":%ld,"
             "\"ack_beep_last_missed_id\":\"%s\","
             "\"ack_beep_best_corr_milli\":%ld,\"uptime_ms\":%lu",
             (unsigned long)ab.marks, (unsigned long)ab.played,
             (unsigned long)ab.missed, (unsigned long)ab.rejected,
             (unsigned long)ab.superseded, ab.pending, ab.last_id,
             (unsigned long)ab.last_ms, (long)ab.last_corr_milli,
             (long)ab.last_tonal_milli, ab.last_missed_id,
             (long)ab.best_corr_milli,
             (unsigned long)(esp_timer_get_time() / 1000));
  } else {
    snprintf(ack_beep_json, kAckBeepCapacity, "\"ack_beep_marks\":null");
  }
  snprintf(
      body, kBodyTotal,
      "{\"frames\":%lu,\"write_fail\":%lu,\"underruns\":%lu,\"plc\":%lu,"
      "\"fec\":%lu,\"late_drops\":%lu,\"gap_events\":%lu,"
      "\"packets_received\":%lu,\"red_recovered\":%lu,\"red_dup_drops\":%lu,"
      "\"nack_sent\":%lu,\"nack_recovered\":%lu,\"nack_late\":%lu,"
      "\"nack_last_rtt_ms\":%lu,\"nack_max_rtt_ms\":%lu,\"nack_rtx_arrived\":%"
      "lu,"
      "\"nack_auto_dark\":%lu,\"rtx_malformed\":%lu,"
      "\"nack_rtt_sample_total\":%lu,\"nack_rtt_samples_ms\":%s,"
      "\"rtvi_rx_total\":%lu,\"rtvi_rx_server_msg\":%lu,\"rtvi_rx_rtx\":%lu,"
      "\"rtvi_rx_parse_fail\":%lu,\"rtvi_rx_dropped\":%lu,"
      "\"dcep_open_rx_sid0\":%lu,\"dcep_open_rx_sid2\":%lu,"
      "\"dcep_ack_tx_sid0\":%lu,\"dcep_ack_tx_sid2\":%lu,"
      "\"dcep_ack_rx_sid0\":%lu,\"dcep_ack_rx_sid2\":%lu,"
      "\"reconfig_rx\":%lu,\"reconfig_tx\":%lu,\"abort_tx\":%lu,"
      "\"gap_resumes\":%lu,\"prebuffer_ms\":%lu,"
      "\"prebuffer_effective_ms\":%lu,\"prebuffer_steps\":%"
      "lu," DECIM_COMP_STATS_FMT "%s,\"led_brightness\":%u,%s}",
      (unsigned long)g_play_stat_frames, (unsigned long)g_play_stat_write_fail,
      (unsigned long)g_play_stat_underruns, (unsigned long)g_play_stat_plc,
      (unsigned long)g_play_stat_fec, (unsigned long)g_rtp_late_drops,
      (unsigned long)g_rtp_gap_events, (unsigned long)g_rtp_packets_received,
      (unsigned long)g_red_recovered, (unsigned long)g_red_dup_drops,
      (unsigned long)g_nack_sent, (unsigned long)g_nack_recovered,
      (unsigned long)g_nack_late, (unsigned long)g_nack_last_rtt_ms,
      (unsigned long)g_nack_max_rtt_ms, (unsigned long)g_nack_rtx_arrived,
      (unsigned long)g_nack_auto_dark, (unsigned long)g_rtx_malformed,
      (unsigned long)g_nack_rtt_sample_total, rtt_samples,
      (unsigned long)g_rtvi_rx_total, (unsigned long)g_rtvi_rx_server_msg,
      (unsigned long)g_rtvi_rx_rtx, (unsigned long)g_rtvi_rx_parse_fail,
      (unsigned long)g_rtvi_rx_dropped, (unsigned long)g_sctp_dcep_open_rx_sid0,
      (unsigned long)g_sctp_dcep_open_rx_sid2,
      (unsigned long)g_sctp_dcep_ack_tx_sid0,
      (unsigned long)g_sctp_dcep_ack_tx_sid2,
      (unsigned long)g_sctp_dcep_ack_rx_sid0,
      (unsigned long)g_sctp_dcep_ack_rx_sid2, (unsigned long)g_sctp_reconfig_rx,
      (unsigned long)g_sctp_reconfig_tx, (unsigned long)g_sctp_abort_tx,
      (unsigned long)g_play_stat_gap_resumes,
      (unsigned long)(g_play_prebuffer_samples / 16),
      (unsigned long)g_play_prebuffer_effective_ms,
      (unsigned long)g_play_prebuffer_steps DECIM_COMP_STATS_ARGS, link_json,
      (unsigned)pipecat_led_brightness(), ack_beep_json);
  httpd_resp_set_type(req, "application/json");
  esp_err_t ret = httpd_resp_sendstr(req, body);
  free(scratch);
  return ret;
}

// GET /led/diag: ring write, read-back and bus counters plus the last 32
// events (t_c3651519, led_ring.h). Memory only: no bus traffic.
static esp_err_t led_diag_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  char *body = static_cast<char *>(heap_caps_malloc(
      PIPECAT_LED_DIAG_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (body == nullptr ||
      !pipecat_led_diag_json(body, PIPECAT_LED_DIAG_CAPACITY)) {
    free(body);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_sendstr(req, "{\"error\":\"led diag did not render\"}");
  }
  esp_err_t sent = httpd_resp_sendstr(req, body);
  free(body);
  return sent;
}

// POST /led/diag?inject=write|effect|power: one test fault on the real chip.
static esp_err_t led_inject_handler(httpd_req_t *req) {
  char query[32] = {0};
  char what[8] = {0};
  httpd_resp_set_type(req, "application/json");
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "inject", what, sizeof(what)) != ESP_OK ||
      !pipecat_led_inject(what)) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(
        req,
        "{\"error\":\"need ?inject=write, or effect|power in led_ring_mode 1 "
        "or 2\"}");
  }
  return httpd_resp_sendstr(req, "{\"ok\":true}");
}

void pipecat_init_ota_server() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = OTA_HTTP_PORT;
  config.ctrl_port = 32768;
  // +1 on both arms for GET /xvf/dump (t_a527ebfa).
#if PIPECAT_XVF_AEC_FILTER
  config.max_uri_handlers = 11;
#else
  config.max_uri_handlers = 10;
#endif
#if PIPECAT_REDIAL
  config.max_uri_handlers += 1;  // POST /webrtc/redial (webrtc.cpp)
#endif
  config.max_uri_handlers += 3;  // GET/POST/DELETE /hub/url (t_056748fb)
  config.max_uri_handlers += 2;  // GET/POST /led/diag (t_c3651519)
#if PIPECAT_XVF_ROUTE_CAL
  config.max_uri_handlers += 2;  // GET/POST /xvf/route (t_3565803e)
#endif
#if PIPECAT_BLE_PROXY
  config.max_uri_handlers += 2;  // GET/POST /ble/proxy (ble_proxy.cpp)
#endif
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;

  ESP_ERROR_CHECK(httpd_start(&g_ota_server, &config));

  httpd_uri_t upload_uri = {
      .uri = "/ota/upload",
      .method = HTTP_POST,
      .handler = ota_upload_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t status_uri = {
      .uri = "/ota/status",
      .method = HTTP_GET,
      .handler = ota_status_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t rollback_uri = {
      .uri = "/ota/rollback",
      .method = HTTP_POST,
      .handler = ota_rollback_handler,
      .user_ctx = NULL,
  };
  // Persistent XVF/AIC tuning and its device-owned NVS introspection surface.
  httpd_uri_t tune_uri = {
      .uri = "/xvf/tune",
      .method = HTTP_POST,
      .handler = xvf_tune_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t params_uri = {
      .uri = "/xvf/params",
      .method = HTTP_GET,
      .handler = xvf_params_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t read_uri = {
      .uri = "/xvf/read",
      .method = HTTP_GET,
      .handler = xvf_read_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t beam_uri = {
      .uri = "/xvf/beam",
      .method = HTTP_GET,
      .handler = xvf_beam_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t dump_uri = {
      .uri = "/xvf/dump",
      .method = HTTP_GET,
      .handler = xvf_dump_handler,
      .user_ctx = NULL,
  };
#if PIPECAT_XVF_AEC_FILTER
  httpd_uri_t aec_filter_uri = {
      .uri = "/xvf/aec_filter",
      .method = HTTP_GET,
      .handler = xvf_aec_filter_handler,
      .user_ctx = NULL,
  };
#endif
  httpd_uri_t stats_uri = {
      .uri = "/playback/stats",
      .method = HTTP_GET,
      .handler = playback_stats_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t selftest_uri = {
      .uri = "/playback/selftest",
      .method = HTTP_POST,
      .handler = playback_selftest_handler,
      .user_ctx = NULL,
  };
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &upload_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &status_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &rollback_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &tune_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &params_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &read_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &beam_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &dump_uri));
#if PIPECAT_XVF_AEC_FILTER
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &aec_filter_uri));
#endif
#if PIPECAT_XVF_ROUTE_CAL
  httpd_uri_t route_get_uri = {
      .uri = "/xvf/route",
      .method = HTTP_GET,
      .handler = xvf_route_get_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t route_post_uri = {
      .uri = "/xvf/route",
      .method = HTTP_POST,
      .handler = xvf_route_post_handler,
      .user_ctx = NULL,
  };
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &route_get_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &route_post_uri));
#endif
  httpd_uri_t hub_url_get = {
      .uri = "/hub/url",
      .method = HTTP_GET,
      .handler = hub_url_get_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t hub_url_post = {
      .uri = "/hub/url",
      .method = HTTP_POST,
      .handler = hub_url_post_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t hub_url_delete = {
      .uri = "/hub/url",
      .method = HTTP_DELETE,
      .handler = hub_url_delete_handler,
      .user_ctx = NULL,
  };
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &stats_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &selftest_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &hub_url_get));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &hub_url_post));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &hub_url_delete));
  httpd_uri_t led_diag_uri = {
      .uri = "/led/diag",
      .method = HTTP_GET,
      .handler = led_diag_handler,
      .user_ctx = NULL,
  };
  httpd_uri_t led_inject_uri = {
      .uri = "/led/diag",
      .method = HTTP_POST,
      .handler = led_inject_handler,
      .user_ctx = NULL,
  };
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &led_diag_uri));
  ESP_ERROR_CHECK(httpd_register_uri_handler(g_ota_server, &led_inject_uri));
#if PIPECAT_REDIAL
  ESP_ERROR_CHECK(pipecat_webrtc_register_http(g_ota_server));
#endif
#if PIPECAT_BLE_PROXY
  ESP_ERROR_CHECK(pipecat_ble_proxy_register_http(g_ota_server));
#endif
  ESP_LOGI(LOG_TAG, "OTA HTTP server listening on port %d", OTA_HTTP_PORT);
}

bool pipecat_mdns_started() {
  return g_mdns_started;
}

bool pipecat_ota_server_started() {
  return g_ota_server != nullptr;
}

static void ota_validation_watchdog_task(void *arg) {
  vTaskDelay(pdMS_TO_TICKS(OTA_ROLLBACK_TIMEOUT_MS));
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  get_running_ota_state(&state);
  if (!g_validation_confirmed && state == ESP_OTA_IMG_PENDING_VERIFY) {
    ESP_LOGE(
        LOG_TAG,
        "OTA image still pending after %d ms; marking invalid and rolling back",
        OTA_ROLLBACK_TIMEOUT_MS);
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
  vTaskDelete(NULL);
}

void pipecat_start_ota_validation_watchdog() {
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  get_running_ota_state(&state);
  ESP_LOGI(LOG_TAG, "Running OTA slot state: %s", ota_state_name(state));
  if (state == ESP_OTA_IMG_PENDING_VERIFY) {
    xTaskCreate(ota_validation_watchdog_task, "ota_watchdog", 4096, NULL, 5,
                NULL);
  } else {
    g_validation_confirmed = true;
  }
}

void pipecat_validate_ota_if_healthy() {
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  get_running_ota_state(&state);
  if (state != ESP_OTA_IMG_PENDING_VERIFY) {
    g_validation_confirmed = ota_state_is_valid_for_status(state);
    return;
  }

  if (!health_check_passes()) {
    return;
  }

  esp_err_t ret = esp_ota_mark_app_valid_cancel_rollback();
  if (ret == ESP_OK) {
    g_validation_confirmed = true;
    ESP_LOGI(LOG_TAG, "OTA image validated; rollback cancelled");
  } else {
    ESP_LOGE(LOG_TAG, "Unable to validate OTA image: %s", esp_err_to_name(ret));
  }
}
