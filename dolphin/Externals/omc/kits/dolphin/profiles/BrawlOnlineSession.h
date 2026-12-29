// PPOM's two readers. GameBridge still opens the CSS and writes SESSION.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnlineCodes.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitPool.h"
#include "OmcKitCup.h"
#include "OmcKitSession.h"

namespace OmcKit::PPOM
{
// The caller distinguishes loss of its server from a refusal or a failed
// peer connection. Never call back into the client under its matchmaking lock.
inline bool MatchState(Online::Client::MatchState& ms, bool server_lost = false,
                       uint64_t generation = 0,
                       Online::Matchmaking::Mode mode = Online::Matchmaking::Mode::Unranked,
                       const std::string& peer_code = {}, const std::string& local_code = {})
{
  const auto st = GameSession::Read();
  if (!st)
  {
    if (!server_lost || !OmcKitPool::Pending(generation))
      return false;
    ms.state = Online::Matchmaking::State::Matchmaking;
    ms.error.clear();
    return true;
  }
  if (st->phase == OmcKitMenu::Phase::Searching)
  {
    ms.state = Online::Matchmaking::State::Matchmaking;
    return true;
  }
  ms.handoff = "started";
  if (st->phase != OmcKitMenu::Phase::Connected)
  {
    ms.session.phase = "ended";
    ms.session.error = st->outcome.text;
    // CSS consumes this marker for all ends. Only the HUD distinguishes a drop.
    ms.session.detail["disconnected"] = picojson::value(true);
    return true;
  }
  ms.state = Online::Matchmaking::State::ConnectionSuccess;
  ms.session.phase = "running";
  auto& match = ms.match.emplace();
  match.mode = static_cast<int>(mode);
  match.is_host = st->host;
  const auto& group = st->group;
  const bool four = group.roster.n_ports == 4;
  const bool twos = four && group.roster.ports[0].team_id != OMC_TEAM_NONE;
  const bool cup = st->games == OmcKitMenu::Games::Cup;
  const auto bracket = cup ? Cup::Read() : Cup::State{};
  match.local_player_index = four ? group.local : st->host ? 0 : 1;
  if (twos)
    match.twos_splits.emplace_back();
  for (int i = 0; i < (four ? 4 : 2); ++i)
  {
    auto& p = match.players.emplace_back();
    p.port = i + 1;
    p.is_local = i == match.local_player_index;
    if (four)
    {
      const auto& port = group.roster.ports[i];
      if (twos)
        match.twos_splits.front()[i] = port.team_id;
      p.display_name = group.peers[port.peer_id].name;
    }
    else if (cup)
      p.display_name = bracket.names[i];
    else
    {
      const auto& name = p.is_local ? st->local_name : st->peer;
      p.display_name = mode == Online::Matchmaking::Mode::Teams ? RoomDisplayName(name) : name;
      if (mode == Online::Matchmaking::Mode::Direct)
        p.connect_code = p.is_local ? local_code : peer_code;
    }
  }
  return true;
}

inline Gprb::Session::Lobby Lobby()
{
  const auto st = GameSession::Read();
  if (!st)
    return Gprb::Session::GetLobby();
  Gprb::Session::Lobby value{};
  if (const auto* ready = std::any_cast<Gprb::Session::Lobby>(&st->setup))
    value = *ready;
  else if (st->phase == OmcKitMenu::Phase::Connected)
  {
    value.active = value.connected = true;
    value.local_port = st->host ? 0 : 1;
    value.num_players = 2;
    value.game = 1;
    if (st->games == OmcKitMenu::Games::Cup)
      Cup::Read().Restore(value);
  }
  const auto lock = Gprb::Session::GetLocalLock();
  const bool locked = lock.ready && lock.game == value.game;
  // Locked in with the stage still to pick: the kit only shows the fighter (Picks in BrawlOnline.h), so the clock runs on.
  const bool picks_stage = (st->games == OmcKitMenu::Games::Open || st->games == OmcKitMenu::Games::Cup) &&
                           (value.stage_pickers >> value.local_port & 1);
  const bool stage_open = value.num_players == 2 && locked &&
                          (lock.stage_pick == Gprb::Session::STAGE_PENDING ||
                           (picks_stage && lock.stage_pick == Gprb::Session::NO_STAGE));
  if (!value.setup_ready && (!locked || stage_open) && st->first_pick != std::chrono::steady_clock::time_point{})
  {
    // Show the existing deadline (session.c second_pick_us), with two players and with four. There
    // is no deadline before a player commits, and SELECT never extends it.
    const auto until = st->first_pick + GameSession::SecondPick(st->games);
    const auto left = std::chrono::ceil<std::chrono::seconds>(until - std::chrono::steady_clock::now());
    if (left.count() > 0)
      value.ready_seconds = static_cast<uint8_t>(left.count());
  }
  if (value.num_players == 4 && !value.setup_ready)
  {
    if (locked)
      value.ready_ports |= 1u << value.local_port;
    value.remote_ready = (value.ready_ports | (1u << value.local_port)) == 15;
  }
  else
  {
    value.remote_ready |= st->peer_locked;
    // With two players as with four: whose fighter is locked in. ready_seconds with this player's own bit
    // set means only their stage is still open.
    if (value.num_players == 2 && !value.setup_ready)
      value.ready_ports = static_cast<uint8_t>((locked ? 1u << value.local_port : 0u) |
                                               (st->peer_locked ? 2u >> value.local_port : 0u));
  }
  value.in_match |= st->driver == DriverState::Playing;
  value.disconnected = GameSession::Dropped(*st);
  return value;
}

inline std::optional<Gprb::Session::LockIn> TwosLock(const Gprb::Session::Lobby& lobby, int port)
{
  if (!GameSession::Owned())
    return Gprb::Session::GetPlayerLock(port);
  if (lobby.num_players != 4 || port < 0 || port >= lobby.num_players || !lobby.players[port].present)
    return std::nullopt;
  if (port == lobby.local_port && !lobby.setup_ready)
    return Gprb::Session::GetLocalLock();
  Gprb::Session::LockIn lock{};
  lock.game = lobby.game;
  lock.ready = (lobby.ready_ports >> port) & 1;
  lock.char_kind = lobby.players[port].char_kind;
  lock.costume = lobby.players[port].costume;
  return lock;
}

inline std::optional<Gprb::Session::TwosEnd> TakeTwosEnd()
{
  const auto st = GameSession::Read();
  if (!st)
    return Gprb::Session::TakeTwosEnd();
  if (st->driver != DriverState::Over)
    return std::nullopt;
  // A completed single game goes back to the party. BO already handles a
  // disconnected group by starting a new search from that same party.
  using Kind = Gprb::Session::TwosEndKind;
  if (GameSession::Dropped(*st))
    return Gprb::Session::TwosEnd{Kind::Search, "A player disconnected", 0};
  return Gprb::Session::TwosEnd{Kind::Idle, {}, 0};
}
}  // namespace OmcKit::PPOM
