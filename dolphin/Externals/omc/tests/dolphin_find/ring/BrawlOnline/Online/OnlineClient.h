// Minimal PPOM match-state fields used by the kit.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <map>
#include <optional>
#include <string>
#include <vector>

#ifdef OMC_TEST_BO_ROOMS
#include <picojson.h>
#else
namespace picojson
{
using value = bool;
}
#endif
namespace Online
{
namespace Matchmaking
{
enum class Mode { Ranked, Unranked, Direct, Teams, Party, Twos };
enum class State { Idle, Matchmaking, ConnectionSuccess, ErrorEncountered };
}
struct Player
{
  int port;
  bool is_local;
  std::string display_name, connect_code;
};
struct Match
{
  int mode, local_player_index;
  bool is_host;
  std::vector<Player> players;
  std::vector<std::array<unsigned char, 4>> twos_splits;
};
namespace Client
{
struct MatchState
{
  Matchmaking::State state = Matchmaking::State::Idle;
  std::string error, handoff;
  std::optional<Match> match;
  struct
  {
    std::string phase, error;
    std::map<std::string, bool> detail;
  } session;
};
// The game's own cancel, which also ends its server's search.
inline int cleanups = 0;
inline void Cleanup() { ++cleanups; }
}
}
