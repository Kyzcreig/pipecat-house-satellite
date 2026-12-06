#!/usr/bin/env python3
"""Source contract for the led_idle_off knob (t_cb8619f7).

Pins what the frame test cannot see:
  1. Tune entry led_idle_off: own TuneTarget, range 0..1, default 0, NOT in the
     xvf_dsp persistent set (/xvf/params and the golden key-set untouched).
  2. Persisted in the existing "led" NVS namespace under key "idle_off", through
     the self-persist hook (so persist=0 stays volatile).
  3. Loaded at boot BEFORE the boot splash (init_i2c_and_codec).
  4. Readback is the live atomic.
  5. pipecat_led_step() has exactly one knob branch: LED_IDLE -> LED_OFF.
"""
from pathlib import Path
import re
import sys

ROOT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
MEDIA = (ROOT / "xiao-esp32-s3" / "src" / "media.cpp").read_text()


def function_body(source: str, signature: str) -> str:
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


# 1. Tune entry.
table_start = MEDIA.index("static const TuneEntry kTuneEntries[]")
table = MEDIA[table_start : MEDIA.index("\n};", table_start)]
assert re.search(
    r'\{"led_idle_off",\s*0,\s*0,\s*TuneTarget::LED_IDLE_OFF,\s*false,\s*true,'
    r"\s*0\.0f,\s*1\.0f,\s*0\.0f,\s*false\}",
    table,
), "led_idle_off tune entry missing, persistent in xvf_dsp, or default not 0"
assert "static std::atomic<uint8_t> s_led_idle_off{0};" in MEDIA, "knob default not 0"

# 2. NVS: led namespace, key idle_off, via self-persist.
assert '#define LED_NVS_IDLE_OFF_KEY "idle_off"' in MEDIA
save = function_body(MEDIA, "static esp_err_t led_idle_off_save(")
assert "nvs_open(LED_NVS_NAMESPACE" in save and "LED_NVS_IDLE_OFF_KEY" in save
assert save.index("nvs_set_u8") < save.index("nvs_commit")
selfp = function_body(MEDIA, "bool pipecat_xvf_param_self_persist(")
idle_br = selfp[selfp.index("TuneTarget::LED_IDLE_OFF") :]
assert "led_idle_off_save(" in idle_br.split("return true;", 1)[0], "self-persist does not save led_idle_off"

# 3. Loaded before the boot splash.
init = function_body(MEDIA, "void pipecat_init_audio_capture()")
assert init.index("led_idle_off_load();") < init.index("init_i2c_and_codec();"), \
    "led_idle_off loaded after the boot splash"
load = function_body(MEDIA, "static void led_idle_off_load(")
assert "nvs_open(LED_NVS_NAMESPACE" in load and "LED_NVS_IDLE_OFF_KEY" in load
assert "s_led_idle_off.store(" in load

# 4. Tune stores the live atomic; readback reads it.
tune = function_body(MEDIA, "esp_err_t pipecat_xvf_tune(")
br = tune[tune.index("TuneTarget::LED_IDLE_OFF") :].split("return ESP_OK;", 1)[0]
assert "s_led_idle_off.store(" in br and "result->applied = true" in br
read = function_body(MEDIA, "esp_err_t pipecat_xvf_read_param(")
rb = read[read.index("TuneTarget::LED_IDLE_OFF") :].split("return ESP_OK;", 1)[0]
assert "s_led_idle_off.load()" in rb

# 5. One branch in the step.
step = function_body(MEDIA, "static void pipecat_led_step()")
assert step.count("s_led_idle_off") == 1, "knob read more than once in pipecat_led_step"
assert re.search(
    r"if \(st == LED_IDLE && s_led_idle_off\.load\(\)\) \{\s*st = LED_OFF;\s*\}", step
), "knob branch is not LED_IDLE -> LED_OFF"
assert step.index("s_led_idle_off") < step.index("led_render(st, led_beam);")

print("ok - led_idle_off source contract")
