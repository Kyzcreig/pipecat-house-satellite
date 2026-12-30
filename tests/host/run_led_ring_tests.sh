#!/usr/bin/env bash
# led_ring.h (t_c3651519): the real write policy, read-back and event log on a
# fake chip, plus mutation arms that must each turn it RED. Mutations run
# against a disposable copy; the checkout is never written.
set -uo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
cd "$WORK" || exit 1
H="$WORK/led_ring.h"
cp "$REPO/xiao-esp32-s3/src/led_ring.h" "$REPO/tests/host/test_led_ring.cpp" "$WORK/"
run() { g++ -std=c++17 -Wall -Wextra -Werror -I. -o t test_led_ring.cpp 2>cc.log && ./t; }

run || { cat cc.log; exit 1; }
python3 -c 'import json; json.load(open("diag.json"))' || { echo "FAIL: /led/diag is not JSON"; exit 1; }

cp "$H" orig.h
fails=0
mutant() { # name perl-expr
  perl -0pi -e "$2" "$H"
  if cmp -s "$H" orig.h; then
    echo "MUTATION DID NOT APPLY (source moved; update the runner): $1"; fails=$((fails + 1))
  elif run >/dev/null 2>&1; then
    echo "MUTATION SURVIVED: $1"; fails=$((fails + 1))
  elif [ -s cc.log ]; then
    echo "MUTATION DID NOT COMPILE: $1"; fails=$((fails + 1))
  else
    echo "ok - goes RED on: $1"
  fi
  cp orig.h "$H"
}
mutant "mode 0 skips unchanged frames" 's/if \(mode != 0 && same &&/if (same \&\&/'
mutant "the repeat never stops" 's/settled_ = same;/settled_ = false;/'
mutant "the repeat never happens" 's/settled_ = same;/settled_ = true;/'
mutant "second read dropped (a bad read counts as a bad write)" 's/if \(still < 0\)/if (still < -1)/'
mutant "a confirmed bad write is not sent again" 's/(BAD_WRITE, still, sent_\[still\], again\[still\]\);\n)    valid_ = false;/$1/'
mutant "chip restart not noticed" 's/effect != LED_RING_EFFECT_HOST\)/false)/'
mutant "power cut while a lit frame shows" 's/if \(mode != 2 \|\| !dark\)/if (mode != 2)/'
mutant "power cut before the dark frame settles" 's/\} else if \(settled_\) \{/} else {/'
mutant "a power write is trusted without read-back" 's/on == power_want_\)/true)/'
mutant "frame not repeated after power-on" 's/(if \(on\) \{\n)          valid_ = false;[^\n]*/$1/'
mutant "a storm fills the event list" 's/now_ms - last\.ms < 1000/false/'
exit "$fails"
