// The card uses only the launching app's signed best-of-three queue.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include "BrawlOnlineSearch.h"

namespace OmcKit::PPOM
{
// Only the kit thread reads the SDK. A fresh hello or a sign-out invalidates
// the previous search, even if a different eligible player is now signed in.
inline std::atomic<uint64_t> ranked_offer{0};

inline unsigned char CardMenuState()
{
  return ranked_offer.load() ? 5 : 4;
}

inline SharedTarget CardRankedTarget(uint64_t generation)
{
  if (!generation || !ranked_offer.load())
    return {};
  // The site selects ranked-v1 from this exact pair. No BO matchmaker runs
  // in parallel and Native must acquire the signed seat before the ticket.
  return {generation, Online::Matchmaking::Mode::Ranked, 2, {},
          R"({"mode":"bo3","pool":"omc-0:pplus-bo3","seats":1,"ask_sign_in":false})"};
}
}  // namespace OmcKit::PPOM
