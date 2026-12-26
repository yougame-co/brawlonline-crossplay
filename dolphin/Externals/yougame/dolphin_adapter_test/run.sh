#!/bin/bash
# run.sh [GCAdapter.cpp ...]: the shared adapter with each game's own GCAdapter.cpp (default: this repo's).
# Needs only a C++20 compiler. SPDX-License-Identifier: GPL-2.0-or-later
set -eo pipefail
files=()
for f in "$@"; do files+=("$(cd "$(dirname "$f")" && pwd)/$(basename "$f")"); done
cd "$(dirname "$0")"
O=$PWD/build; mkdir -p "$O"  # ignored by git, written over by the next run
# Every header those files name is the one stub.
for h in Common/{BitUtils,Event,Flag,Thread,TimedHistory,ScopeGuard,CommonTypes}.h Common/Config/Config.h Common/Logging/Log.h \
  Core/{Core,CoreTiming,System,LibusbUtils}.h Core/Config/MainSettings.h Core/HW/SI/{SI,SI_Device}.h Core/HW/SystemTimers.h \
  InputCommon/{GCPadStatus,LocalInput}.h fmt/format.h libusb.h; do
  mkdir -p "$O/inc/$(dirname "$h")"; echo '#include "dolphin_stub.h"' > "$O/inc/$h"
done
[ $# -gt 0 ] || files=("$(cd ../../../Source/Core/InputCommon && pwd)/GCAdapter.cpp")
# Games side by side, and each game's cases side by side: they mostly wait.
game() {
  local f=$1 d=$O/$2 bad=0 t pids=()
  mkdir -p "$d/own/InputCommon"; cp "${f%.cpp}.h" "$d/own/InputCommon/GCAdapter.h"
  sed 's#"../../../Externals/yougame/yougame_dolphin_adapter.h"#"yougame_dolphin_adapter.h"#' "$f" > "$d/game.cpp"
  c++ -std=c++20 -g ${SANITIZE:+-fsanitize=$SANITIZE} -Wall -Wno-unused -DGCADAPTER_CPP="\"$d/game.cpp\"" \
    -I "$d/own" -I "$O/inc" -I . -I .. adapter_test.cpp -pthread -o "$d/test" || return 1
  for t in app app-ports app-no-usb old-app not-wanted late lines match-pull match-first picking match-begins; do YOUGAME_STDIO=1 "$d/test" $t & pids+=($!); done
  for t in match-pull match-first; do OWN_MATCH=1 YOUGAME_STDIO=1 "$d/test" $t | sed 's/$/ (its own match)/' & pids+=($!); done
  "$d/test" alone & pids+=($!)
  if [[ "$f" == "$(cd ../../../Source/Core/InputCommon && pwd)/GCAdapter.cpp" ]]; then
    "$d/test" first-pad & pids+=($!)
  fi
  YOUGAME_STDIO=1 ORCA_SESSION=1 "$d/test" orca & pids+=($!)
  for t in "${pids[@]}"; do wait "$t" || bad=1; done
  # The two match cases must notice a game that doesn't say a match is running.
  for t in match-pull match-first; do
    if NO_MATCH_WORD=1 YOUGAME_STDIO=1 "$d/test" $t > "$d/$t.txt"; then echo "FAIL $t passes without the game's word"; bad=1
    else echo "ok   $t without the game's word fails $(grep -c FAILED "$d/$t.txt") checks"; fi
  done
  return $bad
}
bad=0 n=0 jobs=()
for f in "${files[@]}"; do game "$f" $n > "$O/$n.txt" 2>&1 & jobs+=($!); n=$((n + 1)); done
for ((i = 0; i < n; i++)); do
  wait "${jobs[i]}" || bad=1
  echo "== ${files[i]}"; cat "$O/$i.txt"
done
exit $bad
