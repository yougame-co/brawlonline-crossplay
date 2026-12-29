// Offline checks for signed card Direct. No account, network or game.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineDirect.h"
#include "check.h"

int main()
{
  using namespace OmcKit::PPOM;
  using Mode = Online::Matchmaking::Mode;
  CHECK(!AppDirectTarget(0, "AB#1").generation);
  for (const auto* invalid : {"", "#1", "A#1234", "ABCDE#1", "AB#0", "AB#01", "AB#12345",
                              "ABCD#1234", "ab#1", "AB#", "AB##1", "AB#1\"", "YKFB", "KFQBTX"})
    CHECK(!AppDirectTarget(7, invalid).generation);
  for (const auto* peer : {"A#1", "A#999", "AB#1", "ABC#1234", "ABCD#999"})
  {
    const auto first = OfferedDirectTarget(7, 42, peer);
    if (!YOUGAME_DIRECT)
    {
      CHECK(!first.generation && !IsAppDirect("", peer, 42));
      continue;
    }
    CHECK(first.generation == 7 && first.mode == Mode::Direct && first.seats == 2);
    CHECK(first.code == peer && first.local_code.empty() && !first.cup);
    const auto& json = first.target_json;
    CHECK(IsAppDirect(json, peer, 42));
    CHECK(!IsAppDirect(json, peer, 43) && !OfferedDirectTarget(7, 0, peer).generation);
    CHECK(!IsAppDirect(AppDirectTarget(7, peer).target_json, peer, 42));
    CHECK(json.find(R"("account":"auto")") != json.npos && json.find(R"("guest":false)") != json.npos);
    CHECK(json.find("connect_code") == json.npos && json.find("own_mm") == json.npos);
    CHECK(json.find("code_proof") == json.npos && json.find("player_name") == json.npos);
    CHECK(!IsAppDirect(json, "ZZ#7", 42) && !IsAppDirect(json, "", 42));
    for (const auto* extra : {R"("guest":true)", R"("connect_code":"ZZ#7")", R"("room":"YKFB")",
                              R"("opponent_game":"unknown")", R"("direct":"ZZ#7")"})
      CHECK(!IsAppDirect(json.substr(0, json.size() - 1) + "," + extra + "}", peer, 42));
    CHECK(!OfferedDirectTarget(8, 42, peer, 3).generation);
    for (unsigned source : {1u, 2u})
    {
      const auto choice = OfferedDirectTarget(8, 42, peer, source);
      CHECK(IsAppDirect(choice.target_json, peer, 42));
      CHECK(choice.target_json.find(source == 1 ? "yougame" : "brawl-online") != json.npos);
      CHECK(choice.target_json.find("connect_code") == json.npos);
    }
    const auto retry = OfferedDirectTarget(8, 42, peer);
    CHECK(retry.generation == 8 && retry.target_json == json);
  }
}
