#!/usr/bin/env python3
"""Source contract for NVS-persistent XVF DSP tuning."""
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]
MAIN = (ROOT / "xiao-esp32-s3" / "src" / "main.cpp").read_text()
MAIN_H = (ROOT / "xiao-esp32-s3" / "src" / "main.h").read_text()
MEDIA = (ROOT / "xiao-esp32-s3" / "src" / "media.cpp").read_text()
OTA = (ROOT / "xiao-esp32-s3" / "src" / "ota.cpp").read_text()


def function_body(source: str, signature: str) -> str:
    """Return one C/C++ function body using balanced braces."""
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1 : pos]
    raise AssertionError(f"unterminated function: {signature}")

PERSISTENT_PARAMS = {
    "asr_gain",
    "gamma_e",
    "dtsensitive",
    "agc_maxgain",
    "agc_desired",
    "min_nn",
    "min_ns",
    "dac_atten",
    "hpf_onoff",
    "attns_mode",
}
table_start = MEDIA.index("static const TuneEntry kTuneEntries[]")
table_end = MEDIA.index("\n};", table_start)
table = MEDIA[table_start:table_end]
persistent_in_table = set()
for match in re.finditer(r'\{"([^"]+)",(.*?)\},', table, re.DOTALL):
    flags = re.search(
        r"TuneTarget::[A-Z0-9_]+,\s*(true|false),\s*(true|false),",
        match.group(2),
    )
    assert flags, f"cannot parse tune-table flags for {match.group(1)}"
    if flags.group(1) == "true":
        persistent_in_table.add(match.group(1))
assert persistent_in_table == PERSISTENT_PARAMS

# One table owns the allowlist, value range, typed write/readback, and replay defaults.
assert "bool persistent;" in MEDIA
assert "pipecat_xvf_persistent_param_count" in MEDIA
assert "pipecat_xvf_persistent_param_name" in MEDIA
assert "pipecat_xvf_param_default" in MEDIA
assert "xvf_read_scalar" in MEDIA
assert "pipecat_xvf_read_param" in MAIN_H
read_body = function_body(MEDIA, "esp_err_t pipecat_xvf_read_param(")
assert "find_tune_entry(param)" in read_body
assert "xvf_read_scalar(entry->resid, entry->cmd" in read_body
assert "clamp_dtsensitive" in MEDIA
assert "XVF_CMD_PP_GAMMA_E = 24" in MEDIA
assert re.search(
    r'\{"gamma_e",\s*XVF_RESID_PP,\s*XVF_CMD_PP_GAMMA_E,\s*'
    r'TuneTarget::XVF_FLOAT,\s*true,\s*true,\s*0\.0f,\s*2\.0f,\s*1\.0f,\s*false\}',
    table,
)
assert "XVF_CMD_AEC_HPFONOFF = 1" in MEDIA
assert re.search(
    r'\{"hpf_onoff",\s*XVF_RESID_AEC,\s*XVF_CMD_AEC_HPFONOFF,\s*'
    r"TuneTarget::XVF_INT32,\s*true,\s*true,\s*0\.0f,\s*4\.0f,\s*2\.0f,\s*false\}",
    table,
)
# Boot ordering for hpf_onoff: the baked profile write (value 2) runs inside
# pipecat_init_audio_capture() -> init_i2c_and_codec() -> configure_xvf3800_
# dsp_profile(). main.cpp orders pipecat_replay_xvf_params() AFTER that call
# (asserted below), so a persisted corner overlays the bake rather than being
# silently overridden on every boot.
profile_body = function_body(MEDIA, "static void configure_xvf3800_dsp_profile()")
assert "xvf_write_int32(XVF_RESID_AEC, XVF_CMD_AEC_HPFONOFF, 2)" in re.sub(
    r"\s+", " ", profile_body
)
# attns_mode (PP 17/32, t_5e4ffc35): fleet value 1 (Apollo 2026-10-11). The
# baked boot write, the table replay default and the reconciler pin agree on 1.
assert "XVF_CMD_PP_ATTNS_MODE = 32" in MEDIA
assert re.search(
    r'\{"attns_mode",\s*XVF_RESID_PP,\s*XVF_CMD_PP_ATTNS_MODE,\s*'
    r"TuneTarget::XVF_INT32,\s*true,\s*true,\s*0\.0f,\s*1\.0f,\s*1\.0f,\s*false\}",
    table,
), "attns_mode tune-table row drifted"
assert "xvf_write_int32(XVF_RESID_PP, XVF_CMD_PP_ATTNS_MODE, 1)" in re.sub(
    r"\s+", " ", profile_body
)
# sys_delay (AUDIO_MGR 35/26) is VOLATILE (persistent=false: no NVS key, no
# boot replay), so the chip runs whatever configure_xvf3800_dsp_profile()
# bakes at every boot. That bake and the table's replay default must agree.
# Value -30 is the t_bfdf7151 measurement (2026-10-04 kitchen sweep): 12 never
# converged the AEC (0/64 playback polls, clean echo p95 1329); -30 converged
# 62/62 (echo p95 200). Pinned by t_ef9294b3.
SYS_DELAY = -30
sys_delay_row = re.search(
    r'\{"sys_delay",\s*XVF_RESID_AUDIO_MGR,\s*XVF_CMD_AUDIO_MGR_SYS_DELAY,\s*'
    r"TuneTarget::XVF_INT32,\s*false,\s*true,\s*-64\.0f,\s*256\.0f,\s*"
    r"(-?\d+)\.0f,\s*false\}",
    table,
)
assert sys_delay_row, "sys_delay tune-table row drifted"
assert int(sys_delay_row.group(1)) == SYS_DELAY, sys_delay_row.group(0)
baked_sys_delay = re.search(
    r"xvf_write_int32\(XVF_RESID_AUDIO_MGR, XVF_CMD_AUDIO_MGR_SYS_DELAY, (-?\d+)\)",
    re.sub(r"\s+", " ", profile_body),
)
assert baked_sys_delay, "configure_xvf3800_dsp_profile() no longer bakes sys_delay"
assert int(baked_sys_delay.group(1)) == SYS_DELAY, baked_sys_delay.group(0)
i2c_body = function_body(MEDIA, "static void init_i2c_and_codec()")
assert "configure_xvf3800_dsp_profile();" in i2c_body
capture_body = function_body(MEDIA, "void pipecat_init_audio_capture()")
assert "init_i2c_and_codec();" in capture_body

assert "1.0e-8f" in MEDIA  # PP_AGCDESIREDLEVEL documented floor
assert "1000.0f" in MEDIA  # ASROUTGAIN / PP_AGCMAXGAIN documented ceiling
tune_body = function_body(MEDIA, "esp_err_t pipecat_xvf_tune(")
assert tune_body.index("xvf_write_float") < tune_body.index("xvf_read_scalar")
assert "result->readback_valid = true" in tune_body
assert "result->applied = fabsf(result->readback - applied_value)" in tune_body
assert "ret = ESP_ERR_INVALID_RESPONSE" in tune_body

# Successful verified writes persist the normalized value unless explicitly disabled.
assert '#define DSP_NVS_NAMESPACE "xvf_dsp"' in OTA
save_body = function_body(OTA, "static esp_err_t save_dsp_param(")
assert save_body.index("nvs_set_blob") < save_body.index("nvs_commit")
tune_handler = function_body(OTA, "static esp_err_t xvf_tune_handler(")
assert 'httpd_query_key_value(query, "persist"' in tune_handler
assert 'strcmp(persist_s, "0") != 0' in tune_handler
tune_handler_tokens = re.sub(r"\s+", " ", tune_handler)
assert (
    "if (ret == ESP_OK && result.applied && persist && "
    "pipecat_xvf_param_persistent(param)) { "
    "ret = save_dsp_param(param, result.applied_value);"
) in tune_handler_tokens
assert r'\"persisted\"' in tune_handler

# Boot replay is non-fatal, uses the same tune/readback path, and precedes WebRTC.
replay_body = function_body(OTA, "void pipecat_replay_xvf_params()")
retry_body = function_body(OTA, "static esp_err_t replay_dsp_param(")
assert "replay_dsp_param(param, stored_value, &result)" in replay_body
assert "pipecat_xvf_tune(param, stored_value, result)" in retry_body
assert "kReplayAttempts" in retry_body and "vTaskDelay" in retry_body
# t_24b971e7: a TRANSIENT replay failure (readback ESP_ERR_TIMEOUT) must never
# overwrite a valid stored value with the baked default. Only an invalid stored
# value restores the bake.
failed_branch = replay_body[
    replay_body.index("esp_err_t tune_ret = replay_dsp_param(") :
    replay_body.index("applied++;")
]
assert "restore_dsp_default" not in failed_branch, failed_branch
invalid_branch = replay_body[
    replay_body.index("if (load_ret != ESP_OK || !isfinite(stored_value))") :
    replay_body.index("PipecatXvfTuneResult result = {};")
]
assert "restore_dsp_default(param)" in invalid_branch
restore_body = function_body(OTA, "static void restore_dsp_default(")
assert "pipecat_xvf_param_default(param, &default_value)" in restore_body
assert '"nvs_dsp: %lu params applied"' in replay_body
assert MAIN.index("pipecat_init_audio_capture();") < MAIN.index(
    "pipecat_replay_xvf_params();"
) < MAIN.index("pipecat_init_webrtc();")

# Introspection and reset expose only stored truth, not baked assumptions.
params_body = function_body(OTA, "static esp_err_t xvf_params_handler(")
assert 'httpd_query_key_value(query, "reset"' in params_body
assert "clear_dsp_params()" in params_body
assert "load_dsp_param(nvs, param, &value)" in params_body
clear_body = function_body(OTA, "static esp_err_t clear_dsp_params(")
assert clear_body.index("nvs_erase_all") < clear_body.index("nvs_commit")
read_handler = function_body(OTA, "static esp_err_t xvf_read_handler(")
assert 'httpd_query_key_value(query, "param"' in read_handler
assert "pipecat_xvf_read_param(param, &readback, &readback_valid)" in read_handler
assert r'\"readback\":%.9g' in read_handler
assert r'\"readback\":null' in read_handler
server_body = function_body(OTA, "void pipecat_init_ota_server()")
assert '.uri = "/xvf/params"' in server_body
assert '.uri = "/xvf/read"' in server_body
assert ".method = HTTP_GET" in server_body
assert "httpd_register_uri_handler(g_ota_server, &params_uri)" in server_body
assert "httpd_register_uri_handler(g_ota_server, &read_uri)" in server_body
registered_handlers = server_body.count("httpd_register_uri_handler(")
# +/xvf/aec_filter (t_c1bfa4f6), +/xvf/dump (t_a527ebfa), +GET/POST/DELETE /hub/url (t_056748fb;
# their slots are a `+= 3` increment, like /webrtc/redial's `+= 1`), +GET/POST /xvf/route
# (t_3565803e, `+= 2` under PIPECAT_XVF_ROUTE_CAL), +GET/POST /led/diag (t_c3651519).
assert registered_handlers == 18
# Slot arithmetic on the ALL-ON arm: the first `= N` is the PIPECAT_XVF_AEC_FILTER
# base (every registration in the file is compiled in), plus every `+=`.
base = int(re.search(r"config\.max_uri_handlers = (\d+);", server_body).group(1))
increments = sum(int(n) for n in re.findall(r"config\.max_uri_handlers \+= (\d+);", server_body))
# External registrations: /webrtc/redial (1, webrtc.cpp) and GET/POST
# /ble/proxy (2, ble_proxy.cpp, t_6215e36e).
assert base + increments == registered_handlers + 1 + 2, (base, increments, registered_handlers)
assert "pipecat_webrtc_register_http(g_ota_server)" in server_body
assert "pipecat_ble_proxy_register_http(g_ota_server)" in server_body

print("xvf nvs source contract: PASS")
