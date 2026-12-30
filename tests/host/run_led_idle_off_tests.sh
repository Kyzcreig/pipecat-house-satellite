#!/usr/bin/env bash
# led_idle_off knob (t_cb8619f7): frame test on the real LED step/render code,
# source contract, and mutation arms that prove both gate (each must turn RED).
# Mutations run against a disposable copy; the checkout is never written.
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/xiao-esp32-s3/src"
cp "$REPO/xiao-esp32-s3/src/"{led_phase.h,led_ring.h,main.h,media.cpp} "$WORK/xiao-esp32-s3/src/"
F="$REPO/tests/host/test_led_idle_off_frames.py"
S="$REPO/tests/host/test_led_idle_off_source.py"
M="$WORK/xiao-esp32-s3/src/media.cpp"

python3 "$F" "$WORK" || exit 1
python3 "$S" "$WORK" || exit 1

cp "$M" "$WORK/media.cpp.orig"
fails=0
check() { # name, which-test
  if cmp -s "$M" "$WORK/media.cpp.orig"; then
    echo "MUTATION DID NOT APPLY (source moved; update the runner): $1"; fails=$((fails + 1))
  elif python3 "$2" "$WORK" >/dev/null 2>&1; then
    echo "MUTATION SURVIVED: $1"; fails=$((fails + 1))
  else
    echo "ok - goes RED on: $1"
  fi
  cp "$WORK/media.cpp.orig" "$M"
}

perl -0pi -e 's/  if \(st == LED_IDLE && s_led_idle_off\.load\(\)\) \{\n    st = LED_OFF;\n  \}\n//' "$M"
check "knob branch removed (idle stays lit)" "$F"
perl -0pi -e 's/if \(st == LED_IDLE && s_led_idle_off\.load\(\)\)/if (st == LED_IDLE \&\& !s_led_idle_off.load())/' "$M"
check "knob inverted (knob 0 darkens today's ring)" "$F"
perl -0pi -e 's/if \(st == LED_IDLE && s_led_idle_off\.load\(\)\)/if (st != LED_OFF \&\& s_led_idle_off.load())/' "$M"
check "knob darkens conversation states too" "$F"
perl -0pi -e 's/static std::atomic<uint8_t> s_led_idle_off\{0\};/static std::atomic<uint8_t> s_led_idle_off{1};/' "$M"
check "knob default 1" "$S"
perl -0pi -e 's/(\{"led_idle_off", 0, 0, TuneTarget::LED_IDLE_OFF, )false/${1}true/' "$M"
check "knob made xvf_dsp-persistent (would enter the golden key-set)" "$S"
perl -0pi -e 's/  led_idle_off_load\(\);\n  init_i2c_and_codec\(\);/  init_i2c_and_codec();\n  led_idle_off_load();/' "$M"
check "knob loaded after the boot splash" "$S"
perl -0pi -e 's/    \*ret = led_idle_off_save\(static_cast<uint8_t>\(applied_value\)\);\n//' "$M"
check "self-persist drops the save" "$S"

exit "$fails"
