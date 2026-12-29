// host.cpp against a fake site: signing in, the kept sign-in, a ticket, refusals.
// Built and run by tests/run.sh.
#include <cstdio>
#include <cstdlib>
#include <map>
#include <fstream>

#include "agent_test.hpp"
#include "host.hpp"

using namespace ygonline;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

#include "host_fixture.hpp"

static HttpReply reply(int status, const char* body) { HttpReply r; r.status = status; r.body = body; return r; }

int main() {
  {
    std::ifstream stream("tests/session-store.json");
    std::string bytes; std::getline(stream, bytes);
    const auto vector = yglink::json::parse(bytes);
    CHECK(vector);
    const auto key = vector->str("key").value();
    CHECK(vector->str("file") == sha256Hex(key).substr(0, 32));
    CHECK(vector->str("target") == "YouGame:" + key);
    CHECK(vector->str("mutex") == "Local\\YouGame:" + key);
    Clock clock;
    Site store;
    std::string lines;
    Host running(clock, store, true, [&](const std::string& line) { lines += line; });
    const auto hello = R"(yg {"id":1,"type":"hello","game":"sky-game"})";
    // Opening a pool before the first hello must also start the watcher.
    running.poolCall("sky-game", {}, nullptr, [](Answer) {});
    running.line(hello);
    auto writer = store.lock(key);
    store.secrets[key] = dump(*vector->get("session"));
    store.secrets[key+"/launcher"] = Object().str("owner","launcher").str("hash",sha256Hex("fixture")).text();
    lines.clear();
    clock.pass(2500);
    CHECK(lines.empty());
    writer.reset();
    clock.pass(2500);
    CHECK(lines.find(R"({"type":"signedIn"})") != std::string::npos);
    running.line(hello);
    CHECK(lines.find(R"("name":"Sky")") != std::string::npos && store.opened.empty());
    store.replies["/oauth/token#refresh"] = reply(200,R"({"access_token":"access","refresh_token":"next"})");
    store.failSave = true;
    running.line(R"(yg {"id":2,"type":"replayList"})");
    clock.pass(4500);
    CHECK(store.secrets[key].find("fixture") != std::string::npos);
    CHECK(store.secrets[key+"/launcher"].find(sha256Hex("fixture")) != std::string::npos);
    store.failSave = false;
    const int refused = store.reads;
    clock.pass(60000);
    CHECK(store.reads == refused);
    running.line(hello);
    CHECK(store.secrets[key+"/launcher"].find(sha256Hex("next")) != std::string::npos);
    auto expected = dump(*vector->get("session"));
    expected.replace(expected.find("fixture"),7,"next");
    CHECK(store.secrets[key] == expected);
    store.secrets[key].clear();
    clock.pass(2500);
    CHECK(lines.find(R"({"type":"signedOut"})") != std::string::npos);
    CHECK(lines.rfind("netReady") > lines.rfind("signedOut") && lines.rfind("netReady") != std::string::npos);
    running.end();

    // Recovery inside adopt() must use the rotated token, not the snapshot
    // read just before retrying the write.
    Site retry;
    retry.secrets[key] = dump(*vector->get("session"));
    retry.replies = store.replies;
    Host second(clock, retry, true, [](const auto&) {});
    second.line(hello);
    retry.failSave = true;
    second.line(R"(yg {"id":2,"type":"replayList"})");
    clock.pass(500);
    retry.failSave = false;
    clock.pass(60000);
    second.line(R"(yg {"id":3,"type":"signOut"})");
    clock.pass(500);
    CHECK(!retry.asked.empty() && retry.asked.back().body.find("token=next") != std::string::npos);
    CHECK(retry.secrets[key].empty());
    second.end();
  }
  Clock loop;
  Site site;
  std::string said;
  const auto say = [&](const std::string& line) { said += line; };
  const auto has = [&](const char* part) { return said.find(part) != std::string::npos; };
  const char* HELLO = "yg {\"id\":1,\"type\":\"hello\",\"game\":\"smash\",\"version\":\" 1.0.5-omc.2 \"}\n";
  const char* TICKET = "yg {\"id\":9,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"ranked\":false,\"lobby\":{\"version\":1}}\n";
  const std::string SEAT = "yg " + Object().num("id", 20).str("type", "playerSeat").str("profile", "toy@0").str("session", std::string(64, 'a')).text();
  {
    Host host(loop, site, true, say);
    host.line(R"(yg {"id":90,"type":"matchFailed","reason":"peer_no"})");
    host.line(R"(yg {"id":91,"type":"replayDrain"})");
    CHECK(has(R"("re":90,"ok":true)") && has(R"("re":91,"ok":true)") && site.asked.empty());
    CHECK(said.find("\"re\":90") < said.find("\"re\":91"));
    said.clear();
    host.line(HELLO);
    CHECK(has("\"re\":1,\"ok\":true") && has("\"signedIn\":false") && has("\"player\":null") && has("\"netBroker\":{"));
    said.clear();
    host.line(R"(yg {"id":31,"type":"replayList"})");
    CHECK(has("\"code\":\"signedOut\"") && site.asked.empty());
    said.clear();
    host.line(TICKET);
    CHECK(has("\"code\":\"signedOut\"") && site.asked.empty());
    said.clear();
    host.line(SEAT);
    CHECK(has("\"delegation\":") && has("\"notAfter\":") && !has("\"voucher\":") && site.asked.empty());
    CHECK(!site.secrets["https://staging.yougame.co/player/smash/toy@0/guest"].empty());

    // A signed result needs no account. It's tried again when the site is busy, and refused when it isn't one.
    said.clear();
    host.line("yg {\"id\":21,\"type\":\"matchReceipt\",\"receipt\":\"zz\"}\n");
    CHECK(has("\"code\":\"badRequest\"") && site.asked.empty());
    site.replies["/api/results/receipts"] = reply(503, "");
    said.clear();
    host.line("yg {\"id\":22,\"type\":\"matchReceipt\",\"receipt\":\"00ff41\"}\n");
    CHECK(has("\"code\":\"unavailable\"") && site.asked.size() == 1 && site.asked[0].body == std::string("\0\xff\x41", 3) && site.asked[0].bearer.empty());
    CHECK(site.receiptFiles.size() == 2); // index and one payload
    site.replies["/api/results/receipts"] = reply(201, R"({"ok":true})");
    loop.pass(31'000);
    CHECK(site.receiptFiles.empty() && site.asked.size() == 2);
    site.replies["/api/results/receipts"] = reply(400, R"({"error":"no"})");
    said.clear();
    host.line("yg {\"id\":23,\"type\":\"matchReceipt\",\"receipt\":\"00\"}\n");
    CHECK(has("\"code\":\"badRequest\"") && site.asked.size() == 3);
    site.asked.clear();

    // Signing in opens the site's own page once, and the game hears when it's done.
    site.replies["/oauth/game-client"] = reply(200, R"({"client_id":"game-1"})");
    site.replies["/oauth/device_authorization"] = reply(200,
        R"({"device_code":"dev","user_code":"AB-CD","verification_uri":"https://staging.yougame.co/link","verification_uri_complete":"https://staging.yougame.co/link?code=AB-CD","expires_in":600,"interval":5})");
    site.replies["/oauth/token#code"] = reply(400, R"({"error":"authorization_pending"})");
    said.clear();
    host.line("yg {\"id\":2,\"type\":\"signIn\"}\n");
    CHECK(has(R"("opened":true,"where":"browser","code":{"user_code")") && site.opened.size() == 1);
    host.line("yg {\"id\":3,\"type\":\"signIn\"}\n");
    CHECK(site.opened.size() == 2 && site.opened[0] == site.opened[1]);
    loop.pass(12000);
    CHECK(!has("signedIn"));
    site.replies["/oauth/token#code"] = reply(200, R"({"access_token":"a1","refresh_token":"r1","expires_in":3600})");
    site.replies["/api/multiplayer/code"] = reply(200, R"({"account":"42","name":"Ada"})");
    const std::string slot = "https://staging.yougame.co/smash";
    auto busy = site.lock(slot);
    loop.pass(6000);
    CHECK(!has("signInFailed") && site.secrets[slot].empty());
    busy.reset();
    loop.pass(500);
    CHECK(site.secrets[slot].find("u-42") != std::string::npos && site.opened.size() == 2);
    CHECK(has("{\"push\":{\"type\":\"signedIn\"}}") && has("netReady"));
    said.clear();
    host.line(HELLO);
    CHECK(has("\"signedIn\":true") && has(R"("id":"u-42","name":"Ada")"));

    // A launcher can sign in while the device page is open. A refused read must not replace its record.
    {
      Clock clock;
      Site other;
      other.replies = site.replies;
      Host game(clock, other, true, [](const auto&) {});
      game.line(HELLO);
      game.line(R"(yg {"id":2,"type":"signIn"})");
      const auto saved = other.secrets[slot] = R"({"refresh":"other","id":"u-7"})";
      other.unread = true;
      const int before = other.reads;
      clock.pass(16000);
      CHECK(other.reads == before + 1 && !other.saves);
      CHECK(other.asked.size() >= 4 && other.secrets[slot] == saved);
      game.end();
    }

    // Opening a page after a refused read must not make the account look empty.
    {
      Clock clock;
      Site other;
      other.replies = site.replies;
      other.unread = true;
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      game.line(R"(yg {"id":2,"type":"signIn"})");
      CHECK(other.opened.size() == 1);
      events.clear();
      game.line(HELLO);
      CHECK(events.find(R"("storeUnread":true)") != std::string::npos && other.reads == 1);
      CHECK(!other.saves);
      game.end();
    }

    // Once the slot opens, a refused write never leads to another device save.
    {
      Clock clock;
      Site other;
      other.replies = site.replies;
      other.failSave = true;
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      game.line(R"(yg {"id":2,"type":"signIn"})");
      clock.pass(80000);
      CHECK(other.saves == 1 && other.secrets[slot].empty());
      game.line(HELLO);
      CHECK(events.find(R"("signedIn":true)") != std::string::npos && other.saves == 1);
      game.end();
    }

    // Only the player's explicit approval can replace the same damaged record.
    for (int change = 0; change < 4; ++change) {
      Clock clock;
      Site other;
      other.replies = site.replies;
      other.secrets[slot] = "incomplete";
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      CHECK(events.find(R"("storeDamaged":true)") != std::string::npos);
      game.line(R"(yg {"id":2,"type":"signIn"})");
      CHECK(events.find("damaged_sign_in") != std::string::npos && other.opened.empty() && !other.saves);
      game.line(R"(yg {"id":3,"type":"signIn","replaceDamaged":true})");
      CHECK(other.opened.size() == 1 && !other.saves);
      if (change == 1) other.secrets[slot] = "different";
      if (change == 2) other.secrets[slot] = site.secrets[slot];
      if (change == 3) other.unread = true;
      const auto before = other.secrets[slot];
      clock.pass(16000);
      if (change) CHECK(other.secrets[slot] == before && !other.saves);
      else {
        CHECK(other.secrets[slot].find("u-42") != std::string::npos);
        game.end();
        Host next(clock, other, true, [&](const auto& line) { events = line; });
        next.line(HELLO);
        CHECK(events.find(R"("signedIn":true)") != std::string::npos);
        next.end();
        continue;
      }
      game.end();
    }

    // A custom button may cancel before the page opens or during the poll.
    for (bool opening : {false, true}) {
      Clock clock;
      Site other;
      other.replies = site.replies;
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      other.slow = opening;
      game.line(R"(yg {"id":2,"type":"signIn"})");
      other.slow = true;
      if (!opening) clock.pass(5500);
      CHECK(!other.later.empty());
      events.clear();
      game.line(R"(yg {"id":3,"type":"cancelSignIn"})");
      CHECK(events.find(R"("re":3,"ok":true,"result":{"cancelled":true})") != std::string::npos);
      game.line(R"(yg {"id":4,"type":"cancelSignIn"})");
      CHECK(events.find(R"("cancelled":false)") != std::string::npos);
      other.answer();
      other.slow = false;
      clock.pass(10000);
      CHECK(other.opened.size() == (opening ? 0u : 1u) && other.secrets[slot].empty());
      CHECK(events.find("signedIn") == std::string::npos);
      if (opening) CHECK(events.find(R"("code":"declined")") != std::string::npos);
      game.line(R"(yg {"id":5,"type":"signIn"})");
      clock.pass(6000);
      CHECK(events.find("signedIn") != std::string::npos && !other.secrets[slot].empty());
      events.clear();
      game.line(R"(yg {"id":6,"type":"cancelSignIn"})");
      CHECK(events.find(R"("cancelled":false)") != std::string::npos && !other.secrets[slot].empty());
      game.end();
    }

    // A longer hold cannot discard approval or overwrite a concurrent sign-in.
    for (bool timeout : {false, true}) {
      Clock clock;
      Site other;
      other.replies = site.replies;
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      game.line(R"(yg {"id":2,"type":"signIn"})");
      auto held = other.lock(slot);
      clock.pass(timeout ? 16000 : 5500);
      if (!timeout) other.secrets[slot] = R"({"refresh":"other","id":"u-7"})";
      held.reset();
      clock.pass(3000);
      game.line(HELLO);
      CHECK(events.find("u-42") != std::string::npos && events.find("signInFailed") == std::string::npos);
      CHECK(timeout ? other.secrets[slot].empty() : other.secrets[slot].find("other") != std::string::npos);
      game.end();
    }

    {
      Clock clock;
      Site other;
      other.replies = site.replies;
      other.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"main"})");
      other.secrets[slot] = site.secrets[slot];
      const std::string player = "https://staging.yougame.co/player/smash/toy@0/42";
      other.secrets[player] = "incomplete";
      // No refresh response: getting the account voucher takes one offline retry.
      other.replies.erase("/oauth/token#refresh");
      std::string events;
      Host game(clock, other, true, [&](const auto& line) { events += line; });
      game.line(HELLO);
      game.line(SEAT);
      CHECK(events.find("damaged_player_key") != std::string::npos);
      game.line(R"(yg {"id":3,"type":"repairPlayerKey","profile":"toy@0","seat":0})");
      CHECK(other.secrets[player] == "incomplete" && events.find("badRequest") != std::string::npos);
      events.clear();
      game.line(R"(yg {"id":4,"type":"repairPlayerKey","profile":"toy@0","seat":0,"confirmed":true})");
      CHECK(events.find(R"("ok":true)") != std::string::npos && other.secrets[player].size() == 64);
      const auto saved = other.secrets[player];
      events.clear();
      game.line(SEAT);
      CHECK(events.find(R"("re":20)") == std::string::npos);
      clock.pass(1000);
      CHECK(events.find(R"("re":20,"ok":true)") != std::string::npos);
      CHECK(events.find(R"("delegation":)") != std::string::npos);
      CHECK(other.secrets[player] == saved);
      CHECK(!other.secrets.count("https://staging.yougame.co/player/smash/toy@0/guest"));
      clock.pass(2000);  // The three-second seat deadline must not answer twice.
      CHECK(events.find(R"("re":20)") == events.rfind(R"("re":20)"));
      game.end();
    }

    // Only the slug from hello, and the same player's sign-in on both metadata and body.
    site.replies["/api/replays"] = reply(200, R"({"replays":[{"id":"r"}],"quota":100})");
    said.clear();
    host.line(R"(yg {"id":32,"type":"replayList","slug":"other"})");
    CHECK(has(R"("replays":[{"id":"r"}])") && has(R"("quota":100)") && !site.asked.back().bearer.empty());
    CHECK(site.asked.back().url == "https://staging.yougame.co/api/replays?slug=smash&list=1");
    site.replies["/api/replays"] = reply(200, R"({"id":"r&x","kind":"input","replay":{"events":[]}})");
    said.clear();
    host.line(R"(yg {"id":33,"type":"replayRead","replayId":"r&x"})");
    CHECK(has(R"("replay":{"events":[]})") && site.asked.back().url.find("?slug=smash&id=r%26x") != std::string::npos);
    site.replies["/api/replays"] = reply(200, R"({"id":"r","kind":"file","encoding":"identity","bytes":2})");
    site.replies["/api/replays/body"] = reply(200, "");
    site.replies["/api/replays/body"].body = std::string("\0\xff", 2);
    said.clear();
    host.line(R"(yg {"id":34,"type":"replayRead","replayId":"r"})");
    CHECK(has(R"("base64":"AP8=")") && !site.asked.back().bearer.empty());
    CHECK(site.asked.back().url == "https://staging.yougame.co/api/replays/body?slug=smash&id=r");
    site.replies["/api/replays/body"] = reply(404, "{}");
    said.clear();
    host.line(R"(yg {"id":35,"type":"replayRead","replayId":"r"})");
    CHECK(has(R"("code":"not_found")") && !has("base64"));
    said.clear();
    host.line(R"(yg {"id":36,"type":"replaySave"})");
    CHECK(has(R"("code":"notYet")"));
    // A copy a newer build replaced is told to update, and asked again at the next search.
    site.replies["/api/native/builds/by-file"] = reply(410, R"({"error":"Replaced build"})");
    said.clear();
    host.line(TICKET);
    CHECK(has("build_replaced") && has("out of date"));
    // The lookup names the game's version (trimmed) and this machine's system, as the app's does,
    // so the site can place a copy no build row names and the ticket route can say "update to play online".
    {
      std::string byFile;
      for (const HttpRequest& one : site.asked)
        if (one.url.find("/api/native/builds/by-file?") != std::string::npos) byFile = one.url;
      CHECK(byFile.find("&version=1.0.5-omc.2&") != std::string::npos);
      CHECK(byFile.find("&system=") != std::string::npos);
    }

    // A ticket, with what the page sends.
    site.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"b1"})");
    site.replies["/api/multiplayer/ticket"] = reply(200,
        R"({"url":"wss://rooms-staging.yougame.co/branch","ticket":"t.t.t","room":null,"queue":"casual","player":{"id":"u-42","name":"Ada"},"account":"name-of-42","secretish":1})");
    said.clear();
    host.line(TICKET);
    CHECK(has("\"ticket\":\"t.t.t\"") && has("/branch") && has("\"player\":{\"id\":\"u-42\",\"name\":\"Ada\"}") && !has("secretish"));
    CHECK(has("\"account\":\"name-of-42\""));
    const HttpRequest& r = site.asked.back();
    CHECK(r.bearer == "a1" && r.body.find(R"("native_build":"b1")") != std::string::npos && r.body.find(R"("lobby":{"version":1})") != std::string::npos);
    CHECK(r.body.find(R"("copy_version":"1.0.5-omc.2")") != std::string::npos);
    CHECK(r.body.find("omc_fingerprint") == std::string::npos);
    // The copy's omc name tag goes on the ticket (the site finds its equivalence group by it); a malformed one doesn't.
    const std::string tag(64, 'a');
    host.line("yg {\"id\":10,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"omc_fingerprint\":\"" + tag + "\"}\n");
    CHECK(site.asked.back().body.find(R"("omc_fingerprint":")" + tag + "\"") != std::string::npos);
    host.line("yg {\"id\":11,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"omc_fingerprint\":\"" + std::string(64, 'A') + "\"}\n");
    CHECK(site.asked.back().body.find("omc_fingerprint") == std::string::npos);
    // The game's own matchmaker goes on (rooms never pairs two seats with it); a malformed one doesn't.
    host.line("yg {\"id\":30,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"own_mm\":\"examplegame\"}\n");
    CHECK(site.asked.back().body.find(R"("own_mm":"examplegame")") != std::string::npos);
    host.line("yg {\"id\":31,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"own_mm\":\"Example Game\"}\n");
    CHECK(site.asked.back().body.find("own_mm") == std::string::npos);
    // Its key goes on only beside it, and only when it is well formed.
    host.line("yg {\"id\":37,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"own_mm\":\"examplegame\",\"own_mm_key\":\"start-1\"}\n");
    CHECK(site.asked.back().body.find(R"("own_mm":"examplegame","own_mm_key":"start-1")") != std::string::npos);
    for (const char* two : {R"("own_mm":"examplegame","own_mm_key":"Start 1")", R"("own_mm_key":"start-1")"}) {
      host.line(std::string(R"(yg {"id":38,"type":"mpTicket","players":2,"mode":"unranked",)") + two + "}\n");
      CHECK(site.asked.back().body.find("own_mm_key") == std::string::npos);
    }
    // A host may leave the room's code to the site. A code that is there still has to be right.
    host.line(R"(yg {"id":39,"type":"mpTicket","players":2,"mode":"unranked","create_room":true})");
    CHECK(site.asked.back().body.find(R"("create_room":true)") != std::string::npos && site.asked.back().body.find("room_code") == std::string::npos);
    for (const char* two : {R"("create_room":true,"room_code":"YKFB")", R"("create_room":true,"room_code":"")", R"("room_code":"KFQB")"}) {
      const auto before = site.asked.size();
      said.clear();
      host.line(std::string(R"(yg {"id":40,"type":"mpTicket","players":2,"mode":"unranked",)") + two + "}");
      CHECK(has("\"code\":\"bad_options\"") && site.asked.size() == before);
    }
    // A queue Find's session public key goes on too (the site signs it into the go); a malformed one doesn't.
    const std::string session(64, 'b');
    host.line("yg {\"id\":13,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"omc_session\":\"" + session + "\"}\n");
    CHECK(site.asked.back().body.find(R"("omc_session":")" + session + "\"") != std::string::npos);
    host.line("yg {\"id\":14,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"omc_session\":\"" + std::string(63, 'b') + "\"}\n");
    CHECK(site.asked.back().body.find("omc_session") == std::string::npos);
    // Preserve the exact pre-invite v1 and ranked OMC0 POST bytes, including the broker's metadata.
    const std::string prefix = R"({"slug":"smash","native_build":"b1","player_id":"5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a","name":"Ada","anonymous":false,)";
    const std::string copy = R"(,"copy_version":"1.0.5-omc.2","copy_sha256":")" + tag + "\"";
    host.line(TICKET);
    CHECK(site.asked.back().body == prefix + R"("queue":"casual","players":2,"mode":"unranked","lobby":{"version":1})" + copy + "}");
    const std::string singles = R"("players":2,"mode":"singles","lobby":{"version":1,"minPlayers":2,"maxLocalPlayers":1,"compatibility":"omc-0:pplus"},"omc_fingerprint":")"
        + tag + R"(","omc_session":")" + session + "\"";
    host.line(R"(yg {"id":31,"type":"mpTicket","ranked":true,)" + singles + "}");
    CHECK(site.asked.back().body == prefix + R"("queue":"ranked",)" + singles + copy + "}");

    const std::string player(64, 'c'), signature(128, 'd');
    const auto row = Object().str("player", player).num("notAfter", 1800003600).str("delegation", signature);
    const auto lobby = Object().num("version", 1).num("minPlayers", 4).num("maxLocalPlayers", 1).str("compatibility", "omc-1:pplus-2v2");
    const auto invite = Object().num("id", 32).str("type", "mpTicket").num("players", 4).flag("ranked", false)
        .str("mode", "2v2").str("room", "abcdef").str("queue", "private").num("local_players", 1)
        .num("omc_major", 1).num("omc_minor", 3).str("omc_fingerprint", tag).str("omc_session", session)
        .str("omc_player", player).str("omc_engine_release", "engine-1").str("copy_build", "Kit 1")
        .raw("lobby", Object(lobby).flag("public", true).text())
        .raw("omc_seats", "[" + Object(row).str("voucher", "local").text() + "]")
        .str("native_build", "other").str("copy_version", "other").str("omc_seed", "local")
        .str("direct", "other").str("own_mm", "other").flag("public", true).flag("extra", true).text();
    host.line("yg " + invite);
    CHECK(site.asked.back().body == prefix + R"("queue":"private","room":"abcdef","players":4,"mode":"2v2","lobby":)" +
          lobby.text() + R"(,"local_players":1,"omc_major":1,"omc_minor":3,"omc_player":")" + player +
          R"(","omc_seats":[)" + row.text() + R"(],"omc_fingerprint":")" + tag +
          R"(","omc_engine_release":"engine-1","omc_session":")" + session + "\"" +
          copy + R"(,"copy_build":"Kit 1"})");
    const auto posted = site.asked.back().body;
    auto friendInvite = invite;
    friendInvite.replace(friendInvite.find("mpTicket"), 8, "mpFriendRoom");
    said.clear();
    host.line("yg " + friendInvite);
    CHECK(has("\"re\":32,\"ok\":true") && site.asked.back().body == posted);
    // A game's own private room can be for more than two. Only rooms by code, create and Direct are for two.
    for (int players : {4, 8}) {
      const auto own = Object().num("id", 34).str("type", "mpTicket").num("players", players).str("mode", "teams")
          .str("queue", "private").str("room", "abcdefgh").raw("lobby", R"({"version":1})");
      const auto before = site.asked.size();
      host.line("yg " + own.text());
      CHECK(site.asked.size() == before + 1);
      CHECK(site.asked.back().body == prefix + R"("queue":"casual","players":)" + std::to_string(players) +
            R"(,"mode":"teams","lobby":{"version":1},"room":"abcdefgh")" + copy + "}");
      for (const auto& two : {Object().str("room", "YKFB"), Object().flag("create_room", true).str("room_code", "KFQB"),
                              Object().str("queue", "private").str("direct", "NAME#123")}) {
        auto ask = Object(two).num("id", 35).str("type", "mpTicket").num("players", players).str("mode", "teams");
        said.clear();
        host.line("yg " + ask.text());
        CHECK(has("\"code\":\"bad_options\"") && site.asked.size() == before + 1);
      }
    }
    {
      const auto before = site.asked.size();
      host.line(R"(yg {"id":36,"type":"mpTicket","players":2,"mode":"unranked","queue":"private","room":"abcdefgh"})");
      CHECK(site.asked.size() == before + 1 && site.asked.back().body.find(R"("queue":"private")") != std::string::npos);
      CHECK(site.asked.back().body.find(R"("public":false)") != std::string::npos);
      host.line(R"(yg {"id":37,"type":"mpTicket","players":2,"mode":"unranked","queue":"private","direct":"NAME#123"})");
      CHECK(site.asked.size() == before + 2 && site.asked.back().body.find(R"("queue":"private")") != std::string::npos);
      CHECK(site.asked.back().body.find(R"("visibility":"invite")") != std::string::npos);
    }
    // Invalid invites never fall back to ranked/casual, even with a missing player or queue.
    const auto asks = site.asked.size();
    for (const auto* key : {"queue", "room", "players", "mode", "omc_player", "omc_session", "omc_fingerprint",
                            "omc_major", "omc_minor", "omc_seats", "local_players", "lobby", "copy_build", "omc_engine_release"}) {
      auto bad = invite;
      bad.replace(bad.find(json::quote(key)), json::quote(key).size(), "\"missing\"");
      if (std::string(key) == "copy_build" || std::string(key) == "omc_engine_release")
        bad.insert(1, json::quote(key) + ":" + json::quote(std::string(257, 'x')) + ",");
      said.clear();
      host.line("yg " + bad);
      CHECK(has("\"code\":\"badRequest\"") && site.asked.size() == asks);
    }
    const auto casual = Object().num("id", 33).str("type", "mpTicket").num("players", 4)
        .str("mode", "2v2").str("queue", "casual").flag("ranked", false).num("omc_link", 1).num("local_players", 1)
        .str("omc_fingerprint", tag).str("omc_session", session).str("omc_player", player)
        .raw("lobby", lobby.text());
    said.clear();
    host.line("yg " + Object(casual).str("room", "abcdef").text());
    CHECK(has("\"code\":\"badRequest\"") && site.asked.size() == asks);
    auto wrong = casual.text();
    wrong.replace(wrong.find(player), player.size(), std::string(63, 'b'));
    said.clear();
    host.line("yg " + wrong);
    CHECK(has("\"code\":\"badRequest\"") && site.asked.size() == asks);
    // Only the site knows the listing's open engines. Preserve its refusal, with no second search.
    const auto accepted = site.replies["/api/multiplayer/ticket"];
    site.replies["/api/multiplayer/ticket"] = reply(400, R"({"code":"bad_omc1","error":"No single game version matches this invite."})");
    said.clear();
    host.line("yg " + invite);
    CHECK(has("No single game version matches this invite.") && site.asked.size() == asks + 1);
    // A site that names no account: the field stays missing, never filled in here.
    site.replies["/api/multiplayer/ticket"] = reply(200, R"({"url":"wss://rooms-staging.yougame.co/branch","ticket":"t.t.t"})");
    said.clear();
    host.line(TICKET);
    CHECK(has("\"ticket\":\"t.t.t\"") && !has("\"account\""));
    said.clear();
    site.replies["/api/multiplayer/ticket"] = accepted;
    host.line("yg " + casual.text());
    CHECK(has("\"code\":\"search_unavailable\""));
    site.replies["/api/multiplayer/ticket"] = reply(200, R"({"mode":"2v2","ticket":"fixture","queue":"casual","player":{"id":"alice"}})");
    said.clear();
    host.line("yg " + casual.text());
    CHECK(has("\"mode\":\"2v2\"") && has("\"ok\":true"));
    site.replies["/api/multiplayer/ticket"] = accepted;
    const auto team = json::parse(site.asked.back().body);
    CHECK(team && team->integer("omc_link", 1, 1) && team->str("queue") == "casual" && team->str("omc_player") == player && !team->get("room"));
    CHECK(!team->get("omc_seats") && !team->get("omc_major") && !team->get("omc_minor") && !team->get("party"));
    host.line(TICKET);
    // For the pool's build-pair record: this program's hash always, the game's omc HELLO name when the find gave one.
    CHECK(site.asked.back().body.find(R"("copy_sha256":")" + std::string(64, 'a') + "\"") != std::string::npos);
    CHECK(site.asked.back().body.find("copy_build") == std::string::npos);
    host.line("yg {\"id\":12,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"copy_build\":\"Your Game v1.2.3\"}\n");
    CHECK(site.asked.back().body.find(R"("copy_build":"Your Game v1.2.3")") != std::string::npos);
    host.line("yg {\"id\":13,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\",\"copy_build\":\"" + std::string(257, 'x') + "\"}\n");
    CHECK(site.asked.back().body.find("copy_build") == std::string::npos);
    // An agent test seat's tickets say so, signed in or a guest, so production can refuse it; others' never do.
    CHECK(site.asked.back().body.find("omc_agent_test") == std::string::npos);
    host.agentTest = true;
    host.line("yg {\"id\":15,\"type\":\"mpTicket\",\"players\":2,\"mode\":\"unranked\"}\n");
    CHECK(site.asked.back().body.find(R"("omc_agent_test":true)") != std::string::npos);
    host.agentTest = false;
    host.end();
  }
  {
    // A copy no build row names gets the live build stood in (by-file `by: "listing"`) and is asked again at the next
    // search: once its own upload is in, its real build goes on the ticket. A failed re-ask keeps the stand-in.
    Host host(loop, site, true, say);
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a3","refresh_token":"r3","expires_in":3600})");
    host.line(HELLO);
    site.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"live","by":"listing"})");
    host.line(TICKET);
    CHECK(site.asked.back().body.find(R"("native_build":"live")") != std::string::npos);
    CHECK(site.asked.back().body.find(R"("copy_by":"listing")") != std::string::npos);
    site.replies["/api/native/builds/by-file"] = reply(503, "{}");
    host.line(TICKET);
    CHECK(site.asked.back().body.find(R"("native_build":"live")") != std::string::npos);
    CHECK(site.asked.back().body.find(R"("copy_by":"listing")") != std::string::npos);
    site.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"own","test_build":true})");
    host.line(TICKET);
    CHECK(site.asked.back().body.find(R"("native_build":"own")") != std::string::npos);
    CHECK(site.asked.back().body.find("copy_by") == std::string::npos);
    site.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"other"})");
    host.line(TICKET);
    CHECK(site.asked.back().body.find(R"("native_build":"own")") != std::string::npos);
    host.end();
  }
  {
    // The next start is signed in already, with a fresh token; the new refresh token is kept.
    Host host(loop, site, true, say);
    said.clear();
    host.line(HELLO);
    CHECK(has("\"signedIn\":true") && has("Ada"));
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a2","refresh_token":"r2","expires_in":3600})");
    host.line(TICKET);
    CHECK(site.asked.back().bearer == "a2" && site.secrets["https://staging.yougame.co/smash"].find("r2") != std::string::npos);
    // Busy is tried again; the site's own words reach the game.
    site.replies["/api/multiplayer/ticket"] = reply(503, R"({"code":"busy","error":"Busy right now."})");
    const size_t before = site.asked.size();
    said.clear();
    host.line(TICKET);
    loop.pass(4000);
    CHECK(site.asked.size() == before + 3 && has("Busy right now."));
    // A sign-in ended on the site: the game is signed out, nothing kept.
    loop.pass(3'600'000);
    site.replies["/oauth/token#refresh"] = reply(400, R"({"error":"invalid_grant"})");
    said.clear();
    host.line(TICKET);
    CHECK(has("\"code\":\"signedOut\"") && site.secrets["https://staging.yougame.co/smash"].empty());
    CHECK(has("{\"push\":{\"type\":\"signedOut\"}}"));  // told at once, not at its next request
    host.end();
  }
  {
    for (const bool unreadable : {false, true}) {  // The store won't give the sign-in up: the player hears so and stays signed in.
      Clock clock;
      Site site;
      std::string& kept = site.secrets["https://staging.yougame.co/smash"];
      const std::string original = R"({"refresh":"r1","client":"game-1","id":"u-42","name":"Ada"})";
      kept = original;
      const char* OUT = R"(yg {"id":12,"type":"signOut"})";
      said.clear();
      Host one(clock, site, true, say);
      one.line(HELLO);
      (unreadable ? site.unread : site.failSave) = true;
      one.line(OUT);
      CHECK(has("\"re\":12,\"ok\":false") && !has("signedOut") && kept == original && site.asked.empty());
      CHECK(unreadable ? has(STORE_UNREAD) :
            has(R"("code":"signOutFailed")") && has("Couldn't sign out on this PC. Try again."));
      said.clear();
      clock.pass(5000);
      one.line(HELLO);
      CHECK(has("\"signedIn\":true") && !has("{\"push\":{\"type\":\"signedIn\"}}"));
      site.unread = site.failSave = false;
      clock.pass(61000);
      said.clear();
      one.line(OUT);
      CHECK(has("\"re\":12,\"ok\":true") && kept.empty() && site.asked.size() == 1 &&
            site.asked.front().url.find("/oauth/revoke") != std::string::npos);
      said.clear();
      clock.pass(10000);
      one.line(HELLO);
      CHECK(has("\"signedIn\":false") && !has("{\"push\":{\"type\":\"signedIn\"}}"));
      one.end();
    }
  }
  {
    Clock clock;
    Site store;
    store.unread = true;
    Host host(clock, store, true, say);
    host.line(HELLO);
    said.clear();
    host.line(R"(yg {"id":12,"type":"signOut"})");
    CHECK(has(R"("re":12,"ok":false)") && has(STORE_UNREAD));
    CHECK(store.saves == 0 && store.asked.empty());
    host.end();
  }
  for (bool replaced : {false, true}) {
    // A refused cleanup must not resurrect a session the site has ended.
    Clock clock;
    Site store;
    auto& kept = store.secrets["https://staging.yougame.co/smash"];
    kept = R"({"refresh":"old","client":"game-1","id":"u-42","name":"Ada"})";
    store.replies["/api/native/builds/by-file"] = reply(200, R"({"build_id":"live"})");
    store.replies["/oauth/token#refresh"] = reply(400, R"({"error":"invalid_grant"})");
    Host host(clock, store, true, say);
    host.line(HELLO);
    said.clear();
    store.failSave = true;
    host.line(TICKET);
    CHECK(has(R"("code":"signOutFailed")") && !kept.empty());
    said.clear();
    const auto requests = store.asked.size();
    clock.pass(5000);
    host.line(HELLO);
    CHECK(has(R"("signedIn":false)") && !has(R"("type":"signedIn")"));
    const char* out = R"(yg {"id":12,"type":"signOut"})";
    host.line(out);
    CHECK(has(R"("code":"signOutFailed")") && !kept.empty());
    store.failSave = false;
    if (replaced) kept = R"({"refresh":"other","client":"game-1","id":"u-43","name":"Lee"})";
    const auto replacement = kept;
    said.clear();
    host.line(out);
    CHECK(has(R"("re":12,"ok":true)") && store.asked.size() == requests);
    CHECK(replaced ? kept == replacement : kept.empty());
    host.end();
  }
  {
    // Two copies of the game: the second uses the sign-in the first one refreshed, never the spent one.
    const char* KEPT = R"({"refresh":"r1","client":"game-1","id":"u-42","name":"Ada"})";
    std::string& kept = site.secrets["https://staging.yougame.co/smash"];
    kept = KEPT;
    site.replies["/api/multiplayer/ticket"] = reply(200, R"({"url":"https://x/branch","ticket":"t.t.t"})");
    Host one(loop, site, true, say), two(loop, site, true, say);
    one.line(HELLO);
    two.line(HELLO);
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a2","refresh_token":"r2","expires_in":3600})");
    // A failed reread during refresh must keep both the stored and in-memory session for retry.
    site.unread = true;
    said.clear();
    one.line(TICKET);
    CHECK(has(R"("code":"busy")") && !has("signedOut") && kept == KEPT);
    const auto denied = site.reads;
    for (int i = 0; i < 10; ++i) one.line(TICKET);
    CHECK(site.reads == denied && has(STORE_UNREAD) && !has("signedOut"));
    site.unread = false;
    loop.pass(60000);
    one.line(TICKET);
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a3","refresh_token":"r3","expires_in":3600})");
    size_t from = site.asked.size();
    two.line(TICKET);
    bool right = false;
    for (; from < site.asked.size(); ++from) right = right || site.asked[from].body.find("refresh_token=r2") != std::string::npos;
    CHECK(right && kept.find("r3") != std::string::npos);

    // One refreshes at a time.
    loop.pass(3'600'000);
    site.slow = true;
    from = site.asked.size();
    one.line(TICKET);
    two.line(TICKET);
    CHECK(site.asked.size() == from + 1);
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a4","refresh_token":"r4","expires_in":3600})");
    site.answer();
    loop.pass(1000);
    CHECK(site.asked.back().body.find("refresh_token=r4") != std::string::npos);

    // The game ends while the site answers: the new token is kept first.
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a5","refresh_token":"r5","expires_in":3600})");
    bool ended = false;
    two.end([&] { ended = true; });
    CHECK(!ended);
    site.answer();
    CHECK(ended && kept.find("r5") != std::string::npos);

    // Signed out while the site makes a ticket: the game doesn't get it.
    site.slow = false;
    one.line(TICKET);
    site.slow = true;
    one.line(TICKET);
    one.line("yg {\"id\":12,\"type\":\"signOut\"}\n");
    said.clear();
    site.answer();
    CHECK(has("\"code\":\"signedOut\"") && !has("t.t.t"));
    site.slow = false;

    // Odd text from a player or a game: the rest is still read, and a request is always answered.
    const std::string deep = std::string(40, '[') + "\"]\"" + std::string(40, ']');
    const auto v = yglink::json::parseLoose("{\"state\":" + deep + ",\"half\":\"\\ud800x\",\"me\":\"p1\"}");
    CHECK(v && v->str("me") == "p1" && v->str("half") == "\xEF\xBF\xBDx" && !yglink::json::parse("{\"state\":" + deep + "}"));
    said.clear();
    one.line("yg {\"id\":13,\"type\":oops}\n");
    CHECK(has("\"re\":13,\"ok\":false"));
    one.end();
  }
  {
    // An unknown account is asked first, but a missing site never holds a seat past three seconds.
    site.secrets["https://staging.yougame.co/smash"] = R"({"refresh":"r1","client":"game-1","name":"Ada"})";
    site.slow = true;
    Host host(loop, site, true, say);
    host.line(HELLO);
    said.clear();
    host.line(SEAT);
    CHECK(!has("\"re\":20"));
    loop.pass(3000);
    CHECK(has("\"re\":20,\"ok\":true") && !has("\"voucher\":"));
    site.replies["/oauth/token#refresh"] = reply(200, R"({"access_token":"a6","refresh_token":"r6","expires_in":3600})");
    site.answer();
    site.answer();
    site.slow = false;
    said.clear();
    host.line(SEAT);
    CHECK(has("\"re\":20,\"ok\":true") && !site.secrets["https://staging.yougame.co/player/smash/toy@0/42"].empty());
    host.line("yg {\"id\":21,\"type\":\"signOut\"}");
    CHECK(!site.secrets["https://staging.yougame.co/player/smash/toy@0/42"].empty());
    host.end();
  }
  // A test build, a copy YouGame doesn't know, or no answer: the guest key, and no voucher asked for.
  for (const auto& found : {reply(200, R"({"build_id":"b2","test_build":true,"branch_id":"x"})"), reply(404, "{}"), HttpReply{}}) {
    const auto kept = site.replies["/api/native/builds/by-file"];
    site.replies["/api/native/builds/by-file"] = found;
    site.secrets.erase("https://staging.yougame.co/player/smash/toy@0/42");
    site.secrets["https://staging.yougame.co/smash"] = R"({"refresh":"r6","client":"game-1","name":"Ada","id":"u-42"})";
    Host host(loop, site, true, say);
    host.line(HELLO);
    site.asked.clear();
    said.clear();
    host.line(SEAT);
    CHECK(has("\"re\":20,\"ok\":true") && !has("\"voucher\":"));
    CHECK(!site.secrets.count("https://staging.yougame.co/player/smash/toy@0/42"));
    for (const auto& r : site.asked) CHECK(r.url.find("/api/results/voucher") == std::string::npos);
    host.end();
    site.replies["/api/native/builds/by-file"] = kept;
  }
  {
    // With the app open: its ticket opens connections here, until it says the account changed. No hello, no sign-in.
    const char* MINE = "yg {\"re\":1,\"ok\":true,\"result\":{\"netBroker\":{\"version\":1,\"own\":1,\"direct\":{\"relayOnly\":true}}}}";
    CHECK(Host::leaves(MINE) == 1 && Host::leaves("yg {\"re\":1,\"ok\":true,\"result\":{\"netBroker\":{\"version\":1}}}") == 0);
    CHECK(Host::leaves("yg {\"push\":{\"type\":\"playerArrived\",\"result\":{\"netBroker\":{\"own\":1}}}}") == 1);
    CHECK(Host::leaves("yg {\"re\":2,\"ok\":true,\"result\":{}}") == -1 && !Host::concerns("yg {\"re\":2,\"ok\":true,\"result\":{}}"));
    // {"p":"me","g":"game","m":"default","q":"casual","k":2,"exp":1300}
    const std::string ticket = "eyJwIjoibWUiLCJnIjoiZ2FtZSIsIm0iOiJkZWZhdWx0IiwicSI6ImNhc3VhbCIsImsiOjIsImV4cCI6MTMwMH0.x";
    const std::string open = "yg " + Object().num("id", 4).str("type", "netOpen").str("ticket", ticket).text();
    const std::string told = "yg {\"re\":3,\"ok\":true,\"result\":" + Object().str("ticket", ticket).str("url", "wss://rooms-staging.yougame.co/match").text() + "}";
    Host host(loop, site, true, say);
    said.clear();
    host.line(open);
    const std::string refused = said;
    CHECK(has("\"re\":4,\"ok\":false") && Host::concerns(told));
    host.heard(MINE);
    host.heard(told);
    said.clear();
    host.line(open);
    CHECK(has("\"re\":4") && said != refused);  // it tried: this site has no sockets
    host.heard("yg {\"push\":{\"type\":\"netEnd\"}}");
    said.clear();
    host.line(open);
    CHECK(said == refused);
    host.end();
  }
  {
    // An agent test seat (agent_test.hpp): production fails as offline without a request, staging goes through.
    CHECK(productionYouGame("https://yougame.co/api/multiplayer/ticket") && productionYouGame("wss://rooms.yougame.co/x"));
    CHECK(productionYouGame("https://YouGame.co:443") && productionYouGame("https://yougame.example.dev/a"));
    CHECK(productionYouGame("https://toy.yougame.co/") && productionYouGame("https://yougame.co?x=1"));
    CHECK(!productionYouGame("https://staging.yougame.co/api") && !productionYouGame("wss://rooms-staging.yougame.co/x"));
    CHECK(!productionYouGame("https://toy-stg.yougame.co/") && !productionYouGame("https://turn.example.com/"));
    CHECK(productionYouGame("https://yougame.co.evil.example/")); // The yougame. prefix alone triggers the guard.
    CHECK(!productionYouGame("https://notyougame.co/") && !productionYouGame("https://rooms.yougame.co.evil.example/"));
    // The user agent: the test mark with a label, and the run's pool tag only with both and only when well formed.
    CHECK(onlineUserAgent(nullptr, "run-1") == "YouGameOnline/1" && onlineUserAgent("", "run-1") == "YouGameOnline/1");
    CHECK(onlineUserAgent("t", nullptr) == "YouGameOnline/1 YouGameAgentTest/1");
    CHECK(onlineUserAgent("t", "run_1-A") == "YouGameOnline/1 YouGameAgentTest/1 YouGameTestPool/run_1-A");
    CHECK(onlineUserAgent("t", "") == "YouGameOnline/1 YouGameAgentTest/1");
    CHECK(onlineUserAgent("t", "a b") == "YouGameOnline/1 YouGameAgentTest/1");
    CHECK(onlineUserAgent("t", std::string(41, 'a').c_str()) == "YouGameOnline/1 YouGameAgentTest/1");
    CHECK(onlineUserAgent("t", std::string(40, 'a').c_str()) == "YouGameOnline/1 YouGameAgentTest/1 YouGameTestPool/" + std::string(40, 'a'));
    auto inner = std::make_unique<Site>();
    Site& site = *inner;
    site.replies["/api/results/receipts"] = reply(201, "{}");
    StagingOnly guarded(std::move(inner));
    int status = -1;
    HttpRequest r;
    r.method = "POST", r.url = "https://yougame.co/api/results/receipts";
    guarded.http(r, [&](HttpReply a) { status = a.status; });
    CHECK(status == 0 && site.asked.empty());
    r.url = "https://staging.yougame.co/api/results/receipts";
    guarded.http(r, [&](HttpReply a) { status = a.status; });
    CHECK(status == 201 && site.asked.size() == 1);
    bool failed = false;
    WsHandlers on;
    on.close = [&](int code, std::string, bool f) { failed = f && code == 1006; };
    CHECK(!guarded.connect("wss://rooms.yougame.co/room", 1024, on) && failed);
    CHECK(!guarded.openBrowser("https://yougame.co/oauth") && guarded.openBrowser("https://staging.yougame.co/oauth"));
  }
  std::puts("host_test: ok");
}
