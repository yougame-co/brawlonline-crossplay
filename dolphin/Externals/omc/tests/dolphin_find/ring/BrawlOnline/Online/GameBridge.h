// PPOM session offsets used by the game-owned profile.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>

namespace Online::GameBridge
{
constexpr uint32_t SESSION_QUIT_BY = 0x21d, SESSION_QUIT_RUNBACK = 0x21e;
inline uint32_t session_address;
inline uint32_t SessionAddress() { return session_address; }
inline uint32_t SessionSize() { return session_address ? SESSION_QUIT_RUNBACK + 1 : 0; }
}
