// Standalone, offline. Link GameSetup.cpp, SetFormat.cpp and fmt (C++23).
// Uses the actual BO formats, timers and PPOM adapter without booting a game.
// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdlib>
#include "BrawlOnline/Online/GameBuild.h"
#include "Common/Logging/Log.h"
#include "profiles/BrawlOnlineRanked.h"

namespace
{
OmcKitMenu::Status match;
}

namespace OmcKit::GameSession
{
bool Active() { return true; }
std::optional<OmcKitMenu::Status> Read() { return match; }
}  // namespace OmcKit::GameSession

namespace Gprb::Session
{
Lobby GetLobby() { std::abort(); }
LockIn GetLocalLock() { std::abort(); }
std::optional<LockIn> GetPlayerLock(int) { std::abort(); }
picojson::object GetPlayerExtra(int) { std::abort(); }
LinkRoundTrip GetLinkRoundTrip() { std::abort(); }
const std::vector<u16>& DefaultStages() { std::abort(); }
void SetLocalExtra(const picojson::object&) {}
void SetStageDecider(std::function<StageDecision(u32)>) {}
void SetQualityIgnorePing(bool) {}
bool PeerAnswered() { return true; }
}  // namespace Gprb::Session

namespace Online::GameBuild
{
std::string Key() { return "Project+:offline"; }
std::string CharacterName(u8) { return {}; }
}  // namespace Online::GameBuild
namespace Common::Log
{
void GenericLogFmtImpl(LogLevel, LogType, const char*, int, fmt::string_view, const fmt::format_args&) {}
}  // namespace Common::Log

static void Play(u8 me)
{
  using namespace Online::GameSetup;
  using namespace OmcKit::PPOM;
  const u8 them = 1 - me;
  match.games = OmcKitMenu::Games::BestOfThree;
  match.phase = OmcKitMenu::Phase::Connected;
  match.host = !me;
  steps = {};
  const auto begin = [&](u8 game, u8 winner = 0xff, u8 stage = 0xff, bool restart = false) {
    Gprb::Session::Lobby lobby{};
    lobby.active = lobby.connected = true;
    lobby.local_port = me;
    lobby.game = game;
    match.setup = lobby;
    steps.Begin(game, me, winner, stage, restart);
    BeginSteps({"One", "Two", "", ""});
    steps.peer.game = game;
    steps.peer.port = them;
    assert(IsActive());
  };
  const auto lock = [&] {
    Gprb::Session::LockIn choice;
    choice.char_kind = 3;
    steps.Lock(choice);
  };
  const auto act = [&](u8 port, u8 stage) {
    if (port == me)
      assert(Act(stage));
    else
      steps.peer.actions.push_back(stage);
    return Current();
  };
  begin(1);
  steps.median_ms = 20;
  steps.samples = 8;
  steps.peer.ping = 180;
  auto view = Current();
  assert(view.type == StepType::PingCheck && view.ping_ms == 180 && !view.may_lock);
  assert(Act(PING_ACT_PLAY));
  steps.peer.answer = 1;
  steps.peer.fighter = 5;
  view = Current();
  assert(view.type == StepType::Char && view.may_lock && view.seconds == 45);
  assert(steps.mine.answer == 1 && steps.mine.ping == 37 && !PlayerLock(them, true));
  lock();
  assert(PlayerLock(them, true)->char_kind == 5);
  view = Current();
  assert(view.type == StepType::Strike && view.count == 1 && view.my_turn == !me);
  assert(view.selectable == std::vector<u8>({9, 33, 1, 46, 4}) && !Act(31));
  view = act(0, 1);
  assert(view.count == 2 && view.my_turn == bool(me));
  view = act(1, 4);
  assert(view.count == 1);
  view = act(1, 9);
  assert(view.count == 1 && view.seconds == 10 && view.my_turn == !me);
  view = act(0, 46);
  assert(view.type == StepType::Done && view.stage == 33 && steps.mine.stage == 33);
  assert(steps.mine.actions == (me ? std::vector<u8>{4, 9} : std::vector<u8>{1, 46}));

  begin(2, 0, 33);
  view = Current();
  assert(view.type == StepType::Char && view.may_lock == !me && steps.mine.ping == 0xffff);
  if (!me)
    lock();
  else
    steps.peer.fighter = 5;
  view = Current();
  assert(view.type == StepType::Char && view.may_lock == bool(me));
  if (me)
    lock();
  else
    steps.peer.fighter = 5;
  view = Current();
  assert(view.count == 2 && view.my_turn == !me);
  assert(view.selectable == std::vector<u8>({35, 31, 12, 45, 9, 33, 1, 46, 4}));
  act(0, 1);
  view = act(0, 35);
  assert(view.type == StepType::Pick && view.my_turn == bool(me));
  view = act(1, 31);
  assert(view.stage == 31);

  begin(3, 0, 31, true);
  view = Current();
  assert(view.type == StepType::Resume && view.stage == 31 && view.seconds == 45);
  assert(steps.mine.actions.empty() && steps.mine.stage == 31 && SetGameOf(3) == 2);
  lock();
  steps.peer.fighter = 5;
  assert(!Current().may_lock);
  begin(4, 1, 31);
  lock();
  steps.peer.fighter = 5;
  view = Current();
  assert(view.selectable.size() == 8 && view.my_turn == bool(me));
  assert(std::find(view.selectable.begin(), view.selectable.end(), 33) == view.selectable.end());
  act(1, 1);
  act(1, 4);
  assert(!Act(33));
  assert(act(0, 45).stage == 45);
  begin(5, 0xfe, 45);
  assert(steps.mine.fighter == 3);
  steps.peer.fighter = 5;
  view = Current();
  assert(view.type == StepType::Strike && view.selectable.size() == 5 && view.my_turn == !me);
  End();
}

int main()
{
  Play(0);
  Play(1);
}
