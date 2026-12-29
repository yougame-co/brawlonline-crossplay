// Translate Native's private lobby to BO's existing room view. Access under the BO room lock.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include "BrawlOnlineCodes.h"
#include "BrawlOnline/Online/Rooms.h"
#include "OmcKitSession.h"

namespace OmcKit::PPOM
{
struct GroupRoom
{
  using View = Online::Rooms::View;
  View view;
  std::array<std::string, 4> ids;
  std::array<bool, 4> bo{}, away{};
  // Effective CSS locks, including legacy seats. Never use admission votes here.
  std::array<bool, 4> room_ready{};
  bool has_ready = false, all_ready = false;
  int64_t revision = -1;
  size_t count = 0;
  bool app_only = false;  // No second BO server to report locks on this card.
  bool mixed = false;
  std::optional<int> command;  // -1 for a team change, otherwise the port to remove
  int team = 0;

  // Native verifies the signed offer. Validate the display state separately,
  // including partially filled rooms, before using a port as a command target.
  bool Read(const std::string& json, const std::string& code, std::string_view mode, size_t native)
  {
    using namespace Online::Rooms;
    picojson::value root;
    if ((mode != "2v2" && mode != "ffa") || !picojson::parse(root, json).empty() ||
        !root.is<picojson::object>())
      return false;
    const auto number = [](const picojson::value& v, double max) -> int64_t {
      if (!v.is<double>())
        return -1;
      const double n = v.get<double>();
      return n >= 0 && n <= max && std::floor(n) == n ? static_cast<int64_t>(n) : -1;
    };
    const auto text = [](const picojson::value& v) {
      return v.is<std::string>() ? v.get<std::string>() : std::string{};
    };
    const auto host = text(root.get("host")), self = text(root.get("self"));
    const auto& players = root.get("participants");
    const auto rev = number(root.get("revision"), 9007199254740991.0);
    if (rev < 0 || rev < revision || host.empty() || self.empty() || !players.is<picojson::array>())
      return false;
    GroupRoom next;
    next.count = players.get<picojson::array>().size();
    if (!next.count || next.count > 4)
      return false;
    next.revision = rev;
    auto& v = next.view;
    v.code = code;
    v.is_public = false;
    v.teams = mode == "2v2";
    v.mode = v.teams ? Mode::Teams : Mode::Ffa;
    v.host = 1;
    v.rules.emplace();
    v.ruleset.name = "P+ default";
    for (auto& seat : v.slots)
      seat.open = true;
    size_t bo_count = 0, flags = 0;
    for (const auto& p : players.get<picojson::array>())
    {
      if (!p.is<picojson::object>())
        return false;
      const int port = static_cast<int>(number(p.get("port"), 3));
      const int color = static_cast<int>(number(p.get("team"), v.teams ? 1 : 3));
      const auto id = text(p.get("id")), name = text(p.get("name"));
      if (port < 0 || color < 0 || (!v.teams && color != port) ||
          id.empty() || id.size() > 128 ||
          id.find('\0') != id.npos || name.find_first_not_of(" \t\r\n") == name.npos ||
          name.find('\0') != name.npos || !next.ids[port].empty() ||
          std::find(next.ids.begin(), next.ids.end(), id) != next.ids.end() ||
          (port == 0) != (id == host))
        return false;
      next.ids[port] = id;
      if (id == self)
        v.you = port + 1;
      auto& seat = v.slots[port];
      seat.host = port == 0;
      auto& player = seat.player.emplace();
      player.name = RoomDisplayName(name);
      if (player.name.find_first_not_of(" \t\r\n") == std::string::npos)
        return false;
      next.away[port] = (p.get("away").is<bool>() && p.get("away").get<bool>()) ||
                        (p.get("in_game").is<bool>() && p.get("in_game").get<bool>());
      // In FFA the display team is the port. The signed roster, game
      // setup and receipt use OMC_TEAM_NONE on every port.
      player.team = v.teams ? static_cast<u8>(color) : OMC_TEAM_NONE;
      player.ready = p.get("ready").is<bool>() && p.get("ready").get<bool>();
      if (p.get("own_mm").is<bool>())
      {
        ++flags;
        next.bo[port] = p.get("own_mm").get<bool>();
        bo_count += next.bo[port];
      }
    }
    if (next.ids[0].empty() || !v.you || (revision == rev && (ids != next.ids || view.you != v.you)))
      return false;
    if (root.get("roomReady").is<picojson::array>() && root.get("allRoomReady").is<bool>())
    {
      for (const auto& value : root.get("roomReady").get<picojson::array>())
      {
        const auto id = text(value);
        const auto member = std::find(next.ids.begin(), next.ids.end(), id);
        if (id.empty() || member == next.ids.end())
          return false;
        const auto port = member - next.ids.begin();
        if (next.room_ready[port])
          return false;
        next.room_ready[port] = true;
      }
      next.has_ready = true;
      next.all_ready = root.get("allRoomReady").get<bool>() &&
                       std::all_of(next.room_ready.begin(), next.room_ready.end(), [](bool r) { return r; });
    }
    if (revision == rev)
      for (int i = 0; i < 4; ++i)
        if (v.slots[i].player && v.slots[i].player->team != view.slots[i].player->team)
          return false;
    // Native returns a boolean for each seat. A complete all-BO
    // lineup can arrive before BO's last room-state. Never take it.
    next.mixed = flags == next.count ? bo_count < next.count : native < next.count;
    *this = std::move(next);
    return true;
  }

  bool Balanced() const
  {
    if (!view.teams)
      return true;
    for (int i = 0; i < 4; ++i)
      if (!view.slots[i].player || view.slots[i].player->team != i / 2)
        return false;
    return true;
  }

  bool Matches(const GroupStatus& group) const
  {
    if (!mixed || count != 4 || !Balanced() || group.roster.n_ports != 4 || group.roster.n_peers != 4 ||
        group.roster.policy.friends != 1 || group.local + 1 != view.you)
      return false;
    for (int i = 0; i < 4; ++i)
    {
      const auto& row = group.roster.ports[i];
      if (row.port != i || row.peer_id != i || row.team_id != view.slots[i].player->team ||
          group.peers[i].name.find_first_not_of(" \t\r\n") == std::string::npos)
        return false;
    }
    return true;
  }

  bool Submit(const Online::Rooms::Request& r)
  {
    using Online::Rooms::Op;
    if (!mixed)
      return false;
    if (r.op == Op::Team)
    {
      if (view.teams && r.team <= 2)
      {
        command = -1;
        team = r.team == 2 ? 0 : r.team;  // BO cycles three colours, Rooms has two
      }
      return true;
    }
    if (r.op != Op::Slot || r.flag || r.slot < 2 || r.slot > 4 || ids[r.slot - 1].empty())
      return false;
    if (view.you == view.host)
      command = r.slot - 1;
    return true;
  }

  bool Send(uint64_t generation)
  {
    if (!command)
      return false;
    const bool queued = *command == -1 ?
        OmcKitFind::RoomCommand(generation, "team", revision, team, {}) :
        OmcKitFind::RoomCommand(generation, "kick", revision, 0, ids[*command]);
    command.reset();
    return queued;
  }
};

// Only the host requests an offer. Native's ready bits are admission votes,
// not START presses. BO guests in our own mirror report through room-ready.
struct RoomStart
{
  using Clock = RoomSearch::Clock;
  int64_t sent = -1;
  int64_t press_revision = -1;
  unsigned retries = 0;
  std::optional<Clock::time_point> retry_at;
  bool refused = false, locked = false;
  std::string line;
  std::array<bool, 4> ready{}, stale{};

  void ClearLocks(const GroupRoom::View* native)
  {
    sent = press_revision = -1;
    retries = 0;
    retry_at.reset();
    refused = false;
    locked = false;
    ready = {};
    line.clear();
    if (native)
      for (int i = 0; i < 4; ++i)
        stale[i] = native->slots[i].player && native->slots[i].player->ready;
  }

  void Update(const GroupRoom& room, const GroupRoom::View* native, uint64_t generation,
              bool local, bool allow, const std::string& error, bool room_ready, Clock::time_point now)
  {
    const auto& v = room.view;
    const bool host = native && v.you == v.host && native->you == native->host;
    const bool fresh_press = local && !locked;
    if (room_ready && room.has_ready && allow && !room.away[v.you - 1] &&
        (local != locked || (press_revision != room.revision && room.room_ready[v.you - 1] != local)))
    {
      // The same roster revision covers simultaneous presses. A B edge must
      // reach the server even if the preceding START is still in flight.
      press_revision = room.revision;
      OmcKitFind::RoomCommand(generation, "room-ready", room.revision, local ? 1 : 0, {});
    }
    locked = local;
    if (sent == room.revision && !error.empty())
      refused = true;
    if (sent != room.revision ||
        (fresh_press && refused && error != "host_only" && error != "update_required"))
    {
      sent = -1;
      refused = false;
      retries = 0;
      retry_at.reset();
    }
    std::string waiting;
    unsigned names = 0, extra = 0;
    const auto wait = [&](const std::string& name) {
      if (names && waiting.size() + name.size() > 19)
        ++extra;
      else
      {
        if (names++)
          waiting += ", ";
        waiting += name;
      }
    };
    ready = {};
    for (int i = 0; i < 4; ++i)
    {
      const auto& p = v.slots[i].player;
      if (!p)
        continue;
      if (room.away[i])
        wait(p->name);
      else if (room_ready)
      {
        ready[i] = room.room_ready[i];
        if (i + 1 != v.you && !ready[i])
          wait(p->name);
      }
      else if (i + 1 == v.you)
        ready[i] = local;
      else
        ready[i] = room.app_only || !room.bo[i];
    }
    // Never infer authority from a display name. All the other BO members
    // must be ready, even if their slots differ between the two rooms.
    if (native && !room_ready && !room.app_only)
      for (int i = 0; i < 4; ++i)
      {
        const auto& p = native->slots[i].player;
        if (!p || !p->ready)
          stale[i] = false;
        if (!p || i + 1 == native->you)
          continue;
        const bool ok = p->ready && !p->in_game && !stale[i];
        if (!ok)
          wait(p->name);
        for (int j = 0; j < 4; ++j)
          if (room.bo[j] && !room.away[j] && j + 1 != v.you &&
              v.slots[j].player->name == p->name)
            ready[j] = ok;
      }
    if (extra)
      waiting += " +" + std::to_string(extra);
    line.clear();
    const bool roster_pending = host && !room_ready && !room.app_only && room.bo[0] &&
        std::count(room.bo.begin(), room.bo.end(), true) !=
        std::count_if(native->slots.begin(), native->slots.end(), [](const auto& s) { return !!s.player; });
    const bool may_start = host && local && allow && !roster_pending && room.count == 4 &&
                           room.Balanced() && waiting.empty() && (!room_ready || room.all_ready) &&
                           !native->slots[0].player->ready;
    // Only a reported refusal releases an outstanding request. Silence after
    // queueing never authorizes another offer, even after the last delay.
    const bool transient = error == "omc1_admission" || error == "stale_revision" || error == "starting";
    if (!may_start || !refused || !transient || retries >= 3)
      retry_at.reset();
    else if (!retry_at)
      retry_at = now + std::chrono::seconds(1 << retries);
    else if (now >= *retry_at)
    {
      ++retries;
      retry_at.reset();
      sent = -1;
      refused = false;
    }
    if (room.count < 4 || roster_pending || (refused && error == "room_not_full"))
      line = "Waiting for players";
    else if (!room.Balanced() || (refused && error == "unbalanced_teams"))
      line = "Pick different teams";
    else if (sent == room.revision && local && !refused)
      line = "Starting the game";
    else if (!waiting.empty())
      line = "Waiting on: " + waiting;
    else if (local)
    {
      line = "Ready";
      if (may_start && sent != room.revision)
      {
        sent = room.revision;
        refused = !OmcKitFind::RoomCommand(generation, "start", sent, 0, {});
        if (!refused)
          line = "Starting the game";
      }
    }
  }
};
}  // namespace OmcKit::PPOM
