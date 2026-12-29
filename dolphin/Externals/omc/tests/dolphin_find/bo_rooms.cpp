// Real BO room model, fake driver and library. No online accounts or emulator.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineRooms.h"
#include "check.h"
#include "room_refusals.h"

static int capability_checks = 0;
static bool private_tickets = true;
static bool pending = true, owned = false;
static OmcKitFind::Outcome outcome;
static OmcKitMenu::Status session;
static std::string lobby_json, command, target, lobby_mode = "2v2";
static int64_t revision;
static std::string hosted_room;
std::string OmcKitFind::HostedRoom(uint64_t) { return hosted_room; }
static uint64_t failed_create;
static bool welcomed;
bool OmcKitFind::ShowHostedCode(uint64_t gen, const std::string& code)
{
  return gen && welcomed && !hosted_room.empty() && code.size() == 4;
}
bool OmcKitFind::CreateFailed(uint64_t gen) { return gen && gen == failed_create; }
static uint64_t closed_generation;
bool OmcKitFind::RoomClosed(uint64_t gen) { return gen && gen == closed_generation; }
static int color, starts;
static bool accepts = true;
static OmcKitFind::RoomControls controls;
std::string OmcKitFind::RoomLobby(uint64_t, std::string& mode, RoomControls& out)
{
  out = controls;
  mode = lobby_mode;
  return lobby_json;
}
bool OmcKitFind::RoomCommand(uint64_t, const char* action, int64_t rev, int team, const std::string& id)
{
  command = action;
  target = id;
  revision = rev;
  color = team;
  if (command == "start")
  {
    CHECK(id.empty() && team == 0);
    ++starts;
  }
  return accepts;
}

static bool peer_left = false;
bool OmcKitFind::RoomPeerLeft() { return peer_left; }
bool OmcKitFind::GuestDirect()
{
  ++capability_checks;
  return private_tickets;
}
bool OmcKitPool::Pending(uint64_t) { return pending; }
const OmcKitFind::Outcome& OmcKitFind::LastResult() { return outcome; }
bool OmcKit::GameSession::Claim(OmcKitMenu::Games games)
{
  CHECK(!owned && games == (lobby_json.empty() ? OmcKitMenu::Games::Open : OmcKitMenu::Games::Single));
  return owned = true;
}
void OmcKit::GameSession::Release() { owned = false; }
std::optional<OmcKitMenu::Status> OmcKit::GameSession::Read() { return session; }

static void CheckBusy(const Online::Rooms::View& host, std::string_view finish)
{
  using namespace std::chrono_literals;
  using namespace Online::Rooms;
  OmcKit::PPOM::SharedRooms room;
  const auto tick = [&](auto elapsed) {
    return room.Poll(true, &host, false, 1, OmcKit::PPOM::RoomSearch::Clock::time_point{} + elapsed);
  };
  room.NativeState(host, true);
  pending = true;
  tick(0s);
  const auto create = room.Wait().target_json;
  hosted_room = "abc123def456";
  tick(0s);
  hosted_room.clear();
  pending = false;
  outcome.reason = "unreachable";
  tick(0s);
  pending = true;
  tick(2s);
  const auto returning = room.Wait().target_json;
  CHECK(returning.find(R"("room":"abc123def456")") != std::string::npos);
  pending = false;
  outcome.reason = "busy";
  tick(17s);  // Native used its five three-second waits
  pending = true;
  tick(20s);
  CHECK(!room.Wait().generation);
  tick(21s);
  CHECK(room.Wait().target_json == returning);
  if (finish == "ok")
  {
    hosted_room = "abc123def456";
    tick(22s);
    const auto recovered = room.Wait().generation;
    hosted_room.clear();
    CHECK(!tick(2min) && room.Wait().generation == recovered && recovered);
  }
  else if (finish == "no_room")
  {
    pending = false;
    outcome.reason = "no_room";
    tick(22s);
    pending = true;
    tick(24s);
    CHECK(room.Wait().target_json == create);
  }
  else
  {
    pending = false;
    tick(36s);
    pending = true;
    tick(44s);
    CHECK(room.Wait().target_json == returning);
    CHECK(std::string_view(tick(45s)) == "This room isn't available right now.");
    Snapshot snap;
    snap.phase = Phase::In;
    snap.view = host;
    CHECK(room.Snapshot(snap) && snap.view->code == host.code && !snap.error);
    CHECK(snap.text == "This room isn't available right now." && !room.Wait().generation);
    room.NativeState(host, false);
    CHECK(!tick(2min) && !room.Wait().generation && room.Hosting());
    snap.text = "Waiting for players";
    CHECK(room.Snapshot(snap) && snap.text == "Waiting for players");
  }
  room.Close();
  outcome = {};
}

static void CheckLocal(Online::Rooms::View host)
{
  using namespace std::chrono_literals;
  using namespace Online::Rooms;
  using namespace OmcKit::PPOM;
  SharedRooms room;
  const auto tick = [&](auto elapsed) {
    return room.Poll(true, &host, false, 1, RoomSearch::Clock::time_point{} + elapsed);
  };
  const auto hidden = [&] {
    Snapshot snap;
    snap.phase = Phase::In;
    snap.view = host;
    CHECK(room.Snapshot(snap) && snap.view->code == host.code);
    return snap.hide_room_code;
  };
  room.OpenLocal(host);
  CHECK(hidden());
  tick(0s);
  const auto first = room.Wait();
  CHECK(first.generation && first.code == host.code && hidden());
  outcome.reason = "room_code_taken";
  failed_create = first.generation + 1;
  CHECK(!room.RedrawLocalCode(host));
  failed_create = first.generation;
  CHECK(room.RedrawLocalCode(host));
  CHECK(!room.Wait().generation && !room.Take(first.generation, host).generation);
  CHECK(!tick(1s));
  const auto retry = room.Wait();
  CHECK(hidden() && retry.generation && retry.generation != first.generation);
  CHECK(retry.code == host.code && retry.code != first.code && retry.code.size() == 4);
  CHECK(host.code.find_first_not_of(RoomLetters) == std::string::npos);
  CHECK(retry.target_json.find("\"room_code\":\"" + host.code + "\"") != std::string::npos);
  CHECK(!host.slots[1].open && host.slots[2].open && host.rules->hazard_stages == std::vector<u8>{31});
  failed_create = retry.generation;
  pending = false;
  CHECK(!room.RedrawLocalCode(host));
  CHECK(std::string_view(tick(2s)) == HostRefusal("room_code_taken"));
  CHECK(!room.Wait().generation && hidden() && host.code == retry.code);
  pending = true;
  room.NativeState(host, false);
  CHECK(!tick(5min) && !room.Wait().generation);
  room.Close();
  failed_create = 0;
  outcome = {};
  room.OpenLocal(host);
  tick(0s);
  hosted_room = "abc123def456";
  tick(1s);
  CHECK(hidden());
  welcomed = true;
  tick(2s);
  CHECK(!hidden());
  welcomed = false;
  tick(3s);
  CHECK(hidden());
  hosted_room.clear();
  pending = false;
  outcome.reason = "unreachable";
  tick(4s);
  pending = true;
  tick(6s);
  CHECK(room.Wait().target_json.find(R"("room":"abc123def456")") != std::string::npos);
  outcome.reason = "room_code_taken";
  failed_create = room.Wait().generation;
  CHECK(!room.RedrawLocalCode(host) && hidden());
  room.Close();
  CHECK(!room.RedrawLocalCode(host) && !tick(10min) && !room.Wait().generation);
  room.NativeState(host, true);  // A BO mirror never needs a YouGame welcome.
  tick(0s);
  failed_create = room.Wait().generation;
  CHECK(!room.RedrawLocalCode(host) && !hidden());
  room.Close();
  failed_create = 0;
  outcome = {};
}

static void CheckStart(bool teams)
{
  using namespace Online::Rooms;
  OmcKit::PPOM::SharedRooms room;
  View host;
  host.host = host.you = 1;
  host.code = "KFQB";
  host.teams = teams;
  host.mode = teams ? Mode::Teams : Mode::Ffa;
  host.rules.emplace();
  host.ruleset.name = "P+ default";
  for (auto& seat : host.slots)
    seat.open = true;
  host.slots[0].player.emplace().name = "A";
  auto& guest = host.slots[1].player.emplace();
  guest.name = "B";
  lobby_mode = teams ? "2v2" : "ffa";
  auto lobby = [&](int rev, int count, bool swap = false) {
    lobby_json = R"({"host":"a","self":"a","revision":)" + std::to_string(rev) + R"(,"participants":[)";
    for (int i = 0; i < count; ++i)
    {
      const int port = swap && (i == 1 || i == 2) ? 3 - i : i;
      if (i)
        lobby_json += ',';
      lobby_json += R"({"id":")" + std::string(1, 'a' + i) + R"(","name":")" +
                    std::string(1, 'A' + i) + R"(","port":)" + std::to_string(port) +
                    R"(,"team":)" + std::to_string(teams ? port / 2 : port) +
                    R"(,"ready":false,"own_mm":)" + (i < 2 ? "true}" : "false}");
    }
    lobby_json += "]}";
  };
  Snapshot snap;
  auto poll = [&](bool locked, unsigned game = 1) {
    CHECK(!room.Poll(true, &host, locked, game));
    CHECK(room.Snapshot(snap) && !snap.error);
    return snap.text;
  };
  room.NativeState(host, true);
  lobby(3, 4);
  guest.ready = true;
  poll(true);
  CHECK(!room.HostStart() && !starts);  // an older library starts by itself
  controls.host_start = true;
  const auto check_retry = [&](std::string error, std::string_view scenario) {
    using namespace std::chrono_literals;
    OmcKit::PPOM::SharedRooms retry;
    retry.NativeState(host, true);
    lobby(3, 4);
    const auto tick = [&](auto elapsed, bool locked = true) {
      const auto now = OmcKit::PPOM::RoomSearch::Clock::time_point{} + elapsed;
      CHECK(!retry.Poll(true, &host, locked, 1, now) && retry.Snapshot(snap) && !snap.error);
      return snap.text;
    };
    CHECK(tick(0s) == "Starting the game" && starts == 1);
    controls.error = error;
    CHECK(tick(0s) == "Ready" && tick(999ms) == "Ready" && starts == 1);
    if (scenario == "revision")
    {
      lobby(4, 4);
      controls.error.clear();
      CHECK(tick(999ms) == "Starting the game" && revision == 4 && starts == 2);
      tick(10s);
      CHECK(starts == 2);
    }
    else if (scenario == "unlock")
    {
      tick(999ms, false);
      tick(10s, false);
      CHECK(starts == 1);
      CHECK(tick(11s) == "Starting the game" && starts == 2);
    }
    else if (scenario == "manual")
    {
      tick(10s);
      CHECK(starts == 1);
      tick(11s, false);
      tick(12s);
      CHECK(starts == (error == "host_only" || error == "update_required" ? 1 : 2));
    }
    else
    {
      CHECK(tick(1s) == "Starting the game" && starts == 2);
      if (scenario == "accepted")
      {
        controls.error.clear();
        CHECK(tick(1s) == "Starting the game" && tick(30s) == "Starting the game" && starts == 2);
      }
      else
      {
        CHECK(tick(1s) == "Ready" && tick(2999ms) == "Ready" && starts == 2);
        CHECK(tick(3s) == "Starting the game" && starts == 3);
        CHECK(tick(3s) == "Ready" && tick(6999ms) == "Ready" && starts == 3);
        CHECK(tick(7s) == "Starting the game" && starts == 4);
        CHECK(tick(7s) == "Ready" && tick(60s) == "Ready" && starts == 4);
        tick(61s, false);
        CHECK(tick(62s) == "Starting the game" && starts == 5);
      }
    }
    retry.Close();
    controls.error.clear();
    starts = 0;
  };
  for (auto scenario : {"accepted", "exhausted", "revision", "unlock"})
    check_retry("omc1_admission", scenario);
  for (auto error : {"stale_revision", "starting"})
    check_retry(error, "exhausted");
  for (auto error : {"other", "unknown", "host_only", "update_required"})
    check_retry(error, "manual");
  {
    // The host's uncommitted offer vanished with its socket. The same
    // Find can recover the same revision. A fresh press must still work.
    OmcKit::PPOM::SharedRooms returning;
    returning.NativeState(host, true);
    lobby(3, 4);
    CHECK(!returning.Poll(true, &host, true, 1) && starts == 1);
    const auto held = returning.Wait().generation;
    Request kick;
    kick.op = Op::Slot;
    kick.slot = 3;
    CHECK(returning.Command(kick));
    lobby_json.clear();
    command.clear();
    for (int i = 0; i < 3; ++i)
      CHECK(!returning.Poll(true, &host, true, 1) && returning.Snapshot(snap) &&
            snap.text == "Waiting for players" && snap.game == 2 && !snap.error);
    CHECK(returning.Group() && returning.Wait().generation == held && command.empty());
    lobby(3, 4);
    CHECK(!returning.Poll(true, &host, true, 1) && starts == 1 && command.empty());
    CHECK(!returning.Poll(true, &host, true, 2) && starts == 2 && revision == 3);
    CHECK(!returning.Poll(true, &host, true, 2) && starts == 2);
    returning.Close();
    starts = 0;
    command.clear();
  }
  {
    OmcKit::PPOM::SharedRooms waiting;
    View lagging = host;
    lagging.slots[1].player.reset();
    waiting.NativeState(lagging, true);
    CHECK(!waiting.Poll(true, &lagging, true, 1) && !starts);
    CHECK(waiting.Snapshot(snap) && snap.text == "Waiting for players");
    if (teams)
    {
      waiting.NativeState(host, false);
      lobby(4, 4);
      lobby_json.replace(lobby_json.find(R"("team":1)"), 8, R"("team":0)");
      CHECK(!waiting.Poll(true, &host, true, 1) && !starts);
      CHECK(waiting.Snapshot(snap) && snap.text == "Pick different teams");
    }
    waiting.Close();
  }
  lobby(4, 3);
  CHECK(poll(true) == "Waiting for players" && !starts);
  CHECK(!room.NativeReady(1));
  Request edit;
  edit.op = Op::Slot;
  edit.slot = 3;
  CHECK(room.Command(edit));
  poll(true);
  CHECK(command == "kick" && target == "c" && !starts);
  guest.ready = false;
  lobby(5, 4);
  CHECK(poll(true) == "Waiting on: B" && !starts);
  poll(false);  // B takes back the lock-in
  guest.ready = true;
  poll(false);
  CHECK(!starts && !snap.view->slots[0].player->ready);
  guest.in_game = true;
  CHECK(poll(true) == "Waiting on: B" && !starts);
  guest.in_game = false;
  CHECK(poll(true) == "Starting the game" && starts == 1 && revision == 5);
  for (const auto* error : {"room_not_full", "unbalanced_teams", "starting", "host_only",
                            "update_required", "stale_revision"})
  {
    controls.error = error;
    const std::string expected = controls.error == "room_not_full" ? "Waiting for players" :
        controls.error == "unbalanced_teams" ? "Pick different teams" : "Ready";
    CHECK(poll(true) == expected && poll(true) == expected && starts == 1);
  }
  controls.error.clear();
  lobby(6, 4);
  CHECK(poll(true) == "Starting the game" && starts == 2 && revision == 6);
  poll(true);
  CHECK(starts == 2);
  auto& group = session.group;
  group.local = 0;
  group.roster.n_ports = group.roster.n_peers = 4;
  group.roster.policy.friends = 1;
  for (int i = 0; i < 4; ++i)
  {
    group.roster.ports[i].port = group.roster.ports[i].peer_id = i;
    group.roster.ports[i].team_id = teams ? i / 2 : OMC_TEAM_NONE;
    group.peers[i].name = "Player";
  }
  const auto generation = room.Wait().generation;
  CHECK(room.Take(generation, host).seats == 4 && owned);
  CHECK(!room.Command(edit));
  // A room socket drop retires only this game. While Native renews the
  // seat there is no lobby snapshot and the previous grant cannot be reused.
  lobby_json.clear();
  session.driver = OmcKit::DriverState::Over;
  poll(true);
  CHECK(!owned && !room.Playing() && room.Wait().generation == generation);
  CHECK(!room.Take(generation, host).generation && starts == 2);
  session.driver = OmcKit::DriverState::Choosing;
  lobby(7, 4);
  poll(true);
  CHECK(room.Wait().generation == generation);
  CHECK(!owned && !room.Playing() && snap.game == 2 && starts == 2);
  CHECK(!snap.view->slots[0].player->ready && !snap.view->slots[1].player->ready);
  guest.ready = false;
  poll(false, 2);
  if (teams)
  {
    CHECK(poll(true, 2) == "Waiting on: B");
    lobby(8, 4, true);  // a guest changed teams after the host readied
    poll(true, 2);
    CHECK(snap.game == 3 && !snap.view->slots[0].player->ready);
  }
  const auto game = snap.game;
  guest.ready = true;
  poll(false, game);
  CHECK(starts == 2);
  accepts = false;
  CHECK(poll(true, game) == "Ready" && poll(true, game) == "Ready" && starts == 3);
  accepts = true;
  poll(false, game);
  CHECK(poll(true, game) == "Starting the game" && starts == 4);
  room.Close();
  // An Orca host starts its own room. A BO guest only locks in locally.
  CHECK(room.Join("YBCF"));
  lobby(9, 4);
  lobby_json.replace(lobby_json.find(R"("self":"a")"), 10, R"("self":"b")");
  CHECK(!room.Poll(true, nullptr, true, 1) && room.Snapshot(snap));
  CHECK(snap.text == "Ready" && snap.view->you == 2 && starts == 4);
  group.local = 1;
  const auto joined = room.Wait().generation;
  CHECK(room.Take(joined, {}).seats == 4 && owned);
  session.driver = OmcKit::DriverState::Playing;
  closed_generation = generation;  // late close from an earlier Find
  CHECK(!room.Poll(true) && room.Playing());
  closed_generation = joined;  // roomClosed before socket close or driver Over
  CHECK(pending && std::string_view(room.Poll(true)) == "The host left the room.");
  CHECK(!room.Playing() && !room.Group() && !owned && !room.Wait().generation);
  Snapshot left;
  CHECK(room.Snapshot(left) && !left.error && left.text == "The host left the room.");
  session.driver = OmcKit::DriverState::Choosing;
  closed_generation = 0;
  room.Close();
  // Planned capability, simulated only in this fixture. Admission ready
  // stays false throughout. Effective room locks change without a new rev.
  controls.room_ready = true;
  room.NativeState(host, true);
  const auto locks = [&](int rev, bool all) {
    lobby(rev, 4);
    lobby_json.pop_back();
    lobby_json += all ? R"(,"roomReady":["a","b","c","d"],"allRoomReady":true})" :
                        R"(,"roomReady":["b","c","d"],"allRoomReady":false})";
  };
  // Asked for, but the site's switch is off: no presses are listed and the host's START still starts.
  lobby(9, 4);
  command.clear();
  CHECK(poll(true) == "Starting the game" && command == "start" && starts == 5);
  poll(false);
  --starts;
  locks(10, false);
  CHECK(poll(true) == "Ready" && command == "room-ready" && color == 1 && target.empty());
  command.clear();
  poll(true);
  CHECK(command.empty() && starts == 4);
  poll(false);
  CHECK(command == "room-ready" && color == 0 && revision == 10);
  poll(true);
  CHECK(command == "room-ready" && color == 1 && starts == 4);
  controls.error = "stale_revision";
  command.clear();
  poll(true);
  CHECK(command.empty());
  controls.error.clear();
  locks(11, false);
  poll(true);
  CHECK(command == "room-ready" && color == 1 && revision == 11);
  locks(11, true);
  CHECK(poll(true) == "Starting the game" && starts == 5);
  poll(false);
  CHECK(command == "room-ready" && color == 0 && revision == 11);
  locks(12, false);
  poll(false);
  CHECK(starts == 5);
  room.Close();
  controls = {};
  command.clear();
  lobby_json.clear();
  starts = 0;
}

// The other player's own choice reads calmly with their name. A lost link stays the game's red line.
static void CheckLeave()
{
  using namespace Online::Rooms;
  struct End { const char* reason; bool rooms, calm; };
  for (const bool host : {true, false})
    for (const End end : {End{"quit", false, true}, End{"timeout", true, true}, End{"timeout", false, false},
                          End{"error", false, false}, End{"desync", false, false}, End{"ended", false, false}})
    {
      OmcKit::PPOM::SharedRooms room;
      room.Poll(true);
      View own;
      own.host = own.you = 1;
      own.code = "KFQB";
      own.rules.emplace();
      own.ruleset.name = "P+ default";
      own.slots[0].open = own.slots[1].open = own.slots[0].host = true;
      own.slots[0].player.emplace().name = "Me";
      session = {};
      session.phase = OmcKitMenu::Phase::Connected;
      session.host = host;
      session.local_name = "Me";
      session.peer = "Hands 75";
      if (host)
      {
        room.OpenLocal(own);
        room.Poll(true, &own);
      }
      else
        CHECK(room.Join("KFQB", true));
      CHECK(room.Take(room.Wait().generation, host ? std::optional<View>(own) : std::nullopt).generation);
      Snapshot snap;
      CHECK(room.Snapshot(snap) && snap.game_active && !snap.ended);
      session.phase = OmcKitMenu::Phase::Idle;
      session.driver = OmcKit::DriverState::Over;
      session.outcome = {OmcKitFind::OMC_MATCH_ENDED, "", {}, {}, end.reason};
      peer_left = end.rooms;
      snap = {};
      CHECK(room.Snapshot(snap) == end.calm && !owned && !room.Playing());
      if (end.calm)
      {
        CHECK(snap.text == "Hands 75 left the room." && !snap.error && snap.ended && !snap.view);
        room.Poll(true);
        snap = {};
        CHECK(room.Snapshot(snap) && snap.ended && snap.text == "Hands 75 left the room.");
        CHECK(room.Join("BCDF", true));  // a new code starts clean
        snap = {};
        CHECK(room.Snapshot(snap) && !snap.ended && snap.text == "Joining room BCDF");
      }
      peer_left = false;
      room.Close();
    }
  session = {};
}

int main(int argc, char** argv)
{
  if (argc > 1 && std::string_view(argv[1]) == "--leave")
  {
    CheckLeave();
    return 0;
  }
  if (argc == 2)
  {
    using namespace OmcKit::PPOM;
    SharedRooms room;
    room.Poll(true);
    session.phase = OmcKitMenu::Phase::Connected;
    session.driver = OmcKit::DriverState::Choosing;
    session.local_name = "Blue";
    if (std::string_view(argv[1]) == "--signed-teams")
    {
      using namespace Online::Rooms;
      View host;
      host.host = host.you = 1;
      host.code = "KFQB";
      host.mode = Mode::Teams;
      host.teams = true;
      host.rules.emplace();
      host.ruleset.name = "P+ default";
      host.slots[0].player.emplace().name = "Host";
      for (auto& seat : host.slots)
        seat.open = true;
      room.NativeState(host, true);
      room.Poll(true);
      const auto gen = room.Wait().generation;
      CHECK(gen && room.Wait().seats == 4);
      controls.signed_teams = controls.host_start = true;
      lobby_json = R"({"host":"a","self":"a","revision":7,"participants":[)"
                   R"({"id":"a","port":0,"team":0,"name":"Host","own_mm":true},)"
                   R"({"id":"b","port":1,"team":0,"name":"B","own_mm":true},)"
                   R"({"id":"c","port":2,"team":1,"name":"C","own_mm":true},)"
                   R"({"id":"d","port":3,"team":1,"name":"D","own_mm":true}]})";
      room.Poll(true, &host, false, 1);
      CHECK(room.Group() && room.HostStart() && !starts);
      room.Poll(true, &host, true, 1);
      CHECK(starts == 1 && revision == 7 && command == "start");
      auto& group = session.group;
      group.local = 0;
      group.roster.n_ports = group.roster.n_peers = 4;
      group.roster.policy.friends = 1;
      for (int i = 0; i < 4; ++i)
      {
        group.roster.ports[i].port = group.roster.ports[i].peer_id = i;
        group.roster.ports[i].team_id = i / 2;
        group.peers[i].name = "Player";
      }
      group.roster.policy.friends = 0;
      CHECK(!room.Take(gen, host).generation && !owned);
      group.roster.policy.friends = 1;
      group.roster.n_peers = 2;
      CHECK(!room.Take(gen, host).generation && !owned);
      group.roster.n_peers = 4;
      group.roster.ports[3].peer_id = 2;
      CHECK(!room.Take(gen, host).generation && !owned);
      group.roster.ports[3].peer_id = 3;
      CHECK(room.Take(gen, host).seats == 4 && owned);
      room.Close();
      CHECK(!owned && !room.Wait().generation);
      CHECK(room.Join("KFQB", true));
      lobby_json.replace(lobby_json.find("self") + 7, 1, "d");
      group.local = 3;
      lobby_json.replace(lobby_json.find("true"), 4, "false");
      room.Poll(true, nullptr, true, 1);
      CHECK(room.Group() && starts == 1);
      CHECK(room.Take(room.Wait().generation, {}).seats == 4 && owned);
      room.Close();
      return 0;
    }
    if (std::string_view(argv[1]) == "--ffa")
    {
      CheckStart(false);
      using namespace Online::Rooms;
      lobby_mode = "ffa";
      lobby_json = R"({"revision":8,"host":"a","self":"d","participants":[)"
                   R"({"id":"a","port":0,"team":0,"name":"A","own_mm":false},)"
                   R"({"id":"b","port":1,"team":1,"name":"B","own_mm":true},)"
                   R"({"id":"c","port":2,"team":2,"name":"C","own_mm":false},)"
                   R"({"id":"d","port":3,"team":3,"name":"D","own_mm":true}]})";
      CHECK(room.Join("YBCF"));
      const auto gen = room.Wait().generation;
      room.Poll(true);  // same generation as the initial unranked request
      Snapshot snap;
      CHECK(room.Snapshot(snap) && snap.view && snap.view->mode == Mode::Ffa);
      CHECK(!snap.view->teams && snap.view->you == 4 && snap.view->slots[3].player->team == 255);
      Request change;
      change.op = Op::Team;
      CHECK(room.Command(change));
      room.Poll(true);
      CHECK(command.empty());
      auto& group = session.group;
      group.local = 3;
      group.roster.n_ports = group.roster.n_peers = 4;
      group.roster.policy.friends = 1;
      for (int i = 0; i < 4; ++i)
      {
        group.roster.ports[i].port = group.roster.ports[i].peer_id = i;
        group.roster.ports[i].team_id = i;
        group.peers[i].name = "Player";
      }
      CHECK(!room.Take(gen, {}).generation && !owned);
      for (int i = 0; i < 4; ++i)
        group.roster.ports[i].team_id = OMC_TEAM_NONE;
      CHECK(room.Take(gen, {}).seats == 4 && owned);
      session.driver = OmcKit::DriverState::Over;
      room.Poll(true);
      CHECK(!owned && room.Wait().generation == gen && !room.Take(gen, {}).generation);
      session.driver = OmcKit::DriverState::Choosing;
      lobby_json.replace(lobby_json.find(":8"), 2, ":9");
      lobby_mode = "2v2";
      CHECK(!room.Take(gen, {}).generation && !owned);
      lobby_mode = "ffa";
      CHECK(room.Take(gen, {}).seats == 4 && room.Snapshot(snap) && snap.game == 2);
      CHECK(room.Back() && !owned && !room.Wait().generation);
      lobby_json.clear();
      View host;
      host.code = "KFQB";
      host.you = host.host = 1;
      host.mode = Mode::Ffa;
      for (auto& seat : host.slots)
        seat.open = true;
      host.slots[0].player.emplace().name = "A";
      host.rules.emplace();
      host.ruleset.name = "P+ default";
      room.NativeState(host, true);
      room.Poll(true);
      CHECK(room.Wait().target_json.find("omc-1:pplus-ffa") != std::string::npos);
      lobby_json = R"({"revision":2,"host":"a","self":"a","participants":[)"
                   R"({"id":"a","port":0,"team":0,"name":"A","own_mm":true},)"
                   R"({"id":"c","port":2,"team":2,"name":"C","own_mm":false}]})";
      room.Poll(true);
      CHECK(room.Group() && room.Snapshot(snap) && snap.view->slots[2].player->name == "C");
      change.op = Op::Slot;
      change.slot = 3;
      CHECK(room.Command(change));
      room.Poll(true);
      CHECK(command == "kick" && target == "c" && revision == 2 && color == 0);
      room.NativeLeft();
      CHECK(!room.Group() && !room.Wait().generation);
      return 0;
    }
    if (std::string_view(argv[1]) == "--group")
    {
      CheckStart(true);
      using namespace Online::Rooms;
      View host;
      host.code = "KFQB";
      host.you = host.host = 1;
      host.teams = true;
      host.mode = Mode::Teams;
      for (auto& seat : host.slots)
        seat.open = true;
      host.slots[0].player.emplace().name = "Blue";
      host.rules.emplace();
      host.ruleset.name = "P+ default";
      room.NativeState(host, true);
      room.Poll(true);
      const auto gen = room.Wait().generation;
      CHECK(gen && room.Wait().seats == 4);
      CHECK(room.Wait().target_json.find(R"("room_code":"KFQB")") != std::string::npos);
      CHECK(room.Wait().target_json.find("omc-1:pplus-2v2") != std::string::npos);
      auto lobby = [](int rev, bool full) {
        std::string json = R"({"host":"a","self":"a","revision":)" + std::to_string(rev);
        json += R"(,"participants":[{"id":"a","port":0,"name":"Blue","team":0,"ready":false},)"
                R"({"id":"b","port":2,"name":"Red","team":1,"ready":true})";
        if (full)
          json += R"(,{"id":"c","port":1,"name":"C","team":0},{"id":"d","port":3,"name":"D","team":1})";
        return json + "]}";
      };
      lobby_json = lobby(3, false);
      room.Poll(true);
      Snapshot snap;
      CHECK(room.Snapshot(snap) && snap.view && snap.view->teams && !snap.game_active);
      CHECK(snap.view->slots[2].player->name == "Red" && snap.view->slots[2].player->ready);
      CHECK(!snap.view->slots[1].player && snap.view->slots[1].open);
      Request change;
      change.op = Op::Team;
      change.team = 1;
      CHECK(room.Command(change));
      room.Poll(true);
      CHECK(command == "team" && revision == 3 && target.empty() && color == 1);
      change.op = Op::Slot;
      change.slot = 3;
      CHECK(room.Command(change));
      room.Poll(true);
      CHECK(command == "kick" && target == "b" && revision == 3);
      host.slots[1].player.emplace().name = "C";
      host.mode = Mode::OneVsOne;  // mm reports two players even with four ports open
      room.NativeState(host, false);
      lobby_json = lobby(5, true);
      room.Poll(true);
      CHECK(room.Wait().generation == gen);
      auto& group = session.group;
      group.local = 0;
      group.roster.n_ports = group.roster.n_peers = 4;
      group.roster.policy.friends = 1;
      for (int i = 0; i < 4; ++i)
      {
        group.roster.ports[i].port = group.roster.ports[i].peer_id = i;
        group.roster.ports[i].team_id = i / 2;
        group.peers[i].name = "Player";
      }
      group.peers[2].name.clear();
      CHECK(!room.Take(gen, host).generation && !owned);
      group.peers[2].name = "Red";
      CHECK(room.Take(gen, host).seats == 4 && owned);
      auto& setup = session.setup.emplace<Gprb::Session::Lobby>();
      setup.ready_ports = 4;
      setup.players[2].char_kind = 7;
      setup.players[2].costume = 3;
      CHECK(room.Snapshot(snap) && snap.game_active && snap.game == 1);
      CHECK(snap.view->slots[2].player->character == 7 && snap.view->slots[2].player->costume == 3);
      session.driver = OmcKit::DriverState::Over;
      room.Poll(true);
      CHECK(!owned && !room.Playing() && !room.Take(gen, host).generation);
      session.driver = OmcKit::DriverState::Choosing;
      lobby_json = lobby(6, true);
      CHECK(room.Take(gen, host).generation == gen && room.Snapshot(snap) && snap.game == 2);
      room.NativeLeft();
      CHECK(!room.Playing() && !owned && !room.Wait().generation);
      host.you = 2;
      room.NativeState(host, false);
      lobby_json.clear();
      room.Poll(true);
      CHECK(room.Wait().target_json.find(R"("room":"KFQB")") != std::string::npos);
      pending = false;
      outcome.reason = "unsupported_version";
      CHECK(!room.Poll(true) && !room.Wait().generation);
      pending = true;
      room.NativeState(host, false);
      CHECK(!room.Poll(true) && !room.Wait().generation);
      room.NativeLeft();
      room.NativeState(host, false);
      CHECK(!room.Poll(true) && room.Wait().generation);
      // Native can report a fourth BO player before BO's socket does.
      lobby_json = R"({"revision":8,"host":"a","self":"c","participants":[)"
                   R"({"id":"a","port":0,"team":0,"name":"A","own_mm":true},)"
                   R"({"id":"b","port":2,"team":1,"name":"B","own_mm":true},)"
                   R"({"id":"c","port":1,"team":0,"name":"C","own_mm":true},)"
                   R"({"id":"d","port":3,"team":1,"name":"D","own_mm":true}]})";
      room.Poll(true);
      CHECK(!room.Wait().generation && !room.Group());
      room.NativeState(host, false);
      lobby_json.replace(lobby_json.rfind("true"), 4, "false");
      room.Poll(true);
      CHECK(room.Group() && room.Snapshot(snap) && snap.view->you == 2);
      host.slots[2].player.emplace();
      host.slots[3].player.emplace();
      room.NativeState(host, false);
      CHECK(!room.Wait().generation && !room.Group());
      return 0;
    }
    if (std::string_view(argv[1]) == "--name")
    {
      for (bool host : {false, true})
      {
        session.host = host;
        CHECK(room.Join("YKFB"));
        session.peer = "  ";
        CHECK(!room.Take(room.Wait().generation, {}).generation && !owned);
        session.peer = " \xC2\xB7 Cross-play";
        CHECK(!room.Take(room.Wait().generation, {}).generation && !owned);
        session.peer = "Robin \xC2\xB7 Cross-play";
        CHECK(room.Take(room.Wait().generation, {}).generation && owned);
        Online::Rooms::Snapshot first;
        CHECK(room.Snapshot(first) && first.view);
        CHECK(first.view->slots[host ? 1 : 0].player->name == "Robin");
        CHECK(session.peer == "Robin \xC2\xB7 Cross-play");
        CHECK(RoomDisplayName("Osprey") == "Osprey");
        CHECK(RoomDisplayName("Robin \xC2\xB7 Club") == "Robin \xC2\xB7 Club");
        CHECK(first.view->slots[host ? 0 : 1].player->name == "Blue");
        room.Close();
      }
      return 0;
    }
    CHECK(std::string_view(argv[1]) == "--back");
    uint32_t edge = 0;
    const auto button = [&](uint32_t addr) { return addr == edge ? 0x200u : 0u; };
    CHECK(!room.Back());
    CHECK(room.Join("YKFB"));
    session.peer = "Red";
    CHECK(room.Take(room.Wait().generation, {}).generation && owned);
    edge = 0x1000 + 0x244 + 8;  // held B
    CHECK(!RoomBackPressed(button, 0x1000));
    session.driver = OmcKit::DriverState::Playing;
    CHECK(!room.Back() && owned);
    session.driver = OmcKit::DriverState::Choosing;
    edge = 0x1000 + 0x244 + 7 * 0x40 + 12;
    CHECK(RoomBackPressed(button, 0x1000) && room.Back());
    CHECK(!room.Playing() && !owned && !room.Back());
    CHECK(room.Join("YFQB"));
    return 0;
  }
  using namespace Online::Rooms;
  using OmcKit::PPOM::SharedRooms;
  View host;
  host.code = "KFQB";
  host.you = host.host = 1;
  host.slots[0].open = host.slots[1].open = true;
  host.slots[0].player.emplace();
  host.ruleset.name = "P+ default";
  host.rules.emplace().hazard_stages = {31};
  CHECK(SharedRooms::Eligible(host));
  View moved = host;
  moved.slots[1].open = false;
  moved.slots[2].open = true;
  CHECK(SharedRooms::Eligible(moved));
  auto excluded = [&](auto change) {
    View other = host;
    change(other);
    CHECK(!SharedRooms::Eligible(other));
  };
  excluded([](View& v) { v.slots[2].open = true; });
  excluded([](View& v) { v.teams = true; });
  excluded([](View& v) { v.twos = true; });
  excluded([](View& v) { v.mode = Mode::Ffa; });
  excluded([](View& v) { v.ruleset.name = "Custom"; });
  excluded([](View& v) { v.slots[1].open = false; });
  excluded([](View& v) { v.rules->stocks = 2; });
  excluded([](View& v) { v.ruleset.best_of = 3; });
  excluded([](View& v) { v.invite = true; });
  excluded([](View& v) { v.slots[0].player->watching = true; });
  excluded([](View& v) { v.slots[0].player->sitting_out = true; });

  SharedRooms room;
  for (int i = 0; i < 200; ++i)
    CHECK(!room.Poll(true));
  CHECK(capability_checks == 0);
  CheckLocal(moved);
  for (const auto* finish : {"ok", "timeout", "no_room"})
    CheckBusy(host, finish);
  private_tickets = false;
  room.NativeState(host, true);
  room.Poll(true);
  CHECK(!room.Hosting() && !room.Join("YKFB"));
  private_tickets = true;
  room.NativeState(host, true);
  room.Poll(false);
  CHECK(!room.Hosting() && !room.Join("YKFB"));
  room.Poll(true);
  const auto first = room.Wait().generation;
  CHECK(first && room.Hosting());
  View full = host;
  full.slots[1].player.emplace();
  room.NativeState(full, false);
  CHECK(!room.Hosting() && !room.Take(first, full).generation && !owned);
  room.NativeState(host, false);
  room.Poll(true);
  const auto next = room.Wait().generation;
  CHECK(next && next != first && !room.Take(first, host).generation);
  room.NativeLeft();
  CHECK(!room.Take(next, host).generation && !owned);
  room.NativeState(host, false);  // inherited
  room.Poll(true);
  CHECK(!room.Hosting());
  room.NativeState(host, true);
  room.Poll(true);
  session.phase = OmcKitMenu::Phase::Connected;
  session.host = true;
  session.local_name = "Blue";
  session.peer = "Red";
  CHECK(room.Take(room.Wait().generation, host).generation && owned);
  Snapshot snap;
  CHECK(room.Snapshot(snap) && snap.game_active && snap.view->you == 1);
  CHECK(snap.view->slots[1].player->name == "Red" && !snap.view->slots[2].open);
  session.peer_locked = true;
  CHECK(room.Snapshot(snap) && snap.view->slots[1].player->ready);
  session.peer_locked = false;
  session.setup = Gprb::Session::Lobby{.game = 2, .stage_pickers = 2};
  CHECK(room.Snapshot(snap) && snap.game == 1 && snap.pickers == 2);
  CHECK(!snap.view->slots[1].player->ready);
  session.setup.reset();
  room.Close();
  CHECK(!owned);

  for (const auto* code : {"missing_fingerprint", "unsupported_version", "build_mismatch", "update_required"})
  {
    pending = true;
    room.NativeState(host, true);
    CHECK(!room.Poll(true) && room.Hosting());
    pending = false;
    outcome.reason = code;
    CHECK(!room.Poll(true) && !room.Hosting() && !room.Wait().generation);
    room.NativeState(host, false);
    CHECK(!room.Poll(true) && !room.Hosting());
    CHECK(room.Join("YKFB"));
    CHECK(std::string_view(room.Poll(true)) == OmcKit::PPOM::BuildRefusal(code));
    room.Close();
  }
  {
    // YouGame refuses the host: its line shows once in the lobby, which stays open and is asked again.
    using namespace std::chrono_literals;
    SharedRooms hosting;
    const auto tick = [&](auto elapsed) {
      return hosting.Poll(true, &host, false, 1, OmcKit::PPOM::RoomSearch::Clock::time_point{} + elapsed);
    };
    const auto text = [&] {
      Snapshot lobby;
      lobby.phase = Phase::In;
      lobby.view = host;
      lobby.text = "Waiting for players";
      CHECK(hosting.Snapshot(lobby) && !lobby.error && lobby.view->code == host.code);
      return lobby.text;
    };
    pending = true;
    hosting.NativeState(host, true);
    CHECK(!tick(0s) && text() == "Waiting for players");
    pending = false;
    outcome = {};
    outcome.room_notice = "Sign in to play this mode.";
    CHECK(std::string_view(tick(0s)) == "Sign in to play this mode." && text() == "Sign in to play this mode.");
    pending = true;
    CHECK(!tick(2s) && hosting.Wait().generation && text() == "Sign in to play this mode.");
    pending = false;
    CHECK(!tick(3s) && text() == "Sign in to play this mode.");
    pending = true;
    tick(7s);
    hosted_room = "abc123def456";
    CHECK(!tick(8s) && text() == "Waiting for players");
    hosted_room.clear();
    hosting.Close();
    outcome = {};
  }
  pending = true;
  CHECK(room.Join("YBCF"));
  pending = false;
  outcome.room_notice = "Try joining again later.";
  CHECK(std::string_view(room.Poll(true)) == "Try joining again later.");
  outcome = {};
  Snapshot normal;
  CHECK(room.Snapshot(normal) && !normal.error && normal.text == "Try joining again later.");
  room.Close();
  for (const auto& fixture : room_refusals)
  {
    pending = true;
    CHECK(room.Join("YBCF"));
    Snapshot joining;
    CHECK(room.Snapshot(joining) && joining.phase == Phase::Joining && !joining.error);
    pending = false;
    outcome.reason = fixture.code;
    CHECK(std::string_view(room.Poll(true)) == fixture.line);
    Snapshot notice;
    CHECK(room.Snapshot(notice) && notice.phase == Phase::None && !notice.error);
    CHECK(notice.text == fixture.line && !room.Wait().generation);
    room.Close();
    Snapshot cleared;
    CHECK(room.Snapshot(cleared) && cleared.text.empty());
  }
  CHECK(room.Join("YKFB"));
  pending = false;
  outcome.reason = "room_full";
  CHECK(std::string_view(room.Poll(true)) == "This room is full.");
  pending = true;
  CHECK(room.Join("YKFB"));
  session.host = false;
  CHECK(room.Take(room.Wait().generation, {}).generation && owned);
  CHECK(room.Snapshot(snap) && snap.view->you == 2 && snap.view->code == "YKFB");
  session.phase = OmcKitMenu::Phase::Idle;
  CHECK(!room.Snapshot(snap) && !owned && !room.Playing());
}
