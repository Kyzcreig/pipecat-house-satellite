#!/usr/bin/env bash
# led_state readback (t_f629abdd): readback test on the real LED step and the
# real /xvf/read diag reader, plus mutation arms that must each turn it RED.
# Mutations run against a disposable copy; the checkout is never written.
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/xiao-esp32-s3/src"
cp "$REPO/xiao-esp32-s3/src/"{led_phase.h,led_ring.h,main.h,media.cpp} "$WORK/xiao-esp32-s3/src/"
T="$REPO/tests/host/test_led_state_readback.py"
M="$WORK/xiao-esp32-s3/src/media.cpp"

python3 "$T" "$WORK" || exit 1

cp "$M" "$WORK/media.cpp.orig"
fails=0
check() { # name
  if cmp -s "$M" "$WORK/media.cpp.orig"; then
    echo "MUTATION DID NOT APPLY (source moved; update the runner): $1"; fails=$((fails + 1))
  elif python3 "$T" "$WORK" >/dev/null 2>&1; then
    echo "MUTATION SURVIVED: $1"; fails=$((fails + 1))
  else
    echo "ok - goes RED on: $1"
  fi
  cp "$WORK/media.cpp.orig" "$M"
}

perl -0pi -e 's/  s_led_state\.store\(led_state_code\(st\)\);\n//' "$M"
check "step never stores the state (readback stuck)"
perl -0pi -e 's/(  \/\/ led_idle_off: the connected idle ring)/  s_led_state.store(led_state_code(st));\n$1/; s/(  g_led_state = st;\n)  s_led_state\.store\(led_state_code\(st\)\);\n/$1/' "$M"
check "stored before the idle_off mapping (reads idle while the ring is dark)"
perl -0pi -e 's/(    case LED_THINKING:\n      return PIPECAT_LED_STATE_)THINKING;/${1}SPEAKING;/' "$M"
check "thinking reported as speaking"
perl -0pi -e 's/    case LED_LISTENING:\n    case LED_WAITING:\n      return PIPECAT_LED_STATE_WAITING;\n//' "$M"
check "waiting falls to off"
perl -0pi -e 's/values\[0\] = static_cast<float>\(s_led_state\.load\(\)\);/values[0] = static_cast<float>(s_led_idle_off.load());/' "$M"
check "reader returns the knob, not the ring state"
perl -0pi -e 's/(    \{"led_idle_off", 0, 0, TuneTarget::LED_IDLE_OFF)/    {"led_state", 0, 0, TuneTarget::LED_IDLE_OFF, false, true, 0.0f, 6.0f,\n     0.0f, false},\n$1/' "$M"
check "led_state made writable through the tune table"
perl -0pi -e 's/    s_led_state\.store\(PIPECAT_LED_STATE_BOOT\);\n//' "$M"
check "boot splash not reported"
perl -0pi -e 's/  if \(s_led_state\.load\(\) != was\) \{/  if (false) {/' "$M"
check "a change of state leaves no event"
perl -0pi -e 's/  if \(s_led_state\.load\(\) != was\) \{/  if (true) {/' "$M"
check "an event on every frame"
perl -0pi -e 's/phase == PHASE_SPEAKING && g_server_phase == PHASE_CONVERSATION/false/' "$M"
check "green the board picked in conversation mode blamed on the hub"

exit "$fails"
