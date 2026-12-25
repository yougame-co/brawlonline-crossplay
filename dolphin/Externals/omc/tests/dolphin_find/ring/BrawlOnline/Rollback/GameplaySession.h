// PPOM fields the kit consumes from BO 0.2.57.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace Gprb::PeerData
{
constexpr uint32_t COSTUME_ALT_Z = 0x40, COSTUME_ALT_R = 0x80;
}
namespace Gprb::Session
{
struct LockIn
{
  bool ready = false;
  uint8_t css = 0xff, char_kind = 0xff, costume = 0, local_pad = 0xff;
  uint16_t stage_pick = 0xffff;
  uint32_t game = 0;
  std::array<uint8_t, 60> port_values{};
};
inline LockIn local;
inline LockIn GetLocalLock() { return local; }
inline std::optional<LockIn> GetPlayerLock(int) { return std::nullopt; }
enum class TwosEndKind { None, Search, Idle };
struct TwosEnd
{
  TwosEndKind kind;
  std::string text;
  uint8_t avoid_ports;
};
inline std::optional<TwosEnd> TakeTwosEnd() { return std::nullopt; }
inline constexpr uint16_t NO_STAGE = 0xffff, STAGE_PENDING = 0xfffe;
struct Lobby
{
  bool active{}, connected{}, setup_ready{}, remote_ready{}, in_match{}, disconnected{};
  bool desynced{}, desync_cancelled{};
  int local_port{}, num_players{};
  uint32_t game{};
  uint16_t stage{};
  uint8_t last_winner = 0xff, stage_pickers{};
  std::array<uint8_t, 4> session_wins{};
  bool twos{}, teams{}, team_colors{};
  uint8_t ready_ports{}, ready_seconds{};
  std::array<uint8_t, 4> twos_teams{};
  struct Player
  {
    bool present{};
    uint8_t char_kind = 0xff, costume{}, team{};
    std::array<uint8_t, 60> port_values{};
  };
  std::array<Player, 4> players{};
};
inline Lobby GetLobby() { return {.game = 42}; }
}
