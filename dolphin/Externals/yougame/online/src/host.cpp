#include "host.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "omc_release.hpp"
#include "omc_codes.hpp"
#include "omc_sign.hpp"
#include "dev_site.hpp"

namespace ygonline {
namespace {
using V = json::Value;

constexpr int64_t TOKEN_MARGIN_MS = 60'000;
constexpr int LINE_MAX_BYTES = 200 * 1024;  // yougame.h YG__LOCAL_LINE_MAX

const Answer SIGN_OUT_FAILED = Answer::bad("signOutFailed", "Couldn't sign out on this PC. Try again.");
const Answer OFFLINE = Answer::bad("unreachable", "Couldn't reach YouGame. Check your connection.");
const Answer BUSY = Answer::bad("busy", "YouGame is busy. Try again in a moment.");
constexpr const char* ROOM_UNAVAILABLE = "The room couldn't be opened. Try again later.";

std::string urlEncode(const std::string& text) {
  std::string out;
  char hex[4];
  for (const unsigned char c : text) {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      std::snprintf(hex, sizeof hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}
std::string form(std::initializer_list<std::pair<const char*, std::string>> fields) {
  std::string out;
  for (const auto& [key, value] : fields) out += (out.empty() ? "" : "&") + std::string(key) + "=" + urlEncode(value);
  return out;
}
V parsed(const std::string& body) {
  auto v = json::parseLoose(body);
  return v && v->type == V::Type::Object ? std::move(*v) : V{};
}
std::string unhex(const std::string& s) {
  std::string out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) {
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    const int high = digit(s[i]), low = digit(s[i + 1]);
    if (high < 0 || low < 0) return {};
    out += static_cast<char>(high << 4 | low);
  }
  return s.size() % 2 ? std::string() : out;
}
std::string text(const V& v, const char* key) { return v.str(key).value_or(""); }

// Only these public set pools can use a two-player ticket with a delegated player.
bool rankedRequest(const V& m) {
  const auto* lobby=m.get("lobby");
  return m.str("type")=="mpTicket" && lobby &&
         ((m.str("mode")=="bo3" && lobby->str("compatibility")=="omc-0:pplus-bo3") ||
          (m.str("mode")=="cup" && lobby->str("compatibility")=="omc-0:pplus-cup"));
}

bool teamRequest(const V& m) {
  const auto* lobby=m.get("lobby");
  return m.str("type")=="mpTicket" && m.str("mode")=="2v2" && lobby &&
         lobby->str("compatibility")=="omc-1:pplus-2v2" && m.str("queue")!="private";
}

bool validPublicRequest(const V& m,bool teams) {
  const auto& lobby=*m.get("lobby");
  const int count=teams?4:2;
  if (m.str("queue")!="casual" || m.flag("ranked")!=false || !m.integer("players",count,count) ||
      lobby.object.size()!=4 || !lobby.integer("version",1,1) || !lobby.integer("minPlayers",count,count) ||
      !lobby.integer("maxLocalPlayers",1,1)) return false;
  for (const auto& item:m.object) {
    const auto& k=item.first;
    if (!teams && k=="local_players" && m.str("mode")=="bo3" && m.integer(k.c_str(),1,1)) continue;
    if (!teams && k=="cup" && m.str("mode")=="cup") continue;
    if (teams && (k=="omc_link" || k=="omc_pair" || k=="local_players" || k=="omc_engine_release")) continue;
    if (k!="id" && k!="type" && k!="mode" && k!="players" && k!="ranked" && k!="lobby" &&
        k!="queue" && k!="omc_player" && k!="omc_session" && k!="omc_fingerprint" &&
        k!="own_mm" && k!="copy_build") return false;
  }
  if (teams) {
    if (!m.integer("omc_link",1,1) || (m.get("local_players") && !m.integer("local_players",1,1))) return false;
    if (const auto* pair=m.get("omc_pair")) {
      if (pair->object.size()!=3 || !pairHex(text(*pair,"id"),32) || !pairHex(text(*pair,"partner"),64) ||
          pair->str("partner")==m.str("omc_session") || omcDecodeBase64(text(*pair,"sig")).size()!=64) return false;
    }
  }
  for (const auto* k:{"omc_session","omc_player","omc_fingerprint"}) {
    const auto key=text(m,k);
    if (key.size()!=64 || key.find_first_not_of("0123456789abcdef")!=std::string::npos) return false;
  }
  return true;
}

// A search or room by code in a shared pool is always private. Match also marks the way back into such a room.
bool codeRequest(const V& m) {
  const auto* lobby = m.get("lobby");
  const bool shared = lobby && text(*lobby, "compatibility").rfind("omc-", 0) == 0;
  const bool privateQueue = m.str("queue") == "private";
  // A returning two-player client can send just the private queue and long id.
  const bool rejoin = privateQueue && m.integer("players", 2, 2) && m.flag("ranked") != true &&
                      Rooms::validCode(text(m, "room"));
  return m.flag("create_room") == true || shortRoom(text(m, "room")) || rejoin ||
         (shared && m.get("direct")) || (privateQueue && (m.str("visibility") == "invite" || connectCode(text(m, "direct"))));
}

// A named OMC1 invite must never turn into a public search when a field is missing.
// Leave ordinary pair tickets and unnamed group searches on their existing wire format.
bool privateInvite(const V& m) {
  const auto* lobby = m.get("lobby");
  return m.get("omc_player") || ((m.get("room") || m.str("queue") == "private") &&
      (m.get("omc_major") || m.get("omc_seats") || (lobby && text(*lobby, "compatibility").rfind("omc-1:", 0) == 0)));
}

// Match the desktop relay's private OMC1 allow-list. Rebuild both nested objects:
// even a well-formed seat can contain a local voucher that must not go to the site.
bool writeGroupTicket(const V& m, Object& out) {
  const auto room = text(m, "room"), mode = text(m, "mode"), player = text(m, "omc_player");
  const auto* lobby = m.get("lobby");
  const auto* seats = m.get("omc_seats");
  const auto minor = m.integer("omc_minor", 0, 255);
  constexpr auto alphanumeric = "abcdefghijklmnopqrstuvwxyz0123456789";
  if (m.str("queue") != "private" || room.size() < 6 || room.size() > 12 ||
             room.find_first_not_of(alphanumeric) != std::string::npos) return false;
  if ((m.get("ranked") && m.flag("ranked") != false) ||
      mode.empty() || mode.size() > 32 || mode.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos ||
      !m.integer("players", 4, 4) || !m.integer("local_players", 1, 1) || !m.integer("omc_major", 1, 1) || !minor ||
      !lobby || !lobby->integer("version", 1, 1) || !lobby->integer("minPlayers", 4, 4) ||
      !lobby->integer("maxLocalPlayers", 1, 1) || !seats || seats->array.size() != 1) return false;
  const auto pool = text(*lobby, "compatibility");
  if (pool.rfind("omc-1:", 0) != 0 || pool.size() < 7 || pool.size() > 32 ||
      pool.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._:-") != std::string::npos) return false;
  const auto& seat = seats->array.front();
  const auto expiry = seat.integer("notAfter", 1, 9007199254740991LL);
  const auto delegation = text(seat, "delegation");
  const auto hex = [](const std::string& s, size_t n) {
    return s.size() == n && s.find_first_not_of("0123456789abcdef") == std::string::npos;
  };
  if (!hex(player, 64) || !hex(text(m, "omc_session"), 64) || !hex(text(m, "omc_fingerprint"), 64) ||
      seat.str("player") != player || !expiry || !hex(delegation, 128)) return false;
  if (m.get("omc_engine_release") && !validEngineRelease(text(m, "omc_engine_release"))) return false;
  if (m.get("copy_build")) {
    const auto name = text(m, "copy_build");
    if (name.empty() || name.size() > 256 ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < ' ' || c > '~'; })) return false;
  }
  const auto settings = Object().num("version", 1).num("minPlayers", 4).num("maxLocalPlayers", 1).str("compatibility", pool);
  const auto row = Object().str("player", player).num("notAfter", *expiry).str("delegation", delegation);
  out.str("queue", "private").str("room", room);
  out.num("players", 4).str("mode", mode).raw("lobby", settings.text())
     .num("local_players", 1).num("omc_major", 1).num("omc_minor", *minor).str("omc_player", player)
     .raw("omc_seats", "[" + row.text() + "]");
  // The common writer adds the checked session, fingerprint, release and copy name.
  return true;
}

// The game displays this line directly. Preserve the route's code, but never
// forward an internal error or leave the player without a next step.
std::string siteReason(const Answer& failure, int status) {
  const auto& code = failure.code;
  if (code == "not_open") return "This cup isn’t taking check-ins. Check the bracket for your next match.";
  if (code == "window_closed") return "You’re outside the check-in window. Check the time on the cup page.";
  if (code == "not_joined") return "You haven’t joined this cup. Join before checking in.";
  if (code == "gone") return "That invite expired. Ask for a new invite.";
  if (code == "friends_held") return "Friends play is unavailable for this game. Choose another game.";
  if (code == "watch_off" || code == "bad_watch") return "That match isn’t available to watch. Choose another live match.";
  if (code == "muted") return "You’re muted in this chat. Try again when the mute ends.";
  if (code == "banned") return "You’re banned from this chat. Contact the game’s creator.";
  if (code == "not_creator") return "Only the creator can moderate this chat. Ask the creator for help.";
  if (code == "sign_in") return "You’re signed out. Sign in to YouGame.";
  if (failure.error == "The tournament is full.") return "This cup is full. Choose another cup.";
  if (failure.error == "Sign-up is closed.") return "Sign-up has closed. Choose an open cup.";
  if (failure.error == "Use the tournament queue to join this game.") return "This cup uses a queue. Join through the tournament queue.";
  if (failure.error == "The bracket is drawn; you can't leave now.") return "The bracket is set. Contact the host to withdraw.";
  if (failure.error == "Not yours to delete.") return "That message belongs to someone else. Choose one of your messages.";
  if (failure.error == "Write something first.") return "Your message is empty. Type a message before sending.";
  if (failure.error.find("Keep it under ") == 0) return "Your message is too long. Shorten it and send again.";
  if (status == 0) return OFFLINE.error;
  if (status == 429) return "Too many requests. Wait a moment and try again.";
  if (status == 403) return "This account doesn’t have access. Check your permissions on YouGame.";
  if (status == 404) return "That item is no longer available. Refresh the list.";
  if (status == 409) return "That option has changed. Refresh the page.";
  if (status == 400) return "YouGame couldn’t read the request. Check your selection and try again.";
  return "YouGame couldn’t complete the request. Try again in a moment.";
}

// Only stable codes and fixed player-facing text leave the standalone social routes.
Answer socialRefusal(int status, const V& v, bool messageSend) {
  const auto code = text(v, "code"), error = text(v, "error");
  if (!status) return OFFLINE;
  if (status == 429) return Answer::bad("limit", "Too many requests. Wait a moment and try again.");
  if (error == "Session identity mismatch") return Answer::bad("session_changed", "Start the game again to update your activity.");
  if (error == "Game not found") return Answer::bad("not_found", "Game not found. Open its page on YouGame.");
  if (code == "age_denied") return Answer::bad("age_denied", "Check your age settings on YouGame.");
  if (code == "age_unavailable") return Answer::bad("age_unavailable", "Couldn’t check your account. Try again.");
  if (status >= 500 || error == "This isn't available right now.") return BUSY;
  if (code == "sign_in") return Answer::bad("signedOut", "Sign in to YouGame.");
  if (code == "on_yougame") return Answer::bad("on_yougame", "Manage friends on the YouGame friends page.");
  if (code == "not_approved") return Answer::bad("not_approved", "Confirm this action and try again.");
  if (code == "no_request" || error == "No request to accept.")
    return Answer::bad("no_request", "That request is gone. Refresh your friends list.");
  if (error.rfind("That’s you.", 0) == 0) return Answer::bad("self", "Choose someone other than yourself.");
  if (code == "sign_in_again" || error == "Sign in to YouGame again from this game to let it use your messages.")
    return Answer::bad("sign_in_again", "Sign in to YouGame again to use messages.");
  if (error == "Write something first.") return Answer::bad("empty_message", "Write a message first.");
  if (error.rfind("Keep it under ", 0) == 0) return Answer::bad("long_message", "Shorten your message and try again.");
  if (code == "filtered" || (messageSend && status == 400 && error != "Bad request" && !error.empty()))
    return Answer::bad("filtered", "Edit your message and try again.");
  if (code == "friends_only" || code == "not_friends" || error.rfind("Add @", 0) == 0)
    return Answer::bad("not_friends", "Add this player as a friend first.");
  if (code == "friends_held") return Answer::bad(code, "Friends play is unavailable. Choose another game.");
  if (code == "match_room" || error == "You can’t invite into this room.")
    return Answer::bad("match_room", "Invite from your own lobby.");
  if (code == "gone") return Answer::bad(code, "This lobby ended. Start another to invite.");
  if (code == "not_tester") return Answer::bad(code, "Send this player a tester link first.");
  if (code == "test_build") return Answer::bad(code, "This test ended. Open the latest build on YouGame.");
  if (code == "orca_channel") return Answer::bad(code, "Choose the same release channel in both accounts.");
  if (code == "agent_wall") return Answer::bad(code, "You can’t play together. Choose another player.");
  if (code == "blocked" || error == "You can’t message this player." || error == "You can’t add this player." || error == "You can’t invite this player.")
    return Answer::bad("blocked", "Contact is blocked. Choose another player.");
  if (code == "private" || (status == 403 && code.empty() && !error.empty() &&
      error != "A YouGame player sign-in does not work here." && error != "This token is not a YouGame player sign-in."))
    return Answer::bad("private", "Privacy settings prevent this. Choose another player.");
  const char* reason = status == 400 ? "bad_request" : status == 403 ? "forbidden" :
                       status == 404 ? "not_found" : status == 409 ? "conflict" : "failed";
  auto failure = Answer::bad(reason, "");
  failure.error = siteReason(failure, status);
  return failure;
}


// Why a room by code can't be joined, in the same words with an account and as a guest. A room of
// another mode is named, so the game can choose that mode's pool.
void roomWords(Answer& why, int status, const V& body, const std::string& room, const std::string& mode) {
  if (status == 409 && shortRoom(room) && why.code == "room_mode") {
    const auto other = text(body, "mode");
    if (mode != other && (other == "2v2" || other == "ffa")) why.roomMode = other;
    else why.error = "This room isn't available right now.";
  }
  if (why.code == "no_room") why.error = "Room not found.";
  if (why.code == "room_full") why.error = "Room is full.";
  if (why.code == "build_mismatch") why.error = "Your game version differs from the host's.";
  if (why.code == "removed") why.error = "The host removed you from this room.";
}
// The site's own refusal, in its words.
Answer refusal(const HttpReply& reply, const V& body) {
  if (reply.status == 0) return OFFLINE;
  const std::string error = text(body, "error");
  if (reply.status == 503 && error.empty()) return BUSY;
  const std::string code = text(body, "code");
  return Answer::bad(code, !error.empty() ? error : code == "cup_over" ? "This match is over." : "Couldn't go online. Try again.");
}
}  // namespace

const Answer Host::SIGNED_OUT = Answer::bad("signedOut", "Sign in to YouGame to play online.");
std::string Host::encode(const std::string& value) { return urlEncode(value); }

#ifdef YOUGAME_DEV_SITE
const char devSite[] = "http://127.0.0.1:3221", devRooms[] = "ws://127.0.0.1:3241";
static std::string siteAddress(bool) { return devSite; }
#else
static std::string siteAddress(bool staging) { return staging ? "https://staging.yougame.co" : "https://yougame.co"; }
#endif

Host::Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say, bool appStarted)
    : loop_(loop), platform_(platform), site_(siteAddress(staging)),
      say_(std::move(say)), rooms_(loop, platform, [this](const std::string& object) { push(object); }),
      together_(loop, platform, site_, [this](bool fresh, Answered done) {
        token(fresh, [this, player = player_, done](Answer a) {
          if (player != player_) return done(SIGNED_OUT);
          if (a.ok) a.result = access_;
          done(std::move(a));
        });
      }, [this](const std::string& object) { push(object); }), playerKeys_(loop, platform, site_, [this] { return wallClock ? wallClock() : int64_t(std::time(nullptr)); }),
      replays_(loop, platform, site_, [this](bool fresh, std::function<void(std::string)> done) {
        // Replay uploads must never reopen a refused store, even after the menu cooldown.
        if (platform_.storeRefused(site_ + "/" + slug_) && (fresh || access_.empty() || loop_.now() >= accessUntil_))
          return done("");
        token(fresh, [this, player = player_, done](Answer a) { done(a.ok && player == player_ ? access_ : ""); });
      }, [this] { return rooms_.recordRoom(); }, &playerKeys_), appStarted_(appStarted) {
  replays_.importResult = [this](const std::string& bytes) { return queueReceipt(bytes); };
  receiptsLater(10000); // resume interrupted submissions, even without sign-in
  static const char HEX[] = "0123456789abcdef";
  for (const unsigned char c : platform_.random(16)) {
    anonymousId_ += HEX[c >> 4];
    anonymousId_ += HEX[c & 15];
  }
}
Host::~Host() { *alive_ = false; }

// A retired Host may be destroyed after end's refresh finishes. Other late answers/timers
// must release their captures without touching it (as Rooms and PlayerKeys already do).
void Host::http(HttpRequest request, std::function<void(HttpReply)> done) {
  platform_.http(std::move(request), [alive = alive_, done = std::move(done)](HttpReply reply) {
    if (*alive) done(std::move(reply));
  });
}
uint64_t Host::after(int64_t ms, Loop::Task task) {
  return loop_.after(ms, [alive = alive_, task = std::move(task)] { if (*alive) task(); });
}

void Host::pairId(std::function<void(std::string)> done) {
  if (stopped_ || (agentTest && site_!=siteAddress(true))) return done({});
  HttpRequest request;
  request.url=site_+"/api/omc/pair-id";
  request.replyLimit=512;
  request.headers.emplace_back("Cache-Control","no-store");
  http(std::move(request), [done=std::move(done)](HttpReply reply) {
    if (reply.status!=200 || reply.body.size()>512) return done({});
    const auto body=json::parse(reply.body);
    const auto id=body && body->object.size()==1?text(*body,"id"):std::string{};
    done(pairHex(id,32)?id:std::string{});
  });
}

void Host::end(std::function<void()> done) {
  stopped_ = true;
  stopFeeds();
  flushReceipts(2000); // leave time for replay capture and teardown within the 3 s close
  replays_.shutdown();
  ++runs_;
  starting_ = {};
  code_ = {};
  rooms_.end();
  together_.end();
  waiting_.clear();
  // A submitted refresh may already have spent the saved token. Keep its
  // answer even when the only caller was a cancelled replay (close has a 3 s timer).
  if (held_) ended_ = std::move(done);
  else if (done) done();
}

void Host::answer(int64_t id, const Answer& a, int retryAfter) {
  Object o;
  o.num("re", id).flag("ok", a.ok);
  if (a.ok) {
    o.raw("result", a.result);
  } else {
    o.str("error", a.error);
    if (!a.code.empty()) o.str("code", a.code);
    if (!a.field.empty()) o.str("field", a.field);
    if (a.retryBusy) o.flag("retryBusy", true);
    if (!a.roomMode.empty()) o.str("room_mode", a.roomMode);
    if (const int wait = std::max(retryAfter, a.retryAfter); wait > 0) o.num("retryAfter", wait);
  }
  say_("yg " + o.text() + "\n");
}
void Host::push(const std::string& object) { say_("yg {\"push\":" + object + "}\n"); }

void Host::line(const std::string& line) {
  const size_t start = line.find('{');
  if (line.rfind("yg ", 0) != 0 || start == std::string::npos) return;
  const size_t last = line.find_last_not_of("\r\n");
  const V m = parsed(line.substr(start, last + 1 - start));
  const auto id = m.integer("id", 1, 9007199254740991);
  if (!id) {
    // yougame.h puts the id first: a request nobody can read is still answered.
    if (line.compare(start, 6, "{\"id\":") == 0)
      if (const long long n = std::atoll(line.c_str() + start + 6); n > 0) answer(n, Answer::bad("badRequest", "YouGame couldn't read this."));
    return;
  }
  const std::string type = text(m, "type");
  const auto done = [this, id = *id](const Answer& a) { answer(id, a); };

  if (type == "netOpen" && sets) rooms_.settle(sets());
  if (type.rfind("net", 0) == 0 || type.rfind("direct", 0) == 0) return rooms_.request(type, m, done);
  // The app presents failures. Standalone, acknowledge locally. A drain reply is a FIFO
  // barrier for earlier notices on this loop; end() still owns final journal capture.
  if (type == "matchFailed" || type == "replayDrain") return done(Answer::good("{}"));
  if (type == "hello") {
    if (slug_.empty()) {
      const auto game = text(m, "game");
      // The site's own rule for a game's address, checked before using the name for stored sign-in or URL paths.
      if (game.empty() || game.size() > 80 || game.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
        return done(Answer::bad("badRequest", "Invalid game name. Open the game from its YouGame page."));
      slug_ = game;
      version_ = copyVersion(text(m, "version"));
    }
    const bool ready = checkStore();
    done(Answer::good(hello(ready)));
    // A sign-in kept without its player's name (the site was away just then): asked once more.
    if (ready && !unread_ && !refresh_.empty() && (playerName_.empty() || playerId_.empty()) && !askedName_) {
      askedName_ = true;
      who([this] { if (!playerName_.empty()) push(R"({"type":"netReady"})"); });
    }
    return;
  }
  // Needs no hello and no sign-in: with the app open, the app had the hello (online.cpp, connects).
  if (type == "matchReceipt") {
    const std::string bytes = unhex(text(m, "receipt"));
    if (bytes.empty() || bytes.size() > 32768) return done(Answer::bad("badRequest", "Expected the match's receipt, in hex."));
    const bool current = m.flag("ended").value_or(false) && !playerId_.empty();
    // Capture a signed final result before starting HTTP. A close can arrive
    // before the log replies. Older, opaque receipts still need its id.
    const bool needsId = current && !replays_.result(bytes);
    return matchReceipt(bytes, [this, id = *id](Answer a, int wait) { answer(id, a, wait); },
                        needsId ? loop_.now() : 0, player_, m.flag("file")==true);
  }
  if (slug_.empty()) return done(Answer::bad("badRequest", "Say hello first."));
#ifdef BO_YOUGAME_CARD
  if (type == "signIn" || type == "signOut")
    return done(Answer::bad("signedOut", "Open the YouGame app to sign in."));
#else
  if (type == "signIn") return signIn(done, m.flag("replaceDamaged") == true);
  if (type == "cancelSignIn") {
    const bool pending = starting_ || !code_.device.empty();
    if (pending) {
      ++runs_;
      replaceDamaged_.clear();
      code_ = {};
      auto opening = std::exchange(starting_, Answered{});
      if (opening) opening(Answer::bad("declined", "Sign-in cancelled."));
      else push(R"({"type":"signInCancelled"})");
    }
    return done(Answer::good(Object().flag("cancelled", pending).text()));
  }
  if (type == "signOut") return signOut(done);
#endif
  if ((type == "replayList" && m.get("scope")) ||
      (type == "replayRead" && text(m, "replayId").rfind("shared:", 0) == 0))
    return siteCall(m, [this, id = *id](Answer a, int wait) { answer(id, a, wait); });
  if (type == "replayList") return replayGet("", done);
  if (type == "replayRead") {
    const auto replay = text(m, "replayId");
    if (replay.empty() || replay.size() > 128)
      return done(Answer::bad("badRequest", "Missing replay ID. Choose a replay from the list."));
    return replayGet(replay, done);
  }
  if (type == "repairPlayerKey") {
    const bool guest = m.flag("guest") == true;
    if (!guest && (refresh_.empty() || playerId_.size() <= 2)) return done(SIGNED_OUT);
    return done(playerKeys_.repair(slug_, guest ? "" : playerId_.substr(2), m));
  }
  if (type == "playerSeat") return playerSeat(m, done);
  if (type == "together") {
    if (refresh_.empty()) return done(SIGNED_OUT);
    return together_.request(slug_, m, done);
  }
  if (type == "gameState") return done(Answer::good("{}"));
  // A named kit invite can use either SDK envelope. Room creation and the
  // ordinary friend picker remain app-only.
  const bool ticketAsk = type == "mpTicket" || (type == "mpFriendRoom" && privateInvite(m));
  if ((type == "omcQueue" || ticketAsk) && m.get("omc_engine_release") &&
      !validEngineRelease(text(m, "omc_engine_release")))
    return done(Answer::bad("badRequest", BAD_ENGINE_RELEASE));
  // A guest search of a shared pool, no YouGame account (POST /api/omc/queue): Match::find in guest mode.
  if (type == "omcQueue") { replays_.guest(true); return omcQueue(m, done); }
  if (ticketAsk) {
    if (!m.get("omc_seats")) replays_.guest(false);
    if (refresh_.empty()) return done(SIGNED_OUT);
    return ticket(m, 0, false, [this, id = *id](const Answer& a, int retryAfter) { answer(id, a, retryAfter); });
  }
  // yougame.h then opens the feedback page in the browser.
  if (type == "openFeedback") return done(Answer::bad("notAvailable", "Open the YouGame app to use this."));
  const auto reply = [this, id = *id](Answer a, int wait) { answer(id, a, wait); };
  // These calls depend on the build even if no ticket has identified this copy yet.
  const bool restricted = type == "friendsLive" || type == "friendsLobbies" ||
                          type == "gameChatMute" || type == "gameChatMutes" || type == "gameChatDelete";
  if (type == "mpRank" || (restricted && !refresh_.empty())) {
    return build([this, m, reply, player = player_](const Answer& known) {
      if (stopped_) return;
      if (player != player_) return reply(SIGNED_OUT, 0);
      if (!known.ok && known.code != "unknown_build") return reply(known, 0);
      siteCall(m, reply);
    });
  }
  siteCall(m, reply);
}

void Host::poolCall(const std::string& game, const V& m, std::shared_ptr<const OmcSession> guest, Answered done, bool standalone) {
  const auto refused = Answer::bad("unavailable", "The pool is unavailable. Open the staging game.");
  if (stopped_ || (appStarted_ && !standalone) || site_ != "https://staging.yougame.co" || game.empty()) return done(refused);
  if (slug_.empty()) { slug_ = game; checkStore(); }
  if (slug_ != game) return done(refused);
  if (m.str("type") == "omcQueue" && guest) return omcQueue(m, done, std::move(guest));
  if (m.str("type") == "playerSeat") return playerSeat(m, done);
  if (m.str("type") == "mpTicket") {
    if (refresh_.empty()) return done(SIGNED_OUT);
    return ticket(m, 0, false, [done](Answer a, int) { done(std::move(a)); });
  }
  if (m.str("type") != "poolMember" || !m.get("headers")) return done(refused);
  // The client constructs the path and headers. No sign-in or redirect to Rooms.
  HttpRequest request;
  request.url = "https://rooms-staging.yougame.co/pool" + text(m,"path");
  request.replyLimit = 65536;
  if (m.str("body")) {
    request.method = "POST";
    request.type = "application/json";
    request.body = text(m,"body");
  }
  for (const auto& [k,v] : m.get("headers")->object) request.headers.emplace_back(k,v.string);
  http(std::move(request), [done](HttpReply r) {
    done(Answer::good(Object().num("status",r.status).str("body",r.body).str("next",r.poolNext).text()));
  });
}

// Keep the same player through token acquisition, the request and at most one 401 retry.
// No game-supplied origin, no guest fallback on a failed refresh.
void Host::siteRequest(HttpRequest r, bool fresh, SiteDone done) {
  auto send = [this, player = player_, r = std::move(r), fresh, done, inbox = inboxGeneration_](Answer auth) mutable {
    if (stopped_) return;
    if (player != player_) return done(SIGNED_OUT, 0);
    if (!auth.ok) return done(auth, 0);
    // A refresh can finish after loading started or another chat call withdrew consent.
    if (r.url == "/api/chats/unread" && (inbox != inboxGeneration_ || !inbox_.watching || (matchActive && matchActive())))
      return done(BUSY, 0);
    HttpRequest wire = r;
    wire.bearer = access_;
    wire.url = site_ + r.url;
    http(std::move(wire), [this, player, r = std::move(r), fresh, done](HttpReply reply) {
      if (stopped_) return;
      if (player != player_) return done(SIGNED_OUT, 0);
      if (reply.status == 401) {
        if (r.url == "/api/chats/unread") {
          // Renew on the next check, without a second unread request in the same minute.
          accessUntil_ = 0;
          return done(BUSY, reply.retryAfter);
        }
        if (!fresh && !refresh_.empty()) return siteRequest(r, true, done);
        return done(SIGNED_OUT, 0);
      }
      const bool chats = r.url.rfind("/api/chats/", 0) == 0;
      if (chats && r.method == "GET" && r.url != "/api/chats/unread" && reply.status == 200) {
        const auto rows = json::parseLoose(reply.body);
        if (rows && rows->type == V::Type::Array)
          return done(Answer::good(Object().raw("messages", dump(*rows)).text()), 0);
        if (!rows || !rows->str("error")) return done(Answer::bad("badReply", "Refresh the chat and try again."), 0);
      }
      const auto v = parsed(reply.body);
      if (reply.status >= 200 && reply.status < 300 && !v.str("error")) {
        if (v.type != V::Type::Object) return done(Answer::bad("badReply", "Couldn't read the reply. Try again."), 0);
        return done(Answer::good(dump(v)), 0);
      }
      if (chats || r.url == "/api/presence" || r.url == "/api/friends" || r.url == "/api/multiplayer/invite" || r.url.find("/social?part=friends") != std::string::npos)
        return done(socialRefusal(reply.status, v, chats && r.method == "POST"), int(v.integer("retryAfter", 1, 86400).value_or(reply.retryAfter)));
      auto failure = refusal(reply, v);
      if (failure.code.empty()) {
        switch (reply.status) {
          case 400: failure.code = "bad_request"; break;
          case 403: failure.code = "forbidden"; break;
          case 404: failure.code = "not_found"; break;
          case 409: failure.code = "conflict"; break;
          case 429: failure.code = "limit"; break;
          default: failure.code = "failed";
        }
      }
      failure.error = siteReason(failure, reply.status);
      done(failure, int(v.integer("retryAfter", 1, 86400).value_or(reply.retryAfter)));
    });
  };
  if (refresh_.empty()) send(Answer::good(""));
  else token(fresh, std::move(send));
}

// The app's answers and pushes as the game hears them ({"re":N,"ok":true,"result":{...}}, {"push":{...}}).
int Host::leaves(const std::string& said) {
  if (said.find("\"netBroker\"") == std::string::npos) return -1;
  const V m = parsed(said.substr(std::min(said.find('{'), said.size())));
  const V* in = m.get("result");
  if (const V* push = m.get("push")) in = push->get("result");
  const V* broker = in ? in->get("netBroker") : nullptr;
  if (!broker) return -1;
  return broker->integer("own", 1, 1) ? 1 : 0;
}
bool Host::concerns(const std::string& said) {
  for (const char* key : {"\"netBroker\"", "\"ticket\"", "\"netEnd\""})
    if (said.find(key) != std::string::npos) return true;
  return false;
}
void Host::heard(const std::string& said) {
  const V m = parsed(said.substr(std::min(said.find('{'), said.size())));
  const V* in = m.get("result");
  if (const V* push = m.get("push")) {
    if (text(*push, "type") == "netEnd") return rooms_.depart(0, false);
    in = push->get("result");
  }
  if (!in) return;
  if (const V* broker = in->get("netBroker")) {
    const V* direct = broker->get("direct");
    rooms_.relayOnly(direct && direct->flag("relayOnly") == true);
  }
  if (!text(*in, "ticket").empty()) rooms_.remember(*in);
}

std::string Host::hello(bool ready) const {
  Object o;
  if (!ready) o.flag("storePending", true);
  if (!ready && unread_) o.flag("storeUnread", true);
  if (!ready && !damaged_.empty()) o.flag("storeDamaged", true);
  o.num("v", 1).flag("app", false).flag("signedIn", !refresh_.empty()).num("lineMax", LINE_MAX_BYTES).num("playerSeat", 1).num("matchReceipt", 1).num("omcNativeTeams", 1);
  Object game;
  game.str("slug", slug_);
  if (!clientId_.empty()) game.str("id", clientId_);
  o.raw("game", game.text());
  if (!refresh_.empty() && !playerName_.empty())
    o.raw("player", Object().str("id", playerId_).str("name", playerName_).text()).flag("nameShared", true);
  else
    o.raw("player", "null");
  if (!refresh_.empty()) o.raw("together", Together::hello());
#ifdef YOUGAME_DEV_SITE
  o.str("siteUrl", site_); // so the game knows that it is this one
#endif
  return o.raw("netBroker", rooms_.hello()).text();
}

// The sign-in, kept between starts -----------------------------------------------------------------

V Host::kept(bool forRemoval) {
  damaged_.clear();
  std::string bytes;
  if (!platform_.readStored(site_ + "/" + slug_, loop_.now(), bytes)) {
    unread_ = true;
    return {};
  }
  const V v = parsed(bytes);
  unread_ = !bytes.empty() && text(v, "refresh").empty();
  if (unread_) damaged_ = sha256Hex(bytes);
  // The server has ended this session. Never load it again while deletion is pending.
  if (!forRemoval && !unread_ && !rejected_.empty()) {
    if (sha256Hex(text(v, "refresh")) == rejected_) return {};
    rejected_.clear();
  }
  return v;
}
void Host::load(const V& v) {
  loaded_ = true;
  refresh_ = text(v, "refresh");
  clientId_ = text(v, "client");
  playerId_ = text(v, "id");
  playerName_ = text(v, "name");
  replays_.session(slug_, appStarted_ || refresh_.empty() ? "" : playerId_, [this] { drainReceipts(); });
}
// A launcher may have signed in after the game's first hello. Don't ask
// Keychain on a timer: macOS keeps the game's own device sign-in.
void Host::watchStore() {
#if !defined(__APPLE__) || defined(YGONLINE_TEST)
  after(2000, [this] {
    // A slow store can leave this check overdue when the game closes. The close never waits for a second read.
    if (stopped_ || (closing && closing())) return;
    if (!unread_ && !starting_ && code_.device.empty() && !platform_.storeRefused(site_ + "/" + slug_))
      checkStore();
    watchStore();
  });
#endif
}
bool Host::checkStore() {
#ifdef BO_YOUGAME_CARD
  if (!watching_) { watching_ = true; load(V{}); }
  return true;
#else
  if (!watching_) { watching_ = true; watchStore(); }
  if (deviceUntil_ || held_) return true;
  unread_ = false;
  auto lock = platform_.lock(site_ + "/" + slug_);
  if (!lock) {
    loaded_ = true;
    // A writer blocks reading or rotating the saved session. It doesn't
    // prevent this copy from using the access it already has.
    return hasAccess();
  }
  if (!waiting_.empty()) return true;
  const V v = kept();
  // Not read isn't signed out: what this copy knows stays as it is.
  if (unread_) return hasAccess();
  // An open device page says nothing about the saved account. Only a confirmed
  // empty slot permits guest play. Don't swap accounts during approval.
  if (starting_ || !code_.device.empty()) return text(v, "refresh").empty();
  if (!loaded_) { lock.reset(); load(v); return true; }
  if (retrySave(text(v, "refresh"))) return true;
  if (!refresh_.empty()) {
    if (text(v, "refresh") == refresh_) return true;
    if (!text(v, "refresh").empty() && text(v, "id") == playerId_) {
      refresh_ = text(v, "refresh");
      return true;
    }
    forget();
    signedOut();
  }
  if (text(v, "refresh").empty() || text(v, "client").empty() ||
      text(v, "id").empty() || text(v, "name").empty()) return true;
  lock.reset();
  ++player_;
  load(v);
  push(R"({"type":"signedIn"})");
  push(R"({"type":"netReady"})");
  return true;
#endif
}
// Another copy of the game may have refreshed since: the kept token is then the good one, and using the old one would
// end the sign-in for both. False: the other copy signed in as someone else.
bool Host::adopt() {
  if (deviceUntil_) return true;
  const V v = kept();
  if (unread_) return false;
  if (retrySave(text(v, "refresh"))) return true;
  const std::string refresh = text(v, "refresh"), id = text(v, "id");
  if (refresh.empty()) return false;
  if (refresh == refresh_) return true;
  if (!playerId_.empty() && id != playerId_) return false;
  refresh_ = refresh;
  return true;
}
bool Host::save() {
  return platform_.writeStored(site_ + "/" + slug_, loop_.now(), Object().str("refresh", refresh_).str("client", clientId_)
                                                .str("id", playerId_).str("name", playerName_).text());
}
// Called under the slot lock. A different record wins over a delayed write.
// True means this snapshot was already spent, even if we just replaced it.
bool Host::retrySave(const std::string& stored) {
  const bool spent = !stale_.empty() && stored == stale_;
  if (!stale_.empty()) {
    if (stored != stale_) owner_.clear();
    else if (!save()) return true;
    stale_.clear();
  } else if (stored != refresh_) owner_.clear();
  if (!owner_.empty() && platform_.saveSecret(site_ + "/" + slug_ + "/launcher",
      Object().str("owner", owner_).str("hash", sha256Hex(refresh_)).text())) owner_.clear();
  return spent;
}

// A sign-in can also end by itself: it expired, or another copy signed out or changed the account. Then a set that is
// being played or reported keeps its own room's ticket. It is never renewed, and Rooms decides how long it counts.
void Host::signedOut(bool chosen) {
  rooms_.depart(playing ? playing() : 0, true, sets && !chosen ? sets() : std::vector<Rooms::Seat>{});
  push(R"({"type":"signedOut"})");
  push(R"({"type":"netReady"})");  // older headers refresh their cached hello
}

// Deletes the kept sign-in if it is this copy's. False: it may still be there.
bool Host::eraseStored() {
  if (deviceUntil_) return true;  // never kept
  const auto stored = text(kept(true), "refresh");
  if (unread_) return false;
  if (stored.empty()) return true;
  if (refresh_.empty()) {
    if (rejected_.empty() || sha256Hex(stored) != rejected_) return true;
  } else if (stored != refresh_ && (stale_.empty() || stored != stale_)) return true;
  return platform_.saveSecret(site_ + "/" + slug_, "");
}

void Host::forget() {
  stopFeeds();
  replays_.stop();
  together_.end("account");
  deviceUntil_ = 0;
  stale_.clear();
  owner_.clear();
  ++player_;
  refresh_.clear();
  access_.clear();
  playerId_.clear();
  playerName_.clear();
}

bool Host::takeTokens(const std::string& body) {
  const V v = parsed(body);
  const std::string access = text(v, "access_token"), refresh = text(v, "refresh_token");
  if (access.empty() || refresh.empty()) return false;
  // Kept before the new access token is used: the old refresh token is spent.
  // A separate non-authorizing marker follows rotations only when it matched
  // the exact credential we spent. Never attach a device login to a launcher.
#if !defined(__APPLE__) || defined(YGONLINE_TEST)
  const auto ownerKey = site_ + "/" + slug_ + "/launcher";
  const auto owner = held_ && !refresh_.empty() ? parsed(platform_.loadSecret(ownerKey)) : V{};
  if (!text(owner, "owner").empty() && text(owner, "hash") == sha256Hex(refresh_))
    owner_ = text(owner, "owner");
#endif
  if (held_ && !deviceUntil_ && stale_.empty()) stale_ = refresh_;
  refresh_ = refresh;
  if (!stale_.empty()) retrySave(stale_);
  access_ = access;
  accessUntil_ = loop_.now() + v.integer("expires_in", 60, 86400).value_or(3600) * 1000 - TOKEN_MARGIN_MS;
  return true;
}

void Host::client(Ready done, int64_t signInRun) {
  if (!clientId_.empty()) return done(Answer::good(""));
  HttpRequest r;
  r.url = site_ + "/oauth/game-client?game=" + encode(slug_);
  http(r, [this, done, signInRun](HttpReply reply) {
    if (signInRun && signInRun != runs_) return;
    const V v = parsed(reply.body);
    clientId_ = reply.status == 200 ? text(v, "client_id") : "";
    if (!clientId_.empty()) return done(Answer::good(""));
    if (reply.status == 0) return done(OFFLINE);
    if (reply.status == 429 || reply.status >= 500) return done(BUSY);
    done(Answer::bad("notAvailable", "This game isn't on YouGame right now."));
  });
}

// Signing in: YouGame's page in the player's browser -------------------------------------------------

void Host::signIn(Answered done, bool replaceDamaged) {
#ifdef YOUGAME_DEV_SITE
  return done(Answer::bad("unavailable", "This test copy plays without a YouGame account."));
#endif
  if (!refresh_.empty()) return done(Answer::bad("alreadySignedIn", "You're already signed in to YouGame."));
  if (starting_) return done(Answer::bad("busy", "Your browser is opening."));
  // Asked again while the page waits: the same page, not a second code.
  if (!code_.device.empty() && loop_.now() < code_.until) {
    platform_.openBrowser(code_.page);
    return done(Answer::good(code_.opened));
  }
  // A game can also open the sign-in page automatically. Only an explicit
  // repair request authorizes replacing the exact damaged entry we reported.
  if (!damaged_.empty() && !replaceDamaged)
    return done(Answer::bad("damaged_sign_in", "Your saved sign-in is damaged. Choose Sign in again."));
  if (replaceDamaged && damaged_.empty())
    return done(Answer::bad("busy", "Your saved sign-in changed. Try again."));
  replaceDamaged_ = replaceDamaged ? damaged_ : "";
  code_ = {};
  starting_ = std::move(done);
  const auto run = ++runs_;
  client([this](const Answer& a) {
    if (a.ok) return startSignIn();
    std::exchange(starting_, Answered{})(a);
  }, run);
}

void Host::startSignIn() {
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/device_authorization";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"client_id", clientId_}, {"scope", "player"}});
  http(r, [this, run = runs_](HttpReply reply) {
    if (run != runs_) return;
    auto done = std::exchange(starting_, Answered{});
    const V v = parsed(reply.body);
    Code code;
    code.device = text(v, "device_code");
    code.user = text(v, "user_code");
    code.page = text(v, "verification_uri_complete");
    if (reply.status != 200 || code.device.empty() || code.page.rfind(site_ + "/", 0) != 0)
      return done(reply.status == 0 ? OFFLINE : reply.status == 429 || reply.status >= 500 ? BUSY
                  : Answer::bad("signInFailed", "Couldn't start the sign-in. Try again."));
    const int64_t expires = v.integer("expires_in", 30, 3600).value_or(600);
    code.until = loop_.now() + expires * 1000;
    code.interval = v.integer("interval", 1, 120).value_or(5) * 1000;
    code.run = run;
    const bool opened = platform_.openBrowser(code.page);
    // The code goes with every answer, as the desktop app's does: a browser that "opened" may never
    // show (no screen, over ssh, Linux without a desktop), and the player can type it on any device.
    code.opened = Object().flag("opened", opened).str("where", opened ? "browser" : "code")
                      .raw("code", Object().str("user_code", code.user).str("verify_url", text(v, "verification_uri"))
                                       .str("qr_text", code.page).num("expires_in", expires).text()).text();
    code_ = code;
    after(code_.interval, [this, run = code.run] { if (code_.run == run) poll(); });
    done(Answer::good(code_.opened));
  });
}

void Host::signInOver(const char* type) {
  code_ = {};
  push(Object().str("type", type).text());
}

void Host::poll() {
  if (code_.device.empty()) return;
  if (loop_.now() >= code_.until) return signInOver("signInExpired");
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/token";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"grant_type", "urn:ietf:params:oauth:grant-type:device_code"}, {"device_code", code_.device}, {"client_id", clientId_}});
  http(r, [this, run = code_.run](HttpReply reply) {
    if (code_.run != run || code_.device.empty()) return;
    if (reply.status == 200) {
      if (!takeTokens(reply.body)) return signInOver("signInFailed");
      code_ = {};
      loaded_ = true;
      deviceUntil_ = loop_.now() + 10000;
      storeDevice();
      platform_.log("signed in");
      return who([this, player = player_] {
        if (player != player_) return;
        push(R"({"type":"signedIn"})");
        push(R"({"type":"netReady"})");  // yougame.h asks hello again: the player's name is in it
      });
    }
    const V v = parsed(reply.body);
    const std::string error = text(v, "error");
    int64_t wait = code_.interval;
    if (reply.status == 400 && error == "slow_down")
      wait = code_.interval = v.integer("interval", 1, 120).value_or(code_.interval / 1000 + 5) * 1000;
    else if (reply.status == 400 && error == "expired_token")
      return signInOver("signInExpired");
    else if (reply.status == 400 && error != "authorization_pending")
      return signInOver("signInFailed");
    else if (reply.status == 401)
      return signInOver("signInFailed");
    else if (reply.retryAfter > 0)
      wait = std::max<int64_t>(wait, reply.retryAfter * 1000LL);
    after(wait, [this, run] { if (code_.run == run) poll(); });
  });
}

void Host::storeDevice() {
  if (stopped_ || deviceUntil_ <= 0) return;
  const auto lock = platform_.lock(site_ + "/" + slug_);
  if (lock) {
    // Recheck under lock after browser approval. A changed or inaccessible slot wins.
    const auto saved = text(kept(), "refresh");
    const bool allowed = replaceDamaged_.empty() ? !unread_ && (saved.empty() || saved == refresh_)
                                                  : damaged_ == replaceDamaged_;
    replaceDamaged_.clear();
    if (allowed && save()) {
      deviceUntil_ = 0;
      damaged_.clear();
      unread_ = false;
      return;
    }
  }
  // Retry lock contention only. A refusal is final for this device approval.
  if (lock || loop_.now() >= deviceUntil_) {
    deviceUntil_ = -1;
    platform_.log("signed in for this run only");
    return;
  }
  after(200, [this, player = player_] { if (player == player_) storeDevice(); });
}

void Host::signOut(Answered done) {
  if (refresh_.empty() && rejected_.empty())
    return done(unread_ ? Answer::bad("busy", STORE_UNREAD) : Answer::good("{}"));
  const auto held = held_ || deviceUntil_ ? held_ : platform_.lock(site_ + "/" + slug_);
  if (!held && !deviceUntil_) return done(BUSY);
  if (refresh_.empty()) {  // Retry only the local cleanup of an already rejected session.
    if (!eraseStored()) return done(SIGN_OUT_FAILED);
    rejected_.clear();
    return done(Answer::good("{}"));
  }
  if (!adopt() && unread_) return done(Answer::bad("busy", STORE_UNREAD));
  // A sign-in that stays in the store would be back within seconds. So nothing else ends before it is gone.
  if (!eraseStored()) return done(SIGN_OUT_FAILED);
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/revoke";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"token", refresh_}, {"client_id", clientId_}});
  forget();
  http(r, [](HttpReply) {});
  done(Answer::good("{}"));
  signedOut(true);
}

void Host::playerSeat(const V& m, Answered done) {
  if (!PlayerKeys::valid(m)) return done(Answer::bad("badRequest", "Expected a profile and a session public key."));
  const int64_t deadline = loop_.now() + 3000;
  const auto ready = [this, m, done, deadline] {
    // A test build, or a program YouGame doesn't know, plays with the guest key: its results stay off the player's account.
    // A guest search's seat is the guest key its queue request was delegated by.
    const bool own = !m.flag("guest").value_or(false) && !refresh_.empty() && !playerId_.empty() && !buildId_.empty() && !testBuild_;
    if (m.flag("require_account")==true && (!own || standIn_))
      return done(Answer::bad("search_unavailable", "Couldn't verify the Ranked player."));
    // Bind a test guest to this sign-in and build before it delegates the match. Explicit
    // guest searches still need the exact guest key that signed their queue request.
    const bool test = testBuild_ && !standIn_ && !appStarted_ && !m.flag("guest").value_or(false) &&
                      !refresh_.empty() && !playerId_.empty() && !buildId_.empty();
    const auto scope = test ? sha256Hex(site_ + '\0' + slug_ + '\0' + buildId_ + '\0' +
                                        playerId_.substr(2) + '\0' + text(m, "profile")) : "";
    if (!m.integer("seat", 1, 7)) replays_.guest(!own && !test, scope);
    const std::string account = own ? playerId_.substr(2) : "";  // without its "u-"
    playerKeys_.seat(slug_, m, account, [this, player = player_](std::string body, std::function<void(HttpReply)> reply) {
      token(false, [this, player, body, reply](Answer a) {
        if (!a.ok || player != player_) return reply({});
        auto v = parsed(body);
        Object o;
        o.str("slug", slug_);
        for (const char* f : {"profile", "player", "proof"}) o.str(f, text(v, f));
        o.num("time", v.integer("time", 0, INT64_MAX).value_or(0));
        HttpRequest r;
        r.method = "POST";
        r.url = site_ + "/api/results/voucher";
        r.type = "application/json";
        r.body = o.text();
        r.bearer = access_;
        http(r, [this, player, reply](HttpReply r) { reply(player == player_ ? r : HttpReply{}); });
      });
    }, done, deadline - loop_.now(), scope);
  };
  if (refresh_.empty() || m.flag("guest").value_or(false)) return ready();
  auto asked = std::make_shared<bool>(false);
  const auto once = [asked, ready] { if (!*asked) { *asked = true; ready(); } };
  const auto timer = after(3000, once);
  build([this, timer, once](const Answer& known) {
    const auto go = [this, timer, once] { loop_.cancel(timer); once(); };
    if (!known.ok || !playerId_.empty()) return go();
    who(go);
  });
}

// Only the game from hello. Never follow a URL in a row or accept an origin from the game.
// A second GET is needed for recordings stored as bytes. Never mix two players across the reads.
void Host::replayGet(std::string id, Ready done, std::string metadata, bool fresh) {
  token(fresh, [this, player = player_, id, done, metadata, fresh](Answer auth) {
    if (player != player_) return done(SIGNED_OUT);
    if (!auth.ok) return done(auth);
    HttpRequest r;
    r.url = site_ + (metadata.empty() ? "/api/replays?" : "/api/replays/body?") +
        "slug=" + encode(slug_) + (id.empty() ? "&list=1" : "&id=" + encode(id));
    r.bearer = access_;
    r.replyLimit = (metadata.empty() ? 2 : 20) * 1024 * 1024;
    http(std::move(r), [this, player, id, done, metadata, fresh](HttpReply reply) {
      if (player != player_) return done(SIGNED_OUT);
      if (reply.status == 401 && !fresh) return replayGet(id, done, metadata, true);
      if (reply.status == 401) return done(SIGNED_OUT);
      if (reply.status == 404) return done(Answer::bad("not_found", "Replay unavailable. Choose another replay."));
      if (reply.status != 200) return done(refusal(reply, parsed(reply.body)));
      const auto invalid = Answer::bad("badReply", "Couldn't read the replay data. Try again.");
      if (!metadata.empty()) {
        if (reply.body.empty()) return done(invalid);
        auto row = metadata;
        row.pop_back(); // the compact object from dump below
        return done(Answer::good(row + ",\"base64\":\"" + omcBase64(reply.body) + "\"}"));
      }
      const V row = parsed(reply.body);
      if (id.empty()) {
        const auto* list = row.get("replays");
        if (!list || list->type != V::Type::Array) return done(invalid);
      } else {
        if (text(row, "id") != id) return done(invalid);
        const auto kind = text(row, "kind");
        if (kind == "file" || kind == "match" || kind == "state" || kind == "orca")
          return replayGet(id, done, dump(row));
        if (kind == "feed") return done(Answer::bad("notYet", "This replay needs a stream. Open it in the YouGame app."));
        if (!row.get("replay")) return done(invalid);
      }
      // Preserve the original input events, including nested game data, exactly.
      done(Answer::good(reply.body));
    });
  });
}

// The player's name and id, as the site gives them. Signed in stands either way.
void Host::who(std::function<void()> done) {
  token(false, [this, done](const Answer& a) {
    if (!a.ok) return done();
    HttpRequest r;
    r.url = site_ + "/api/multiplayer/code";
    r.bearer = access_;
    http(r, [this, done, player = player_](HttpReply reply) {
      const V v = parsed(reply.body);
      if (reply.status == 200 && player == player_ && !refresh_.empty() && !text(v, "account").empty()) {
        playerId_ = "u-" + text(v, "account");
        playerName_ = text(v, "name");
        if (!appStarted_) replays_.session(slug_, playerId_);
        // Not kept while another copy writes: the next start asks again.
        if (!deviceUntil_) {
          if (const auto held = platform_.lock(site_ + "/" + slug_); held && adopt() && stale_.empty()) save();
        }
      }
      done();
    });
  });
}

bool Host::hasAccess() const {
  return !refresh_.empty() && !access_.empty() && loop_.now() < accessUntil_;
}

// Good when access_ works now. One refresh at a time.
void Host::token(bool fresh, Ready done) {
  if (refresh_.empty()) return done(SIGNED_OUT);
  if (!fresh && hasAccess()) return done(Answer::good(""));
  waiting_.push_back(std::move(done));
  if (waiting_.size() == 1) refresh(0);
}

void Host::refresh(int waited) {
  client([this, waited](const Answer& a) {
    if (!a.ok) return refreshed(a);
    if (refresh_.empty()) return refreshed(SIGNED_OUT);
    if (deviceUntil_ < 0) return spend(0);  // private to this run
    held_ = platform_.lock(site_ + "/" + slug_);
    if (!held_) {  // another copy of the game is refreshing
      if (waited >= 80) return refreshed(BUSY);
      after(250, [this, waited] { refresh(waited + 1); });
      return;
    }
    if (!adopt()) {
      if (unread_) return refreshed(Answer::bad("busy", STORE_UNREAD));
      forget();
      signedOut();
      return refreshed(SIGNED_OUT);
    }
    spend(0);
  });
}
void Host::spend(int tries) {
  if (refresh_.empty()) return refreshed(SIGNED_OUT);
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/oauth/token";
  r.type = "application/x-www-form-urlencoded";
  r.body = form({{"grant_type", "refresh_token"}, {"refresh_token", refresh_}, {"client_id", clientId_}});
  http(r, [this, tries, used = refresh_](HttpReply reply) {
    if (refresh_ != used) return refreshed(refresh_.empty() ? SIGNED_OUT : OFFLINE);  // signed out meanwhile
    if (reply.status == 200) return refreshed(takeTokens(reply.body) ? Answer::good("") : OFFLINE);
    // A lost answer may have spent the token: the site takes it once more within a minute.
    if (reply.status == 0 && tries == 0) {
      after(1000, [this] { spend(1); });
      return;
    }
    if (reply.status == 400 && text(parsed(reply.body), "error") == "invalid_grant") {
      const bool erased = eraseStored();
      if (!erased) rejected_ = sha256Hex(stale_.empty() ? refresh_ : stale_);
      forget();
      signedOut();
      return refreshed(erased ? SIGNED_OUT : SIGN_OUT_FAILED);
    }
    refreshed(reply.status == 0 ? OFFLINE : reply.status == 401 ? Answer::bad("notAvailable", "This game isn't on YouGame right now.") : BUSY);
  });
}
void Host::refreshed(const Answer& a) {
  held_.reset();
  if (ended_) ended_();
  std::vector<Ready> waiting;
  waiting.swap(waiting_);
  for (const Ready& ready : waiting) ready(a);
}

// Finding a match ----------------------------------------------------------------------------------

// This machine as the site names a build's system; null on one it has none for.
const char* Host::hostSystem() {
#if defined(_WIN32)
#define YG_OS "windows"
#elif defined(__APPLE__)
#define YG_OS "macos"
#elif defined(__linux__)
#define YG_OS "linux"
#endif
#if defined(__x86_64__) || defined(_M_X64)
#define YG_CPU "x64"
#elif defined(__aarch64__) || defined(_M_ARM64)
#define YG_CPU "arm64"
#endif
#if defined(YG_OS) && defined(YG_CPU)
  return YG_OS "-" YG_CPU;
#else
  return nullptr;
#endif
#undef YG_OS
#undef YG_CPU
}

// The game's version as the site may be told it: trimmed, printable ASCII, 1 to 64.
std::string Host::copyVersion(const std::string& v) {
  const size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  std::string t = v.substr(a, b + 1 - a);
  if (t.size() > 64) return "";
  for (unsigned char c : t)
    if (c < 0x20 || c > 0x7e) return "";
  return t;
}

// Public, and never with the player's sign-in.
void Host::byFile(std::function<void(HttpReply)> done) {
  HttpRequest r;
  r.url = site_ + "/api/native/builds/by-file?slug=" + encode(slug_) + "&sha256=" + programSha_;
  // As the app's own lookup sends them: with the game's version and this machine's
  // system the site can name the listing's build for a copy no build row names, so an older copy hears
  // "update to play online" from the ticket route instead of "doesn't recognise this copy".
  if (!version_.empty()) r.url += "&version=" + encode(version_);
  if (const char* system = hostSystem()) r.url += "&system=" + std::string(system);
  http(r, [this, done = std::move(done)](HttpReply reply) {
    // 410: a newer build replaced this one. Any other answer says nothing about its age.
    if (newer && (reply.status == 200 || reply.status == 410))
      newer(reply.status == 410 || parsed(reply.body).flag("current") == false);
    done(std::move(reply));
  });
}
// A guest search never asks which build this is. The answer can come late or not at all: nothing waits for it.
void Host::checkVersion() {
  if (stopped_ || loop_.now() < versionNext_) return;
  versionNext_ = loop_.now() + 600000;
  const auto ask = [this](std::string sha) {
    if (stopped_ || sha.empty()) return;
    programSha_ = std::move(sha);
    byFile([](HttpReply) {});
  };
  if (!programSha_.empty()) return ask(programSha_);
  platform_.hashProgram([alive = alive_, ask](std::string sha) { if (*alive) ask(std::move(sha)); });
}

void Host::build(Ready done) {
  // A stand-in is asked again at every search: once this copy's own upload finishes (or its version is listed), the
  // site names its real build, and its test branch's or version's pool with it. A failed re-ask keeps the stand-in.
  if (!buildId_.empty() && !standIn_) return done(Answer::good(""));
  const std::string sha = platform_.programSha256();
  programSha_ = sha;
  const Answer unknown = Answer::bad("unknown_build", "YouGame doesn't recognise this copy. Get the game from its page, then try again.");
  if (sha.empty()) return done(unknown);
  byFile([this, done, unknown](HttpReply reply) {
    if (reply.status == 200) {
      const V v = parsed(reply.body);
      if (!text(v, "build_id").empty()) {
        buildId_ = text(v, "build_id");
        testBuild_ = v.flag("test_build").value_or(false);
        branchId_ = text(v, "branch_id");
        standIn_ = text(v, "by") == "listing";
        replays_.build(standIn_ ? "" : buildId_); // a stand-in is the listing's build, not the one that recorded
      }
    }
    if (!buildId_.empty()) return done(Answer::good(""));
    // 410: a newer build took this one's place (the app's build_replaced).
    if (reply.status == 410)
      return done(Answer::bad("build_replaced", "This copy is out of date. Get the newest one from its page to play online."));
    done(reply.status == 0 ? OFFLINE : reply.status == 404 ? unknown : BUSY);
  });
}

// A signed-in search by connect code. Without "private" the same field names a friend (the friend mode).
static bool accountDirect(const V& m) { return m.str("queue") == "private" && connectCode(text(m, "direct")); }

void Host::ticket(const V& m, int tries, bool fresh, std::function<void(Answer, int)> done) {
  if (m.get("opponent_game") && (text(m,"direct").find_first_not_of(" \t\r\n")==std::string::npos ||
                                 !opponentGameId(text(m,"opponent_game"))))
    return done(Answer::bad("badRequest", "Choose a game for the opponent's code."),0);
  build([this, m, tries, fresh, done](const Answer& known) {
    // A cup takes a program the site doesn't know, or only stands a build in for, as one that names no build: its
    // code is checked against the account, and rooms compares the gameplay files. Not one that is out of date.
    const bool unnamed = rankedRequest(m) && m.str("mode")=="cup" && !programSha_.empty() && (standIn_ || known.code=="unknown_build");
    if (!known.ok && !unnamed) return done(known, 0);
    token(fresh, [this, m, tries, fresh, done, unnamed](const Answer& ready) {
      if (!ready.ok) return done(ready, 0);
      // The page's own request for a native game.
      Object o;
      o.str("slug", slug_);
      if (!unnamed) o.str("native_build", buildId_);
      o.str("player_id", anonymousId_).str("name", playerName_.empty() ? "Player" : playerName_);
      const bool ranked = rankedRequest(m);
      const bool casualGroup = teamRequest(m);
      const bool hosted = !ranked && !casualGroup && privateInvite(m);
      const bool direct = !ranked && !casualGroup && !hosted && accountDirect(m);
      if ((m.get("cup") || m.str("mode")=="cup") &&
          (!ranked || m.str("mode")!="cup" || !cupCode(text(m,"cup"))))
        return done(Answer::bad("cup_unknown", "That match code isn't right. Check it and try again."), 0);
      if (!casualGroup && m.get("omc_pair"))
        return done(Answer::bad("badRequest", "Invalid group search details."), 0);
      o.flag("anonymous", false);
      if (casualGroup) {
        if (!validPublicRequest(m,true) || standIn_ || programSha_.size()!=64)
          return done(Answer::bad("badRequest", "Invalid group search details."), 0);
        o.str("queue","casual").num("players",4).str("mode","2v2").num("omc_link",1)
         .raw("lobby",dump(*m.get("lobby"))).str("omc_player",text(m,"omc_player"));
        if (m.get("local_players")) o.num("local_players",1);
        if (const auto* pair=m.get("omc_pair")) o.raw("omc_pair",dump(*pair));
      } else if (ranked) {
        if (!validPublicRequest(m,false) || (standIn_ && !unnamed) || programSha_.size()!=64 ||
            programSha_.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos)
          return done(Answer::bad("search_unavailable", "Ranked isn't available right now"), 0);
        if (m.str("mode")=="cup") o.str("cup",text(m,"cup"));
        else o.num("local_players",1);
        o.str("queue","casual").num("players",2).str("mode",text(m,"mode"))
         .raw("lobby",dump(*m.get("lobby"))).str("omc_player",text(m,"omc_player"));
      } else if (hosted) {
        if (!writeGroupTicket(m, o))
          return done(Answer::bad("badRequest", "Invalid private match details. Reopen the invite."), 0);
      } else {
        const bool create=m.get("create_room") || m.get("room_code");
        // No room_code at all: the site makes one. One that is there has to be right.
        if (create && (m.flag("create_room")!=true || (m.get("room_code") && !externalRoom(text(m,"room_code"))) || m.get("room") || m.get("direct")))
          return done(Answer::bad("bad_options",ROOM_UNAVAILABLE),0);
        if ((create || direct || shortRoom(text(m,"room"))) && (!m.integer("players",2,2) || m.flag("ranked")==true))
          return done(Answer::bad("bad_options",ROOM_UNAVAILABLE),0);
        if (direct && (create || m.get("room")))
          return done(Answer::bad("bad_options",ROOM_UNAVAILABLE),0);
        const bool closed = codeRequest(m);
        o.str("queue", closed ? "private" : m.flag("ranked").value_or(false) ? "ranked" : "casual");
        if (closed) {
          o.flag("public", false).str("visibility", "invite");
          for (const char* key : {"opponent_game", "create_room", "room_code"})
            if (const V* value = m.get(key)) o.raw(key, dump(*value));
        } else if (const V* value = m.get("public")) o.raw("public", dump(*value));
        for (const char* key : {"links_flag", "players", "mode", "lobby", "direct", "room", "local_players", "omc_seats", "omc_major", "omc_minor"})
          if (const V* value = m.get(key)) o.raw(key, dump(*value));
        if (text(m, "afterMatch") == "stay") o.str("after_match", "stay");
      }
      // This copy's omc name tag (Match::find puts it on the request): the site finds the copy's replay-equivalence
      // group by it when the build posted no playback result of its own. Only a 64 lower-case hex tag goes on.
      if (const std::string tag = text(m, "omc_fingerprint");
          tag.size() == 64 && tag.find_first_not_of("0123456789abcdef") == std::string::npos)
        o.str("omc_fingerprint", tag);
      if (auto release = m.str("omc_engine_release")) o.str("omc_engine_release", *release);
      // The Ed25519 public key a queue Find's session will sign this match's receipt with (Match::find makes it before
      // the ticket): the site signs it into the go so the receipt links to this seat. Only 64 lower-case hex goes on.
      if (const std::string key = text(m, "omc_session");
          key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos)
        o.str("omc_session", key);
      // The game's own matchmaker (Match::find puts it on the request): the site
      // signs it, and rooms never pairs two seats with the same one. Only 1-32 of a-z 0-9 - goes on.
      if (const std::string om = text(m, "own_mm");
          !hosted && ownName(om)) {
        o.str("own_mm", om);
        if (const std::string key = text(m, "own_mm_key");
            !ranked && !casualGroup && !codeRequest(m) && !m.get("direct") && !m.get("room") &&
            !m.get("create_room") && m.flag("ranked")!=true && ownName(key)) o.str("own_mm_key", key);
      }
      // The game's own version, as the app's ticket sends it: a copy the site
      // stood a listed build in for plays in its own version's pool, never the
      // listed build's.
      if (!version_.empty() && !unnamed) o.str("copy_version", version_);
      // For the pool's build-pair record only, never matching: the program this seat
      // runs, and the name and version the game's omc HELLO gives (Match::find puts it on the request).
      if (programSha_.size() == 64 && !unnamed) o.str("copy_sha256", programSha_);
      if (const std::string name = text(m, "copy_build"); !name.empty() && name.size() <= 256) o.str("copy_build", name);
      // The site stood the live build in for this copy (by-file `by: "listing"`): it pools the copy by its own version.
      if (standIn_ && !unnamed) o.str("copy_by", "listing");
      if (agentTest) o.flag("omc_agent_test", true);  // an agent test seat, signed in or a guest: production refuses it (not agent_test: the online suites' queue-apart mark)
      HttpRequest r;
      r.method = "POST";
      r.url = site_ + "/api/multiplayer/ticket";
      r.type = "application/json";
      r.body = o.text();
      r.bearer = access_;
      http(r, [this, m, tries, fresh, done, requestPlayer = player_](HttpReply reply) {
        if (requestPlayer != player_) return done(SIGNED_OUT, 0);  // signed out while the site answered
        const V v = parsed(reply.body);
        const bool direct = accountDirect(m);
        const bool closed = codeRequest(m);
        // What the site says about a search by code. "direct" is a transport flag, only direct_code acknowledges it.
        const auto echo = [&v](Object& out) {
          for (const char* key : {"direct_code", "opponent_code", "opponent_game", "create_room", "room_code", "code_shared"})
            if (const V* value = v.get(key)) out.raw(key, dump(*value));
        };
        if (closed && reply.status == 202) {
          if (m.get("direct") && v.flag("direct_code") != true)
            return done(Answer::bad("unsupported", "Direct matches aren't available here yet."), 0);
          if (text(v, "code") != "waiting") return done(Answer::bad("badAnswer", "This search is unavailable."), 0);
          int delay = reply.retryAfter;
          for (const char* key : {"retryAfter", "retry_after"})
            if (const auto n = v.integer(key, 0, 86400)) delay = std::max(delay, int(*n));
          // The site holds a search for 15 seconds, so ask again well before that.
          Object waiting;
          waiting.flag("waiting", true).str("code", "waiting").num("retryAfter", std::clamp(delay, 5, 86400));
          echo(waiting);
          if (!text(v, "room").empty()) waiting.str("room", text(v, "room"));
          return done(Answer::good(waiting.text()), 0);
        }
        if (reply.status == 200 && !text(v, "ticket").empty()) {
          Object out;
          if (closed) echo(out);
          for (const char* key : {"url", "ticket", "room", "queue", "rating", "rank", "ice", "server", "world", "playlist", "reason",
                                  "bestOf", "winsRequired", "rulesVersion", "direct", "tourney", "account"})
            if (const V* value = v.get(key)) out.raw(key, dump(*value));
          if (closed && shortRoom(text(m,"room")))
            if (const V* host = v.get("room_host")) out.raw("room_host", dump(*host));
          if (rankedRequest(m)) {
            const bool cup=m.str("mode")=="cup";
            if (v.str("mode")!=m.str("mode") || (cup ? !v.get("cup") || v.get("cup")->type!=V::Type::Object : v.flag("bo3")!=true) ||
                v.str("queue")!="casual" ||
                text(v,"url").empty() || !v.get("player") || text(*v.get("player"),"id").empty() || !text(v,"room").empty())
              return done(Answer::bad("search_unavailable", "Ranked is unavailable."), 0);
            if (cup) out.str("mode","cup").raw("cup",dump(*v.get("cup")));
            else out.str("mode","bo3").flag("bo3",true);
          }
          if (teamRequest(m)) {
            const auto* pair=m.get("omc_pair");
            if (v.str("mode")!="2v2" || v.str("queue")!="casual" || !text(v,"room").empty() ||
                (pair && v.str("pair")!=pair->str("id")))
              return done(Answer::bad("search_unavailable", "This team search isn't available right now."), 0);
            out.str("mode","2v2");
            if (pair) out.str("pair",text(v,"pair"));
          }
          if (m.integer("omc_major", 1, 1) || teamRequest(m))
            if (const auto* eq = v.get("equiv")) out.raw("equiv", dump(*eq));
          const V* player = v.get("player");
          out.raw("player", Object().str("id", player ? text(*player, "id") : "")
                                .str("name", player ? text(*player, "name") : "").text());
          rooms_.remember(v, true);
          return done(Answer::good(out.text()), 0);
        }
        // An access token that ended early: one fresh one.
        if (reply.status == 401 && !fresh) return ticket(m, tries, true, done);
        if (reply.status == 503 && text(v, "code") == "busy" && tries < 2) {
          after(1000 * (tries + 1), [this, m, tries, done] { ticket(m, tries + 1, false, done); });
          return;
        }
        Answer why = refusal(reply, v);
        if (reply.status == 401) why = SIGNED_OUT;
        if (direct && reply.status == 429) why = Answer::bad("rate", "Too many tries. Try again in a minute.");
        // A Direct lookup has no room yet. Keep the site's reason for the game.
        if (m.flag("create_room") == true || shortRoom(text(m, "room")))
          roomWords(why, reply.status, v, text(m, "room"), text(m, "mode"));
        if (!m.get("cup")) platform_.log("match refused: " + std::to_string(reply.status) + " " + why.code);
        int after = reply.retryAfter;
        for (const char* key : {"retryAfter", "retry_after"})
          if (const auto n = v.integer(key, 1, 86400)) after = std::max(after,static_cast<int>(*n));
        done(why, after);
      });
    });
  });
}

// A guest's search of a shared pool: the
// queue Find's session key (omc_seed, Match::findKey) signs the request, the guest player key delegates the seat, and
// the answer's socket opens exactly as written with its upgrade signed by the same key (Rooms::guest). No account.
struct Host::OmcAsk {
  std::string mode, channel, name, build, om, omKey, fingerprint, engineRelease, profile, pub, player, room;
  std::string direct, ownCode, opponentGame, alias, pairId, partner, cup;
  bool create = false, linkVersion = false;
  bool coded() const { return create || !direct.empty() || shortRoom(room); }
  bool privateRoom() const { return coded() || !room.empty(); }
  V seat;  // {profile, session}: what PlayerKeys delegates
  std::vector<V> seats;
  int minor = 0;
};
void Host::omcQueue(const V& m, Answered done, std::shared_ptr<const OmcSession> session) {
  std::string hexSeed = text(m, "omc_seed"), seed = unhex(hexSeed);
  if (!session) session = std::make_shared<const OmcSession>(seed);
  crypto_wipe(hexSeed.data(), hexSeed.size());
  crypto_wipe(seed.data(), seed.size());
  const std::string fingerprint = unhex(text(m, "omc_fingerprint")), profile = text(m, "profile");
  if (!session->ok()) return done(Answer::bad("badRequest", "Expected the search's session key."));
  if (fingerprint.size() != 32) return done(Answer::bad("badRequest", "A guest search needs the game's omc_fingerprint (32 bytes, hex)."));
  const std::string pub = session->publicKey();
  std::string pubHex;
  for (const unsigned char c : pub) pubHex += "0123456789abcdef"[c >> 4], pubHex += "0123456789abcdef"[c & 15];
  const V seatAsk = parsed(Object().str("profile", profile).str("session", pubHex).text());
  if (!PlayerKeys::valid(seatAsk)) return done(Answer::bad("badRequest", "A guest search needs the game's profile: printable ASCII, 1 to 63 characters."));
  // Only the fields the body needs, never `m` itself (its omc_seed).
  auto ask = std::make_shared<OmcAsk>();
  ask->mode = text(m, "mode").empty() ? "unranked" : text(m, "mode");
  ask->channel = text(m, "channel"), ask->name = text(m, "name"), ask->build = text(m, "copy_build"), ask->om = text(m, "own_mm"), ask->omKey = text(m, "own_mm_key");
  ask->fingerprint = fingerprint, ask->profile = profile, ask->pub = pub, ask->seat = seatAsk;
  ask->engineRelease = text(m, "omc_engine_release");
  ask->player = text(m, "player_name");
  ask->room = text(m, "room");
  ask->create = m.flag("create_room") == true;
  ask->alias = text(m, "room_code");
  ask->cup = text(m, "cup");
  if ((m.get("cup") || ask->mode=="cup" || ask->name=="omc-0:pplus-cup") &&
      (ask->mode!="cup" || ask->name!="omc-0:pplus-cup" || !cupCode(ask->cup) ||
       ask->privateRoom() || m.get("direct") || m.get("omc_seats") || !ask->channel.empty()))
    return done(Answer::bad("cup_unknown", "That match code isn't right. Check it and try again."));
  ask->linkVersion = m.integer("omc_link", 1, 1).has_value();
  ask->direct = text(m, "direct");
  ask->ownCode = text(m, "connect_code");
  ask->opponentGame = text(m, "opponent_game");
  if (m.get("opponent_game") && (ask->direct.empty() || !opponentGameId(ask->opponentGame)))
    return done(Answer::bad("bad_options", "Choose a game for the opponent's code."));
  const bool direct = m.get("direct") || m.get("connect_code");
  if ((direct && (!connectCode(ask->direct) || !connectCode(ask->ownCode) || ask->direct == ask->ownCode)) ||
      (m.get("create_room") && !ask->create) ||
      ((ask->create || m.get("room_code")) && (!externalRoom(ask->alias) || (!ask->create && !Rooms::validCode(ask->room)))) ||
      (m.get("room") && !Rooms::validCode(ask->room) && !shortRoom(ask->room)) ||
      int(direct) + int(ask->create) + int(m.get("room") != nullptr) > 1)
    return done(Answer::bad("bad_options", "Choose one valid match code."));
  if (const auto* pair = m.get("omc_pair")) {
    ask->pairId = text(*pair, "id");
    ask->partner = text(*pair, "partner");
    if (ask->privateRoom() || ask->mode != "2v2" || ask->name != "omc-1:pplus-2v2" ||
        !pairHex(ask->pairId, 32) || !pairHex(ask->partner, 64) || ask->partner == pubHex)
      return done(Answer::bad("bad_options", "Choose a valid partner for a guest 2v2 search."));
  }
  if (const auto* seats = m.get("omc_seats")) {
    if (seats->array.empty() || seats->array.size() > 8 || !m.integer("omc_major", 1, 1) || !m.integer("omc_minor", 0, 255))
      return done(Answer::bad("badRequest", "Invalid guest seats."));
    ask->seats = seats->array;
    ask->minor = int(*m.integer("omc_minor", 0, 255));
  }
  omcSeat(session, ask, false, done);
  checkVersion();
}
// The seat's delegation (notAfter by the site's clock once a refusal named it) and the body, then the post. `again`: this
// is the one re-sign after a 401 "clock".
void Host::omcSeat(std::shared_ptr<const OmcSession> session, std::shared_ptr<OmcAsk> ask, bool again, Answered done, size_t index, std::string rows) {
  // Find has already obtained all OMC1 delegations through playerSeat. Only re-sign
  // after clock correction. The legacy queue still obtains seat zero here.
  const size_t count = std::max<size_t>(1, ask->seats.size());
  if (index < count) {
    const auto append = [this, session, ask, again, done, index, rows](Answer seat) {
      if (!seat.ok) return done(seat);
      const V s = parsed(seat.result);
      const auto key = unhex(text(s, "player")), delegation = unhex(text(s, "delegation"));
      const auto notAfter = s.integer("notAfter", 1, 9007199254740991LL);
      if (key.size() != 32 || delegation.size() != 64 || !notAfter)
        return done(Answer::bad("unavailable", "Couldn't make a player key."));
      // Keep the exact rows posted on the retry for the local Match handoff.
      if (again && !ask->seats.empty()) ask->seats[index] = s;
      auto row = Object().str("player", omcBase64(key)).num("notAfter", *notAfter).str("delegation", omcBase64(delegation));
      omcSeat(session, ask, again, done, index + 1, rows + (index ? "," : "") + row.text());
    };
    if (!again && !ask->seats.empty()) return append(Answer::good(dump(ask->seats[index])));
    auto request = ask->seat;
    if (index) {
      V seat;
      seat.type = V::Type::Number;
      seat.number = double(index);
      request.object.emplace_back("seat", std::move(seat));
    }
    return playerKeys_.seat(slug_, request, "", {}, append);
  }
  const std::string &mode = ask->mode, &channel = ask->channel, &name = ask->name, &build = ask->build, &om = ask->om,
                    &fingerprint = ask->fingerprint, &profile = ask->profile, &pub = ask->pub;
  Object pool;
  pool.str("profile", profile).str("fingerprint", omcBase64(fingerprint)).str("mode", mode);
  if (!ask->engineRelease.empty()) pool.str("engine_release", ask->engineRelease);
  if (!channel.empty()) pool.str("channel", channel);
  if (!name.empty()) pool.str("name", name);
  if (!ask->seats.empty()) pool.num("major", 1).num("minor", ask->minor);
  Object identity;
  identity.str("session", omcBase64(pub)).raw("seats", "[" + rows + "]");
  Object body;
  body.str("game", slug_).raw("pool", pool.text()).raw("identities", "[" + identity.text() + "]");
  if (ask->linkVersion && !ask->privateRoom() && !ask->seats.empty() && mode == "2v2" && name == "omc-1:pplus-2v2")
    body.num("omc_link", 1);
  if (!ask->pairId.empty()) {
    const auto sig = session->sign(omcPairBytes(ask->pairId, ask->partner));
    body.raw("omc_pair", Object().str("id", ask->pairId).str("partner", ask->partner).str("sig", omcBase64(sig)).text());
  }
  if (!ask->direct.empty()) body.str("direct", ask->direct).str("connect_code", ask->ownCode);
  if (!ask->direct.empty() && !ask->opponentGame.empty()) body.str("opponent_game", ask->opponentGame);
  if (!ask->cup.empty()) body.str("cup",ask->cup);
  if (ask->create) body.flag("create_room", true);
  if (!ask->alias.empty()) body.str("room_code", ask->alias);
  if (!ask->room.empty()) body.str("room", ask->room);
  if (ask->privateRoom() && !ask->seats.empty()) body.str("queue", "private");
  if (!build.empty() && build.size() <= 256) body.str("build", build);
  // The game's own matchmaker, signed into the ticket as `om`.
  if (ownName(om)) {
    body.str("own_mm", om);
    if (!ask->privateRoom() && !ask->linkVersion && ask->cup.empty() && ask->mode!="bo3" && ownName(ask->omKey)) body.str("own_mm_key", ask->omKey);
  }
  // An agent's test copy: production answers it and seats nothing. Its run's pool tag goes
  // in the user agent (agent_test.hpp onlineUserAgent), which the route reads on staging.
  if (agentTest) body.flag("omc_agent_test", true);
  // What the game calls its player, for others to read. The site screens it and may change it; it names nobody.
  if (!ask->player.empty()) body.str("name", ask->player);
  omcPost(session, ask, body.text(), again, done);
}
void Host::omcPost(std::shared_ptr<const OmcSession> session, std::shared_ptr<OmcAsk> ask, std::string body, bool again, Answered done) {
  const auto clock = wallClock ? wallClock : [] { return int64_t(std::time(nullptr)); };
  auto& platform = platform_;
  const auto skew = omcSkew_;
  // Every request and socket upgrade: the time by the site's clock as last heard, and a new nonce (18 bytes, base64url).
  const auto sign = [session, skew, clock, &platform](const std::string& url, const std::string& bytes) {
    std::string random = platform.random(18);
    if (random.size() != 18) return Headers{};
    const auto nonce = omcBase64(random, true);
    crypto_wipe(random.data(), random.size());
    return session->headers(url, bytes, clock() + *skew, nonce);
  };
  HttpRequest r;
  r.method = "POST";
  r.url = site_ + "/api/omc/queue";
  r.type = "application/json";
  r.body = body;
  r.headers = sign(r.url, body);
  http(r, [this, session, ask, again, done, clock, skew, sign](HttpReply reply) {
    const V v = parsed(reply.body);
    const auto room = text(v, "room"), alias = text(v, "room_code");
    if (reply.status == 200 || reply.status == 202) {
      if (!ask->cup.empty() && (reply.status!=200 || v.str("mode")!="cup" || !v.get("cup") ||
          v.get("cup")->type!=V::Type::Object || !room.empty()))
        return done(Answer::bad("update_required", "Update your game to play tournament matches."));
      if (ask->privateRoom() && !ask->seats.empty() && text(v, "mode") != ask->mode)
        return done(Answer::bad("unsupported", ROOM_UNAVAILABLE));
      if (!ask->pairId.empty() && (text(v, "pair") != ask->pairId || text(v, "mode") != ask->mode))
        return done(Answer::bad("unsupported", "Pair searches aren't available here yet."));
      // "direct" is a transport flag. Only direct_code acknowledges the search.
      if (!ask->direct.empty() && v.flag("direct_code") != true)
        return done(Answer::bad("unsupported", "Direct matches aren't available here yet."));
      if ((ask->create && (v.flag("create_room") != true || !shortRoom(alias) ||
                           ask->alias != alias)) ||
          (shortRoom(ask->room) && ask->room != alias))
        return done(Answer::bad("unsupported", ROOM_UNAVAILABLE));
      if (reply.status == 202) {
        if (!ask->coded() || text(v, "code") != "waiting" ||
            (ask->direct.empty() && !Rooms::validCode(room)))
          return done(Answer::bad("badAnswer", ask->direct.empty() && ask->privateRoom() ? ROOM_UNAVAILABLE : "This search is unavailable."));
        int delay = reply.retryAfter;
        for (const char* key : {"retryAfter", "retry_after"})
          if (auto n = v.integer(key, 0, 86400)) delay = std::max(delay, int(*n));
        auto waiting = Object().flag("waiting", true).num("retryAfter", std::clamp(delay, 5, 86400));
        if (Rooms::validCode(room)) {
          waiting.str("room", room);
          if (shortRoom(alias)) waiting.str("room_code", alias);
        }
        return done(Answer::good(waiting.text()));
      }
      const std::string socket = text(v, "socket");
      if (ask->privateRoom()) {
#ifdef YOUGAME_DEV_SITE
        const std::string origin = devRooms;
#else
        const std::string origin = site_ == "https://yougame.co" ? "wss://rooms.yougame.co" : "wss://rooms-staging.yougame.co";
#endif
        if (room.empty() || socket.rfind(origin + "/match?", 0) == 0)
          return done(Answer::bad("unsupported", ROOM_UNAVAILABLE));
        if (!Rooms::validCode(room) || (!ask->coded() && room != ask->room) || socket.rfind(origin + "/", 0) != 0)
          return done(Answer::bad("badAnswer", ROOM_UNAVAILABLE));
      }
      const std::string ticket = rooms_.guest(socket, [sign, skew, clock](const std::string& url, std::optional<int64_t> server) {
        if (server) *skew = *server - clock();
        return sign(url, "");
      }, ask->privateRoom() ? room : "");
      if (ticket.empty()) return done(Answer::bad("badAnswer", "YouGame's queue answered a socket this game can't open."));
      Object out;
      out.str("ticket", ticket).str("queue", text(v, "queue")).str("mode", text(v, "mode"));
      if (const std::string account = text(v, "account"); !account.empty()) out.str("account", account);
      if (!ask->cup.empty()) out.raw("cup",dump(*v.get("cup")));
      if (v.flag("bo3") == true) out.flag("bo3", true);
      if (ask->privateRoom()) {
        out.str("room", room);
        if (shortRoom(alias) && (ask->alias.empty() || ask->alias == alias)) out.str("room_code", alias);
        if (!ask->alias.empty() && ask->alias == alias && v.flag("code_shared") == true) out.flag("code_shared", true);
        if (const V* host = v.get("room_host")) out.raw("room_host", dump(*host));
      }
      if (!ask->seats.empty()) {
        V seats;
        seats.type = V::Type::Array;
        seats.array = ask->seats;
        out.raw("omc_seats", dump(seats)).num("omc_skew", *skew);
      }
      const V* p = v.get("player");
      out.raw("player", Object().str("id", p ? text(*p, "id") : "").str("name", p ? text(*p, "name") : "").text());
      return done(Answer::good(out.text()));
    }
    // The site's clock disagrees with this one: signed once more by the site's, the delegation's notAfter included (a
    // clock over 12 hours off would otherwise send one already expired, or too far ahead).
    if (reply.status == 401 && text(v, "code") == "clock" && !again)
      if (const auto time = v.integer("time", 1, 999999999999LL)) {
        *skew = *time - clock();
        playerKeys_.siteClock(*time);
        return omcSeat(session, ask, true, done);
      }
    Answer why = refusal(reply, v);
    if (ask->privateRoom() && !text(v, "code").empty()) {
      why.code = text(v, "code");
      why.retryBusy = reply.status == 503 && why.code == "busy";
    }
    if (why.code.empty()) why.code = reply.status == 429 ? "rate" : "refused";
    why.retryAfter = int(std::clamp(reply.retryAfter, 0, 86400));
    for (const char* key : {"retryAfter", "retry_after"})
      if (const auto n = v.integer(key, 1, 86400)) why.retryAfter = static_cast<int>(*n);
    if (ask->coded()) {
      if (reply.status == 429) why.code = "rate";
      if ((reply.status == 500 || reply.status == 502 || reply.status == 504) && text(v, "code").empty())
        why.code = "busy";
      roomWords(why, reply.status, v, ask->room, ask->mode);
      if (why.code == "bad_code") why.error = "That isn't a connect code (like ABCD#123)";
      if (why.code == "own_code") why.error = "That's your own code. Enter your opponent's.";
      if (why.code == "rate") why.error = "Too many tries. Try again in a minute.";
      if (why.code == "search_unavailable") why.error = "This search is unavailable.";
      if (why.code == "busy") why.error = "Busy. Try again.";
    }
    if (!ask->privateRoom() && ask->cup.empty()) platform_.log("guest queue refused: " + std::to_string(reply.status) + " " + why.code);
    done(why);
  });
}
}  // namespace ygonline
