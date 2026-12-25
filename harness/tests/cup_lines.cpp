// Standalone, offline: the line after a played tournament set (core CupLines.h).
// c++ -std=c++17 -Wall -Wextra -I core/include harness/tests/cup_lines.cpp -o cup_lines
#include "BrawlOnline/Online/CupLines.h"

#include <cstdio>

int main()
{
  using Online::CupResultLine;
  int bad = 0;
  const auto check = [&bad](const std::string& got, const std::string& want) {
    if (got != want)
      std::printf("got '%s', want '%s'\n", got.c_str(), want.c_str()), ++bad;
  };
  check(CupResultLine({2, 1}, 0, "Match confirmed."), "You won the set 2 - 1");
  check(CupResultLine({2, 1}, 1, "Match confirmed."), "You lost the set 1 - 2");
  check(CupResultLine({0, 3}, 1, "Match confirmed."), "You won the set 3 - 0");
  check(CupResultLine({1, 2}, 0, "Waiting for the match result."),
        "You lost the set 1 - 2. Waiting for the match result.");
  check(CupResultLine({1, 2}, 0, ""), "You lost the set 1 - 2");
  // Not known, or not a finished set: only what the site said.
  check(CupResultLine({2, 1}, -1, "Match confirmed."), "Match confirmed.");
  check(CupResultLine({1, 1}, 0, "This match is over."), "This match is over.");
  if (!bad)
    std::printf("cup lines: ok\n");
  return bad != 0;
}
