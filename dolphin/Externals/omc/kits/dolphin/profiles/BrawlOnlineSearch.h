// Map BO's game-owned waits to matching kit searches.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "BrawlOnline/Online/OnlineClient.h"
#include "OmcKitCup.h"

// Direct sends both connect codes. Only a build made with this switch does that.
#ifndef YOUGAME_DIRECT
#define YOUGAME_DIRECT 0
#endif

namespace OmcKit::PPOM
{
struct SharedTarget
{
  uint64_t generation = 0;  // zero stops following the game's wait
  Online::Matchmaking::Mode mode{};
  unsigned seats = 0;  // total players in the match
  std::string code;
  std::string target_json;
  std::string local_code{};  // Direct only, for the game screen
  bool cup = false;
};

// Direct is the keypad, never the search route. Neither display-code field
// holds the private seat code, even when reusing a target after a drop.
inline SharedTarget CupTarget(uint64_t generation, std::string_view input)
{
  const auto code = Cup::Normalize(input);
  if (!generation || code.empty())
    return {};
  return {generation, Online::Matchmaking::Mode::Direct, 2, {},
          R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":")" + code + R"("})", {}, true};
}

struct SearchRoute
{
  Online::Matchmaking::Mode mode;
  unsigned seats;
  const char* name;
  const char* pool;
  bool enabled;

  std::string Json() const
  {
    return std::string(R"({"mode":")") + name + R"(","pool":")" + pool +
           R"(","own_mm":"brawlonline","ask_sign_in":false})";
  }
};

inline constexpr SearchRoute routes[] = {
    {Online::Matchmaking::Mode::Unranked, 2, "unranked", "omc-0:pplus", true},
    {Online::Matchmaking::Mode::Ranked, 2, "bo3", "omc-0:pplus-bo3", true},
    {Online::Matchmaking::Mode::Direct, 2, "unranked", "omc-0:pplus", bool(YOUGAME_DIRECT)},
    {Online::Matchmaking::Mode::Teams, 2, "unranked", "omc-0:pplus", false},
    {Online::Matchmaking::Mode::Party, 4, "ffa", "omc-1:pplus-ffa", false},
    {Online::Matchmaking::Mode::Twos, 4, "2v2", "omc-1:pplus-2v2", true},
};

// Qt defines slots as an empty macro; the party view has a member of that name.
#pragma push_macro("slots")
#undef slots
// Even a solo search usually has a BO party code. A second member
// requires a linked search and must never fall through to two solos.
template <class View>
bool SoloTwos(const std::optional<View>& party, const std::string& code)
{
  if (!party)
    return code.empty();
  if (!party->twos || party->pair_room || party->code != code || code.empty() ||
      party->you < 1 || party->you > 2)
    return false;
  int slot = 0;
  for (const auto& member : party->slots)
    if (member.player.has_value() != (++slot == party->you))
      return false;
  return true;
}
#pragma pop_macro("slots")

inline SharedTarget Target(uint64_t generation, Online::Matchmaking::Mode mode,
                           const std::string& code, bool solo = false)
{
  if (mode == Online::Matchmaking::Mode::Twos && !solo)
    return {};
  for (const auto& route : routes)
  {
    if (generation && mode == route.mode && route.enabled)
      return {generation, mode, route.seats, code, route.Json()};
  }
  return {};
}
}  // namespace OmcKit::PPOM
