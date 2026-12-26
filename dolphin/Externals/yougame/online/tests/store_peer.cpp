// Offline peer. Only a random test namespace and the public fixture are accepted.
#include "win.hpp"
#include "json_write.hpp"
#include <fstream>
#include <cstdlib>

#if defined(__APPLE__) && !defined(YGONLINE_FILE_SECRETS)
#error The test peer must never access Keychain.
#endif

int main(int argc, char** argv) {
  if (argc != 3) return 1;
  const std::string suffix = argv[1], operation = argv[2];
  if (suffix.size() != 43 || suffix.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos) return 2;
#ifndef _WIN32
  const char* state = std::getenv("XDG_STATE_HOME");
  if (!state || state[0] != '/' || std::string(state).find("/store-peer-" + suffix) == std::string::npos) return 8;
#endif
  std::ifstream in("tests/session-store.json");
  std::string bytes;
  std::getline(in, bytes);
  const auto vector = yglink::json::parse(bytes);
  if (!vector || !vector->get("session")) return 3;
  const auto key = "https://store-test.invalid/" + suffix;
  ygonline::Loop loop;
  auto platform = makePlatform(loop, [](const std::string&) {});
  if (!platform) return 4;
  const auto lock = platform->lock(key);
  if (operation == "busy") return lock ? 5 : 0;
  // Nothing saved is one answer, a store that can't be read another.
  if (operation == "empty" || operation == "closed") {
    if (!lock || !platform->loadSecret(key).empty()) return 10;
    return platform->secretUnread() == (operation == "closed") ? 0 : 11;
  }
  if (!lock || operation != "rotate") return 6;
  const auto& v = *vector->get("session");
  if (platform->loadSecret(key) != ygonline::dump(v)) return 7;
  return platform->saveSecret(key, ygonline::Object().str("refresh", "next").str("client", v.str("client").value())
    .str("id", v.str("id").value()).str("name", v.str("name").value()).text()) ? 0 : 9;
}
