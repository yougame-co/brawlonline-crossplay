// The game's online connections and its direct links, as the YouGame app gives them to a game it
// started, in C++. The wire
// format is the app's exactly, so a game on this library plays against one the app started.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "json_write.hpp"
#include "loop.hpp"
#include "platform.hpp"

namespace ygonline {
inline bool queueMeshRecoverable(int64_t code) {
  return code==1001 || code==1006 || code==1011 || code==1012;
}
// A hint for constructing a public Entry. Rooms verifies the signed ticket.
std::string poolProgram(const std::string& ticket);
// The JSON Rooms hashes for a seat's Declaration (empty if the ticket lacks a field), and the expiry in Unix seconds.
std::string poolSeatDeclaration(const std::string& ticket);
int64_t poolTicketExpiry(const std::string& ticket);
// One answer to a game's request: `result` is a JSON value when ok, else a code and a plain sentence.
struct Answer {
  bool ok = false;
  std::string result = "{}", code, error, field;
  int retryAfter = 0;  // seconds, when the site named a wait with a refusal
  bool retryBusy = false;  // 503 busy while a private room recovers
  std::string roomMode{}; // optional hint from a refused short-code join
  static Answer good(std::string value) { return {true, std::move(value), {}, {}, {}, 0}; }
  static Answer bad(std::string why, std::string sentence) { return {false, "{}", std::move(why), std::move(sentence), {}, 0}; }
};
using Answered = std::function<void(Answer)>;

class Rooms {
public:
  // `push` takes one push object's JSON ({"type":"net",...} or {"type":"direct",...}).
  Rooms(Loop& loop, Platform& platform, std::function<void(const std::string&)> push);
  ~Rooms();
  // The `netBroker` field of hello, a JSON object: mode "internet", the app's limits, and `direct`.
  std::string hello() const;
  // An mpTicket answer on its way to the game. Its ticket may open connections from now on.
  void remember(const json::Value& answer, bool local = false);
  // A set's room and the ticket that returns to it.
  struct Seat { std::string ticket, room; };
  // Forget admission and leave this account's searches and lobbies only. `keep`: sets still being played or
  // reported. From now on their tickets open that one room and nothing else.
  void depart(int64_t playing, bool local = true, const std::vector<Seat>& keep = {});
  // Drop every kept ticket whose set isn't in this list any more.
  void settle(const std::vector<Seat>& waiting);
  // A guest answer's socket (POST /api/omc/queue). The first hop, /match or the requested private room, opens
  // exactly that text, never rebuilt, with the upgrade headers `sign` makes for it (serverTime: the rooms server's clock
  // after its 401 "clock", once; else none). Returns the ticket; empty on a mismatch.
  using Signer = std::function<Headers(const std::string& url, std::optional<int64_t> serverTime)>;
  static bool validCode(const std::string& code);
  std::string guest(const std::string& socket, Signer sign, const std::string& room = {});
  // The player's choice in the app: every link made from now on uses the relay.
  void relayOnly(bool on);
  // Current match room, else the last one closed in the past 15 minutes. Queue/world/watch sockets do not count.
  RecordRoom recordRoom() const;
  // netOpen, netSend, netClose, directAttach, directOpen, directClose. `done` may run before this returns.
  void request(const std::string& type, const json::Value& message, Answered done);
  // The player signed out or the game is ending: leaves rooms, closes every connection and link.
  void end();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace ygonline
