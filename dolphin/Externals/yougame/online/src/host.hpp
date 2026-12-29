// What a game started on its own hears when no YouGame app is open (with it open, only the net*/direct* requests and
// matchReceipt normally come here, plus auto searches when the app is signed out): hello, signIn, signOut, playerSeat, matchReceipt, mpTicket and
// the game-facing site calls (site_calls.cpp), together and the net*/direct* requests, answered as the app's local channel answers them.
#pragma once
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "rooms.hpp"
#include "together.hpp"
#include "player_key.hpp"
#include "replays.hpp"

namespace ygonline {
class OmcSession;  // omc_sign.hpp
class Host {
public:
  // `say` takes one whole line for the game, newline included. Everything here runs on the loop's thread.
  Host(Loop& loop, Platform& platform, bool staging, std::function<void(const std::string&)> say, bool appStarted = false);
  ~Host();
  void line(const std::string& text);  // one line from the game
  // With the app open: its lines to the game. leaves: whether it leaves the connections to us (1, 0), -1 when the
  // line doesn't say. concerns: heard() has something to do with it.
  static int leaves(const std::string& line);
  static bool concerns(const std::string& line);
  void heard(const std::string& line);
  void end(std::function<void()> done = {});  // `done`: the sign-in is kept safely, the loop may stop
  void appStarted() { appStarted_ = true; stopFeeds(); replays_.stop(); }
  // Internal pool client only. Not a general game-controlled HTTP call.
  void poolCall(const std::string& game, const json::Value& request,
                std::shared_ptr<const OmcSession> guest, Answered done, bool standalone = false);
  void pairId(std::function<void(std::string)> done);
  void matchOver() { replays_.matchOver(); }
  void archive(std::string packet, int attempt = 0);
  bool replayResult(const std::string& bytes);
  void checkMessages(); // session pump, loop thread
  std::function<bool()> matchActive;
  std::function<int64_t()> playing;  // currently playing match connection, if any
  std::function<std::vector<Rooms::Seat>()> sets;  // sets being played or still waiting to report
  std::function<bool()> closing;  // the game is closing this session: no more reads of a slow store
  std::function<void(bool)> newer;  // the site said whether a newer version of this copy is out
  bool agentTest = false;  // YOUGAME_AGENT_TEST=1 (agent_test.hpp): tickets say so, so production can refuse the seat
  std::function<int64_t()> wallClock;  // Unix seconds, for the guest queue's signatures; empty: this computer's clock

private:
  using Ready = std::function<void(Answer)>;  // good, or why not

  void answer(int64_t id, const Answer& a, int retryAfter = 0);
  void push(const std::string& object);
  std::string hello(bool ready) const;
  void http(HttpRequest request, std::function<void(HttpReply)> done);
  uint64_t after(int64_t ms, Loop::Task task);

  static const Answer SIGNED_OUT;
  using SiteDone = std::function<void(Answer, int)>;
  static std::string encode(const std::string& value);
  // Anonymous shared services never receive the game's OAuth bearer.
  using Prepare = std::function<bool(const std::string&, HttpRequest&)>;
  using Received = std::function<void(HttpReply)>;
  struct Issuer {
    std::map<std::string, std::string> bases;
    int low = 1, high = 0;
  };
  std::shared_ptr<const Issuer> issuer_;
  std::vector<std::function<void()>> discovering_;
  void discover(std::function<void()> ready);
  void sharedRequest(std::string service, std::string suffix, Prepare prepare, Received done, bool again = false);
  void sharedCup(const json::Value& m, SiteDone done, bool poll, bool identified = false);
  void cupWatch(std::string match, std::string cup, std::string game, std::string mode, SiteDone done, std::string after = {});
  std::map<std::string,std::string> profiles_;
  void sharedLive(const json::Value& m, SiteDone done, std::string expectedCup = {});
  void sharedReplay(const json::Value& m, SiteDone done);
  void siteRequest(HttpRequest request, bool fresh, SiteDone done);
  void siteCall(const json::Value& message, SiteDone done, bool poll = false);
  std::set<std::pair<int64_t, std::string>> deciding_;
  struct Feed {
    uint64_t timer = 0;
    int64_t started = 0, chatFrom = 0;
    std::string cursor;
    int minePages = 0;
    int64_t mineDelay = 15000;
    std::deque<std::string> heard;
    bool first(const std::string& id);
  };
  std::map<std::string, Feed> feeds_;
  uint64_t feedGeneration_ = 0;
  struct Inbox {
    int64_t next = 0;
    int failures = 0;
    bool pending = false, baseline = false, watching = false;
    uint64_t watch = 0;
    Answer last;
    std::string deferred;
    std::map<std::string, int64_t> latest;
  } inbox_;
  uint64_t inboxGeneration_ = 0;
  void stopMessages() { ++inboxGeneration_; inbox_ = {}; }
  bool unreadStoreBlocked() const;
  void unreadMessages(HttpRequest request, SiteDone done, bool poll);
  void stopFeeds();
  void follow(const std::string& call, const json::Value& page, bool poll, int retry);
  bool stopped_ = false;

  void load(const json::Value& entry);
  bool checkStore();
  void storeDevice();
  bool retrySave(const std::string& stored);
  void signedOut(bool chosen = false);
  bool watching_ = false, loaded_ = false;
  std::string damaged_, replaceDamaged_;  // fingerprints only, never sent to the game
  bool unread_ = false;  // the last read of the saved sign-in failed
  int64_t deviceUntil_ = 0;  // -1: this run only
  std::string stale_, owner_;
  void watchStore();
  bool save();
  bool eraseStored();
  void forget();
  std::string rejected_;  // fingerprint of a rejected sign-in still on disk
  json::Value kept(bool forRemoval = false);
  bool adopt();
  void signIn(Answered done, bool replaceDamaged);
  void startSignIn();
  void poll();
  void signOut(Answered done);
  void signInOver(const char* push);
  bool takeTokens(const std::string& body);

  void client(Ready done, int64_t signInRun = 0);  // the game's sign-in id
  bool hasAccess() const;
  void token(bool fresh, Ready done);
  void refresh(int waited);
  void spend(int tries);
  void refreshed(const Answer& a);
  void build(Ready done);  // which published build this program is
  void byFile(std::function<void(HttpReply)> done);  // asks the site about programSha_
  void checkVersion();  // a guest search: only tells newer(), never holds the search up
  int64_t versionNext_ = 0;
  static const char* hostSystem();
  static std::string copyVersion(const std::string& v);
  void who(std::function<void()> done);
  void replayGet(std::string id, Ready done, std::string metadata = {}, bool fresh = false);
  void playerSeat(const json::Value& message, Answered done);
  struct Receipt {
    std::string id, bytes;
    int64_t added = 0, next = 0;
    int tries = 0;
    bool file = false;
  };
  struct ReceiptStore;
  std::map<std::string, Receipt> unsaved_;
  std::set<std::string> sending_;
  std::vector<std::string> deliveredFiles_; // fallback when the journal is unavailable
  void flushReceipts(int budgetMs);
  bool queueReceipt(const std::string& bytes);
  uint64_t drainTimer_ = 0;
  int64_t drainAt_ = 0;
  bool draining_ = false;
  void matchReceipt(const std::string& bytes, std::function<void(Answer, int)> done, int64_t ended, int64_t player, bool file);
  void sendReceipt(Receipt r, std::function<void(HttpReply)> done);
  void receiptsLater(int64_t delay);
  void drainReceipts();
  void ticket(const json::Value& message, int tries, bool fresh, std::function<void(Answer, int)> done);
  void omcQueue(const json::Value& message, Answered done, std::shared_ptr<const OmcSession> session = {});
  struct OmcAsk;  // a guest search's pool and seat fields (host.cpp)
  void omcSeat(std::shared_ptr<const OmcSession> session, std::shared_ptr<OmcAsk> ask, bool again, Answered done,
               size_t index = 0, std::string rows = {});
  void omcPost(std::shared_ptr<const OmcSession> session, std::shared_ptr<OmcAsk> ask, std::string body, bool again, Answered done);

  Loop& loop_;
  Platform& platform_;
  std::string site_;
  std::function<void(const std::string&)> say_;
  Rooms rooms_;
  Together together_;
  PlayerKeys playerKeys_;
  Replays replays_;
  bool appStarted_ = false;

  std::string slug_, clientId_, buildId_, branchId_, anonymousId_;
  std::string programSha_;  // this program's SHA-256 (64 lower-case hex), read once by build()
  std::string version_;  // the first hello's version ("" when it sent none we can pass on)
  bool testBuild_ = false;
  bool standIn_ = false;  // buildId_ is the live build the site stood in for a copy no row names (by-file `by: "listing"`)
  std::string refresh_, access_, playerId_, playerName_;
  int64_t accessUntil_ = 0;
  std::vector<Ready> waiting_;  // for the refresh that is running
  std::shared_ptr<void> held_;  // while the refresh token is being spent
  std::function<void()> ended_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  int64_t player_ = 0;          // one more with each sign-out: an answer asked for before it is too late
  std::shared_ptr<int64_t> omcSkew_ = std::make_shared<int64_t>(0);  // seconds the site's clock is ahead of this one's

  struct Code {
    std::string device, user, page, opened;
    int64_t until = 0, interval = 5000;
    int64_t run = 0;
  };
  Code code_;  // device is empty when no sign-in is running
  Answered starting_;
  bool askedName_ = false;
  int64_t runs_ = 0;
};
}  // namespace ygonline
