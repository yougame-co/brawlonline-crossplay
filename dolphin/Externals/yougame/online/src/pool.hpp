#pragma once
#include "../yougame_online.h"
#include "omc_sign.hpp"
#include "rooms.hpp"
#include <deque>
#include <mutex>
#include <optional>

namespace ygonline {
struct PoolFind;
// The same three requests go to Host or the app. Only Host gets a guest
// OmcSession, never serialized into a relay message.
using PoolSend = std::function<void(json::Value, std::shared_ptr<const OmcSession>, Answered)>;
class Pool : public std::enable_shared_from_this<Pool> {
public:
  static std::shared_ptr<Pool> open(const yg_pool_config&, PoolSend, char* error, const PoolFind* = nullptr);
  int submit(const yg_pool_request&);
  int read(yg_pool_event&);
  int registered(int status, const char* response, char* error) const;
private:
  struct Job {
    int kind = 0, status = 0;
    int64_t until = 0;
    bool retried = false, renewed = false, recovery = false;
    std::string path, body, expected, signature, reason, next, error;
    std::string identitySuffix, voucher;
    Object headers;
  };
  using Work = std::shared_ptr<Job>;
  void finish(Work, std::string failure = {});
  void admit(Work);
  void admitted(Work, const std::string& ticket);
  void request(Work, const std::string& ticket = {});
  void dispatch(Work);
  void receive(Work, Answer);
  bool verified(const json::Value&) const;
  std::string implied(const std::string& ticket) const;
  std::string game_, member_, declaration_, profile_, fingerprint_, seat_, mode_, channel_, pool_;
  std::shared_ptr<const OmcSession> session_;
  PoolSend send_;
  bool guest_ = false;
  bool seatMode_ = false;
  std::string ticket_, build_;
  std::optional<std::string> engineRelease_;
  int64_t issued_ = 0;
  void* ctx_ = nullptr;
  decltype(yg_pool_config::sign) sign_ = nullptr;
  decltype(yg_pool_config::key) key_ = nullptr;
  decltype(yg_pool_config::owner_post) ownerPost_ = nullptr;
  std::mutex lock_;
  std::deque<Work> answers_;
};
} // namespace ygonline
