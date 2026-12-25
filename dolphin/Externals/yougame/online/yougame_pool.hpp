// Optional C++17 convenience layer over the same C table. No kit dependency.
// One per search alias. The caller owns the member's private exchange, the
// driver's session, trusted key directory and durable reservation.
#pragma once
#include "yougame_online.h"
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace yougame {
class PoolMember {
public:
  explicit PoolMember(const yg_pool_config& config, const yg_pool_api* api=yg_online_pool())
    : api_(api), member_(std::string(config.game ? config.game : "") + ":" + (config.service ? config.service : "")) {
    if (api_) handle_=api_->open(&config,error_);
    else std::strcpy(error_,"This library has no joint pool. Update the online library.");
  }
  ~PoolMember() { if (handle_) api_->close(handle_); }
  PoolMember(const PoolMember&)=delete;
  PoolMember& operator=(const PoolMember&)=delete;
  explicit operator bool() const { return handle_!=nullptr; }
  const char* Error() const { return error_; }

  bool Register() { return send(YG_POOL_REGISTER); }
  bool Registered(int status,const std::string& body) {
    return handle_ && api_->registered(handle_,status,body.c_str(),error_);
  }
  bool Post(std::string_view path,std::string_view member,const std::string& body,
            const unsigned char* signature=nullptr,const std::string& choices={}) {
    if (!handle_) return false;
    if (member!=member_) {
      std::strcpy(error_,"This post names another member. Use this listing's registered member.");
      return false;
    }
    const int kind=path=="/entries"?YG_POOL_ENTRY:path=="/votes"?YG_POOL_VOTE:
      path=="/claims"?YG_POOL_CLAIM:path=="/cancel"?YG_POOL_CANCEL:
      path=="/exit"?YG_POOL_EXIT:path=="/didnt-start"?YG_POOL_DIDNT_START:0;
    if (!kind) {
      std::strcpy(error_,"Unknown pool action. Check the POST path.");
      return false;
    }
    if (!send(kind,body,choices,signature)) return false;
    if (kind==YG_POOL_EXIT || kind==YG_POOL_DIDNT_START) released_=true;
    return true;
  }
  bool List(int64_t until,const std::string& after={}) { return send(YG_POOL_LIST,after,{},nullptr,until); }
  bool Offer(const std::string& offer) { return send(YG_POOL_OFFER,offer); }
  bool Choose(const std::string& offer,const unsigned char* signature=nullptr) {
    return send(YG_POOL_CHOOSE,offer,{},signature);
  }
  bool Reply(const std::string& offer,std::string_view reason) {
    return send(YG_POOL_REPLY,offer,std::string(reason));
  }
  bool Recover(std::string_view id,int64_t until,const unsigned char* signature=nullptr) {
    return send(YG_POOL_RECOVER,std::string(id),{},signature,until);
  }
  // Drain on Poll. Deliver choices/replies privately and parse host decisions
  // into the caller's inbox. A successful start is reserved for TakeGo.
  template<class OnEvent> void Read(OnEvent&& receive) {
    if (!handle_) return;
    while (api_->read(handle_,&event_)) {
      if (event_.status==200 && std::strcmp(event_.reason,"failed_start")==0) {
        released_=true;
        ready_.reset();
      }
      if (event_.kind==YG_POOL_STARTED) {
        pending_=false;
        if (!event_.error[0]) {
          if (!released_) ready_=event_.body;
          continue;
        }
      }
      receive(event_);
    }
  }
  // Call only after the kit has saved the reservation, accepted the commit
  // and prepared a private link for this exact roster. The kit stops calling
  // Read while committed, so keep pumping here. Returns the verified /started
  // decision once. The owner attaches Ticket to its private go.
  template<class OnEvent>
  std::optional<std::string> TakeGo(const std::string& offer,OnEvent&& receive) {
    Read(std::forward<OnEvent>(receive));
    if (released_ || handed_ || (!starting_.empty() && starting_!=offer)) return {};
    if (ready_) { handed_=true; return std::exchange(ready_,std::nullopt); }
    if (!pending_ && starting_.empty() && send(YG_POOL_STARTED,offer)) { starting_=offer; pending_=true; }
    return {};
  }
  // After a transient failure, the caller controls retry/backoff.
  void RetryStart() { if (!pending_ && !handed_ && !ready_) starting_.clear(); }
private:
  bool send(int kind,const std::string& body={},const std::string& extra={},
            const unsigned char* signature=nullptr,int64_t until=0) {
    const yg_pool_request request{kind,body.c_str(),until,extra.c_str(),signature};
    if (!handle_) return false;
    if (!api_->submit(handle_,&request)) {
      std::strcpy(error_,"The pool request couldn't be queued. Reopen the pool.");
      return false;
    }
    error_[0]=0;
    return true;
  }
  const yg_pool_api* api_;
  yg_pool* handle_=nullptr;
  std::string member_,starting_;
  std::optional<std::string> ready_;
  bool pending_=false,handed_=false,released_=false;
  char error_[256]{};
  yg_pool_event event_{};
};
} // namespace yougame
