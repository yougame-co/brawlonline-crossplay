// Two peers, no game, socket or account.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlinePair.h"
#include "check.h"
using namespace std::chrono_literals;
using namespace OmcKit::PPOM;

static std::string issued;
static int polls, available;
int OmcKitFind::PollPairId(char out[33])
{
  ++polls;
  out[0] = 0;
  if (available != 1)
    return available;
  CHECK(issued.size() == 32);
  issued.copy(out, 32);
  out[32] = 0;
  available = 0;  // consumed once
  return 1;
}

int main()
{
  std::chrono::steady_clock::time_point now{};
  const std::string a(64, 'a'), b(64, 'b'), tag = "0" + std::string(64, 'c');
  PairRace host, guest;
  unsigned searches = 0;
  const auto start = [&] {
    const auto previous = issued;
    issued = "6b2a3c40" + std::string(24, "abcdef0123456789"[++searches % 16]);
    CHECK(previous != issued);
    polls = available = 0;
    host.Start("training", true, a, now);
    guest.Start("training", false, b, now);
    CHECK(!polls && host.Wire().empty() && guest.Wire().empty());
    CHECK(!guest.Tick({}, {}, false, now) && !polls);
    CHECK(!host.Tick("previous|K" + b, {}, false, now));
    CHECK(polls == 1 && host.Wire().empty());
    CHECK(!host.TargetFor(1, "KFQB").generation);
    available = 1;
    CHECK(!host.Tick(guest.Wire(), {}, false, now));
    CHECK(polls == 2 && !available && !host.TargetFor(1, "KFQB").generation);
    CHECK(host.Wire() == "training|K" + a + issued);
    CHECK(!guest.Tick(host.Wire(), {}, false, now));
    CHECK(guest.Wire() == "training|Q" + b + issued);
    CHECK(!host.Tick(guest.Wire(), {}, false, now) && polls == 2);
    CHECK(host.TargetFor(1, "KFQB").target_json == PairTarget(1, "KFQB", issued, b).target_json);
    CHECK(guest.TargetFor(2, "KFQB").target_json == PairTarget(2, "KFQB", issued, a).target_json);
  };
  start();
  // The guest has an assignment first. Host still chooses BO.
  CHECK(!guest.Tick(host.Wire(), tag, false, now));
  CHECK(guest.Hold(now) && !guest.Granted(now));
  CHECK(host.Tick(guest.Wire(), tag, true, now));
  CHECK(guest.Tick(host.Wire(), tag, false, now));
  CHECK(host.Disabled() && guest.Disabled());
  start();
  // BO arrives on the guest after both HELLOs. Wait for the host.
  CHECK(!guest.Tick(host.Wire(), tag, false, now));
  CHECK(!host.Tick(guest.Wire(), tag, false, now));
  CHECK(host.Hold(now) && !host.Granted(now));
  CHECK(!guest.Tick(host.Wire(), tag, true, now));
  CHECK(!guest.Granted(now));
  CHECK(!host.Tick(guest.Wire(), tag, true, now));
  CHECK(!guest.Tick(host.Wire(), tag, true, now));
  CHECK(guest.Granted(now) && !host.Granted(now));
  CHECK(host.Granted(now + 500ms));
  start();
  CHECK(!guest.Tick(host.Wire(), "1" + tag.substr(1), false, now));
  CHECK(host.Tick(guest.Wire(), tag, false, now));
  CHECK(!host.TargetFor(1, "KFQB").generation);
  start();
  CHECK(!guest.Tick(host.Wire(), tag, false, now));
  CHECK(!host.Tick(guest.Wire(), tag, false, now));
  CHECK(host.Tick({}, tag, false, now + 4s));
  CHECK(guest.Tick({}, tag, false, now + 4s));
  CHECK(!host.Hold(now + 4s) && !guest.Hold(now + 4s));
  start();
  guest.Decline("library refused");
  CHECK(host.Tick(guest.Wire(), {}, false, now));
  CHECK(host.Disabled());
  host.Start("training", true, a, now);
  CHECK(host.Tick({}, {}, false, now + 9s));
  CHECK(host.Disabled());
  // Native can reply just before its eight-second limit. Give the
  // training link time for both messages even after a slow request.
  host.Start("training", true, a, now);
  guest.Start("training", false, b, now);
  polls = available = 0;
  CHECK(!host.Tick({}, {}, false, now) && !guest.Tick({}, {}, false, now));
  CHECK(polls == 1);
  available = 1;
  CHECK(!host.Tick({}, {}, false, now + 7999ms));
  CHECK(!guest.Tick(host.Wire(), {}, false, now + 8200ms));
  CHECK(!host.Tick(guest.Wire(), {}, false, now + 8400ms) && polls == 2);
  CHECK(host.TargetFor(1, "KFQB").generation && guest.TargetFor(2, "KFQB").generation);
  host.Start("training", true, a, now);
  guest.Start("training", false, b, now);
  CHECK(!host.Tick({}, {}, false, now));
  const int pending = polls;
  available = -1;
  CHECK(host.Tick({}, {}, false, now + 8s) && polls == pending + 1);
  CHECK(host.Disabled() && guest.Tick(host.Wire(), {}, false, now + 8100ms));
  CHECK(!host.Tick({}, {}, false, now + 9s) && guest.Disabled() && polls == pending + 1);
  guest.Start("training", false, {}, now);
  CHECK(guest.Disabled());
  start();
  CHECK(!host.Tick({}, {}, false, now + 179s));
  CHECK(host.Tick({}, {}, false, now + 180s) && !host.TargetFor(1, "KFQB").generation);
  CHECK(guest.Tick(host.Wire(), {}, false, now + 180s) && guest.Disabled());
  start();  // same training match and keys, different id
  for (const auto& invalid : {std::string{}, issued.substr(1), issued + "0", std::string(32, 'A')})
  {
    guest.Start("training", false, b, now);
    CHECK(guest.Tick("training|K" + a + invalid, {}, false, now));
    CHECK(guest.Disabled() && !guest.TargetFor(2, "KFQB").generation);
  }
  guest.Start("training", false, b, now);
  CHECK(guest.Tick("training|K" + b + issued, {}, false, now));
  host.Start("training", true, a, now);
  available = 1;
  CHECK(host.Tick("training|Q" + b + std::string(32, '0'), {}, false, now));
  CHECK(host.Disabled() && !host.TargetFor(1, "KFQB").generation);
  host.Start("training", true, a, now);
  available = -1;
  CHECK(host.Tick({}, {}, false, now) && host.Disabled());
  const int stopped = polls;
  CHECK(!host.Tick({}, {}, false, now) && polls == stopped);
  host.Start("training", true, a, now);
  issued = std::string(32, 'Z');
  available = 1;
  CHECK(host.Tick({}, {}, false, now) && host.Disabled());
}
