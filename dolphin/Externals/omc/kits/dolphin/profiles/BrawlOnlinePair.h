// Two BO computers, one casual team. Only public session keys leave Native.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnlineSearch.h"
#include "OmcKitFind.h"
#include <chrono>
#include <cstdint>
#include <string_view>
#include <utility>

namespace OmcKit::PPOM
{
inline bool PairHex(std::string_view value, size_t size)
{
  return value.size() == size && value.find_first_not_of("0123456789abcdef") == value.npos;
}

inline SharedTarget PairTarget(uint64_t generation, const std::string& party,
                               const std::string& id, const std::string& partner)
{
  if (!generation || party.empty() || !PairHex(id, 32) || !PairHex(partner, 64))
    return {};
  auto target = Target(generation, Online::Matchmaking::Mode::Twos, party, true);
  if (!target.generation)
    return {};
  target.target_json.pop_back();
  target.target_json += R"(,"pair":{"id":")" + id + R"(","partner":")" + partner + R"("}})";
  return target;
}
// Repeated BO training state, scoped to this party ticket. Both peers check
// the same OMC1 commit and their assigned team before retiring either ticket.
// The host decides. Once the guest advertises ready, a BO assignment on the
// guest cannot tear down training until the host decides or the wait expires.
class PairRace
{
  using Clock = std::chrono::steady_clock;
  using Time = Clock::time_point;
  static constexpr auto IdWait = std::chrono::seconds(8);
  static constexpr auto PartnerWait = std::chrono::seconds(8);
  enum Step : char { Keys = 'K', Queue = 'Q', Ready = 'R', Commit = 'C', Ack = 'A', Final = 'F', Off = 'X' };

public:
  void Start(std::string match, bool host, std::string key, Time now)
  {
    *this = {};
    prefix_ = std::move(match) + "|";
    host_ = host;
    key_ = std::move(key);
    step_ = prefix_.size() > 1 && PairHex(key_, 64) ? Keys : Off;
    // The server checks its own Unix time. Only elapsed time is reliable
    // locally. Never carry the old reservation into another search.
    expires_ = now + std::chrono::seconds(180);
    // Native can take the entire eight seconds. The guest also needs
    // time to receive K, and the host must still be able to receive Q.
    until_ = now + IdWait + (host_ ? Clock::duration::zero() : PartnerWait);
  }

  bool Started() const { return !prefix_.empty(); }
  bool Disabled() const { return step_ == Off; }
  bool Hold(Time now) const
  {
    return (step_ == Commit || step_ == Ack || step_ == Final || (!host_ && step_ == Ready)) && now < until_;
  }
  bool Granted(Time now) const
  {
    return step_ == Final && now < until_ && (!host_ || now >= sent_final_);
  }
  std::string Wire() const
  {
    if (step_ == Keys && id_.empty())
      return {};  // no request to a legacy peer that would derive a different id
    return prefix_ + char(step_) + (Disabled() ? std::string{} : key_ + id_ + tag_);
  }

  SharedTarget TargetFor(uint64_t generation, const std::string& code) const
  {
    if (Disabled() || step_ == Keys)
      return {};
    return PairTarget(generation, code, id_, partner_);
  }

  const char* Decline(const char* reason)
  {
    step_ = Off;
    return reason;
  }

  // tag is empty until HELLO completes, then a team digit and offer digest.
  // Ignore late states rather than regressing a decision on UDP reordering.
  const char* Tick(std::string_view wire, const std::string& tag, bool bo_found, Time now)
  {
    if (Disabled())
      return nullptr;
    if (bo_found && !Hold(now))
      return Decline("native assignment");
    if (wire.starts_with(prefix_) && wire.substr(prefix_.size()) == "X")
      return Decline("partner declined");
    if (step_ == Keys && host_ && id_.empty())
    {
      // Poll through the deadline so Native can retire a timed-out request.
      char id[33]{};
      const int result = OmcKitFind::PollPairId(id);
      if (!result && now < until_)
        return nullptr;
      if (result != 1 || id[32] || !PairHex(std::string_view(id, 32), 32))
        return Decline("shared pair unavailable");
      id_.assign(id, 32);
      until_ = now + PartnerWait;
    }
    if (step_ != Queue && now >= until_)
      return Decline(step_ == Keys ? "partner unavailable" : "decision timed out");
    if (step_ == Queue && tag.empty() && now >= expires_)
      return Decline("pair expired");
    if (step_ == Queue && !tag.empty())
    {
      tag_ = tag;
      step_ = Ready;
      until_ = now + std::chrono::seconds(3);
    }
    if (!wire.starts_with(prefix_))
      return nullptr;
    wire.remove_prefix(prefix_.size());
    if (wire.size() < 65 || !PairHex(wire.substr(1, 64), 64))
      return nullptr;
    const auto key = wire.substr(1, 64);
    const char peer = wire.front();
    // Host advertises K + public key + id. Guest echoes Q + its key + that
    // id before the host submits. A legacy key alone cannot start a pair.
    if (step_ == Keys)
    {
      if (peer != (host_ ? Queue : Keys))
        return nullptr;
      const auto id = wire.substr(65);
      if (key == key_)
        return Decline("invalid partner key");
      if (!PairHex(id, 32) || (host_ && id != id_))
        return Decline("invalid pair id");
      if (!host_)
        id_ = id;
      partner_ = key;
      step_ = Queue;
    }
    if (key != partner_ || tag_.empty() || (peer != Ready && peer != Commit && peer != Ack && peer != Final))
      return nullptr;
    if (wire.substr(65, 32) != id_ || wire.substr(97) != tag_)
      return Decline("different match or team");
    if (host_ && step_ == Ready && peer == Ready)
    {
      step_ = Commit;
      until_ = now + std::chrono::seconds(2);
    }
    else if (!host_ && step_ == Ready && peer == Commit)
    {
      step_ = Ack;
      until_ = now + std::chrono::seconds(3);
    }
    else if ((host_ && step_ == Commit && peer == Ack) || (!host_ && step_ == Ack && peer == Final))
    {
      step_ = Final;
      // Allow several repeats of the host's final state before leaving.
      sent_final_ = now + std::chrono::milliseconds(400);
      until_ = now + std::chrono::seconds(2);
    }
    return nullptr;
  }

private:
  Step step_ = Off;
  bool host_ = false;
  Time until_{}, sent_final_{}, expires_{};
  std::string prefix_, key_, partner_, id_, tag_;
};
}  // namespace OmcKit::PPOM
