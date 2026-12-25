// App-only public singles. No account is created, loaded or supplied to the game's server.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdlib>
#include <string_view>

#include "BrawlOnline/Online/OnlineClient.h"

namespace OmcKit::PPOM
{
inline bool AppOnly(bool signed_in)
{
  const char* app = std::getenv("YOUGAME_STDIO");
  return !signed_in && app && std::string_view(app) == "1";
}

// The ONLINE page's state: 0 logged out, 1 ok, 2 update required, 3 app singles only.
// Tournament matches don't use the BO server, so a game started from the app keeps their code
// keypad open when that server asks for a newer version. A normal search still gets its refusal.
inline unsigned char MenuState(unsigned char state)
{
  return AppOnly(state == 1) ? 3 : state;
}

// One place to tell a search without a code from one with a code.
inline bool AppQueue(Online::Matchmaking::Mode mode, std::string_view code)
{
  using Mode = Online::Matchmaking::Mode;
  return code.empty() && (mode == Mode::Unranked || mode == Mode::Ranked);
}

// Under the client lock. Give the first app hello time to arrive. After a live
// app disappears, never hand its pending search to another account or server.
struct AppWait
{
  using Clock = std::chrono::steady_clock;
  bool active = false;
  bool connected = false;
  bool lost = false;
  Clock::time_point deadline{};

  void Start(Clock::time_point now)
  {
    *this = {true, false, false, now + std::chrono::seconds(5)};
  }

  bool Observe(bool app_ready, bool signed_in, Clock::time_point now)
  {
    lost |= signed_in || (!app_ready && (connected || now >= deadline));
    connected |= app_ready;
    return active && !lost;
  }
};
}  // namespace OmcKit::PPOM
