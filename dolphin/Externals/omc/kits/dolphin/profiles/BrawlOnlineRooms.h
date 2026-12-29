// The BO rooms lock protects the native roster, the mirrored wait and the
// final choice of server. None of this code calls back into matchmaking.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnlineCodes.h"
#include "BrawlOnlineGroupRoom.h"
#include "BrawlOnline/Online/Rooms.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitPool.h"
#include "OmcKitSession.h"

#include <random>

namespace OmcKit::PPOM
{
class SharedRooms
{
  using View = Online::Rooms::View;
  using Clock = RoomSearch::Clock;

public:
  bool Playing() const { return view_.has_value(); }
  bool Group() const { return group_.mixed; }
  bool HostStart() const { return Group() && controls_.host_start; }
  bool Locked(unsigned game) const { return HostStart() && !Playing() && game == game_; }
  // BO guests can tell the host their lock-in through the native room.
  // Keep its host unready there, so the smaller BO roster cannot start.
  bool NativeReady(unsigned game) const
  {
    return !Group() || (guest_ && !controls_.room_ready && Locked(game));
  }
  bool Command(const Online::Rooms::Request& request)
  {
    // A delayed close-slot press for this game cannot remove someone
    // from the next lobby. Native only accepts commands before the grant.
    return !Playing() && group_.Submit(request);
  }
  bool Hosting() const { return search_.Hosting(); }
  const SharedTarget& Wait() const { return search_.Wait(); }

  // Only a locally created YouGame room owns its letters. A BO mirror
  // must keep advertising the original BO code, even after a collision.
  void OpenLocal(View& room)
  {
    local_ = can_redraw_ = true;
    room.code = LocalCode();
    NativeState(room, true);
  }

  bool RedrawLocalCode(View& room)
  {
    if (!can_redraw_ || !Hosting() || guest_ || Playing() || Group() || room.you != 1 || room.host != 1 ||
        room.code != created_ || Wait().code != created_ || !OmcKitFind::CreateFailed(Wait().generation) ||
        OmcKitFind::LastResult().reason != "room_code_taken")
      return false;
    can_redraw_ = false;
    room.code = LocalCode(created_);
    NativeState(room, true);  // retire this generation without recreating the player's seats or rules
    return true;
  }

  bool ShowingLocalCode() const { return show_code_; }

  // Re-evaluate on every BO state, including a join during HELLO. Only a
  // room we created may be advertised, never one inherited on host leave.
  void NativeState(const View& room, bool created)
  {
    join_notice_.clear();
    if (created || room.code != native_code_)
    {
      incompatible_ = false;
      host_notice_.clear();
    }
    if (created)
      created_ = room.code;
    const bool guest = room.you != room.host;
    const bool group = (guest || created_ == room.code) && GroupEligible(room);
    eligible_ = !incompatible_ && (group || (created_ == room.code && Eligible(room)));
    const std::string mode = !group ? "unranked" : room.teams ? "2v2" : "ffa";
    const size_t count = std::count_if(room.slots.begin(), room.slots.end(),
                                       [](const auto& seat) { return seat.player.has_value(); });
    if (native_count_ != count)
      lobby_.clear();
    if (mode != mode_ || guest != guest_ || room.code != native_code_)
      ResetMirror();
    native_code_ = room.code;
    guest_ = guest;
    mode_ = mode;
    native_count_ = count;
    if (!eligible_)
      Withdraw();
  }

  void Withdraw()
  {
    eligible_ = false;
    if (Hosting())
      ResetMirror();
  }

  void NativeLeft()
  {
    show_code_ = can_redraw_ = false;
    created_.clear();
    host_notice_.clear();
    incompatible_ = false;
    Withdraw();
  }

  void Close()
  {
    local_ = can_redraw_ = false;
    ended_ = false;
    join_notice_.clear();
    NativeLeft();
    ResetMirror();
    if (view_)
    {
      view_.reset();
      GameSession::Release();
    }
  }

  // The room screen can lag the driver. Never turn a gameplay button
  // into a departure after setup or outside a shared room.
  bool Back()
  {
    if (!Playing())
    {
      if (!Group())
        return false;
      Close();
      return true;
    }
    const auto session = GameSession::Read();
    if (!session || session->driver != DriverState::Choosing)
      return false;
    Close();
    return true;
  }

  // UI thread. A failed mirror never interrupts the host's BO lobby.
  const char* Poll(bool enabled, const View* native = nullptr, bool ready = false, unsigned game = 0,
                   Clock::time_point now = Clock::now())
  {
    enabled_ = enabled;
    show_code_ = local_ && enabled && Hosting() && OmcKitFind::ShowHostedCode(Wait().generation, created_);
    if (OmcKitFind::RoomClosed(Wait().generation))
    {
      const bool host = Hosting() && !guest_;
      if (host && local_)
      {
        incompatible_ = true;
        Withdraw();  // the local view still exists, with its letters hidden
        host_notice_ = HostRefusal("room_closed");
        return host_notice_.c_str();
      }
      Close();
      if (host)
      {
        incompatible_ = true;
        return nullptr;
      }
      join_notice_ = RoomError("room_closed");
      return join_notice_.c_str();
    }
    if (Playing() && Group())
    {
      const auto session = GameSession::Read();
      if (session && session->driver != DriverState::Over)
        return nullptr;
      view_.reset();
      GameSession::Release();
      start_.ClearLocks(native);
      for (auto& seat : group_.view.slots)
        if (seat.player)
          seat.player->ready = false;
      if (++game_ > 255)
        game_ = 1;
    }
    if (enabled && Hosting())
    {
      const auto hosted = OmcKitFind::HostedRoom(Wait().generation);
      if (!hosted.empty())
      {
        can_redraw_ = false;
        host_notice_.clear();
      }
      search_.Confirm(hosted);
    }
    if (Wait().generation && (!enabled || !OmcKitPool::Pending(Wait().generation)))
    {
      can_redraw_ = false;  // a later recovery or re-create is never the original attempt
      group_ = {};
      start_ = {};
      controls_ = {};
      editing_ = -1;
      lobby_.clear();
      played_ = -1;
      if (!Hosting())
      {
        search_.Close();
        const auto& result = OmcKitFind::LastResult();
        join_notice_ = enabled && !result.room_notice.empty() ? result.room_notice :
                       RoomError(enabled ? result.reason : "search_unavailable");
        return join_notice_.c_str();
      }
      if (guest_ && OmcKitFind::LastResult().reason == "removed")
      {
        Close();
        join_notice_ = RoomError("removed");
        return join_notice_.c_str();
      }
      // Why players of other games can't join this lobby, in YouGame's own words. Brawl Online's
      // players still can, so it is an ordinary status line and appears once.
      const auto& result = OmcKitFind::LastResult();
      const bool create = local_ && enabled && OmcKitFind::CreateFailed(Wait().generation);
      const auto refused = create ? HostRefusal(result.reason) :
                           enabled && !guest_ ? result.room_notice : std::string{};
      const bool news = !refused.empty() && refused != host_notice_;
      host_notice_ = refused;
      if ((enabled && BuildRefusal(result.reason)) ||
          (create && (result.reason == "room_code_taken" || result.reason == "room_host_disabled" ||
                      result.reason == "room_host_unavailable" || result.reason == "account_required")))
      {
        // BO can update the roster many times. A guest mirroring a BO
        // seat must also stay off this copy until leaving the room.
        incompatible_ = true;
        Withdraw();
        return news ? host_notice_.c_str() : nullptr;
      }
      search_.Retry(now, result.reason, result.retry_after_ms);
      if (news)
        return host_notice_.c_str();
    }
    if (eligible_ && (!Group() || !enabled))
      search_.Mirror(enabled && OmcKitFind::GuestDirect() ? native_code_ : std::string_view{},
                     now, mode_, guest_);
    const bool timeout = search_.ShowTimeout(now);
    if (timeout != host_timeout_)
    {
      host_timeout_ = timeout;
      if (timeout)
        return RoomError("search_unavailable");
    }
    if (Wait().generation && (!Hosting() || Wait().seats == 4))
    {
      // Native can keep the seat while retiring the lobby and its pending
      // offer. Never send a queued edit against a missing or replaced seat.
      if (!Refresh())
        return nullptr;
      if (group_.Send(Wait().generation))
        editing_ = group_.revision;
      if (HostStart())
      {
        if (!controls_.error.empty())
          editing_ = -1;
        if (team_changed_)
        {
          start_.ClearLocks(native);
          if (++game_ > 255)
            game_ = 1;
          team_changed_ = false;
        }
        start_.Update(group_, Hosting() ? native : nullptr, Wait().generation, ready && game == game_,
                      group_.revision > played_ && editing_ != group_.revision, controls_.error,
                      // The site can leave START to the host alone. Its lobby then lists no presses.
                      controls_.room_ready && group_.has_ready, now);
      }
    }
    return nullptr;
  }

  bool Join(const std::string& code, bool any = false)
  {
    if (!enabled_ || !OmcKitFind::GuestDirect() || !search_.Join(code, any))
      return false;
    join_notice_.clear();
    return true;
  }

  SharedTarget Take(uint64_t generation, const std::optional<View>& native)
  {
    if (!enabled_ || !search_.Matches(generation) || Playing())
      return {};
    if ((!Hosting() || Wait().seats == 4) && !Refresh())
      return {};
    if (Wait().seats == 4 || group_.revision >= 0)
    {
      if ((Hosting() ? !eligible_ || !native || native->code != Wait().code || !GroupEligible(*native) :
                       native.has_value()) ||
          !Group() || group_.revision <= played_ || !GameSession::Claim(OmcKitMenu::Games::Single))
        return {};
      const auto session = GameSession::Read();
      if (!session || session->phase != OmcKitMenu::Phase::Connected || !group_.Matches(session->group))
      {
        GameSession::Release();
        return {};
      }
      played_ = group_.revision;
      group_.command.reset();  // the grant closed voting on this revision
      view_ = group_.view;
      view_->status = Online::Rooms::Status::InGame;
      auto target = Wait();
      target.seats = 4;
      return target;
    }
    if ((Hosting() ? !eligible_ || !native || native->code != Wait().code || !Eligible(*native) :
                     native.has_value()) ||
        !GameSession::Claim(OmcKitMenu::Games::Open))
      return {};
    const auto session = GameSession::Read();
    const auto peer = session ? RoomDisplayName(session->peer) : std::string{};
    // The player has to see who the opponent is
    // before accepting a game. Never claim an unnamed seat.
    if (!session || session->phase != OmcKitMenu::Phase::Connected || session->group.roster.n_ports ||
        peer.find_first_not_of(" \t\r\n") == std::string::npos)
    {
      GameSession::Release();
      return {};
    }
    const auto target = Wait();
    search_.Close();
    NativeLeft();
    auto& view = view_.emplace();
    view.code = target.code;
    view.is_public = false;
    view.you = session->host ? 1 : 2;
    view.host = 1;
    view.status = Online::Rooms::Status::InGame;
    view.rules = Online::MatchRules{};
    view.ruleset.name = "P+ default";
    for (int i = 0; i < 2; ++i)
    {
      auto& slot = view.slots[i];
      slot.open = true;
      slot.host = i == 0;
      slot.player.emplace().name = i + 1 == view.you ? RoomDisplayName(session->local_name) : peer;
    }
    return target;
  }

  // Only the screen sees this view. BO's room thread must never send
  // readiness, match reports or spectator packets for a shared game.
  bool Snapshot(Online::Rooms::Snapshot& snap)
  {
    if (Group())
    {
      snap.phase = Online::Rooms::Phase::In;
      snap.view = view_ ? *view_ : group_.view;
      snap.game_active = Playing();
      snap.game = game_;
      snap.pickers = 0;
      snap.text = HostStart() && !Playing() ? start_.line : std::string{};
      snap.error = false;
      if (HostStart() && !Playing())
        for (int i = 0; i < 4; ++i)
          if (auto& p = snap.view->slots[i].player)
            p->ready = start_.ready[i];
      if (const auto session = Playing() ? GameSession::Read() : std::nullopt)
      {
        const auto* lobby = std::any_cast<Gprb::Session::Lobby>(&session->setup);
        for (int i = 0; i < 4; ++i)
        {
          auto& player = *snap.view->slots[i].player;
          player.ready = lobby && (lobby->ready_ports & (1u << i));
          if (lobby && lobby->players[i].char_kind != 0xff)
          {
            player.character = lobby->players[i].char_kind;
            player.costume = lobby->players[i].costume;
          }
        }
      }
    }
    else if (view_)
    {
      const auto session = GameSession::Read();
      if (!session || session->phase != OmcKitMenu::Phase::Connected)
      {
        // Only a departure the other player chose is calm. Every other end is a lost connection.
        const bool left = (session && session->outcome.reason == "quit") || OmcKitFind::RoomPeerLeft();
        const auto name = view_->slots[view_->you == 1 ? 1 : 0].player->name;
        Close();
        if (!left)
          return false;
        join_notice_ = name + " left the room.";
        ended_ = true;
        snap.phase = Online::Rooms::Phase::None;
        snap.view.reset();
        snap.game_active = false;
        snap.text = join_notice_;
        snap.error = false;
        snap.ended = true;
        return true;
      }
      snap.phase = Online::Rooms::Phase::In;
      snap.view = view_;
      snap.view->slots[session->host ? 1 : 0].player->ready = session->peer_locked;
      snap.game_active = true;
      snap.game = 1;  // GameBridge adds the session's game number minus one
      const auto* game = std::any_cast<Gprb::Session::Lobby>(&session->setup);
      snap.pickers = game ? game->stage_pickers : 0;
      snap.text.clear();
      snap.error = false;
    }
    else if (!Hosting() && Wait().generation)
    {
      snap.phase = Online::Rooms::Phase::Joining;
      snap.text = "Joining room " + Wait().code;
      snap.error = false;
    }
    else if (!host_notice_.empty() && snap.phase == Online::Rooms::Phase::In && !snap.error)
      snap.text = host_notice_;
    else if (Hosting() && host_timeout_ && snap.phase == Online::Rooms::Phase::In && !snap.error)
      snap.text = RoomError("search_unavailable");
    else if (!join_notice_.empty() && snap.phase == Online::Rooms::Phase::None && !snap.error)
    {
      // Leave START available to enter a new code. This is an ordinary
      // room status line, with no error colour, sound or OSD.
      snap.text = join_notice_;
      snap.ended = ended_;
    }
    snap.hide_room_code = local_ && !show_code_;
    return true;
  }

  static bool DefaultRules(const View& room)
  {
    if (room.host != 1 || room.twos || room.invite || room.status != Online::Rooms::Status::Waiting ||
        room.set || !room.rules || !room.rules_error.empty() || !room.ruleset.code.empty() ||
        room.ruleset.name != "P+ default" || room.ruleset.best_of ||
        room.ruleset.stage_choice != "loser-picks")
      return false;
    // BO's stock P+ ruleset has a stage 31 exception. A rules menu
    // change also changes the ruleset name to Custom.
    Online::MatchRules defaults;
    if (room.rules->hazard_stages == std::vector<u8>{31})
      defaults.hazard_stages = {31};
    if (*room.rules != defaults)
      return false;
    const auto& host = room.slots[0].player;
    if (!host || host->in_game || host->sitting_out || host->watching)
      return false;
    return true;
  }

  static bool GroupEligible(const View& room)
  {
    // BO computes mode from the current headcount, even for four open ports.
    if (!DefaultRules(room) || room.you < 1 || room.you > 4 ||
        !room.slots[room.you - 1].player)
      return false;
    bool vacant = false;
    for (const auto& seat : room.slots)
    {
      if (!seat.open || (seat.player && (seat.player->watching || seat.player->sitting_out ||
                                         seat.player->in_game)))
        return false;
      vacant |= !seat.player;
    }
    return vacant;  // all four BO players always stay in their own room
  }

  static bool Eligible(const View& room)
  {
    if (!DefaultRules(room) || room.you != 1 || room.teams ||
        room.mode != Online::Rooms::Mode::OneVsOne)
      return false;
    // A host can open P3, then close P2. The empty slot number does
    // not constrain the two ports in the separate shared session.
    unsigned vacant = 0;
    for (size_t i = 1; i < room.slots.size(); ++i)
    {
      if (room.slots[i].player)
        return false;
      vacant += room.slots[i].open;
    }
    return room.slots[0].open && vacant == 1;
  }

private:
  static std::string LocalCode(std::string_view previous = {})
  {
    std::random_device random;
    std::string code;
    for (int i = 0; i < 4; ++i)
      code += RoomLetters[random() % RoomLetters.size()];
    if (code == previous)
      code.back() = RoomLetters[(RoomLetters.find(code.back()) + 1) % RoomLetters.size()];
    return code;
  }

  void ResetMirror()
  {
    show_code_ = false;
    host_timeout_ = false;
    if (Group() && view_)
    {
      view_.reset();
      GameSession::Release();
    }
    search_.Close();
    group_ = {};
    controls_ = {};
    start_ = {};
    editing_ = -1;
    team_changed_ = false;
    lobby_.clear();
    game_ = 1;
    played_ = -1;
  }

  bool Refresh()
  {
    std::string mode;
    auto json = OmcKitFind::RoomLobby(Wait().generation, mode, controls_);
    if (json.empty())
    {
      if (Group())
      {
        group_.command.reset();
        editing_ = -1;
        // A returning seat can get the identical roster revision. Clear
        // the local lock once per gap. Over already advanced a played game.
        if (HostStart() && !lobby_.empty() && group_.revision > played_)
        {
          start_ = {};
          if (++game_ > 255)
            game_ = 1;
        }
        lobby_.clear();
        start_.line = "Waiting for players";
      }
      return group_.revision < 0 && Wait().seats == 2;
    }
    // A typed code starts as unranked. Its first private lobby fixes the
    // mode for every subsequent grant on this generation.
    if ((Hosting() && mode != mode_) ||
        (group_.revision >= 0 && mode != (group_.view.teams ? "2v2" : "ffa")))
      return false;
    if (json == lobby_)
      return true;
    auto next = group_;
    if (!next.Read(json, Wait().code, mode, Hosting() ? native_count_ : 0))
      return false;
    if (controls_.signed_teams && next.view.teams)
    {
      if (Hosting() && (guest_ || native_count_ != 1))
        return false;
      // own_mm names the game, not a second roster. This card has no BO
      // server. Only the signed YouGame lobby knows the other three seats.
      next.app_only = true;
      next.mixed = next.count > 1;
    }
    if (controls_.host_start && next.view.teams && group_.revision > played_)
      for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
          if (!next.ids[i].empty() && next.ids[i] == group_.ids[j] &&
              next.view.slots[i].player->team != group_.view.slots[j].player->team)
            team_changed_ = true;
    group_ = std::move(next);
    if (Hosting() && ((group_.view.you == 1) == guest_ || (!Group() && group_.count == 4)))
    {
      Withdraw();
      return false;
    }
    lobby_ = std::move(json);
    return true;
  }

  GroupRoom group_;
  OmcKitFind::RoomControls controls_;
  RoomStart start_;
  int64_t editing_ = -1;
  bool ended_ = false;  // join_notice_ closes a room this player was in
  bool team_changed_ = false;
  std::string native_code_, mode_ = "unranked", lobby_;
  bool guest_ = false, incompatible_ = false;
  bool local_ = false, can_redraw_ = false, show_code_ = false;
  size_t native_count_ = 0;
  int64_t played_ = -1;
  unsigned game_ = 1;
  bool enabled_ = false, eligible_ = false, host_timeout_ = false;
  std::string join_notice_, host_notice_;
  std::string created_;
  RoomSearch search_;
  std::optional<View> view_;
};
}  // namespace OmcKit::PPOM
