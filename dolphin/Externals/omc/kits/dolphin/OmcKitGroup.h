// Value snapshots for the kit, independent of the lifetime of a v4 event.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "omc/omc1.h"

#ifndef OMC_KIT_V4
#define OMC_KIT_V4 0
#endif

namespace OmcKit
{
inline const char* ClientCaps()
{
#if OMC_KIT_V4
  static const std::string caps = "pads controls join omc1:" + std::to_string(OMC_WIRE_MINOR_V4);
  return caps.c_str();
#else
  return "pads controls join";
#endif
}

struct GroupStatus
{
  omc_roster_v4 roster{};
  uint8_t local = OMC_NO_PEER;
  struct Peer
  {
    std::string name;
    bool connected = false, proposed = false, ready = false, signed_result = false;
    uint8_t path = 0, link = 0;
  };
  std::array<Peer, OMC_MAX_PEERS> peers{};

  uint8_t RemotePorts() const
  {
    uint8_t mask = 0;
    for (int i = 0; i < roster.n_peers; ++i)
      if (i != local)
        mask |= roster.port_mask[i];
    return mask;
  }

  void Update(const omc_status_v4& status)
  {
    roster = status.roster;
    local = status.local_peer;
    for (int i = 0; i < roster.n_peers; ++i)
    {
      const auto& p = status.peers[i];
      peers[i] = {p.name ? p.name : "", p.connected != 0, p.proposed != 0, p.ready != 0,
                  p.signed_result != 0, p.path, p.link_state};
    }
  }
};

namespace detail
{
inline bool SharedGroup(const omc_config_v4& c, std::string_view mode, bool room, bool signed_teams = false)
{
  const auto& r = c.roster;
  if (!c.mode || c.mode != mode || r.n_ports != 4 || r.n_peers != 4 || c.local_peer >= 4 ||
      r.policy.friends != uint8_t(room) || r.policy.queue != OMC_QUEUE_UNRANKED ||
      r.policy.drop_policy != OMC_DROP_VOID_ALL)
    return false;
  // Native exposes display teams 0..3 in an FFA lobby. They must never
  // reach the driver as signed teams, even if the local port looks right.
  if (room)
  {
    if (mode == "ffa")
      return std::all_of(r.ports, r.ports + 4,
                         [](const auto& p) { return p.team_id == OMC_TEAM_NONE; });
    if (mode != "2v2")
      return false;
    if (!signed_teams)
      return true;
    // The private 2v2 lobby is four computers, in port order. Reject a
    // malformed grant before handing a link to the driver.
    for (unsigned i = 0; i < 4; ++i)
      if (r.ports[i].port != i || r.ports[i].peer_id != i || r.ports[i].team_id != i / 2)
        return false;
    return true;
  }
  // The random pool has one seat per computer and no shared replay.
  return mode == "2v2" && !r.policy.share_replay &&
         r.ports[c.local_peer].peer_id == c.local_peer && r.ports[c.local_peer].team_id <= 1;
}

// Team plus the hash of the original offer bytes. Never reserialize the offer
// or use a room's revision as a substitute for its signed commitment.
inline std::string PairTag(const omc_config_v4& c)
{
  std::string tag = std::to_string(c.roster.ports[c.local_peer].team_id);
  constexpr char hex[] = "0123456789abcdef";
  for (const auto byte : c.commit_digest)
  {
    tag += hex[byte >> 4];
    tag += hex[byte & 15];
  }
  return tag;
}

struct PeerPicks
{
  struct Pick
  {
    std::vector<uint8_t> bytes;
    bool final = false;
  };
  std::array<Pick, OMC_MAX_PEERS> by_peer{};

  void Receive(const omc_event_v4& e)
  {
    if ((e.type != OMC_SELECT && e.type != OMC_PROPOSAL) || e.peer_id >= by_peer.size() ||
        e.len > 256 || (e.len && !e.data))
      return;
    Pick& p = by_peer[e.peer_id];
    if (p.final)
      return;
    p.bytes.clear();
    if (e.len)
      p.bytes.assign(e.data, e.data + e.len);
    p.final = e.type == OMC_PROPOSAL;
  }

  size_t Read(uint8_t peer, uint8_t* out, size_t cap, bool* final) const
  {
    if (final)
      *final = false;
    if (peer >= by_peer.size() || by_peer[peer].bytes.size() > cap)
      return 0;
    const Pick& p = by_peer[peer];
    if (final)
      *final = p.final;
    if (!p.bytes.empty())
      std::copy(p.bytes.begin(), p.bytes.end(), out);
    return p.bytes.size();
  }
};
}  // namespace detail
}  // namespace OmcKit
