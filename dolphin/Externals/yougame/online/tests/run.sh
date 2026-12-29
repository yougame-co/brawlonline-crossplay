#!/bin/bash
# Offline only: fake sites, fake app and C ABI/loader; no real platform is instantiated.
set -e
cd "$(dirname "$0")/.."
N=.
L=vendor/link
O=$(mktemp -d "$PWD/tests/build.XXXXXX"); trap 'rm -rf "$O"' EXIT
export TMPDIR="$O"
export CLANG_MODULE_CACHE_PATH="$O/module-cache"
# An offline test copy can include an independent git archive of the pinned
# include tree in tests/omc-reference. Bundles only need the vendored headers.
check_abi() {
  c++ -std=c++17 -Wall -Wextra -Werror -I "$1" -fsyntax-only tests/omc1_abi.cpp
  echo "OMC1 status ABI (211fae14): $1 ok"
}
check_abi third_party/omc/include
# Old game sources still compile. Both diagnostics must point at the matching replacement.
check_friends() {
  local action
  for action in add accept; do
    printf '#include "yougame.h"\nvoid legacy(void) { yg_friends_%s("bo", 0, 0); }\n' "$action" |
      "$@" -I .. -fsyntax-only -Wdeprecated-declarations - 2>"$O/warning"
    grep -Fq "Use yg_friends_${action}_with_approval" "$O/warning" || {
      echo "Missing migration warning for yg_friends_$action"; exit 1;
    }
    printf '#include "yougame.h"\nvoid current(void) { yg_friends_%s_with_approval("bo", 1, 0, 0); }\n' "$action" |
      "$@" -I .. -fsyntax-only -Werror=deprecated-declarations -
  done
  echo "friend call migration ($1) ok"
}
check_friends cc -std=c99 -x c
check_friends c++ -std=c++17 -x c++
reference=${OMC_REFERENCE_INCLUDE:-tests/omc-reference/include}
if [ -n "${OMC_REFERENCE_INCLUDE:-}" ] || [ -d "$reference" ]; then check_abi "$reference"; fi
flags=(-DYGONLINE_TEST)
if [ "${YGONLINE_SANITIZE:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -g -fno-omit-frame-pointer); fi
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/monocypher -I $N/third_party/omc/include -c $N/third_party/monocypher/monocypher.c -o "$O/mono.o"
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/monocypher -I $N/third_party/omc/include -c $N/third_party/monocypher/monocypher-ed25519.c -o "$O/ed.o"
cc "${flags[@]}" -std=c99 -fPIC -fvisibility=hidden -I $N/third_party/omc/include -c $N/third_party/omc/room_relay.c -o "$O/room_relay.o"
objects=("$O/mono.o" "$O/ed.o" "$O/room_relay.o")
for src in "$N"/src/{host,site_calls,pool,shared,receipts,rooms,together,links,player_key,match,mesh,hosted,match_link,replays}.cpp "$L/json.cpp"; do
  obj="$O/$(basename "${src%.cpp}").o"
  c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L -c "$src" -o "$obj"
  objects+=("$obj")
done
for t in host site_calls pool shared rooms together player_key match mesh signed_teams guest runtime faults receipts; do
  extra=()
  if [ "$t" = pool ]; then extra=("$N/src/online.cpp"); fi
  c++ "${flags[@]}" -std=c++17 -Wall -Wextra -I $N/src -I $N/.. -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L "$N/tests/${t}_test.cpp" "${extra[@]}" "${objects[@]}" -pthread -o "$O/$t"
  "$O/$t"
done
# Page helpers are present in the monorepo only. No npm packages needed.
if [ -f ../../../web/test/ts-resolver.mjs ] && command -v node >/dev/null && node -p "process.features.typescript || ''" | grep -q .; then
  node --import ../../../web/test/ts-resolver.mjs tests/site_parity.mjs "$O/site_calls"
  node --import ../../../web/test/ts-resolver.mjs tests/hosted_parity.mjs "$O/mesh"
fi
# The actual POSIX replay file operations, with no networking or credential-store implementation.
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -DYGONLINE_REPLAY_FILES_ONLY -I $N/src -I $L -c "$N/src/posix.cpp" -o "$O/replay_files.o"
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -I $N/src -I $L "$N/tests/replays_test.cpp" "$O/replay_files.o" "${objects[@]}" -pthread -o "$O/replays"
"$O/replays"
if [ "$(uname -s)" = Darwin ]; then
  shared=(-dynamiclib); library=libyougame_online.dylib; dl=()
else
  shared=(-shared); library=libyougame_online.so; dl=(-ldl)
fi
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $L -I $N/third_party/monocypher -I $N/third_party/omc/include \
  "${shared[@]}" "$N/src/online.cpp" "$N/tests/api_platform.cpp" "${objects[@]}" -pthread "${dl[@]}" -o "$O/$library"
# The test build for a site on this computer. An ordinary library has neither of its addresses.
dev=()
for src in "$N"/src/{host,site_calls,pool,shared,receipts,rooms,together,links,player_key,match,mesh,hosted,match_link,replays,online}.cpp; do
  obj="$O/dev_$(basename "${src%.cpp}").o"
  c++ "${flags[@]}" -DYOUGAME_DEV_SITE -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L -c "$src" -o "$obj"
  dev+=("$obj")
done
c++ "${flags[@]}" -DYOUGAME_DEV_SITE -std=c++17 -Wall -Wextra -I $N/src -I $N/.. -I $N/third_party/monocypher -I $N/third_party/omc/include -I $L \
  "$N/tests/dev_site_test.cpp" "${dev[@]}" "$O/json.o" "$O/mono.o" "$O/ed.o" "$O/room_relay.o" -pthread "${dl[@]}" -o "$O/dev_site"
"$O/dev_site"
addresses='127\.0\.0\.1:32[24]1'
LC_ALL=C grep -aqE "$addresses" "$O/dev_site" || { echo "the test build's addresses are missing"; exit 1; }
if LC_ALL=C grep -aqE "$addresses" "$O/$library"; then echo "an ordinary library has the test build's addresses"; exit 1; fi
echo "dev site: absent from an ordinary library ok"
cc "${flags[@]}" -std=c99 -Wall -Wextra -Werror -pedantic -I $N -I $N/.. "$N/tests/api_test.c" "${dl[@]}" -pthread -o "$O/api_test"
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -Werror -I $N -I $N/.. -x c++ -fsyntax-only "$N/tests/api_test.c"
for version in 1 2 3 4; do
  mkdir "$O/v$version"
  cp "$O/api_test" "$O/v$version/"
  cc "${flags[@]}" -std=c99 -Wall -Wextra -Werror -fPIC -I $N -I $N/.. -DLEGACY_VERSION=$version \
    "${shared[@]}" "$N/tests/legacy_api.c" -o "$O/v$version/$library"
  "$O/v$version/api_test" "v$version"
done
"$O/api_test"
# The stdio relay (yg_host relay): a game the app started sends the library's Find through its own stdio.
mkdir "$O/relay"
c++ "${flags[@]}" -std=c++17 -Wall -Wextra -fPIC -fvisibility=hidden -I $N/src -I $N/.. -I $L -I $N/third_party/monocypher -I $N/third_party/omc/include \
  "${shared[@]}" "$N/src/online.cpp" "$N/tests/relay_platform.cpp" "${objects[@]}" -pthread "${dl[@]}" -o "$O/relay/$library"
cc "${flags[@]}" -std=c99 -Wall -Wextra -I $N -I $N/.. "$N/tests/relay_test.c" "${dl[@]}" -pthread -o "$O/relay/relay_test"
"$O/relay/relay_test"
mv "$O/$library" "$O/$library.hidden"
"$O/api_test" absent
