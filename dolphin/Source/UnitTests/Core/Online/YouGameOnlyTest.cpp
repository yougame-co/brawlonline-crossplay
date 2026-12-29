// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The YouGame card (CMake BO_YOUGAME_ONLY) asks no Brawl Online server for anything, even with a
// signed-in user.json in its folder and server addresses in its settings. Both addresses are this
// test's own listeners. Built without the switch the same steps must reach them, so a quiet
// listener means something.

#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <enet/enet.h>
#include <gtest/gtest.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/Ipv6.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "BrawlOnline/Online/PortCheck.h"
#include "BrawlOnline/Online/Ranked.h"
#include "BrawlOnline/Online/Rooms.h"
#include "BrawlOnline/Online/TagCheck.h"
#include "BrawlOnline/Online/User.h"
#include "BrawlOnline/Online/RoomMessages.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#ifdef BO_YOUGAME_ONLY
#include "profiles/BrawlOnlineCardRanked.h"
#include "profiles/BrawlOnlineDirect.h"
#endif

using namespace Online;
using namespace std::chrono_literals;

namespace
{
struct Listener
{
  ENetSocket socket = ENET_SOCKET_NULL;
  u16 port = 0;
  bool tcp;
  int heard = 0;

  explicit Listener(bool stream) : tcp(stream)
  {
    socket = enet_socket_create(tcp ? ENET_SOCKET_TYPE_STREAM : ENET_SOCKET_TYPE_DATAGRAM);
    ENetAddress a{};
    enet_address_set_host(&a, "127.0.0.1");
    if (enet_socket_bind(socket, &a) != 0 || enet_socket_get_address(socket, &a) != 0 ||
        (tcp && enet_socket_listen(socket, 16) != 0))
    {
      return;
    }
    enet_socket_set_option(socket, ENET_SOCKOPT_NONBLOCK, 1);
    port = a.port;
  }
  ~Listener() { enet_socket_destroy(socket); }

  void Poll()
  {
    ENetAddress from{};
    if (tcp)
    {
      const ENetSocket s = enet_socket_accept(socket, &from);
      if (s == ENET_SOCKET_NULL)
        return;
      ++heard;
      enet_socket_destroy(s);
      return;
    }
    char bytes[2048];
    ENetBuffer buffer;
    buffer.data = bytes;
    buffer.dataLength = sizeof(bytes);
    if (enet_socket_receive(socket, &from, &buffer, 1) > 0)
      ++heard;
  }
};

Client::SearchOptions Search(Matchmaking::Mode mode, const char* code = "")
{
  Client::SearchOptions options;
  options.settings.mode = mode;
  options.settings.connect_code = code;
  options.cancel_on_stop = true;
  return options;
}

#ifdef BO_YOUGAME_ONLY
void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

double Number(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<double>() ? it->second.get<double>() : -1;
}
#endif
}  // namespace

TEST(YouGameOnly, AsksNoServer)
{
  ASSERT_EQ(enet_initialize(), 0);
  const std::string dir = File::CreateTempDir();
  ASSERT_FALSE(dir.empty());
  File::SetUserPath(D_USER_IDX, dir + DIR_SEP);
  Config::Init();
  const std::string online = File::GetUserPath(D_ONLINE_IDX);
  ASSERT_TRUE(File::CreateFullPath(online));
  const std::string signed_in = R"({"uid":"made-up","playKey":"made-up","displayName":"Made up",)"
                                R"("connectCode":"MADE#1","latestVersion":"99.0.0"})";
  ASSERT_TRUE(File::WriteStringToFile(online + "user.json", signed_in));

  Listener accounts(true), matchmaking(false);
  ASSERT_NE(accounts.port, 0);
  ASSERT_NE(matchmaking.port, 0);
  Config::SetCurrent(Config::ONLINE_MM_HOST, std::string("127.0.0.1"));
  Config::SetCurrent(Config::ONLINE_MM_HOST6, std::string("::1"));
  Config::SetCurrent(Config::ONLINE_MM_PORT, static_cast<int>(matchmaking.port));
  Config::SetCurrent(Config::ONLINE_ACCOUNTS_URL,
                     "http://127.0.0.1:" + std::to_string(accounts.port));
  Config::SetCurrent(Config::ONLINE_UPNP, false);  // the control must not touch the router

  const auto listen = [&](std::chrono::milliseconds time) {
    for (const auto until = std::chrono::steady_clock::now() + time;
         std::chrono::steady_clock::now() < until; std::this_thread::sleep_for(2ms))
    {
      accounts.Poll();
      matchmaking.Poll();
    }
  };

  // What the game does as it starts (GameBridge::Reset).
  Client::GetUser();
  Rooms::Start();
  Rooms::OnBoot();
  Ipv6::StartDiscovery();
  listen(2s);
  TagCheck::MayShow(u"TAG");
  Match left;
  left.match_id = "made-up";
  left.mode = 0;  // a ranked match left before it began is reported
  Ranked::OnCleanup(&left);
  Rooms::Request create;
  create.op = Rooms::Op::Create;
  Rooms::Submit(create);

#ifdef BO_YOUGAME_ONLY
  {
    // The player's own room: four letters, the host alone in it, the default rules.
    const auto room = Rooms::GetSnapshot();
    ASSERT_TRUE(room.view);
    EXPECT_EQ(room.phase, Rooms::Phase::In);
    EXPECT_TRUE(Rooms::NormalizeRoomCode(room.view->code));
    EXPECT_NE(room.view->code[0], 'Y');
    EXPECT_FALSE(room.view->is_public);
    EXPECT_TRUE(room.view->slots[1].open && !room.view->slots[2].open && !room.view->slots[3].open);
    EXPECT_EQ(room.view->mode, Rooms::Mode::OneVsOne);
    Rooms::Request change;
    change.op = Rooms::Op::Slot;
    change.flag = true;
    for (change.slot = 3; change.slot <= 4; ++change.slot)
      Rooms::Submit(change);
    ASSERT_TRUE(Rooms::GetSnapshot().view);
    EXPECT_TRUE(Rooms::GetSnapshot().view->slots[3].open);
    EXPECT_EQ(Rooms::GetSnapshot().view->mode, Rooms::Mode::Ffa);
    // A private 2v2 room, with a team and everything the host can press in it.
    Rooms::Request teams;
    teams.op = Rooms::Op::Teams;
    teams.flag = true;
    Rooms::Submit(teams);
    ASSERT_TRUE(Rooms::GetSnapshot().view);
    EXPECT_EQ(Rooms::GetSnapshot().view->mode, Rooms::Mode::Teams);
    EXPECT_FALSE(Rooms::GetSnapshot().view->is_public);
    Rooms::Request team;
    team.op = Rooms::Op::Team;
    team.team = 1;
    Rooms::Submit(team);
    listen(1s);
    Rooms::Request leave;
    leave.op = Rooms::Op::Leave;
    Rooms::Submit(leave);
    EXPECT_FALSE(Rooms::GetSnapshot().view);
    // A code that is no room code, and one while the library isn't there: one line, nothing pending.
    Rooms::Request join;
    join.op = Rooms::Op::Join;
    for (const char* code : {"?", "BCDF", "YBCD"})
    {
      join.code = code;
      Rooms::Submit(join);
      EXPECT_TRUE(Rooms::GetSnapshot().error);
      EXPECT_EQ(Rooms::GetSnapshot().phase, Rooms::Phase::None);
    }
  }
  using Mode = Matchmaking::Mode;
  // Started by hand instead of from the app: Unranked, like a tournament code, needs no app.
  SetEnv("YOUGAME_STDIO", "");
  Client::AllowShared(true, true);
  EXPECT_FALSE(Client::FindMatch(Search(Mode::Unranked)));
  EXPECT_TRUE(Client::SearchMode());
  listen(1s);
  Client::Cleanup();
  EXPECT_FALSE(Client::FindMatch(Search(Mode::Direct, "BCDFGH")));
  EXPECT_TRUE(Client::SearchMode());
  Client::Cleanup();
  SetEnv("YOUGAME_STDIO", "1");
  const std::string own = Client::GetUser().GetUserInfo().connect_code;
  EXPECT_TRUE(Rooms::NormalizeConnectCode(own));
  std::vector<Client::SearchOptions> shown{Search(Mode::Unranked), Search(Mode::Direct, "BCDFGH"),
                                           Search(Mode::Direct, "MADE#1")};
  // A room's four letters in the code box: a line that says where they go, never a search.
  EXPECT_NE(Client::FindMatch(Search(Mode::Direct, "BCDF")).value_or("").find("JOIN ROOM"), std::string::npos);
  std::vector<Client::SearchOptions> hidden{Search(Mode::Direct, "BCDF"), Search(Mode::Direct, own.c_str()),
                                            Search(Mode::Teams, "MADE#1"), Search(Mode::Twos), Search(Mode::Party)};
  hidden.push_back(Search(Mode::Ranked));
  for (const auto& options : hidden)
  {
    EXPECT_TRUE(Client::FindMatch(options));
    EXPECT_FALSE(Client::SearchMode());
  }
  // Direct from the app needs the app's offer for the signed-in player. Without it: a line, no search.
  EXPECT_TRUE(Client::FindMatch(Search(Mode::Direct, "MADE#1")));
  EXPECT_FALSE(Client::SearchMode());
  OmcKit::PPOM::app_direct_offer = 1;
  for (const auto& options : shown)
  {
    EXPECT_FALSE(Client::FindMatch(options));
    EXPECT_TRUE(Client::SearchMode());
    // Direct needs the library file beside the game. Without it the search ends with a line.
    const auto now = Client::GetMatchState();
    EXPECT_TRUE(now.state == Matchmaking::State::Matchmaking ||
                (options.settings.connect_code == "MADE#1" && !now.error.empty()));
    listen(1s);
    Client::Cleanup();
  }
  OmcKit::PPOM::app_direct_offer = 0;
  // Ranked, as when the YouGame app offers it: a search through the app, and no server beside it.
  OmcKit::PPOM::ranked_offer = 1;
  EXPECT_FALSE(Client::FindMatch(Search(Mode::Ranked)));
  EXPECT_EQ(Client::SearchMode(), Mode::Ranked);
  EXPECT_EQ(Client::GetMatchState().state, Matchmaking::State::Matchmaking);
  listen(1s);
  Client::Cleanup();
  OmcKit::PPOM::ranked_offer = 0;
  // A whole ranked set's reports: the match starts and the other player goes, the ping check ends it,
  // this player leaves it. Each is a report on a Brawl Online build.
  for (int end = 0; end < 3; ++end)
  {
    Match set;
    set.match_id = "made-up-" + std::to_string(end);
    set.mode = 0;
    set.players.resize(2);
    Ranked::OnSessionStart(set);
    EXPECT_TRUE(Ranked::InSet());
    Ranked::OnStageSelect();
    if (end == 0)
      Ranked::OnPeerGone(false);
    else if (end == 1)
      Ranked::OnPingDeclined();
    Ranked::OnCleanup(&set);
    listen(500ms);
  }
  // Past the rooms' wait for the game's build, after which they would connect by themselves.
  listen(48s);
  EXPECT_EQ(accounts.heard, 0);
  EXPECT_EQ(matchmaking.heard, 0);
  EXPECT_EQ(Client::GetUser().GetUserInfo().uid, "yougame-card");  // a stand-in, not the file's account
  EXPECT_TRUE(Client::GetUser().GetUserInfo().play_key.empty());
  EXPECT_FALSE(Client::GetUser().IsWatching());
  EXPECT_EQ(Client::GetUser().GetFetchStatus(), UserFetchStatus::NotFetched);
  EXPECT_TRUE(TagCheck::MayShow(u"TAG"));
  EXPECT_TRUE(Config::GetMatchmakingHost().empty());
  EXPECT_TRUE(Config::GetMatchmakingHost6().empty());
  EXPECT_TRUE(Config::GetAccountsUrl().empty());
  EXPECT_FALSE(Ipv6::Enabled());
  // A forwarded port is checked by the server, and there is none.
  Config::SetCurrent(Config::ONLINE_FORCE_NETPLAY_PORT, true);
  EXPECT_FALSE(PortCheck::OpenManualPort([] { return false; }));
  EXPECT_EQ(Number(Rooms::Status(), "attempts"), 0);
  EXPECT_EQ(Number(Rooms::Status(), "connects"), 0);
  EXPECT_EQ(Number(Ranked::Status(), "pending_jobs"), 0);
  EXPECT_EQ(Number(Ranked::Status(), "reports_failed"), 0);
#else
  EXPECT_FALSE(Client::FindMatch(Search(Matchmaking::Mode::Unranked)));
  listen(5s);
  EXPECT_GT(accounts.heard, 0);
  EXPECT_GT(matchmaking.heard, 0);
  EXPECT_TRUE(Client::GetUser().IsLoggedIn());
#endif
  // The file is the player's: never changed, never removed.
  std::string kept;
  EXPECT_TRUE(File::ReadFileToString(online + "user.json", kept));
  EXPECT_EQ(kept, signed_in);

  Client::Cleanup();
  Rooms::Shutdown();
  Ranked::Shutdown();
  TagCheck::Shutdown();
  Client::Shutdown();
  Config::Shutdown();
  enet_deinitialize();
  File::DeleteDirRecursively(dir);
}
