#pragma once
#include <map>
#include "rooms.hpp"

namespace ygonline {
class PlayerKeys {
public:
  using Fetch = std::function<void(std::string, std::function<void(HttpReply)>)>;
  PlayerKeys(Loop& loop, Platform& platform, std::string site, std::function<int64_t()> now = {});
  ~PlayerKeys();
  static bool valid(const json::Value& m);
  void seat(const std::string& slug, const json::Value& m, const std::string& account, Fetch fetch, Answered done,
            int64_t wait = 3000, const std::string& testScope = {});
  // A separate player confirmation, never part of an automatic seat request.
  Answer repair(const std::string& slug, const std::string& account, const json::Value& request);
  using CupSign = std::function<std::string(bool reader, const std::string& canonical)>;
  void cup(const std::string& slug, const std::string& profile, const std::string& account,
           const std::string& testScope, std::function<void(std::string, CupSign)> done);
  void testReplay(const std::string& scope, const std::string& receipt, const std::string& digest,
                  const std::string& name, std::function<void(std::string)> done);
  // The site's clock, Unix seconds, as a refusal named it: delegations from now on run by it.
  void siteClock(int64_t siteSeconds) { skew_ = siteSeconds - now_(); }
private:
  struct Key;
  std::string damagedName_, damagedDigest_;
  std::string slot(const std::string& slug, const std::string& profile, const std::string& account,
                   const std::string& testScope, int seat) const;
  void load(const std::string& name, std::function<void(std::shared_ptr<Key>)> done, bool create = true);
  void voucher(std::shared_ptr<Key> key, const std::string& profile, const std::string& account, Fetch fetch, bool again, std::function<void()> done);
  int64_t now() const { return now_() + skew_; }
  Loop& loop_;
  Platform& platform_;
  std::string site_;
  std::function<int64_t()> now_;
  int64_t skew_ = 0;  // seconds this computer's clock is behind the site's, once the site said so
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  std::map<std::string, std::shared_ptr<Key>> keys_;
};
}  // namespace ygonline
