// One game-owned match on the kit's single driver. No matchmaking policy here.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <chrono>
#include <optional>

#include "OmcKitMenu.h"

namespace OmcKit::GameSession
{
// Any thread. Claim inside the game's handoff gate after HELLO, or from
// Search's pool-first leave callback while still searching. The terminal
// snapshot stays readable until Release. An automatic queue retry keeps the
// claim in Searching until another peer connects or the game calls Release.
// These calls never take the driver lock.
bool Claim(OmcKitMenu::Games games = OmcKitMenu::Games::Single);
bool Owned();    // includes a finished session awaiting screen cleanup
bool Active();   // only the claimed live link may read the local lock
std::optional<OmcKitMenu::Status> Read();
void Release();

// UI thread, before considering another handoff. Finish a deferred leave.
// True while the game still owns the session, including its end screen.
bool Service();

// UI thread, while following a Find. Deliver one observed result exactly once.
// True means wait for Find's next Poll to publish the link end before moving on.
using ShowNotice = void (*)(OmcKitFind::Result kind, const std::string& text);
bool Dispatch(DriverState driver, ShowNotice show);

// From the first final pick to the other. Longer in a private game of two (Open: a room code or
// Direct), where the other game may not count down for its slow player. It stays below the 120
// seconds after which Orca stops waiting for our pick, with room for the menu's own pick at the end.
constexpr std::chrono::seconds SecondPick(OmcKitMenu::Games games)
{
  return std::chrono::seconds(games == OmcKitMenu::Games::Open ? 100 : 60);
}

inline bool Dropped(const OmcKitMenu::Status& match)
{
  return match.outcome.result == OmcKitFind::OMC_MATCH_ENDED && match.outcome.reason != "ended";
}
}  // namespace OmcKit::GameSession
