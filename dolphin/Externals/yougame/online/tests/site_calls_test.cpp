// Offline site transport and page parity. No platform or real player session.
#include "host_fixture.hpp"
#include <cassert>
#include <iostream>
using namespace ygonline;
using V = json::Value;

namespace {
const std::string cup = "00000000-0000-4000-8000-0000000000aa";
const std::string at = "/api/tournaments/" + cup;
const std::string base = "https://staging.yougame.co";
const std::string view = R"({"cup":{"id":"cup"},"seat":{"room":"abcdef","match":"m1","private":true}})";
const std::string watch = R"({"url":"https://rooms.example","room":"abcdef","ticket":"fake","watch":"/watch/abcdef","player":{"id":"p","name":"A","other":1},"extra":1})";
const std::string card = R"({"id":")" + cup + R"(","code":"abcdef","created_at":"2027-01-15T08:00:10Z","expires_at":"2027-01-15T09:00:00+00:00","game":{"slug":"sumo"},"from":{"username":"bo","id":"private"},"mode":"race"})";
const std::string list = R"({"invites":[)" + card + R"(,{"id":"unrelated","game":{"slug":"elsewhere"}}]})";
const std::string mine = R"({"cups":[{"id":")" + cup + R"(","status":"open","startsAt":"2027-01-15T08:05:06.000+00:00","checkIn":{"minutes":5},"you":{"joined":true,"checkedIn":false}}]})";

struct Fake : Site {
  bool expire = false, holdPatch = false;
  std::function<void(HttpReply)> patch;
  int refreshes = 0;
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    if (r.url == base + "/oauth/token") {
      ++refreshes;
      return done({200, Object().str("access_token", std::to_string(refreshes)).str("refresh_token", "stub").text()});
    }
    if (expire) { expire = false; asked.push_back(r); return done({401, "{}"}); }
    if (r.method == "PATCH" && holdPatch) { asked.push_back(r); patch = std::move(done); return; }
    if (r.method == "PATCH") { asked.push_back(r); return done({200, R"({"ok":true})"}); }
    Site::http(std::move(r), std::move(done));
  }
};
struct Run {
  Clock loop;
  Fake site;
  V reply;
  std::vector<V> events;
  Host host;
  Run(bool signedIn = true) : host(loop, site, true, [this](const std::string& line) {
    const V v = json::parseLoose(line.substr(3)).value();
    if (v.get("push")) events.push_back(*v.get("push")); else reply = v;
  }) {
    site.replies["/api/native/builds/by-file"] = {200, R"({"build_id":"main"})"};
    if (signedIn) site.secrets[base + "/sumo"] = R"({"refresh":"stub","client":"test","id":"u-a","name":"Ada"})";
    host.line(R"(yg {"id":1,"type":"hello","game":"sumo"})");
  }
  V ask(const std::string& type, const std::string& fields = "{}") {
    const auto params = json::parse(fields).value();
    Object frame;
    frame.num("id", 99).str("type", type).str("slug", "other");
    for (const auto& [key, value] : params.object) frame.raw(key, dump(value));
    reply = {};
    host.line("yg " + frame.text());
    return reply;
  }
};

void calls(bool compare) {
  Run run;
  const auto check = [&](std::string type, std::string fields, std::string method, std::string path,
                         std::string body, std::string response, std::string result = "") {
    run.site.replies[path.substr(0, path.find('?'))] = {200, response};
    const auto answer = run.ask(type, fields);
    assert(answer.flag("ok") == true && answer.get("result"));
    const auto& r = run.site.asked.back();
    assert(r.method == method && r.url == base + path && !r.bearer.empty() && r.body == body);
    assert(dump(*answer.get("result")) == (result.empty() ? response : result));
    if (compare)
      std::cout << Object().str("type", type).raw("fields", fields).str("method", method).str("path", path)
          .str("body", body).raw("response", response).raw("result", dump(*answer.get("result"))).text() << "\n";
  };
  const auto id = Object().str("cup", cup).text();
  check("tournamentsList", R"({"state":"open"})", "GET", "/api/tournaments/game?slug=sumo&part=list&state=open", "", R"({"cups":[]})");
  check("tournamentsMine", "{}", "GET", "/api/tournaments/game?slug=sumo&part=mine", "", mine);
  check("tournamentsGet", id, "GET", at + "?for=game&slug=sumo", "", view, R"({"id":"cup"})");
  check("tournamentsJoin", Object().str("cup", cup).str("notice", "1+2").text(), "POST", at,
        R"({"action":"join","slug":"sumo","notice":"1+2"})", R"({"other":1})", R"({"ok":true})");
  check("tournamentsLeave", id, "POST", at, R"({"action":"leave","slug":"sumo"})", "{}", R"({"ok":true})");
  check("tournamentsCheckIn", id, "POST", at, R"({"action":"checkin","slug":"sumo"})", R"({"checkedIn":true})");
  check("tournamentsPlay", id, "GET", at + "?for=game&slug=sumo", "", view, R"({"room":"abcdef","match":"m1"})");
  check("liveWatch", R"({"room":"abcdef"})", "POST", "/api/multiplayer/ticket", R"({"slug":"sumo","watch":"abcdef"})", watch,
        R"({"url":"https://rooms.example","ticket":"fake","room":"abcdef","watch":"/watch/abcdef","player":{"id":"p","name":"A"}})");
  check("friendsLive", "{}", "GET", "/api/friends/live?slug=sumo", "", R"({"matches":[]})");
  check("friendsList", "{}", "GET", "/api/games/sumo/social?part=friends", "", R"({"friends":[]})");
  check("friendsLobbies", "{}", "GET", "/api/friends/lobbies?slug=sumo", "", R"({"lobbies":[]})");
  check("mpRank", "{}", "GET", "/api/multiplayer/rank?slug=sumo&mode=default&self=1", "", R"({"rank":3})");
  check("mpRank", R"({"standing":true,"history":true})", "GET", "/api/multiplayer/rank?slug=sumo&history=1", "", R"({"me":null,"more":1})", R"({"me":null})");
  const std::string chat = "/api/games/sumo/chat";
  check("gameChat", R"({"after":"2027-01-15T08:00:01+00:00"})", "GET", chat + "?after=2027-01-15T08%3A00%3A01%2B00%3A00", "", R"({"messages":[],"live":true})", R"({"messages":[]})");
  check("gameChatSend", R"({"body":"hey"})", "POST", chat, R"({"body":"hey"})", R"({"message":null})");
  check("gameChatDelete", Object().str("message", cup).text(), "DELETE", chat + "?message=" + cup, "", R"({"ok":true})");
  check("gameChatMute", R"({"username":"bo","minutes":0})", "POST", chat + "/mutes", R"({"username":"bo","minutes":0})", R"({"muted":null})");
  check("gameChatMutes", "{}", "GET", chat + "/mutes", "", R"({"muted":[]})");
  const std::string path = "/api/multiplayer/invites";
  check("invitesList", "{}", "GET", path, "", list, R"({"invites":[{"id":")" + cup +
    R"(","from":{"username":"bo","name":"bo"},"sentAt":"2027-01-15T08:00:10Z","kind":"friends","room":"abcdef","mode":"race"}]})");
  const auto invite = Object().str("invite", cup).text();
  check("invitesAccept", invite, "PATCH", path, Object().str("id", cup).str("status", "accepted").text(), list, R"({"room":"abcdef"})");
  check("invitesDecline", invite, "PATCH", path, Object().str("id", cup).str("status", "dismissed").text(), list, "{}");
  run.site.replies[path] = {200, R"({"invites":[]})"};
  assert(run.ask("invitesDecline", invite).str("code") == "gone" && run.site.asked.back().method == "GET");

  run.site.replies[at] = {409, R"({"code":"window_closed","error":"Closed"})"};
  assert(run.ask("tournamentsCheckIn", id).str("code") == "window_closed");
  run.site.replies[at] = {200, R"({"seat":null})"};
  assert(run.ask("tournamentsPlay", id).str("code") == "no_match");
  run.site.expire = true;
  const auto count = run.site.asked.size();
  run.site.replies[at] = {200, view};
  assert(run.ask("tournamentsGet", id).flag("ok") == true);
  assert(run.site.refreshes == 2 && run.site.asked.size() == count + 2);
  assert(run.site.asked[count].bearer != run.site.asked.back().bearer);
  run.site.replies[at] = {401, "{}"};
  assert(run.ask("tournamentsGet", id).str("code") == "signedOut" && run.site.refreshes == 3);
  const auto before = run.site.asked.size();
  assert(run.ask("tournamentsGet", R"({"cup":"../other"})").str("code") == "bad_request");
  for (auto type : {"charge", "tournamentsSpectate", "tournamentsReplays", "tournamentsCheer", "tournamentsChat",
                    "profileGet", "playerBlock", "playerReport", "notificationsList", "presenceSet"})
    assert(run.ask(type).str("code") == "notYet");
  assert(before == run.site.asked.size());
}
void boundedFields() {
  Run run;
  run.site.replies["/api/native/builds/by-file"] = {200, R"({"build_id":"test","branch_id":"b","test_build":true})"};
  assert(run.ask("gameChatMute").str("code") == "test_build");
  assert(run.ask("friendsLive").str("code") == "test_build");
  run.site.replies["/api/games/sumo/chat"] = {200, "{}"};
  run.ask("gameChatDelete", Object().str("message", cup).flag("own", false).text());
  assert(run.site.asked.back().url == base + "/api/games/sumo/chat?message=" + cup + "&own=1");
  const auto count = run.site.asked.size();
  const std::vector<std::string> bad = {"..", "../other", "sumo?x=1", "sumo#f", "%2F", "2027-01-01\r\n", std::string(81, '1')};
  for (const auto& value : bad) {
    Clock loop;
    Fake site;
    V reply;
    Host host(loop, site, true, [&](const std::string& line) { reply = json::parseLoose(line.substr(3)).value(); });
    host.line("yg " + Object().num("id", 1).str("type", "hello").str("game", value).text());
    assert(reply.str("code") == "badRequest" && site.secrets.empty() && site.asked.empty());
    for (const auto& [type, key] : std::vector<std::pair<std::string, std::string>>{
           {"tournamentsCheckIn", "cup"}, {"invitesAccept", "invite"}, {"liveWatch", "room"},
           {"mpRank", "mode"}, {"gameChat", "before"}, {"gameChat", "after"}, {"gameChatDelete", "message"}})
      assert(run.ask(type, Object().str(key, value).text()).flag("ok") == false);
  }
  assert(run.site.asked.size() == count);
  run.site.replies[at] = {200, "{}"};
  run.ask("tournamentsCheckIn", Object().str("cup", cup).str("match", "../other").str("action", "award")
    .str("user", "other").str("limit", "999").text());
  assert(run.site.asked.back().url == base + at && run.site.asked.back().body == R"({"action":"checkin","slug":"sumo"})");
  Run late;
  late.site.slow = true;
  late.ask("mpRank");
  late.site.slow = false;
  late.ask("signOut");
  late.site.answer();
  assert(late.reply.str("code") == "signedOut");
}
void refusals() {
  Run run;
  for (const auto& [code, action] : std::map<std::string, std::string>{
         {"not_open", "Check the bracket"}, {"window_closed", "Check the time"},
         {"not_joined", "Join before"}, {"unexpected", "Refresh the page"}}) {
    run.site.replies[at] = {409, Object().str("error", "Unavailable").str("code", code).text()};
    const auto reply = run.ask("tournamentsCheckIn", Object().str("cup", cup).text());
    assert(reply.str("code") == code && reply.str("error")->find(action) != std::string::npos);
  }
  run.site.replies[at] = {429, R"({"error":"Wait","retryAfter":7})"};
  const auto limit = run.ask("tournamentsJoin", Object().str("cup", cup).text());
  assert(limit.str("code") == "limit" && limit.integer("retryAfter", 1, 10) == 7);
  assert(limit.str("error")->find("try again") != std::string::npos);
}
void rankBuild() {
  Run run;
  run.site.replies["/api/native/builds/by-file"] = {200, R"({"build_id":"mac","branch_id":"branch","test_build":true})"};
  run.site.replies["/api/multiplayer/rank"] = {200, R"({"me":null})"};
  assert(run.ask("mpRank", R"({"branch":"other","build":"other","history":true})").flag("ok") == true);
  assert(run.site.asked.size() == 2 && run.site.asked[0].url.find("by-file?slug=sumo&") != std::string::npos);
  assert(run.site.asked.back().url == base + "/api/multiplayer/rank?slug=sumo&mode=default&self=1&branch=branch&build=mac&history=1");
  assert(run.ask("mpRank", R"({"standing":true})").flag("ok") == true);
  assert(run.site.asked.size() == 3 && run.site.asked.back().url == base + "/api/multiplayer/rank?slug=sumo&branch=branch&build=mac");
}
void decideOnce() {
  Run run;
  const auto invite = Object().str("invite", cup).text();
  run.site.replies["/api/multiplayer/invites"] = {200, list};
  run.site.slow = run.site.holdPatch = true;
  run.ask("invitesAccept", invite);
  assert(run.ask("invitesDecline", invite).str("code") == "busy" && run.site.later.size() == 1);
  run.site.answer();
  assert(run.site.patch && run.ask("invitesDecline", invite).str("code") == "busy" && run.site.asked.size() == 2);
  run.site.patch({503, "{}"});
  run.site.slow = run.site.holdPatch = false;
  assert(run.ask("invitesDecline", invite).flag("ok") == true);
}
void burst() {
  Run run;
  auto& chat = run.site.replies["/api/games/sumo/chat"];
  chat = {200, R"({"messages":[],"newer":"2027-01-15T08:00:01.000Z","wait":1,"live":true})"};
  run.ask("gameChat", R"({"live":true})");
  std::string lines;
  for (int i = 0; i < 80; ++i) {
    if (i) lines += ",";
    lines += Object().str("id", std::to_string(i)).text();
  }
  chat = {200, R"({"messages":[)" + lines + R"(],"newer":"2027-01-15T08:00:02.000Z","wait":1})"};
  run.loop.pass(2000);
  assert(run.events.size() == 1 && run.events.front().get("messages")->array.size() == 80);
  chat = {200, R"({"messages":[{"id":"81"}],"newer":"2027-01-15T08:00:02.010Z","wait":5})"};
  run.loop.pass(1000);
  assert(run.site.asked.back().url == base + "/api/games/sumo/chat?after=2027-01-15T08%3A00%3A07.001Z");
  assert(run.events.size() == 2 && dump(*run.events.back().get("messages")) == R"([{"id":"81"}])");
}
void historyLive() {
  Run run;
  auto& chat = run.site.replies["/api/games/sumo/chat"];
  chat = {200, R"({"messages":[],"newer":null,"wait":1,"live":true})"};
  run.ask("gameChat", R"({"before":"2027-01-01T00:00:00Z","live":true})");
  chat = {200, R"({"messages":[{"id":"old","at":1800000000999},{"id":"new","at":1800000001500}],"newer":"2027-01-15T08:00:01.500Z"})"};
  run.loop.pass(1000);
  assert(run.site.asked.back().url == base + "/api/games/sumo/chat?after=2027-01-15T08%3A00%3A01.000Z");
  assert(run.events.size() == 1 && dump(*run.events[0].get("messages")) == R"([{"id":"new","at":1800000001500}])");
}
void resubscribe() {
  Run run;
  run.site.replies["/api/tournaments/game"] = {200, R"({"cups":[]})"};
  run.ask("tournamentsMine");
  run.site.slow = true;
  run.loop.pass(15000);
  assert(run.site.later.size() == 1);
  run.site.slow = false;
  run.ask("signOut");
  run.site.replies["/oauth/device_authorization"] = {200,
    R"({"device_code":"dev","user_code":"test","verification_uri_complete":"https://staging.yougame.co/link","interval":1})"};
  run.site.replies["/api/multiplayer/code"] = {200, R"({"account":"b","name":"Bo"})"};
  assert(run.ask("signIn").flag("ok") == true);
  run.loop.pass(1000);
  assert(run.ask("tournamentsMine").flag("ok") == true);
  run.site.answer(); // The old account's poll completes after the new subscription.
  run.site.slow = false;
  const auto requests = run.site.asked.size();
  run.loop.pass(30000);
  assert(run.site.asked.size() == requests + 2);
}
void feeds() {
  Run idle;
  idle.loop.pass(61000);
  assert(idle.site.asked.empty());
  Run run;
  run.site.replies["/api/tournaments/game"] = {200, mine};
  run.site.replies["/api/multiplayer/invites"] = {200, R"({"invites":[]})"};
  run.site.replies["/api/games/sumo/chat"] = {200, R"({"messages":[{"id":"1"}],"wait":5,"newer":"2027-01-15T08:00:01+00:00","live":true})"};
  run.ask("tournamentsMine");
  run.ask("tournamentsMine");
  run.ask("invitesList");
  run.ask("gameChat", R"({"live":true})");
  assert(run.events.empty());
  run.site.replies["/api/games/sumo/chat"] = {200, R"({"messages":[{"id":"1"},{"id":"2"}],"newer":"2027-01-15T08:00:06Z","wait":15})"};
  run.site.replies["/api/multiplayer/invites"] = {200, list};
  run.loop.pass(5000);
  assert(run.events.size() == 2 && run.events[0].str("type") == "checkin" && run.events[1].str("type") == "gameChat");
  assert(run.site.asked.back().url == base + "/api/games/sumo/chat?after=2027-01-15T08%3A00%3A01%2B00%3A00");
  assert(dump(*run.events[1].get("messages")) == R"([{"id":"2"}])");
  run.loop.pass(55000);
  assert(run.events.size() == 3 && run.events.back().str("type") == "invite");
  assert(dump(run.events.back()).find("private") == std::string::npos);
  run.ask("signOut");
  const auto count = run.site.asked.size();
  run.loop.pass(61000);
  assert(count == run.site.asked.size() && run.events.size() == 5 && run.events.back().str("type") == "netReady");

  // A successful Mine that arrives after sign-out cannot leak a cup or start a poll.
  Run late;
  late.site.replies["/api/tournaments/game"] = {200, mine};
  late.site.slow = true;
  late.ask("tournamentsMine");
  late.ask("signOut");
  late.site.answer();
  late.loop.pass(60000);
  assert(late.reply.str("code") == "signedOut" && late.events.size() == 2 && late.events.front().str("type") == "signedOut" && late.events.back().str("type") == "netReady");

  Run guest(false);
  for (auto type : {"tournamentsMine", "tournamentsJoin", "tournamentsLeave", "tournamentsCheckIn", "tournamentsPlay",
                    "friendsList", "friendsLive", "friendsLobbies", "gameChatSend", "gameChatDelete", "gameChatMute",
                    "gameChatMutes", "invitesList", "invitesAccept", "invitesDecline"})
    assert(guest.ask(type).str("code") == "signedOut");
  assert(guest.site.asked.empty());
  guest.site.replies["/api/tournaments/game"] = {200, R"({"cups":[]})"};
  assert(guest.ask("tournamentsList").flag("ok") == true && guest.site.asked.back().bearer.empty());
}
}
int main(int argc, char**) {
  calls(argc > 1);
  boundedFields();
  refusals();
  rankBuild();
  decideOnce();
  burst();
  historyLive();
  resubscribe();
  feeds();
  if (argc == 1) std::cout << "Site call tests passed\n";
}
