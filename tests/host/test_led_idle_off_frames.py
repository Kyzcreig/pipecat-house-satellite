#!/usr/bin/env python3
"""Frame test for the led_idle_off knob (t_cb8619f7).

Compiles the REAL pipecat_led_step(), led_render() and led_hsv() out of
media.cpp (extracted verbatim, with I2C/timer stubs) and records the 12-LED
frame each step writes. Pins:
  * knob 1 + connected + server idle            -> all-zero ring
  * knob 1 + connected + no phase, not playing  -> all-zero ring (TTL fallback)
  * knob 1 + expired idle phase (TTL)           -> all-zero ring
  * knob 1 + thinking / waiting / speaking / conversation / playing -> lit,
    and the exact frames of knob 0 (the knob touches nothing but idle)
  * knob 0 -> idle is today's rotating rainbow (non-zero)
Usage: test_led_idle_off_frames.py [repo_root]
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


def block(signature: str) -> str:
    """Text from `signature` through its matching close brace (plus a `;` for enums)."""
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


HARNESS = r"""
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define PIPECAT_LED_ENABLE 1
#include "led_phase.h"
typedef int esp_err_t;
#define ESP_OK 0
static constexpr uint8_t XVF_LED_COUNT = 12;
static constexpr uint8_t XVF_RESID_AEC = 33;
static constexpr uint8_t XVF_CMD_AEC_AZIMUTH_VALUES = 75;
static bool xvf3800_present = true;
static bool xvf_beam_telemetry_supported = false;
static std::atomic<bool> is_playing{false};
static volatile bool pipecat_webrtc_connected = true;
static std::atomic<uint8_t> s_led_brightness{150};
static std::atomic<uint8_t> s_led_idle_off{0};
static std::atomic<uint8_t> s_led_state{0};  // led_state readback (t_f629abdd)
static int64_t g_now_us = 1000000;
static int64_t esp_timer_get_time() { return g_now_us; }
static uint32_t g_ring[12];
static void led_ring_submit(const uint32_t rgb[12]) { memcpy(g_ring, rgb, sizeof g_ring); }
#include "led_ring.h"
static void ring_event(LedEvent, uint8_t, uint32_t, uint32_t) {}
static esp_err_t xvf_read_floats(uint8_t, uint8_t, float *, size_t) { return ESP_OK; }
static int azimuth_to_led(float) { return 0; }

@@EXTRACTED@@

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } } while (0)

// Run 8 frames of one scenario with the knob set; returns every frame.
struct Frames { uint32_t f[8][12]; };
static Frames run(int phase, uint32_t phase_age_ms, bool playing, bool connected, int knob) {
  Frames out{};
  s_led_idle_off.store((uint8_t)knob);
  is_playing.store(playing);
  pipecat_webrtc_connected = connected;
  g_server_phase.store(phase);
  g_server_phase_ms.store((uint32_t)(g_now_us / 1000) - phase_age_ms);
  for (int k = 0; k < 8; k++) {
    pipecat_led_step();
    memcpy(out.f[k], g_ring, sizeof g_ring);
  }
  return out;
}
static bool all_dark(const Frames &fr) {
  for (int k = 0; k < 8; k++) for (int i = 0; i < 12; i++) if (fr.f[k][i]) return false;
  return true;
}
static bool any_lit_each(const Frames &fr) {
  for (int k = 0; k < 8; k++) { bool lit = false; for (int i = 0; i < 12; i++) lit |= fr.f[k][i] != 0; if (!lit) return false; }
  return true;
}

int main() {
  g_now_us = 100LL * 1000 * 1000;  // 100 s, so a 30 s TTL can expire
  // knob 1: idle looks go dark
  CHECK(all_dark(run(PHASE_IDLE, 0, false, true, 1)), "knob1 server idle not dark");
  CHECK(all_dark(run(PHASE_NONE, 0, false, true, 1)), "knob1 no-phase fallback not dark");
  CHECK(all_dark(run(PHASE_IDLE, LED_PHASE_TTL_MS + 5, false, true, 1)), "knob1 expired phase not dark");
  CHECK(all_dark(run(PHASE_THINKING, LED_PHASE_TTL_MS + 5, false, true, 1)), "knob1 expired thinking (TTL fallback) not dark");
  // knob 1: conversation states stay lit
  CHECK(any_lit_each(run(PHASE_THINKING, 0, false, true, 1)), "knob1 thinking dark");
  CHECK(any_lit_each(run(PHASE_WAITING, 0, false, true, 1)), "knob1 waiting dark");
  CHECK(any_lit_each(run(PHASE_SPEAKING, 0, false, true, 1)), "knob1 speaking dark");
  CHECK(any_lit_each(run(PHASE_CONVERSATION, 0, false, true, 1)), "knob1 conversation dark");
  CHECK(any_lit_each(run(PHASE_NONE, 0, true, true, 1)), "knob1 local playback (no phase) dark");
  // knob 0: today's idle rainbow
  CHECK(any_lit_each(run(PHASE_IDLE, 0, false, true, 0)), "knob0 idle dark (today's ring changed)");
  CHECK(any_lit_each(run(PHASE_NONE, 0, false, true, 0)), "knob0 fallback dark (today's ring changed)");
  // disconnected: dark either way (unchanged)
  CHECK(all_dark(run(PHASE_NONE, 0, false, false, 0)), "knob0 disconnected lit");
  CHECK(all_dark(run(PHASE_NONE, 0, false, false, 1)), "knob1 disconnected lit");

  // Exact frames: the waiting ring (no beam telemetry, no animation state) is
  // the same with the knob 0 and 1.
  {
    Frames w0 = run(PHASE_WAITING, 0, false, true, 0);
    Frames w1 = run(PHASE_WAITING, 0, false, true, 1);
    CHECK(memcmp(w0.f[7], w1.f[7], sizeof w0.f[7]) == 0, "knob changed the waiting frame");
  }
  if (fails) { printf("%d failure(s)\n", fails); return 1; }
  printf("ok - led_idle_off frames: idle dark with knob 1, other states lit, knob 0 = today's ring\n");
  return 0;
}
"""


def main() -> int:
    parts = [
        block("enum LedState {"),
        block("enum ServerPhase {"),
        "static std::atomic<int> g_server_phase{PHASE_NONE};",
        "static std::atomic<uint32_t> g_server_phase_ms{0};",
        "static LedState g_led_state = LED_OFF;",
        block("static uint8_t led_state_code("),
        block("static uint32_t led_hsv("),
        block("static void led_render("),
        block("static void pipecat_led_step()"),
    ]
    defines = "\n".join(re.findall(r"^#define PIPECAT_LED_STATE_\w+ \d+",
                                   (SRC / "main.h").read_text(), re.M))
    src = HARNESS.replace("@@EXTRACTED@@", defines + "\n\n" + "\n\n".join(parts))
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
        return r.returncode


if __name__ == "__main__":
    sys.exit(main())
