// The browser link of "Report a problem", as the real yougame.h builds it.
// A plain "room" there is YouGame's invite: opening the report would join that match.
// SPDX-License-Identifier: MIT OR Apache-2.0
#define YOUGAME_IMPLEMENTATION
#include <yougame.h>
#include "ring/check.h"
#include <cstring>
#include <string>

int main()
{
  // The names the kit gives (OmcKitFind.cpp). The header drops a name it doesn't take.
  for (const char* client : {"brawl-online", "orca", "orca-direct"})
  {
    yg_feedback_match match{};
    match.client = match.opponent_client = client;
    match.client_version = match.opponent_version = "0.2.68-beta.16";
    match.room = "madeup22";
    match.match_at = "2026-12-24T06:30:00Z";
    yg__match kept;
    CHECK(yg__match_take(&kept, &match) == 6);
    char url[YG__FEEDBACK_URL_MAX + 1];
    CHECK(yg__feedback_url(nullptr, "brawl-online", YG_FEEDBACK_BUG, &kept, url, sizeof url) > 0);
    const std::string link = url;
    CHECK(link.find("&matchRoom=madeup22") != link.npos);
    CHECK(link.find("?room=") == link.npos && link.find("&room=") == link.npos);
    CHECK(link.find("&client=" + std::string(client) + "&") != link.npos);

    // What the kit sends: it never names a room.
    match.room = nullptr;
    CHECK(yg__match_take(&kept, &match) == 5);
    CHECK(yg__feedback_url(nullptr, "brawl-online", YG_FEEDBACK_BUG, &kept, url, sizeof url) > 0);
    CHECK(!std::strstr(url, "oom="));
  }
  return 0;
}
