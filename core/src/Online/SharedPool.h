// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Dolphin opts in where it links the kit. The standalone core is also
// distributed without the kit's headers, libraries or CMake files.
#ifdef BO_SHARED_POOL
#include "OmcKit.h"
#include "OmcKitCup.h"
#include "profiles/BrawlOnlineApp.h"
#include "profiles/BrawlOnlinePair.h"
#include "profiles/BrawlOnlineRanked.h"
#include "profiles/BrawlOnlineRooms.h"

namespace OmcKit::PPOM
{
inline constexpr bool BuiltIn = true;
}
#else
#include <chrono>
#include <string_view>

#include "BrawlOnline/Online/GameSetup.h"
#include "BrawlOnline/Online/Matchmaking.h"
#include "BrawlOnline/Online/Rooms.h"
#include "BrawlOnline/Rollback/GameplaySession.h"

namespace Online::Rooms
{
inline bool SharedRoomPlaying() { return false; }
inline void BackSharedRoom() {}
}

namespace OmcKit
{
inline bool InMatch() { return false; }
namespace Cup
{
inline bool Running() { return false; }
}
}

namespace OmcKit::GameSession
{
inline bool Owned() { return false; }
inline void Release() {}
}

namespace OmcKit::PPOM
{
inline constexpr bool BuiltIn = false;

// Keep the game's own lobby, selections, link measurements and set logic.
inline auto Lobby() { return Gprb::Session::GetLobby(); }
inline auto PlayerLock(int port, bool = false) { return Gprb::Session::GetPlayerLock(port); }
inline auto PlayerExtra(int port) { return Gprb::Session::GetPlayerExtra(port); }
inline auto TwosLock(const Gprb::Session::Lobby&, int port) { return PlayerLock(port); }
using Gprb::Session::TakeTwosEnd;
inline auto RoundTrip() { return Gprb::Session::GetLinkRoundTrip(); }
inline bool Ranked() { return false; }
inline bool RankedOver() { return false; }
inline void BeginSteps(const std::array<std::string, 4>&) {}
inline void Publish(const Online::GameSetup::View&, const std::vector<u8>&, int, u8) {}
inline std::string SharedRoomCode(std::u16string_view) { return {}; }
inline bool RoomBackPressed(const auto&, u32) { return false; }

struct SharedTarget
{
  u64 generation = 0;
};
inline SharedTarget Target(u64, Online::Matchmaking::Mode, const std::string&, bool) { return {}; }
inline SharedTarget DirectTarget(u64, const std::string&, const std::string&) { return {}; }
inline bool SoloTwos(const std::optional<Online::Rooms::View>&, const std::string&) { return false; }
struct PairRace
{
  bool Started() const { return false; }
  bool Hold(std::chrono::steady_clock::time_point) const { return false; }
};

struct SharedRooms
{
  void Close() {}
  void NativeLeft() {}
  void NativeState(const Online::Rooms::View&, bool) {}
  void Withdraw() {}
  bool Playing() const { return false; }
  bool Hosting() const { return false; }
  SharedTarget Wait() const { return {}; }
  bool Group() const { return false; }
  bool HostStart() const { return false; }
  bool Locked(unsigned) const { return false; }
  bool NativeReady(unsigned) const { return true; }
  bool Command(const Online::Rooms::Request&) { return false; }
  bool Join(const std::string&) { return false; }
  bool Snapshot(Online::Rooms::Snapshot&) const { return true; }
};
}  // namespace OmcKit::PPOM
#endif

namespace OmcKit::PPOM
{
// With the kit, Direct text without a '#' is a tournament code. An incomplete or
// invalid one must not enter the BO search or history. Without it nothing changes.
inline bool CupEntry(Online::Matchmaking::Mode mode, const std::string& code)
{
  return BuiltIn && mode == Online::Matchmaking::Mode::Direct && !code.empty() &&
         code.find('#') == std::string::npos && code.find("\xef\xbc\x83") == std::string::npos;
}
}  // namespace OmcKit::PPOM
