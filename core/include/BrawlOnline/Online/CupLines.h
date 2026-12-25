// The character select's line once a tournament set is played.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <string>

namespace Online
{
// "You lost the set 1 - 2", this player's games first, then what is still to say about the result:
// `decision`, unless it only confirms it. `me` is the player's slot, -1 when it isn't known.
inline std::string CupResultLine(const std::array<unsigned, 2>& wins, int me, const std::string& decision)
{
  if (me != 0 && me != 1)
    return decision;
  const unsigned mine = wins[me], theirs = wins[1 - me];
  if (mine == theirs)
    return decision;
  std::string line = std::string(mine > theirs ? "You won the set " : "You lost the set ") +
                     std::to_string(mine) + " - " + std::to_string(theirs);
  if (!decision.empty() && decision != "Match confirmed.")
    line += ". " + decision;
  return line;
}
}  // namespace Online
