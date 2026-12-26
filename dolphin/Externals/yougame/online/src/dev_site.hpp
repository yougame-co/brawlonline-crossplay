// Test cards only: the CMake option YOUGAME_DEV_SITE, off by default. A build without it has none of this.
// Such a copy uses only the site and the rooms server on this computer, over plain http and ws. Both addresses are fixed.
// Guests only: no sign-in is read, made or sent.
#pragma once
#ifdef YOUGAME_DEV_SITE
#include <string>
#include <utility>

#include "agent_test.hpp"

namespace ygonline {
extern const char devSite[], devRooms[];  // host.cpp; no slash at the end

inline bool devAddress(const std::string& url, bool websocket) {
  return url.rfind(std::string(websocket ? devRooms : devSite) + "/", 0) == 0;
}

// Around the computer's platform: nothing else is reached, nothing goes out with a sign-in, and no saved sign-in is
// read. A guest's own player key is kept as on any other site, under this site's address.
class DevOnly : public AgentPlatform {
public:
  using AgentPlatform::AgentPlatform;
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    if (devAddress(r.url, false) && r.url.find("/oauth/") == std::string::npos && r.bearer.empty())
      return p_->http(std::move(r), std::move(done));
    done({});
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t max, WsHandlers on) override {
    if (devAddress(url, true)) return p_->connect(url, max, std::move(on));
    if (on.close) on.close(1006, "", true);
    return nullptr;
  }
  std::unique_ptr<Ws> connectWith(const std::string& url, size_t max, WsHandlers on, const Headers& headers) override {
    if (devAddress(url, true)) return p_->connectWith(url, max, std::move(on), headers);
    if (on.close) on.close(1006, "", true);
    return nullptr;
  }
  bool openBrowser(const std::string&) override { return false; }
  std::string loadSecret(const std::string& name) override { return guestKey(name) ? p_->loadSecret(name) : ""; }
  bool saveSecret(const std::string& name, const std::string& value) override {
    return guestKey(name) && p_->saveSecret(name, value);
  }
  bool gameInFront() const override { return p_->gameInFront(); }
  void bringToFront() override { p_->bringToFront(); }

private:
  static bool guestKey(const std::string& name) { return name.rfind(std::string(devSite) + "/player/", 0) == 0; }
};
}  // namespace ygonline
#endif
