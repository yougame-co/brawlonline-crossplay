// Native equivalents of Player.onSdkRequest. Only methods on both PLAYER_ROUTES
// and GAME_ROUTES belong here. The same rows serve explicit calls and polls.
#include "host.hpp"
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
enum class Fields { None, Heartbeat, Read, Send, Invite, Friend, List, Join, Leave, CheckIn, Watch, Rank, Chat, Say, Delete, Mute, Accept, Decline };
enum class Result { Page, Heartbeat, Unread, Messages, Message, SentInvite, Friend, Friends, Cups, Cup, Ok, Seat, Watch, Rank, Chat, Invites, Decision };
struct Route {
  const char *type, *method, *path;
  Fields fields;
  Result result;
  bool publicRead = false;
};
constexpr Route routes[] = {
  {"presenceHeartbeat", "POST", "/api/presence", Fields::Heartbeat, Result::Heartbeat},
  {"messagesSend", "POST", "/api/chats/{user}/messages", Fields::Send, Result::Message},
  {"messagesRead", "GET", "/api/chats/{user}/messages", Fields::Read, Result::Messages},
  {"messagesUnread", "GET", "/api/chats/unread", Fields::None, Result::Unread},
  {"invitesSend", "POST", "/api/multiplayer/invite", Fields::Invite, Result::SentInvite},
  {"friendAction", "POST", "/api/friends", Fields::Friend, Result::Friend},
  {"tournamentsList", "GET", "/api/tournaments/game?slug={game}&part=list", Fields::List, Result::Cups, true},
  {"tournamentsMine", "GET", "/api/tournaments/game?slug={game}&part=mine", Fields::None, Result::Cups},
  {"tournamentsGet", "GET", "/api/tournaments/{cup}?for=game&slug={game}", Fields::None, Result::Cup, true},
  {"tournamentsJoin", "POST", "/api/tournaments/{cup}", Fields::Join, Result::Ok},
  {"tournamentsLeave", "POST", "/api/tournaments/{cup}", Fields::Leave, Result::Ok},
  {"tournamentsCheckIn", "POST", "/api/tournaments/{cup}", Fields::CheckIn, Result::Page},
  {"tournamentsPlay", "GET", "/api/tournaments/{cup}?for=game&slug={game}", Fields::None, Result::Seat},
  {"liveWatch", "POST", "/api/multiplayer/ticket", Fields::Watch, Result::Watch, true},
  {"friendsLive", "GET", "/api/friends/live?slug={game}", Fields::None, Result::Page},
  {"friendsList", "GET", "/api/games/{game}/social?part=friends", Fields::None, Result::Friends},
  {"friendsLobbies", "GET", "/api/friends/lobbies?slug={game}", Fields::None, Result::Page},
  {"mpRank", "GET", "/api/multiplayer/rank?slug={game}", Fields::Rank, Result::Rank, true},
  {"gameChat", "GET", "/api/games/{game}/chat", Fields::Chat, Result::Chat, true},
  {"gameChatSend", "POST", "/api/games/{game}/chat", Fields::Say, Result::Page},
  {"gameChatDelete", "DELETE", "/api/games/{game}/chat", Fields::Delete, Result::Page},
  {"gameChatMute", "POST", "/api/games/{game}/chat/mutes", Fields::Mute, Result::Page},
  {"gameChatMutes", "GET", "/api/games/{game}/chat/mutes", Fields::None, Result::Page},
  {"invitesList", "GET", "/api/multiplayer/invites", Fields::None, Result::Invites},
  // As the site does, resolve the id against a fresh list before sending a decision.
  {"invitesAccept", "PATCH", "/api/multiplayer/invites", Fields::Accept, Result::Decision},
  {"invitesDecline", "PATCH", "/api/multiplayer/invites", Fields::Decline, Result::Decision},
};
std::string str(const V& v, const char* key) { return v.str(key).value_or(""); }
std::string username(const V& m) {
  auto name = str(m, "username");
  if (!name.empty() && name.front() == '@') name.erase(0, 1);
  for (auto& ch : name) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  if (name.size() > 30 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != name.npos) return {};
  return name;
}
bool uuid(const std::string& id) {
  if (id.size() != 36) return false;
  for (size_t i = 0; i < id.size(); ++i) {
    const char c = id[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
    else if (!(('0' <= c && c <= '9') || ('a' <= c && c <= 'f') || ('A' <= c && c <= 'F'))) return false;
  }
  return true;
}
bool room(const std::string& code) {
  return code.size() >= 6 && code.size() <= 12 && code.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == std::string::npos;
}
std::string utcCursor(int64_t ms) {
  const auto seconds = static_cast<std::time_t>(ms / 1000);
  std::tm t{};
#ifdef _WIN32
  if (gmtime_s(&t, &seconds)) return {};
#else
  if (!gmtime_r(&seconds, &t)) return {};
#endif
  char out[32];
  if (!std::strftime(out, sizeof out, "%Y-%m-%dT%H:%M:%S", &t)) return {};
  std::snprintf(out + 19, sizeof out - 19, ".%03dZ", int(ms % 1000));
  return out;
}
// The site's ISO timestamps (UTC Z or an explicit offset, optional fractional seconds).
int64_t timestamp(const std::string& iso) {
  std::tm t{};
  int at = 0;
  if (std::sscanf(iso.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d%n", &t.tm_year, &t.tm_mon, &t.tm_mday,
                  &t.tm_hour, &t.tm_min, &t.tm_sec, &at) != 6 || at != 19 || t.tm_year < 1970) return 0;
  t.tm_year -= 1900;
  --t.tm_mon;
  int ms = 0, offset = 0;
  if (iso[at] == '.') {
    ++at;
    for (int scale = 100; iso[at] >= '0' && iso[at] <= '9'; scale /= 10) ms += (iso[at++] - '0') * scale;
  }
  if (iso[at] == '+' || iso[at] == '-') {
    int h, m;
    if (std::sscanf(iso.c_str() + at + 1, "%2d:%2d", &h, &m) != 2) return 0;
    offset = (iso[at] == '-' ? -1 : 1) * (h * 60 + m);
  } else if (iso[at] != 'Z') return 0;
#ifdef _WIN32
  const auto seconds = _mkgmtime(&t);
#else
  const auto seconds = timegm(&t);
#endif
  return (int64_t(seconds) - offset * 60) * 1000 + ms;
}

// GET also contains other games, scores, account ids and artwork. Expose only
// this game's unexpired room cards, just as gameInvites does. Party routes need the app.
std::string invites(const V& page, const std::string& slug, int64_t now, bool arrivals) {
  std::string rows = "[";
  for (const auto& row : page.get("invites")->array) {
    const auto *game = row.get("game"), *from = row.get("from"), *score = row.get("score");
    if (!game || game->str("slug") != slug || !from || !from->str("username") || (score && score->type != T::Null) ||
        !uuid(str(row, "id")) || !room(str(row, "code")) || timestamp(str(row, "expires_at")) <= now ||
        (arrivals && row.flag("reoffered") == true)) continue;
    const auto username = str(*from, "username"), name = str(*from, "display_name");
    Object card;
    card.str("id", str(row, "id")).raw("from", Object().str("username", username).str("name", name.empty() ? username : name).text())
        .str("sentAt", str(row, "created_at")).str("kind", row.flag("cup") == true ? "cup" : "friends").str("room", str(row, "code"));
    if (row.str("mode")) card.str("mode", str(row, "mode"));
    if (rows.size() > 1) rows += ",";
    rows += card.text();
  }
  return Object().raw("invites", rows + "]").text();
}
} // namespace

void Host::siteCall(const V& m, SiteDone done, bool poll) {
  const auto type = str(m, "type");
  if (type == "tournamentsHandle") return done(Answer::good(R"({"ok":true})"),0);
  if (type.rfind("tournaments",0) == 0 && (m.str("scope") == "shared" ||
      str(m,"cup").rfind("omc-",0) == 0 || type == "tournamentsReport")) return sharedCup(m,done,poll);
  if (type == "liveList" || (type == "liveWatch" && m.get("match"))) return sharedLive(m, done);
  if (type == "replayList" || type == "replayRead") return sharedReplay(m, done);
  const auto it = std::find_if(std::begin(routes), std::end(routes), [&](const Route& r) { return type == r.type; });
  if (it == std::end(routes)) return done(Answer::bad("notYet", "Open the YouGame app to use this."), 0);
  if (it->result == Result::Unread && m.get("watch")) {
    const auto watch = m.flag("watch");
    if (!watch) return done(Answer::bad("bad_request", "Choose whether to watch messages."), 0);
    if (!*watch) {
      // Preserve both the pending caller's answer and the request deadline across a pause.
      ++inbox_.watch;
      inbox_.watching = inbox_.baseline = false;
      inbox_.deferred.clear();
      return done(Answer::good(R"({"watch":false})"), 0);
    }
  }
  if (refresh_.empty() && !it->publicRead) return done(SIGNED_OUT, 0);
  if (testBuild_ && (type == "friendsLive" || type == "friendsLobbies" || type == "gameChatMute" || type == "gameChatMutes"))
    return done(Answer::bad("test_build", "This feature needs the main build. Open it on YouGame."), 0);
  HttpRequest r;
  r.method = it->method;
  r.url = it->path;
  const auto cup = str(m, "cup"), code = str(m, "room"), invite = str(m, "invite");
  if (const auto pos = r.url.find("{cup}"); pos != std::string::npos) {
    if (!uuid(cup)) return done(Answer::bad("bad_request", "Invalid cup. Choose a cup from the list."), 0);
    r.url.replace(pos, 5, cup);
  }
  if (const auto pos = r.url.find("{game}"); pos != std::string::npos) r.url.replace(pos, 6, encode(slug_));
  const bool standing = m.flag("standing") == true, live = m.flag("live") == true;
  const bool accept = it->fields == Fields::Accept;
  switch (it->fields) {
    case Fields::None:
      if (it->result == Result::Unread) return unreadMessages(std::move(r), std::move(done), poll);
      break;
    case Fields::Heartbeat: {
      const auto session = str(m, "session");
      if (!uuid(session)) return done(Answer::bad("bad_request", "Start the game again to update your activity."), 0);
      Object body;
      body.str("slug", slug_).str("session", session);
      if (m.flag("end") == true) body.flag("end", true);
      r.body = body.text();
      break;
    }
    case Fields::Read: case Fields::Send: {
      const auto name = username(m);
      if (name.empty() || poll) return done(Answer::bad("bad_request", "Choose a player to message."), 0);
      r.url.replace(r.url.find("{user}"), 6, name);
      if (it->fields == Fields::Send) {
        const auto message = str(m, "text");
        if (message.empty()) return done(Answer::bad("empty_message", "Write a message first."), 0);
        r.body = Object().str("text", message).text();
        break;
      }
      r.url += "?limit=51"; // one extra row tells us whether there is an older page
      if (m.flag("opened") != true) r.url += "&peek=1";
      if (m.get("before")) {
        const auto before = str(m, "before");
        if (before.size() < 19 || before.size() > 40 || before.find_first_not_of("0123456789T:.+Z-") != before.npos ||
            !timestamp(before)) return done(Answer::bad("bad_request", "Refresh the chat and try again."), 0);
        r.url += "&before=" + encode(before);
      }
      break;
    }
    case Fields::Invite: {
      const auto name = username(m), mode = str(m, "mode");
      if (poll || name.empty()) return done(Answer::bad("bad_request", "Choose a player to invite."), 0);
      if (m.get("mode") && (mode.empty() || mode.size() > 32 ||
          mode.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != mode.npos))
        return done(Answer::bad("bad_request", "Choose a mode from the game."), 0);
      if (m.get("room") && !room(code)) return done(Answer::bad("bad_request", "Choose a lobby to invite from."), 0);
      Object body;
      body.str("slug", slug_).str("username", name);
      if (!mode.empty()) body.str("mode", mode);
      if (!code.empty()) body.str("code", code);
      r.body = body.text();
      break;
    }
    case Fields::Friend: {
      const auto action = str(m, "action"), name = username(m);
      if (action != "add" && action != "accept")
        return done(Answer::bad("on_yougame", "Manage friends on the YouGame friends page."), 0);
      if (poll || m.flag("approved") != true)
        return done(Answer::bad("not_approved", "Choose Add or Accept to confirm."), 0);
      if (name.empty()) return done(Answer::bad("bad_request", "Check the username and try again."), 0);
      r.body = Object().str("username", name).str("action", action == "add" ? "request" : "accept").flag("approved", true).text();
      break;
    }
    case Fields::List:
      if (m.get("state")) {
        const auto state = str(m, "state");
        if (state != "open" && state != "running" && state != "done" && state != "cancelled")
          return done(Answer::bad("bad_request", "Invalid cup filter. Choose open, running, done or cancelled."), 0);
        r.url += "&state=" + state;
      }
      break;
    case Fields::Join: case Fields::Leave: case Fields::CheckIn: {
      Object body;
      body.str("action", it->fields == Fields::Join ? "join" : it->fields == Fields::Leave ? "leave" : "checkin").str("slug", slug_);
      const auto notice = str(m, "notice");
      if (it->fields == Fields::Join && !notice.empty() && notice.size() <= 40 && notice.find_first_not_of("0123456789+-") == std::string::npos)
        body.str("notice", notice);
      r.body = body.text();
      break;
    }
    case Fields::Watch:
      if (!room(code)) return done(Answer::bad("bad_watch", "Invalid match. Choose a live match."), 0);
      r.body = Object().str("slug", slug_).str("watch", code).text();
      break;
    case Fields::Rank:
      if (!standing || m.get("mode")) {
        const auto mode = m.get("mode") ? str(m, "mode") : "default";
        if (mode.empty() || mode.size() > 32 || mode.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
          return done(Answer::bad("bad_request", "Invalid mode. Choose a mode from the game."), 0);
        r.url += "&mode=" + encode(mode);
      }
      if (!standing) r.url += "&self=1";
      if (testBuild_) {
        if (branchId_.empty()) return done(Answer::bad("unknown_build", "This version is out of date. Open the latest build on YouGame."), 0);
        r.url += "&branch=" + encode(branchId_) + "&build=" + encode(buildId_);
      }
      if (m.flag("history") == true) r.url += "&history=1";
      break;
    case Fields::Chat:
      for (const auto key : {"before", "after"}) {
        const auto value = str(m, key);
        if (value.empty()) continue;
        if (value.size() < 10 || value.size() > 40 || value.find_first_not_of("0123456789T:.+Z-") != std::string::npos)
          return done(Answer::bad("bad_request", "Invalid chat time. Refresh the chat."), 0);
        r.url += std::string("?") + key + "=" + encode(value);
        break;
      }
      break;
    case Fields::Say: r.body = Object().str("body", str(m, "body")).text(); break;
    case Fields::Delete:
      if (!uuid(str(m, "message"))) return done(Answer::bad("bad_request", "Invalid message. Choose one from the chat."), 0);
      r.url += "?message=" + str(m, "message") + (testBuild_ ? "&own=1" : "");
      break;
    case Fields::Mute: {
      Object body;
      body.str("username", str(m, "username"));
      if (const auto minutes = m.integer("minutes", 0, 525600)) body.num("minutes", *minutes);
      if (const auto ban = m.flag("ban")) body.flag("ban", *ban);
      r.body = body.text();
      break;
    }
    case Fields::Accept: case Fields::Decline:
      if (!uuid(invite)) return done(Answer::bad("bad_request", "Invalid invite. Choose one from the list."), 0);
      r.body = Object().str("id", invite).str("status", accept ? "accepted" : "dismissed").text();
      break;
  }
  if (!r.body.empty()) r.type = "application/json";
  if (it->result == Result::Decision) {
    // A decline after an acceptance means Leave. Hold the claim across both
    // the pending-card read and the decision, including any refresh retry.
    const auto claim = std::make_pair(player_, invite);
    if (!deciding_.insert(claim).second)
      return done(Answer::bad("busy", "Already answering this invite. Wait for the reply."), 0);
    HttpRequest list;
    list.url = r.url;
    auto finish = [this, claim, done](Answer a, int wait) {
      deciding_.erase(claim);
      done(std::move(a), wait);
    };
    return siteRequest(list, false, [this, r, invite, accept, done = std::move(finish)](Answer a, int wait) {
      if (!a.ok) return done(a, wait);
      const auto page = json::parseLoose(a.result);
      if (!page || !page->get("invites") || page->get("invites")->type != T::Array) return done(Answer::bad("busy", "Can't read invites. Try again."), 0);
      const auto cards = json::parseLoose(invites(*page, slug_, loop_.wall(), false));
      if (cards) for (const auto& card : cards->get("invites")->array) {
        if (card.str("id") != invite) continue;
        return siteRequest(r, false, [done, accept, roomCode = str(card, "room")](Answer decision, int retry) {
          if (!decision.ok) return done(decision, retry);
          const auto v = json::parseLoose(decision.result);
          if (!v || v->flag("ok") != true || v->str("already") == "pending")
            return done(Answer::bad("busy", "Couldn't answer the invite. Try again."), 0);
          done(Answer::good(accept ? Object().str("room", roomCode).text() : "{}"), 0);
        });
      }
      done(Answer::bad("gone", "That invite is gone. Ask for a new invite."), 0);
    });
  }

  siteRequest(r, false, [this, it, type, standing, live, poll, code, name = username(m), done, generation = feedGeneration_](Answer a, int wait) {
    if (poll && generation != feedGeneration_) return;
    auto page = a.ok ? json::parseLoose(a.result) : std::optional<V>{};
    const auto invalid = Answer::bad("badReply", "Couldn't read the reply. Try again.");
    if (!page) {
      if (generation == feedGeneration_ && (type == "messagesRead" || type == "messagesSend") &&
          (a.code == "sign_in_again" || a.code == "signedOut")) {
        stopMessages();
        inbox_.last = a;
      }
      if (poll && feeds_.count(type)) follow(type, {}, true, wait);
      return done(a.ok ? invalid : a, wait);
    }
    const auto& v = *page;
    switch (it->result) {
      case Result::Page: break;
      case Result::Heartbeat: {
        const auto playing = v.integer("playing", 0, 9007199254740991);
        a = playing ? Answer::good(Object().num("playing", *playing).text()) : invalid;
        break;
      }
      case Result::Unread: break; // handled above
      case Result::Messages: {
        const auto* rows = v.get("messages");
        if (!rows || rows->type != T::Array || rows->array.size() > 51) return done(invalid, 0);
        for (const auto& row : rows->array)
          if (!row.str("id") || !row.str("from") || !row.str("text") || !row.str("at")) return done(invalid, 0);
        const bool more = rows->array.size() > 50;
        const auto older = more ? str(rows->array[1], "at") : "";
        if (more && !timestamp(older)) return done(invalid, 0);
        std::string messages = "[";
        for (size_t i = more ? 1 : 0; i < rows->array.size(); ++i) {
          if (messages.size() > 1) messages += ",";
          messages += dump(rows->array[i]);
        }
        a = Answer::good(Object().raw("messages", messages + "]").raw("older", more ? json::quote(older) : "null").text());
        break;
      }
      case Result::Message:
        if (!v.str("id") || !v.str("at")) a = invalid;
        else a = Answer::good(Object().str("id", str(v, "id")).str("at", str(v, "at")).text());
        break;
      case Result::SentInvite: {
        const auto* to = v.get("to");
        const auto sent = str(v, "code");
        if (!room(sent) || (!code.empty() && code != sent) || !to || to->str("username") != name) return done(invalid, 0);
        Object recipient;
        recipient.str("username", name);
        if (to->str("display_name")) recipient.str("display_name", str(*to, "display_name"));
        else recipient.raw("display_name", "null");
        a = Answer::good(Object().str("room", sent).raw("to", recipient.text()).text());
        break;
      }
      case Result::Friend: {
        const auto state = str(v, "state");
        a = state == "requested" || state == "friends" ? Answer::good(Object().str("state", state).text()) : invalid;
        break;
      }
      case Result::Friends: {
        const auto *friends = v.get("friends"), *incoming = v.get("incoming"), *outgoing = v.get("outgoing");
        if (!friends || friends->type != T::Array || (incoming && incoming->type != T::Array) ||
            (outgoing && outgoing->type != T::Array)) a = invalid;
        break;
      }
      case Result::Cups:
        if (!v.get("cups") || v.get("cups")->type != T::Array) a = invalid;
        break;
      case Result::Cup:
        a = v.get("cup") && v.get("cup")->type == T::Object ? Answer::good(dump(*v.get("cup"))) : invalid;
        break;
      case Result::Ok: a = Answer::good(R"({"ok":true})"); break;
      case Result::Seat: {
        const auto* seat = v.get("seat");
        if (!seat || !seat->str("room")) return done(Answer::bad("no_match", "You have no match right now. Check the bracket."), 0);
        Object out;
        out.str("room", str(*seat, "room"));
        if (seat->get("match")) out.raw("match", dump(*seat->get("match")));
        a = Answer::good(out.text());
        break;
      }
      case Result::Watch: {
        if (!v.str("url") || str(v, "ticket").empty() || v.str("room") != code || v.str("watch") != "/watch/" + code)
          return done(invalid, 0);
        const auto* player = v.get("player");
        Object out;
        out.str("url", str(v, "url")).str("ticket", str(v, "ticket")).str("room", code).str("watch", "/watch/" + code)
            .raw("player", player && player->str("id") && player->str("name")
              ? Object().str("id", str(*player, "id")).str("name", str(*player, "name")).text() : "null");
        rooms_.remember(v);
        a = Answer::good(out.text());
        break;
      }
      case Result::Rank:
        if (standing) a = Answer::good(Object().raw("me", v.get("me") ? dump(*v.get("me")) : "null").text());
        break;
      case Result::Chat: {
        if (!v.get("messages") || v.get("messages")->type != T::Array) { a = invalid; break; }
        Object out;
        for (const auto& [key, value] : v.object) if (key != "live") out.raw(key, dump(value));
        if (live && v.flag("live") == true) out.flag("live", true);
        a = Answer::good(out.text());
        break;
      }
      case Result::Invites:
        if (!v.get("invites") || v.get("invites")->type != T::Array) a = invalid;
        else a = Answer::good(invites(v, slug_, loop_.wall(), poll));
        break;
      case Result::Decision: break; // handled above
    }
    done(a, wait);
    if (stopped_ || appStarted_ || generation != feedGeneration_) return;
    if (poll || (a.ok && (type == "tournamentsMine" || type == "invitesList" || (type == "gameChat" && live && v.flag("live") == true))))
      follow(type, !a.ok ? V{} : it->result == Result::Invites ? json::parseLoose(a.result).value_or(V{}) : v, poll, wait);
  });
}

bool Host::unreadStoreBlocked() const {
  return (access_.empty() || loop_.now() >= accessUntil_) && platform_.storeRefused(site_ + "/" + slug_);
}

// Only a game's messagesUnread call starts this feed. A missed deadline stays due, so
// the session pump makes just one check when a match ends, even after a long set.
void Host::checkMessages() {
  if (!inbox_.watching || !inbox_.next || inbox_.pending) return;
  if (!inbox_.deferred.empty() && !(matchActive && matchActive())) {
    auto event = std::move(inbox_.deferred);
    inbox_.deferred.clear();
    push(event);
  }
  if (!inbox_.watching || loop_.now() < inbox_.next || (matchActive && matchActive())) return;
  if (unreadStoreBlocked()) return;
  siteCall(*json::parse(R"({"type":"messagesUnread"})"), [](Answer, int) {}, true);
}

void Host::unreadMessages(HttpRequest request, SiteDone done, bool poll) {
  const auto busy = Answer::bad("busy", "Try checking your messages again in a moment.");
  if (appStarted_ || stopped_) return done(Answer::bad("notAvailable", "Open messages in YouGame."), 0);
  if (inbox_.last.code == "sign_in_again" || inbox_.last.code == "signedOut") return done(inbox_.last, 0);
  if (!poll) inbox_.watching = true;
  if (inbox_.pending) return done(busy, 0);
  const auto now = loop_.now();
  if (inbox_.next > now)
    return done(inbox_.last, inbox_.last.ok ? 0 : int((inbox_.next - now + 999) / 1000));
  if (matchActive && matchActive()) {
    inbox_.next = now + 1;
    inbox_.last = busy;
    return done(busy, 0);
  }
  // Starting or resuming the feed can be automatic too. Leave the check due
  // until a foreground action has successfully read the saved sign-in.
  if (unreadStoreBlocked()) {
    if (!inbox_.next) inbox_.next = std::max<int64_t>(1, now);
    return done(Answer::bad("busy", STORE_UNREAD), 0);
  }
  inbox_.pending = true;
  auto finish = [this, generation = inboxGeneration_, watch = inbox_.watch, done, poll](Answer a, int wait) {
    if (generation != inboxGeneration_)
      return done(inbox_.last.code == "sign_in_again" ? inbox_.last : SIGNED_OUT, 0);
    inbox_.pending = false;
    if (a.code == "sign_in_again" || a.code == "signedOut") {
      stopMessages();
      inbox_.last = a;
      return done(a, wait);
    }
    bool arrival = false;
    std::string chats = "[";
    int64_t total = 0;
    if (a.ok) {
      const auto page = json::parseLoose(a.result);
      const auto* rows = page ? page->get("chats") : nullptr;
      const auto invalid = Answer::bad("badReply", "Couldn't check your messages. Try again.");
      if (!rows || rows->type != T::Array) a = invalid;
      std::map<std::string, int64_t> latest;
      if (a.ok) for (const auto& row : rows->array) {
        const auto from = str(row, "from"), at = str(row, "at");
        const auto count = row.integer("unread", 1, 9007199254740991);
        const auto when = at.size() <= 40 && at.find_first_not_of("0123456789T:.+Z-") == at.npos ? timestamp(at) : 0;
        if (from.empty() || from.size() > 30 || from.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != from.npos ||
            !count || *count > 9007199254740991 - total || !when || !latest.emplace(from, when).second) {
          a = invalid;
          break;
        }
        total += *count;
        const auto old = inbox_.latest.find(from);
        if (old == inbox_.latest.end() || when > old->second) arrival = true;
        if (chats.size() > 1) chats += ",";
        chats += Object().str("from", from).num("unread", *count).str("at", at).text();
      }
      if (a.ok && page->integer("total", 0, 9007199254740991) != total) a = invalid;
      if (a.ok) {
        chats += "]";
        a = Answer::good(Object().num("total", total).raw("chats", chats).text());
        const bool current = inbox_.watching && watch == inbox_.watch;
        arrival = arrival && current && inbox_.baseline;
        if (current) {
          inbox_.baseline = true;
          inbox_.latest = std::move(latest);
        }
      }
    }
    // Spread requests by up to five seconds. Use exponential delays like replay retries
    // and respect a longer server wait. No retry loop on malformed or busy replies.
    inbox_.failures = a.ok ? 0 : std::min(inbox_.failures + 1, 8);
    const auto random = platform_.random(1);
    const auto jitter = random.empty() ? 0 : uint8_t(random[0]) * 20;
    const auto delay = std::max<int64_t>(60000LL << inbox_.failures, 1000LL * std::max(wait, a.retryAfter));
    inbox_.next = loop_.now() + delay + jitter;
    inbox_.last = a;
    if (poll && a.ok && arrival) {
      const auto event = Object().str("type", "messagesUnread").num("total", total).raw("chats", chats).text();
      if (matchActive && matchActive()) inbox_.deferred = event;
      else push(event);
    }
    done(a, wait);
  };
  siteRequest(std::move(request), false, std::move(finish));
}

bool Host::Feed::first(const std::string& id) {
  if (id.empty() || std::find(heard.begin(), heard.end(), id) != heard.end()) return false;
  heard.push_back(id);
  if (heard.size() > 500) heard.pop_front();
  return true;
}
void Host::stopFeeds() {
  stopMessages();
  ++feedGeneration_;
  for (const auto& entry : feeds_) loop_.cancel(entry.second.timer);
  feeds_.clear();
}

// One in-flight read per subscription. No socket or new subscribe message:
// Mine, List and gameChat(live) are the existing native opt-ins.
void Host::follow(const std::string& call, const V& page, bool poll, int retry) {
  auto [it, added] = feeds_.try_emplace(call);
  if (!poll && !added) return;
  auto& feed = it->second;
  const auto now = loop_.wall();
  if (added) feed.started = now;
  int64_t delay = 15000;
  const bool shared = call.rfind("sharedMine/",0) == 0;
  if (shared || call == "tournamentsMine") {
    if (const auto* cups = page.get("cups")) for (const auto& cup : cups->array) {
      const auto *you = cup.get("you"), *window = cup.get("checkIn");
      const auto id = str(cup,"id");
      const bool valid = shared ? id.size() == 68 && id.rfind("omc-",0) == 0 &&
        id.find_first_not_of("0123456789abcdef",4) == id.npos : uuid(id);
      if (cup.str("status") != "open" || !valid || !window || !you ||
          you->flag("joined") != true || you->flag("checkedIn") != false) continue;
      const auto start = timestamp(str(cup, "startsAt"));
      const auto opens = start - window->integer("minutes", 5, 240).value_or(0) * 60000;
      if (now < opens) delay = std::min(delay, opens - now);
      if ((!shared || cup.flag("checkInOpen") == true) && opens <= now && now < start && feed.first(str(cup, "id") + "/" + std::to_string(start)))
        push(Object().str("type", "checkin").raw("cup", dump(cup)).text());
    }
  } else if (call == "invitesList") {
    delay = 60000; // InviteToasts' fallback read
    if (const auto* cards = page.get("invites")) for (const auto& card : cards->array)
      if (feed.first(str(card, "id")) && poll && timestamp(str(card, "sentAt")) >= feed.started)
        push(Object().str("type", "invite").raw("invite", dump(card)).text());
  } else {
    delay = page.integer("wait", 1, 300).value_or(10) * 1000;
    if (added && str(page, "newer").empty()) {
      // A history page has no high-water mark. The server also replays five
      // seconds before the requested cursor, so filter those lines locally.
      feed.chatFrom = now;
      feed.cursor = utcCursor(now);
    } else if (const auto newer = str(page, "newer"); !newer.empty()) {
      const auto last = timestamp(feed.cursor), next = timestamp(newer);
      // A full page (wait=1) entirely within the server's five-second
      // overlap can repeat indefinitely. Resume just beyond its last ms.
      // Keep that lower bound if a short, overlapping reply moves backward.
      if (poll && delay == 1000 && last && next <= last)
        feed.cursor = utcCursor((next ? next : last) + 5001);
      else if (!last || next > last)
        feed.cursor = newer;
    }
    std::string fresh = "[";
    if (const auto* lines = page.get("messages")) for (const auto& line : lines->array) {
      if (feed.chatFrom && line.integer("at", 0, 9007199254740991).value_or(0) < feed.chatFrom) continue;
      if (!feed.first(str(line, "id")) || !poll) continue;
      if (fresh.size() > 1) fresh += ",";
      fresh += dump(line);
    }
    if (fresh.size() > 1) push(Object().str("type", "gameChat").raw("messages", fresh + "]").text());
  }
  if (shared) {
    const auto next = str(page,"next");
    delay = std::min(delay,feed.mineDelay);
    // A page from an explicit cursor isn't necessarily the first. Restart
    // from the beginning on subscription and after every bounded scan.
    const bool restart = added && !page.get("cups");
    if (restart || (++feed.minePages < 16 && next.size() == 68 && next.rfind("omc-",0) == 0 &&
        next.find_first_not_of("0123456789abcdef",4) == next.npos && next > feed.cursor)) {
      feed.cursor = next;
      feed.mineDelay = delay;
      delay = 0;
    } else {
      feed.cursor.clear();
      feed.minePages = 0;
      feed.mineDelay = 15000;
    }
  }
  feed.timer = after(std::max<int64_t>(delay, int64_t(retry) * 1000), [this, call, shared, generation = feedGeneration_] {
    if (generation != feedGeneration_) return;
    const auto found = feeds_.find(call);
    if (found == feeds_.end()) return;
    Object m;
    if (call.rfind("sharedMine/",0) == 0) m.str("type","tournamentsMine").str("scope","shared").str("game",call.substr(11));
    else m.str("type", call);
    if (!found->second.cursor.empty()) m.str("after", found->second.cursor);
    if (const auto request = json::parse(m.text())) siteCall(*request, [this,shared,call,generation](Answer a,int wait) {
      if (shared && generation == feedGeneration_ && !stopped_)
        follow(call,a.ok ? json::parseLoose(a.result).value_or(V{}) : V{},true,wait);
    }, true);
  });
}
} // namespace ygonline
