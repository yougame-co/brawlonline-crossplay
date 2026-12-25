// Adapt BS1 to the existing PPOM Ranked steps. Native BO games still use Gprb.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/GameSetup.h"
#include "BrawlOnlineSession.h"
#include "BrawlOnlineSteps.h"

namespace OmcKit::PPOM
{
inline bool Ranked()
{
  const auto state = GameSession::Read();
  return state && state->games == OmcKitMenu::Games::BestOfThree;
}

inline bool RankedOver()
{
  if (!Ranked())
    return false;
  const auto lobby = Lobby();
  return lobby.desync_cancelled || lobby.session_wins[0] == 2 || lobby.session_wins[1] == 2;
}

inline void BeginSteps(const std::array<std::string, 4>& names)
{
  using namespace Online::GameSetup;
  if (!steps.mine.game || steps.begun || !Ranked() || !GameSession::Active())
    return;
  if (steps.mine.game == 1)
  {
    Begin(steps.mine.port, {Starters.begin(), Starters.end()}, {Stages.begin(), Stages.end()});
    SetPortNames(names);
  }
  else if (steps.restart)
    OnGameRestarting(steps.mine.game - 1, steps.previous_stage, 0);
  else
    OnGameResult(steps.previous_winner, steps.previous_stage);
  steps.begun = true;
}

inline std::optional<Gprb::Session::LockIn> PlayerLock(int port, bool preview = false)
{
  if (!steps.begun)
    return Gprb::Session::GetPlayerLock(port);
  if (port == steps.mine.port)
    return steps.mine.fighter == 0xff ? std::nullopt : std::optional{steps.lock};
  const auto& peer = steps.peer;
  if (port != peer.port || peer.fighter == 0xff ||
      (preview && peer.game == 1 && steps.mine.fighter == 0xff))
    return std::nullopt;
  Gprb::Session::LockIn lock;
  lock.ready = true;
  lock.game = peer.game;
  lock.char_kind = peer.fighter;
  lock.costume = peer.costume;
  lock.css = peer.css;
  return lock;
}

inline picojson::object PlayerExtra(int port)
{
  if (!steps.begun)
    return Gprb::Session::GetPlayerExtra(port);
  const auto& peer = steps.peer;
  if (!peer.game || port != peer.port)
    return {};
  picojson::array actions;
  for (auto stage : peer.actions)
    actions.emplace_back(double(stage));
  picojson::object extra;
  extra["gs"] = picojson::value(picojson::object{
      {"g", picojson::value(double(peer.game))}, {"a", picojson::value(actions)}});
  if (peer.ping != 0xffff)
    extra["pg"] = picojson::value(picojson::object{
        {"r", picojson::value(double(peer.ping))}, {"a", picojson::value(double(peer.answer))}});
  return extra;
}

inline Gprb::Session::LinkRoundTrip RoundTrip()
{
  return steps.begun ? Gprb::Session::LinkRoundTrip{steps.median_ms, steps.samples} :
                       Gprb::Session::GetLinkRoundTrip();
}

// Called with GameSetup's mutex. Do not call the driver or the session here.
inline void Publish(const Online::GameSetup::View& view, const std::vector<uint8_t>& actions,
                    int ping, uint8_t answer)
{
  if (!steps.begun || steps.mine.game != view.game)
    return;
  auto& mine = steps.mine;
  if (mine.game == 1 && ping >= 0)
  {
    mine.ping = static_cast<uint16_t>(ping);
    mine.answer = answer;
  }
  steps.can_lock = view.may_lock;
  if (view.stage != 0xffff)
    mine.stage = static_cast<uint8_t>(view.stage);
  mine.actions = actions;
}
}  // namespace OmcKit::PPOM
