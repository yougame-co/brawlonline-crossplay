#pragma once
#include <string>
#include "omc/session.h"

namespace ygonline {
// Match libomc's omc_release_read exactly. Unknown releases are omitted on the wire.
inline bool validEngineRelease(const std::string& release) {
  if (release.empty() || release.size() > OMC_ENGINE_RELEASE_MAX) return false;
  for (unsigned char c : release)
    if (c < '!' || c > '~') return false;
  return true;
}
inline constexpr const char* BAD_ENGINE_RELEASE =
    "Invalid omc_engine_release. Use 1-64 printable ASCII characters without spaces, or omit it if unknown.";
} // namespace ygonline
