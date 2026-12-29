// The menu's own pick clock functions, cut out of online_menu.cpp by CMake, with only the state they read.
// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>
#include "pick_clock.h"

#define CHECK(x) ((x) ? (void)0 : (std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x), std::exit(1)))

namespace PPOM
{
enum { MODE_RANKED, MODE_UNRANKED, MODE_DIRECT, MODE_TEAMS, MODE_TWOS = 5 };
enum { LS_NONE, LS_CONNECTING, LS_CONNECTED };
struct Local
{
  unsigned char state, localPort, readySeconds, readyPorts;
};
static struct
{
  Local local;
} g_block;
}  // namespace PPOM
enum { PH_IDLE, PH_CONNECTED };
enum { ROOM_ENTRY_NONE, ROOM_ENTRY_JOIN };
static struct
{
  int mode, phase, roomEntry;
  bool cup;
  struct
  {
    bool active;
  } step;
} s;
static int g_onlinePickStage;
static bool stepSession();
#include "menu_clock.inc"

int main()
{
  auto& local = PPOM::g_block.local;
  // The other player is in, this one is not, and five seconds are left.
  const auto late = [&](int mode, bool room, bool step = false, bool cup = false) {
    s = {mode, PH_CONNECTED, room ? ROOM_ENTRY_JOIN : ROOM_ENTRY_NONE, cup, {step}};
    local = {PPOM::LS_CONNECTED, 0, 5, 2};
    g_onlinePickStage = 0;
    return fighterDue();
  };
  // Only the stage is open, on the stage select.
  const auto stage = [&] {
    local.readyPorts = 3;
    local.readySeconds = 8;
    CHECK(!stageTimeUp());
    g_onlinePickStage = 1;
    return stageTimeUp();
  };
  CHECK(late(PPOM::MODE_DIRECT, false) && stage());
  // A connected room without a set: the clock runs there too.
  CHECK(late(PPOM::MODE_TEAMS, true));
  CHECK(stepSession());
  CHECK(stage());
  local.readyPorts = 2;
  local.readySeconds = 6;
  CHECK(!fighterDue());
  // Steps with their own times, and a tournament match.
  CHECK(!late(PPOM::MODE_TEAMS, true, true) && !stage());
  CHECK(!late(PPOM::MODE_RANKED, false, true) && !late(PPOM::MODE_RANKED, false));
  CHECK(!late(PPOM::MODE_TWOS, true) && !late(PPOM::MODE_TWOS, false));
  CHECK(!late(PPOM::MODE_DIRECT, false, false, true));
  std::puts("the menu's pick clock: ok");
}
