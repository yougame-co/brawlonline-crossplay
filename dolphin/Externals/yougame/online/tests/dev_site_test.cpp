// The test build (YOUGAME_DEV_SITE) through the C API: every search is a guest's, on the two fixed addresses of this
// computer. No sign-in is read, made or sent. Nothing here opens a connection.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>

#include "dev_site.hpp"
#include "host_fixture.hpp"
#include "match.hpp"
#include "omc_sign.hpp"
#include "yougame.h"
#include "../yougame_online.h"

extern "C" const yg_match_api* yougame_online_match(int);
extern "C" const yg_host* yougame_online_host(int);
extern "C" int yougame_online_staging(int);
using namespace ygonline;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
namespace {
using V = json::Value;
const std::string site = "http://127.0.0.1:3221", rooms = "ws://127.0.0.1:3241";
std::string str(const V& v, const char* key) { return v.str(key).value_or(""); }
std::string ticket(const std::string& more) {
  return omcBase64(R"({"p":"g-a","g":"game","s":"session","n":"Guest","u":null,"m":"unranked","k":2,"exp":2000000000,)" + more +
                   R"(,"ok":{"q":"pool","s":"session","k":2}})", true) + ".fixture";
}
const std::string queueSocket = "/match?ticket=" + ticket(R"("q":"casual")") + "&accept=1";
const std::string roomSocket = "/room/abc123?ticket=" + ticket(R"("q":"private","c":"abc123")");

struct Seen {
  std::mutex m;
  std::vector<HttpRequest> requests;
  std::vector<std::string> sockets;
  std::set<std::string> read, saved;
  std::string answer;  // the next answers of /api/omc/queue
  int browsers = 0;
} seen;
struct Open : Ws {
  bool send(const std::string&) override { return true; }
  void close(int, const std::string&) override {}
};
struct Fake : Site {
  std::string nativeConfig() override {
    return R"({"slug":"game","profile":"toy@0","omc_fingerprint":")" + std::string(64, 'f') + "\"}";
  }
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    HttpReply a;
    {
      std::lock_guard lock(seen.m);
      seen.requests.push_back(r);
      if (r.url == site + "/api/omc/queue") a = {200, seen.answer};
      else a = {404, "{}"};
    }
    done(a);
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t, WsHandlers on) override {
    { std::lock_guard lock(seen.m); seen.sockets.push_back(url); }
    on.open();
    return std::make_unique<Open>();
  }
  std::unique_ptr<Ws> connectWith(const std::string& url, size_t max, WsHandlers on, const Headers&) override {
    return connect(url, max, std::move(on));
  }
  bool openBrowser(const std::string&) override { std::lock_guard lock(seen.m); ++seen.browsers; return true; }
  // A sign-in saved for every site, this one's too.
  std::string loadSecret(const std::string& name) override {
    std::lock_guard lock(seen.m);
    seen.read.insert(name);
    if (name.find("/player/") != std::string::npos) return "";
    return R"({"refresh":"saved","client":"saved","id":"u-a","name":"A"})";
  }
  bool saveSecret(const std::string& name, const std::string&) override {
    std::lock_guard lock(seen.m);
    seen.saved.insert(name);
    return true;
  }
};

const yg_match_api* api;
V status() {
  char out[2048];
  CHECK(api->status(out, sizeof out) > 0);
  return json::parse(out).value();
}
template <class F> void until(F done) {
  for (int i = 0; i < 5000; ++i) {
    if (done()) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  std::printf("last status: %s\n", dump(status()).c_str());
  CHECK(!"in time");
}
void answer(const std::string& socket, const std::string& more) {
  std::lock_guard lock(seen.m);
  seen.sockets.clear();
  seen.answer = Object().str("socket", socket).str("queue", "casual").text();
  seen.answer.pop_back();
  seen.answer += more + "}";
}
std::vector<std::string> sockets() { std::lock_guard lock(seen.m); return seen.sockets; }
std::string error() { return str(status(), "error"); }

void addresses() {
  CHECK(devAddress(site + "/api/omc/queue", false) && devAddress(rooms + "/match?x", true));
  for (const std::string url : {"http://127.0.0.1:3221", "http://127.0.0.1:32210/", "http://127.0.0.1:3221@other.invalid/",
                                "http://127.0.0.1:3219/", "http://localhost:3221/", "https://127.0.0.1:3221/",
                                "https://staging.yougame.co/", "https://yougame.co/", "ws://127.0.0.1:3241/"})
    CHECK(!devAddress(url, false));
  for (const std::string url : {"ws://127.0.0.1:3221/", "wss://127.0.0.1:3241/", "wss://rooms-staging.yougame.co/", "http://127.0.0.1:3221/"})
    CHECK(!devAddress(url, true));
}
// Whatever a caller asks for, the wrapper lets only this computer's site through, and never with a sign-in.
void wrapper() {
  DevOnly only(std::make_unique<Fake>());
  int status = -1, closed = 0;
  const auto ask = [&](const std::string& url, const std::string& bearer = "") {
    HttpRequest r;
    r.url = url;
    r.bearer = bearer;
    status = -1;
    only.http(r, [&](HttpReply a) { status = a.status; });
    return status;
  };
  CHECK(ask(site + "/anything") == 404);
  CHECK(ask(site + "/anything", "token") == 0 && ask(site + "/oauth/token") == 0);
  CHECK(ask("https://yougame.co/api/omc/queue") == 0 && ask("https://staging.yougame.co/api/omc/queue") == 0);
  WsHandlers on;
  on.open = [] {};
  on.close = [&](int, std::string, bool failed) { closed += failed; };
  CHECK(only.connect(rooms + "/room/abc123", 1, on) && !closed);
  CHECK(!only.connect("wss://rooms.yougame.co/room/abc123", 1, on) && closed == 1);
  CHECK(!only.connectWith("wss://rooms-staging.yougame.co/match", 1, on, {}) && closed == 2);
  CHECK(!only.openBrowser(site + "/link") && !seen.browsers);
  CHECK(only.loadSecret(site + "/game").empty() && only.loadSecret("https://yougame.co/game").empty());
  CHECK(!only.saveSecret(site + "/game", "x") && only.saveSecret(site + "/player/game/toy@0/guest", "x"));
  std::lock_guard lock(seen.m);
  CHECK(seen.read.empty() && seen.requests.size() == 1);
  seen.requests.clear();
  seen.saved.clear();
}
void searches() {
  api = yougame_online_match(1);
  CHECK(api && yougame_online_staging(0) == 1 && yougame_online_staging(-1) == 1);
  // The account the game asks for is left out.
  answer(rooms + queueSocket, R"(,"mode":"unranked")");
  api->find("queue", R"({"account":"auto","guest":true,"staging":true})");
  until([] { return !sockets().empty(); });
  CHECK(sockets()[0] == rooms + queueSocket && str(status(), "phase") == "queue");
  api->cancel();
  until([] { return str(status(), "phase") == "idle"; });
  // A room by code.
  answer(rooms + roomSocket, R"(,"mode":"unranked","room":"abc123","room_code":"YKFB")");
  api->find("room", R"({"guest":true,"room":"YKFB"})");
  until([] { return !sockets().empty(); });
  CHECK(sockets()[0] == rooms + roomSocket && str(status(), "phase") == "room");
  api->cancel();
  until([] { return str(status(), "phase") == "idle"; });
  // A site that names another rooms server isn't followed.
  answer("wss://rooms-staging.yougame.co" + roomSocket, R"(,"mode":"unranked","room":"abc123","room_code":"YKFB")");
  api->find("room", R"({"guest":true,"room":"YKFB"})");
  until([] { return !error().empty(); });
  CHECK(sockets().empty());
  // Nor does a game that asks for the live site get one.
  { std::lock_guard lock(seen.m); seen.requests.clear(); }
  api->find("queue", R"({"guest":true,"staging":false})");
  until([] { return error() == "This test copy doesn't play on yougame.co."; });
  { std::lock_guard lock(seen.m); CHECK(seen.requests.empty()); }
  answer(rooms + queueSocket, R"(,"mode":"unranked")");
  api->find("queue", R"({"guest":true})");
  until([] { return !sockets().empty(); });
  api->cancel();
  until([] { return str(status(), "phase") == "idle"; });
  // What needs an account says so.
  for (const char* mode : {"friend", "invite"}) {
    api->find(mode, R"({"guest":true,"name":"A"})");
    until([] { return error() == "This test copy plays without a YouGame account."; });
  }
  api->find("queue", "{}");
  until([] { return error() == "This test copy plays without a YouGame account."; });
}
void signIn() {
  static std::mutex m;
  static std::string heard;
  const auto* host = yougame_online_host(1);
  CHECK(host && host->open(host->ctx, 0, [](void*, const char* line, size_t n) { std::lock_guard lock(m); heard.append(line, n); }, nullptr) == 1);
  for (const std::string line : {R"(yg {"id":1,"type":"hello","game":"game"})", R"(yg {"id":2,"type":"signIn"})", R"(yg {"id":3,"type":"mpTicket","players":2})"})
    CHECK(host->write(host->ctx, (line + "\n").c_str(), line.size() + 1));
  until([] { std::lock_guard lock(m); return heard.find("\"re\":3") != std::string::npos; });
  std::lock_guard lock(m);
  CHECK(heard.find("\"signedIn\":false") != std::string::npos);
  CHECK(heard.find("\"siteUrl\":\"http://127.0.0.1:3221\"") != std::string::npos);
  CHECK(heard.find("This test copy plays without a YouGame account.") != std::string::npos);
  CHECK(heard.find("\"code\":\"signedOut\"") != std::string::npos);
}
}  // namespace
std::string readNativeConfig() { return "{}"; }
std::unique_ptr<Platform> makePlatform(Loop&, std::function<void(const std::string&)>) { return std::make_unique<Fake>(); }
int main() {
  addresses();
  wrapper();
  searches();
  signIn();
  yougame_online_host(1)->close(yougame_online_host(1)->ctx);
  {
    std::lock_guard lock(seen.m);
    CHECK(!seen.requests.empty() && !seen.browsers);
    for (const auto& r : seen.requests) CHECK(r.url.rfind(site + "/", 0) == 0 && r.bearer.empty() && r.url.find("/oauth/") == std::string::npos);
    for (const auto& name : seen.read) CHECK(name.rfind(site + "/player/", 0) == 0);
    for (const auto& name : seen.saved) CHECK(name.rfind(site + "/player/", 0) == 0);
  }
  std::puts("dev site: guests on this computer's site only, no sign-in ok");
}
