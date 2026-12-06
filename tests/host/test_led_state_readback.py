#!/usr/bin/env python3
"""led_state readback (t_f629abdd): GET /xvf/read?param=led_state returns the
state the ring is rendering right now, after the led_idle_off mapping.

Compiles the REAL pipecat_led_step(), led_render(), led_hsv(), led_state_code()
and pipecat_xvf_read_diag() (with its kDiagEntries table) out of media.cpp,
with I2C/timer stubs, then for each scenario steps the LED loop and reads
led_state back through the same reader /xvf/read uses. Pins:
  * disconnected                                  -> off (0)
  * connected idle, knob 0 / no-phase fallback    -> idle (1)
  * connected idle, knob 1 / no-phase fallback    -> off (0)
  * waiting / thinking / speaking / conversation  -> 2 / 3 / 4 / 5 (knob 0 and 1)
  * local playback with no server phase           -> speaking (4)
  * an expired phase falls back like the ring does (idle -> 1, knob 1 -> 0)
  * the code agrees with the ring: 0 <=> the frame is all zero
  * name lookup is case-insensitive, max_values 0 is refused
Plus source contracts: the codes in main.h are the documented names; led_state
is not a tune param (POST /xvf/tune answers 404); the boot splash writes BOOT
then OFF; the reader has no write path.
Usage: test_led_state_readback.py [repo_root]
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[2]
SRC = ROOT / "xiao-esp32-s3" / "src"
MEDIA = (SRC / "media.cpp").read_text()
MAIN_H = (SRC / "main.h").read_text()

DOCUMENTED = {
    "OFF": 0, "IDLE": 1, "WAITING": 2, "THINKING": 3,
    "SPEAKING": 4, "CONVERSATION": 5, "BOOT": 6,
}


def block(signature: str) -> str:
    start = MEDIA.index(signature)
    brace = MEDIA.index("{", start)
    depth = 0
    for pos in range(brace, len(MEDIA)):
        if MEDIA[pos] == "{":
            depth += 1
        elif MEDIA[pos] == "}":
            depth -= 1
            if depth == 0:
                end = pos + 1
                if MEDIA[end : end + 1] == ";":
                    end += 1
                return MEDIA[start:end]
    raise AssertionError(f"unterminated: {signature}")


def source_contract() -> list[str]:
    errs = []
    codes = dict((n, int(v)) for n, v in re.findall(r"#define PIPECAT_LED_STATE_(\w+) (\d+)", MAIN_H))
    if codes != DOCUMENTED:
        errs.append(f"main.h led_state codes drifted: {codes} != {DOCUMENTED}")
    tune = MEDIA[MEDIA.index("static const TuneEntry kTuneEntries[]") : MEDIA.index("static const TuneEntry *find_tune_entry(")]
    if '"led_state"' in tune:
        errs.append("led_state is in the tune table (it must be read-only)")
    diag = block("esp_err_t pipecat_xvf_read_diag(")
    for forbidden in ("xvf_write", "nvs_", "s_led_state.store", "i2c_master_transmit("):
        if forbidden in diag:
            errs.append(f"read path writes: {forbidden}")
    splash_at = MEDIA.index("#if PIPECAT_LED_ENABLE && PIPECAT_LED_BOOT_SPLASH")
    splash = MEDIA[splash_at : MEDIA.index("#endif", splash_at)]
    if not re.search(r"s_led_state\.store\(PIPECAT_LED_STATE_BOOT\);.*xvf_led_fill\(0x000000\);\s*s_led_state\.store\(PIPECAT_LED_STATE_OFF\);", splash, re.S):
        errs.append("boot splash does not write BOOT then OFF around the splash")
    step = block("static void pipecat_led_step()")
    toks = re.sub(r"\s+", " ", step)
    marks = ("s_led_idle_off.load()", "s_led_state.store(led_state_code(st));", "led_render(st, led_beam);")
    pos = [toks.find(m) for m in marks]
    if min(pos) < 0 or not pos[0] < pos[1] < pos[2]:
        errs.append("led_state is not stored after the idle_off mapping and before the render")
    return errs


HARNESS = r"""
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
#define PIPECAT_LED_ENABLE 1
#include "led_phase.h"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
@@DEFINES@@
@@XVF_CONSTS@@
static constexpr uint8_t XVF_LED_COUNT = 12;
static bool xvf3800_present = true;
static bool xvf_beam_telemetry_supported = false;
static std::atomic<bool> is_playing{false};
static volatile bool pipecat_webrtc_connected = true;
static std::atomic<uint8_t> s_led_brightness{150};
static std::atomic<uint8_t> s_led_idle_off{0};
static std::atomic<uint8_t> s_led_state{PIPECAT_LED_STATE_OFF};
static int64_t g_now_us = 1000000;
static int64_t esp_timer_get_time() { return g_now_us; }
static uint32_t g_ring[12];
static esp_err_t xvf_write_led_ring(const uint32_t rgb[12]) {
  memcpy(g_ring, rgb, sizeof g_ring);
  return ESP_OK;
}
static int g_xvf_reads = 0;
static esp_err_t xvf_read_floats(uint8_t, uint8_t, float *, size_t) { g_xvf_reads++; return ESP_OK; }
static esp_err_t xvf_read_bytes(uint8_t, uint8_t, uint8_t *, size_t) { g_xvf_reads++; return ESP_OK; }
static uint32_t load_le32(const uint8_t *) { return 0; }
static int azimuth_to_led(float) { return 0; }

@@EXTRACTED@@

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

// Step the LED loop 3 times, then read led_state the way /xvf/read does.
static int read_after(int phase, uint32_t age_ms, bool playing, bool connected, int knob, bool *dark) {
  s_led_idle_off.store((uint8_t)knob);
  is_playing.store(playing);
  pipecat_webrtc_connected = connected;
  g_server_phase.store(phase);
  g_server_phase_ms.store((uint32_t)(g_now_us / 1000) - age_ms);
  for (int k = 0; k < 3; k++) pipecat_led_step();
  *dark = true;
  for (int i = 0; i < 12; i++) if (g_ring[i]) *dark = false;
  float v[4] = {-1, -1, -1, -1};
  size_t n = 99;
  int reads = g_xvf_reads;
  esp_err_t r = pipecat_xvf_read_diag("led_state", v, 4, &n);
  if (r != ESP_OK || n != 1 || g_xvf_reads != reads) return -100;
  return (int)v[0];
}

struct Case { const char *name; int phase; uint32_t age; bool playing; bool conn; int knob; int want; };

int main() {
  g_now_us = 100LL * 1000 * 1000;
  const uint32_t OLD = LED_PHASE_TTL_MS + 5;
  const Case cases[] = {
    {"disconnected knob0", PHASE_NONE, 0, false, false, 0, PIPECAT_LED_STATE_OFF},
    {"disconnected knob1", PHASE_NONE, 0, false, false, 1, PIPECAT_LED_STATE_OFF},
    {"server idle knob0", PHASE_IDLE, 0, false, true, 0, PIPECAT_LED_STATE_IDLE},
    {"no-phase idle knob0", PHASE_NONE, 0, false, true, 0, PIPECAT_LED_STATE_IDLE},
    {"server idle knob1", PHASE_IDLE, 0, false, true, 1, PIPECAT_LED_STATE_OFF},
    {"no-phase idle knob1", PHASE_NONE, 0, false, true, 1, PIPECAT_LED_STATE_OFF},
    {"expired thinking knob0", PHASE_THINKING, OLD, false, true, 0, PIPECAT_LED_STATE_IDLE},
    {"expired thinking knob1", PHASE_THINKING, OLD, false, true, 1, PIPECAT_LED_STATE_OFF},
    {"waiting knob1", PHASE_WAITING, 0, false, true, 1, PIPECAT_LED_STATE_WAITING},
    {"thinking knob1", PHASE_THINKING, 0, false, true, 1, PIPECAT_LED_STATE_THINKING},
    {"speaking knob1", PHASE_SPEAKING, 0, false, true, 1, PIPECAT_LED_STATE_SPEAKING},
    {"conversation knob1", PHASE_CONVERSATION, 0, false, true, 1, PIPECAT_LED_STATE_CONVERSATION},
    {"waiting knob0", PHASE_WAITING, 0, false, true, 0, PIPECAT_LED_STATE_WAITING},
    {"thinking knob0", PHASE_THINKING, 0, false, true, 0, PIPECAT_LED_STATE_THINKING},
    {"speaking knob0", PHASE_SPEAKING, 0, false, true, 0, PIPECAT_LED_STATE_SPEAKING},
    {"conversation knob0", PHASE_CONVERSATION, 0, false, true, 0, PIPECAT_LED_STATE_CONVERSATION},
    {"local playback no phase knob1", PHASE_NONE, 0, true, true, 1, PIPECAT_LED_STATE_SPEAKING},
  };
  for (const Case &c : cases) {
    bool dark = false;
    int got = read_after(c.phase, c.age, c.playing, c.conn, c.knob, &dark);
    char msg[160];
    snprintf(msg, sizeof msg, "%s: led_state=%d want %d", c.name, got, c.want);
    CHECK(got == c.want, msg);
    snprintf(msg, sizeof msg, "%s: ring dark=%d but led_state=%d (readback disagrees with the ring)", c.name, dark, got);
    CHECK(dark == (got == PIPECAT_LED_STATE_OFF), msg);
  }
  // The timeline order the bench check expects, one step at a time.
  {
    const int seq[] = {PHASE_IDLE, PHASE_WAITING, PHASE_THINKING, PHASE_SPEAKING, PHASE_IDLE};
    const int want[] = {0, 2, 3, 4, 0};
    for (int i = 0; i < 5; i++) {
      bool dark;
      int got = read_after(seq[i], 0, false, true, 1, &dark);
      char msg[96];
      snprintf(msg, sizeof msg, "timeline step %d: led_state=%d want %d", i, got, want[i]);
      CHECK(got == want[i], msg);
    }
  }
  {
    float v[1];
    size_t n = 0;
    CHECK(pipecat_xvf_read_diag("LED_STATE", v, 1, &n) == ESP_OK && n == 1, "case-insensitive name refused");
    CHECK(pipecat_xvf_read_diag("led_state", v, 0, &n) == ESP_ERR_INVALID_SIZE, "max_values 0 not refused");
    CHECK(pipecat_xvf_read_diag("led_statex", v, 1, &n) == ESP_ERR_NOT_FOUND, "unknown name not 404");
  }
  if (fails) { printf("%d failure(s)\n", fails); return 1; }
  printf("ok - led_state readback: %d scenarios + timeline match the ring\n", (int)(sizeof cases / sizeof cases[0]));
  return 0;
}
"""


def main() -> int:
    errs = source_contract()
    for e in errs:
        print(f"FAIL: {e}")
    defines = "\n".join(re.findall(r"^#define PIPECAT_LED_STATE_\w+ \d+", MAIN_H, re.M))
    consts = "\n".join(dict.fromkeys(re.findall(r"^static constexpr uint8_t XVF_(?:RESID|CMD)_\w+ = \d+;", MEDIA, re.M)))
    parts = [
        block("enum LedState {"),
        "static LedState g_led_state = LED_OFF;",
        block("static uint8_t led_state_code("),
        block("enum ServerPhase {"),
        "static std::atomic<int> g_server_phase{PHASE_NONE};",
        "static std::atomic<uint32_t> g_server_phase_ms{0};",
        block("static uint32_t led_hsv("),
        block("static void led_render("),
        block("static void pipecat_led_step()"),
        block("enum class DiagType"),
        block("struct DiagEntry {"),
        block("static const DiagEntry kDiagEntries[]"),
        block("esp_err_t pipecat_xvf_read_diag("),
    ]
    src = (HARNESS.replace("@@DEFINES@@", defines).replace("@@XVF_CONSTS@@", consts)
           .replace("@@EXTRACTED@@", "\n\n".join(parts)))
    cxx = os.environ.get("CXX", "c++")
    with tempfile.TemporaryDirectory() as tmp:
        cpp = Path(tmp) / "t.cpp"
        exe = Path(tmp) / "t"
        cpp.write_text(src)
        r = subprocess.run([cxx, "-std=c++17", "-Wall", "-Werror", "-Wno-unused-variable",
                            "-Wno-unused-function", "-I", str(SRC), str(cpp), "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stdout + r.stderr)
            print("FAIL: harness did not compile (source moved? update the extractor)")
            return 2
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        print(r.stdout, end="")
        rc = r.returncode
    if errs:
        return 1
    if rc == 0:
        print("ok - led_state source contract: codes documented, read-only, BOOT/OFF around the splash")
    return rc


if __name__ == "__main__":
    sys.exit(main())
