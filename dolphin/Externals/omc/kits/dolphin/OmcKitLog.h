// The app retains [omc-kit] diagnostics. Keep dynamic values on one line
// and omit paths, addresses and endpoints, including in opt-in debug logs.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace OmcKit::detail
{
inline const char* LogText(const char* text)
{
  const std::string_view line(text);
  if (line.find_first_of("/\\@\r\n") != line.npos)
    return "[redacted]";
  // A colon within a word can be a port or part of an IPv6 literal.
  // Keep ordinary labels ("status: ...") and sentence punctuation.
  int dots = 0;
  for (size_t i = 0; i < line.size(); ++i)
  {
    const char c = line[i];
    if (c == ':' && i + 1 < line.size() && line[i + 1] != ' ')
      return "[redacted]";
    if (c == '.' && i && line[i - 1] >= '0' && line[i - 1] <= '9' &&
        i + 1 < line.size() && line[i + 1] >= '0' && line[i + 1] <= '9')
    {
      if (++dots == 3)
        return "[redacted]";
    }
    else if (c < '0' || c > '9')
      dots = 0;
  }
  return text;
}

// One game's live viewing in the log: the first yes, the first inputs taken, the first refusal, and a site
// that three posts in a row couldn't reach. Only the status, never the match, an address or a key. Empty:
// nothing new to say.
struct LiveLog
{
  bool open = false, inputs = false, refused = false, unreachable = false;
  int lost = 0;
  std::string Line(bool frames, bool closing, int status)
  {
    lost = status ? 0 : lost + 1;
    if (lost == 3 && !std::exchange(unreachable, true))
      return "live viewing: no connection to the site";
    if (status == 200 && frames && !std::exchange(inputs, true))
      return "live viewing: the site took the first inputs";
    if (status == 200 && !frames && !closing && !std::exchange(open, true))
      return "live viewing: the site accepted this game";
    if (status >= 400 && !std::exchange(refused, true))
      return std::string("live viewing: the site refused ") + (frames ? "the inputs" : "this game") + ", HTTP " +
             std::to_string(status);
    return {};
  }
};
}  // namespace OmcKit::detail
