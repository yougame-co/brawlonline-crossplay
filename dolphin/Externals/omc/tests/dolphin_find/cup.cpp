// A tournament match's code through the kit's real Find, with BO's own profile and no network.
// SPDX-License-Identifier: GPL-2.0-or-later
#define main bo_main
#include "bo.cpp"
#undef main
#include "OmcKitCup.h"
#include <deque>
#include <functional>
#include <tuple>
#include "OmcKitLog.h"
#ifndef _WIN32
#include <unistd.h>
#endif

namespace
{
constexpr char TARGET[] = R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})";
constexpr char SET[] = R"("set":{"id":"0123456789abcdef0123456789abcdef","bestOf":5,"winsRequired":3,"expires":1798109000000})";
uint64_t generation = 100;
bool wanted, claimed;

void Tick(const char* target)  // the game asks again and again while the player waits
{
  OmcKitPool::Search(generation, [](uint64_t g) { return wanted && g == generation; },
                     [](uint64_t) { return claimed = OmcKit::GameSession::Claim(OmcKitMenu::Games::Cup); }, target);
}
void Search(const char* target = TARGET)
{
  wanted = true;
  claimed = false;
  OmcKit::Cup::Begin(++generation);
  find_method.clear();
  queue_request.clear();
  Tick(target);
}
void Tell(int event, std::string status, const char* phase = "queue")
{
  private_event = event;
  private_phase = phase;
  status_json = std::move(status);
  OmcKitFind::Poll();
}
bool Has(const char* text) { return queue_request.find(text) != std::string::npos; }
// Found, connected and choosing, with the set and the score YouGame gave.
void Meet(const char* games, const char* live = "")
{
  Search();
  status_json = std::string("{") + SET + R"(,"cup":{"match":"m1","games":)" + games + R"(,"names":["Ada","Bo"])" + live + "}}";
  private_event = 0;
  ticket_mode = "casual";
  room = true;
  OmcKitFind::Poll();
  room = false;
  private_event = -1;
  status.state = "choosing";
  callbacks.note(callbacks.ctx, "connected", "");
  OmcKitFind::Poll();
  CHECK(claimed && OmcKit::GameSession::Active() && OmcKit::InMatch() && !OmcKit::Cup::Read().failed);
}
// What the kit writes to the log meanwhile.
std::string Logged(const std::function<void()>& run)
{
  std::string log;
#ifndef _WIN32
  std::fflush(stderr);
  std::FILE* const file = std::tmpfile();
  const int was = dup(2);
  CHECK(file && was >= 0 && dup2(fileno(file), 2) == 2);
  run();
  std::fflush(stderr);
  CHECK(dup2(was, 2) == 2);
  close(was);
  std::rewind(file);
  for (int c; (c = std::fgetc(file)) != EOF;)
    log += static_cast<char>(c);
  std::fclose(file);
#else
  run();
#endif
  return log;
}
// The rest of this file fakes the driver's notes. End its real session too, or it takes no other match.
void EndSession()
{
  room = true;  // reaches the real driver
  OmcKit::Leave();
  room = false;
  OmcKitFind::Poll();
}
// The players' link is over and the game went back to its menu.
void Part()
{
  callbacks.note(callbacks.ctx, "playing", "");
  callbacks.note(callbacks.ctx, "over", "Match over");
  status.state = "idle";
  OmcKitFind::Poll();
  OmcKitFind::Poll();
  OmcKit::GameSession::Release();
  EndSession();
  CHECK(!OmcKit::InMatch() && !OmcKitFind::Searching());
}
void Later(const std::string& status)
{
  MockClock::time += std::chrono::seconds(1);
  Tell(-1, status);
}
void Stop()
{
  wanted = false;
  OmcKitFind::Poll();
  CHECK(!OmcKitFind::Searching());
}
}  // namespace

// The loser picks the stage, the link ends before that, and both come back: two real drivers, the kit's side
// with its own callbacks. The other side is a game that takes no START, so sends no pick, before it has seen
// our fighter, and it forgets that with the link. Without the early SELECT both games wait for good.
#undef omc_drv_their_pick
extern "C" size_t omc_drv_their_pick(const omc_drv*, uint8_t*, size_t, int*);
#undef omc_drv_frame
extern "C" const omc_drv_plan* omc_drv_frame(omc_drv*, const void*);
namespace
{
std::deque<std::vector<uint8_t>> wire[2];
uint64_t wire_us;
omc_drv* pair[2];  // ours, theirs
bool they_wait, they_picked, loaded;
std::string our_end;
int sent_proposals;
std::vector<uint8_t> their_view, our_proposal;

omc_drv* Driver(int side, bool host)
{
  auto config = driver_config;
  config.pacing = 1;  // with a clock of its own
  omc_drv_host h{};
  h.size = sizeof h;
  if (side == 0)
  {
    h = callbacks;
    h.note = [](void* ctx, const char* what, const char* text) {
      if (!std::strcmp(what, "meeting") || !std::strcmp(what, "connected"))
        return;  // Meet said both
      if (!std::strcmp(what, "over"))
        our_end = text;
      callbacks.note(ctx, what, text);
    };
    h.picks = [](void* ctx, uint8_t* out, size_t cap) {
      const size_t n = callbacks.picks(ctx, out, cap);
      if (n)
        our_proposal.assign(out, out + n), ++sent_proposals;
      return n;
    };
    h.load = [](void* ctx, const uint8_t* setup, size_t len) {
      status.ports = status.host ? 1 : 2;
      const int refused = callbacks.load(ctx, setup, len);
      loaded = !refused;
      return refused;
    };
  }
  else
  {
    h.hash = [](void*) { return uint64_t{1}; };
    h.over = [](void*, uint32_t, omc_result*) { return 0; };
    h.load = [](void*, const uint8_t*, size_t) { return 0; };
    h.picks = [](void*, uint8_t* out, size_t cap) -> size_t {
      uint8_t seen[64];
      int final = 0;
      const size_t n = omc_drv_their_pick(pair[1], seen, sizeof seen, &final);
      if (n)
        their_view.assign(seen, seen + n);
      if (they_wait && (n != 21 || seen[1] != 1 || seen[4] != 3))
        return 0;
      const uint8_t pick[] = {0, 1, 1, status.host, 5, 0, 255, 3, 3, 4, 10, 11, 12, 0, 1, 5, 2, 2, 128, 255, 255};
      CHECK(cap >= sizeof pick);
      std::memcpy(out, pick, sizeof pick);
      they_picked = true;
      return sizeof pick;
    };
    h.setup = [](void*, const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len, uint8_t* out,
                 size_t cap) { return callbacks.setup(callbacks.ctx, mine, mine_len, theirs, theirs_len, out, cap); };
  }
  h.session_clock_us = [](void*) { return wire_us; };
  const char* why = nullptr;
  auto* const driver = omc_drv_new(&config, &h, &why);
  CHECK(driver && !why);
  static int seats[] = {0, 1};
  const omc_link link{&seats[side],
                      [](void* ctx, const void* data, size_t n) {
                        const auto* bytes = static_cast<const uint8_t*>(data);
                        wire[!*static_cast<int*>(ctx)].emplace_back(bytes, bytes + n);
                      },
                      [](void* ctx, uint8_t* data, uint32_t) -> size_t {
                        auto& in = wire[*static_cast<int*>(ctx)];
                        if (in.empty())
                          return 0;
                        const size_t n = in.front().size();
                        std::memcpy(data, in.front().data(), n);
                        in.pop_front();
                        return n;
                      },
                      nullptr};
  const std::string ticket = "OMC_SECRET=" + std::string(32, '0') + "\nOMC_MACHINE=" +
                             std::to_string((side == 0) == host ? 0 : 1) + "\n";
  CHECK(!omc_drv_link(driver, &link) && !omc_drv_ticket(driver, ticket.data(), ticket.size()));
  return driver;
}

// Both games run for this long, at 60 frames a second, or until `done`.
bool Run(double seconds, const std::function<bool()>& done = [] { return false; })
{
  for (int i = 0; i < seconds * 60; ++i)
  {
    wire_us += 16667;
    for (auto* driver : pair)
      omc_drv_frame(driver, nullptr);
    if (done())
      return true;
  }
  return false;
}

void Return(const char* games, bool host, bool wait)
{
  status.host = host;
  Meet(games);
  auto& lock = Gprb::Session::local;
  lock = {};
  their_view.clear(), our_proposal.clear(), stage_preview.clear(), our_end.clear();
  they_wait = wait, they_picked = loaded = false;
  sent_proposals = 0;
  wire[0].clear(), wire[1].clear();
  pair[0] = Driver(0, host), pair[1] = Driver(1, host);
  stage_driver = pair[0];
}

// START with the fighter: the stage is still to come, as the game's menu says it.
void LockIn()
{
  auto& lock = Gprb::Session::local;
  lock.ready = true;
  lock.char_kind = 3;
  lock.game = OmcKit::PPOM::Lobby().game;
  lock.stage_pick = Gprb::Session::STAGE_PENDING;
}

void Apart()
{
  stage_driver = nullptr;
  for (auto*& driver : pair)
    omc_drv_free(std::exchange(driver, nullptr));
  if (OmcKit::GameSession::Active())
    callbacks.note(callbacks.ctx, "over", "left:timeout");
  status.state = "idle";
  OmcKitFind::Poll();
  OmcKitFind::Poll();
  OmcKit::GameSession::Release();
  EndSession();
}

int StageReturn()
{
  using namespace OmcKit;
  for (const bool host : {true, false})
  {
    const char* const lost = host ? "[1]" : "[0]";
    const auto open = [] { return PPOM::Lobby().remote_ready; };
    const auto finish = [&] {
      CHECK(Run(5, open) && !sent_proposals && !loaded);
      // As in the menu: with the other player's pick there the stage select opens.
      CHECK(PPOM::Lobby().ready_seconds > 50 && PPOM::Lobby().ready_seconds <= 60 && PPOM::Lobby().ready_ports == 3);
      Run(20);
      CHECK(!sent_proposals && our_end.empty());
      Gprb::Session::local.stage_pick = 0x21;
      CHECK(Run(5, [] { return loaded; }) && sent_proposals == 1);
      CHECK(our_proposal[1] == 1 && our_proposal[4] == 3 && !our_proposal[19] && our_proposal[20] == 0x21);
      const auto css = PPOM::Lobby();
      CHECK(css.setup_ready && css.game == 2 && css.stage == 0x21);
      CHECK(css.players[host ? 0 : 1].char_kind == 3 && css.players[host ? 1 : 0].char_kind == 5);
    };

    // The link ends before the pick, three times over. Each time both start anew.
    for (int again = 0; again < 3; ++again)
    {
      Return(lost, host, true);
      CHECK(PPOM::Lobby().game == 2 && PPOM::Lobby().stage_pickers == (host ? 1 : 2));
      CHECK(!Run(3, open) && their_view.empty() && !they_picked);  // no fighter from us yet, so none from them
      LockIn();
      CHECK(Run(5, open) && they_picked && !sent_proposals);
      CHECK(their_view.size() == 21 && their_view[1] == 1 && their_view[4] == 3 && their_view[19] == 0xff);
      Apart();
    }
    // Then the game starts.
    Return(lost, host, true);
    Run(1);
    LockIn();
    finish();
    Apart();

    // The time for the stage runs out. Both come back, and the game starts.
    Return(lost, host, true);
    Run(1);
    LockIn();
    CHECK(Run(5, open));
    CHECK(!Run(55, [] { return !our_end.empty(); }));
    CHECK(Run(10, [] { return !our_end.empty(); }) && our_end == "left:picks" && !sent_proposals);
    Apart();
    Return(lost, host, true);
    Run(1);
    LockIn();
    finish();
    Apart();

    // Their pick is there before our fighter (Brawl Online itself, for one). Taking the
    // fighter back (B) and another one: they see the newest.
    Return(lost, host, false);
    CHECK(Run(5, open) && they_picked && their_view.empty());
    LockIn();
    Gprb::Session::local.char_kind = 7;
    Run(1);
    CHECK(!sent_proposals && stage_preview[4] == 7);
    Gprb::Session::local.ready = false;
    Run(1);
    LockIn();
    finish();
    Apart();

    // The winner doesn't pick the stage: nothing goes ahead, and the fighter is the whole pick.
    Return(host ? "[0]" : "[1]", host, false);
    LockIn();
    Run(1);
    CHECK(!sent_proposals && stage_preview.empty());
    Gprb::Session::local.stage_pick = 0xffff;
    CHECK(Run(5, [] { return sent_proposals == 1; }) && our_proposal[19] == 0xff && stage_preview.empty());
    Apart();
  }
  Stop();
  return 0;
}
}  // namespace

int main(int argc, char** argv)
{
  using namespace OmcKit;
#if OMC_KIT_LIVE && !defined(_WIN32)
  setenv("https_proxy", "http://127.0.0.1:1", 1);  // the real address below, never the real site
#endif
  SConfig::GetInstance().game_id = "RSBE01";
  status.state = "idle";
  CHECK(Install({}, {.save = [](int64_t) {}, .load = [](uint32_t) { return false; }}));
  PatchHooks(Core::System::GetInstance());
  private_event = -1;
  if (argc == 2 && !std::strcmp(argv[1], "--stage-return"))
  {
    app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})";
    return StageReturn();
  }

  // The first code after the program's start, signed out: the search itself starts the library, whose hello comes
  // later. Nothing goes out before that, least of all as a guest.
  app_hello = nullptr;
  Search();
  for (int i = 0; i < 4; ++i)
  {
    MockClock::time += std::chrono::seconds(1);
    OmcKitFind::Poll();
    Tick(TARGET);
    CHECK(find_method.empty() && !sign_ins && !Cup::Read().failed);
  }
  app_hello = R"({"app":false,"signedIn":false})";
  Tick(TARGET);
  CHECK(find_method.empty() && OmcKitFind::Searching() && std::exchange(sign_ins, 0) == 1);
  Stop();

  // Signed out without the app: the browser's sign-in first, once. The code goes out when that is over.
  const auto waits = [](const char* line) {
    private_event = -1;
    MockClock::time += std::chrono::minutes(4);
    OmcKitFind::Poll();
    return find_method.empty() && OmcKitFind::Searching() && Cup::Read().text == line && !Cup::Read().failed;
  };
  constexpr char OPENING[] = "Sign in to YouGame in your browser...";
  constexpr char ADDRESS[] = "Sign in to YouGame in your browser, or open https://staging.yougame.co/device and enter the code WDJB-MJHT";
  static_assert(sizeof ADDRESS <= 120);  // the game's own line
  const yg_result opened{1, R"({"opened":true,"code":{"user_code":"WDJB-MJHT","verify_url":"https://staging.yougame.co/device"}})"};
  const yg_result offline_answer{0, "", "offline"}, already{0, "", "alreadySignedIn"};
  for (const char* over : {"signInFailed", "signInExpired", "refused"})
  {
    Search();
    CHECK(sign_ins == 1 && waits(OPENING));
    if (!std::strcmp(over, "refused"))
      sign_in_answer(nullptr, &offline_answer);
    else
    {
      sign_in_answer(nullptr, &opened);
      CHECK(waits(ADDRESS));
      mock_push(nullptr, over, "{}");
    }
    CHECK(Cup::Read().failed && Cup::Read().text.starts_with("Sign in to YouGame with the account") && !OmcKitFind::Searching());
    CHECK(find_method.empty() && std::exchange(sign_ins, 0) == 1);
    Stop();
  }
  // Left with the page still open, then approved: nothing starts by itself. The same code entered again goes out.
  Search();
  Stop();
  sign_in_answer(nullptr, &opened);
  app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})";
  mock_push(nullptr, "signedIn", "{}");
  for (int i = 0; i < 3; ++i)
  {
    MockClock::time += std::chrono::seconds(10);
    OmcKitFind::Poll();
    OmcKitPool::Search(0, {}, {}, TARGET);
    CHECK(find_method.empty() && !OmcKitFind::Searching());
  }
  Search();
  CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")") && !Has("\"guest\"") && std::exchange(sign_ins, 0) == 1);
  Stop();
  app_hello = R"({"app":false,"signedIn":false})";
  // Signed in: the same code, by itself.
  Search();
  sign_in_answer(nullptr, &opened);
  CHECK(waits(ADDRESS));
  app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})";
  mock_push(nullptr, "signedIn", "{}");
  OmcKitFind::Poll();
  CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")") && Has(R"("account":"auto")") && sign_ins == 1);
  Stop();
  app_hello = R"({"app":false,"signedIn":false})";
  Search();
  sign_in_answer(nullptr, &already);  // from another copy, just now
  OmcKitFind::Poll();
  CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")"));
  Stop();
  // Unranked never asks for it, and neither does a player who is signed in or whose app is open.
  sign_ins = 0;
  Search(R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})");
  CHECK(find_method == "queue" && Has(R"("guest":true)"));
  Stop();
  for (const char* hello : {R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})", R"({"app":true,"signedIn":false})"})
  {
    app_hello = hello;
    Search();
    CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")"));
    Stop();
  }

  // The library still reads its saved sign-in: it looks there first. Without one the guest is refused, and that
  // asks for the sign-in, but not a second time.
  app_hello = R"({"storePending":true,"app":false,"signedIn":false})";
  Search();
  CHECK(sign_ins == 0 && find_method == "queue");
  find_method.clear();
  Tell(YG_MATCH_FAILED, R"({"code":"cup_account","error":"This match belongs to another account."})");
  CHECK(sign_ins == 1 && waits(OPENING));
  mock_push(nullptr, "signedIn", "{}");
  OmcKitFind::Poll();
  CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")"));
  Tell(YG_MATCH_FAILED, R"({"code":"cup_account","error":"This match belongs to another account."})");
  CHECK(sign_ins == 1 && Cup::Read().failed && Cup::Read().text == "This match belongs to another account.");
  Stop();
  Search();
  CHECK(find_method == "queue" && Has(R"("mode":"cup")") && Has(R"("cup":"KFQBTX")") && Has(R"("pool":"omc-0:pplus-cup")"));
  CHECK(Has(R"("guest":true)") && Has(R"("account":"auto")") && !Has("own_mm") && !Has("omc_engine_release"));
  Tell(YG_MATCH_STATUS, R"({"phase":"queue","queued":true,"cup":{"match":"m1","bestOf":5,"opponent":"Ada","until":0}})");
  CHECK(Cup::Read().text == "Waiting for Ada" && !Cup::Read().failed);
  cancels = 0;
  MockClock::time += std::chrono::minutes(30);  // waiting is no timeout while the seat is held
  Tell(-1, status_json);
  CHECK(OmcKitFind::Searching() && cancels == 0);

  // A friend's room from the app, or another Find, never ends that wait. The player reads why.
  CHECK(std::string_view(Cup::LeaveQuestion(generation)) == "Stop waiting for your tournament match?");
  for (const bool friends : {true, false})
  {
    queue_request.clear();
    OSD::last.clear();
    CHECK(!(friends ? OmcKitFind::JoinRoom("friend-room") : OmcKitFind::Find("queue", "{}")));
    CHECK(OSD::last == "You're waiting for your tournament match. Leave it first to play someone else.");
    CHECK(queue_request.empty() && OmcKitFind::Searching() && cancels == 0);
    CHECK(Cup::Read().text == "Waiting for Ada" && !Cup::Read().failed);
  }

  // A lost connection keeps trying the same code and nothing else.
  for (int i = 0; i < 12; ++i)
  {
    queue_request.clear();
    Tell(YG_MATCH_FAILED, R"({"code":"unreachable"})");
    CHECK(OmcKitFind::Searching() && !Cup::Read().failed);
    private_event = -1;
    MockClock::time += std::chrono::seconds(11);
    OmcKitFind::Poll();
    CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")") && Has(R"("mode":"cup")") && Has(R"("account":"auto")"));
  }
  Stop();

  // Every refusal ends the search with its own line, in the same generation, without a second request.
  for (const auto& [code, text] : {std::pair{"cup_unknown", "That match code isn't right. Check it and try again."},
                                   {"cup_early", "This match isn't open yet."}, {"cup_over", "This match is over."},
                                   {"cup_taken", "Someone else is using this code. Ask the organizer for a new one."},
                                   {"cup_ticket", "YouGame couldn't verify this tournament match. Try your code again."},
                                   {"cup_wait", "Too many tries. Try again in a minute."},
                                   {"clock", "Check your computer's clock, then try again."},
                                   {"cup_same_key", "Both players are using the same copy of the game's player data. Each needs their own."},
                                   {"cup_replaced", "Your code was replaced. Enter the new one."},
                                   {"build_mismatch", "Your game files are different. Both players need the same version."},
                                   {"something_new", "Couldn't open this match. Try again, or ask the organizer."}})
  {
    Search();
    queue_request.clear();
    Tell(YG_MATCH_FAILED, std::string(R"({"code":")") + code + "\"}");
    CHECK(Cup::Read().failed && Cup::Read().text == text && !OmcKitFind::Searching());
    private_event = -1;
    MockClock::time += std::chrono::minutes(2);
    OmcKitFind::Poll();
    OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; }, TARGET);
    CHECK(queue_request.empty() && !OmcKitFind::Searching());
    Stop();
  }
  // An old copy: the line, in place of another try. Not started from the app, so it names no page.
  for (const char* code : {"update_required", "old_build", "build_replaced"})
  {
    Search();
    queue_request.clear();
    Tell(YG_MATCH_FAILED, std::string(R"({"code":")") + code + "\"}");
    CHECK(Cup::Read().failed && !OmcKitFind::Searching());
    CHECK(Cup::Read().text == "This version is out of date. Close Dolphin and update Brawl Online.");
    private_event = -1;
    MockClock::time += std::chrono::minutes(2);
    OmcKitFind::Poll();
    CHECK(queue_request.empty() && !Online::Client::cleanups);  // its own screen shows the line
    Stop();
  }
  // The app never gets ready: the same code twice more, then the reason. A starting app needs that time too. One that
  // doesn't know a copy started on its own never does, and the code works once the app is closed.
  const auto* const before = app_hello;
  for (const auto& [transport, hello, line] :
       {std::tuple{YG_TRANSPORT_STDIO, R"({"app":true,"signedIn":true,"omcCup":1,"netBroker":{"mode":"yougame"}})",
                   "YouGame isn't ready. Restart the YouGame app, then search again."},
        std::tuple{YG_TRANSPORT_LOCAL, R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"}})", "Close the YouGame app and try again."}})
  {
    Search();
    mock_transport = transport;
    app_hello = hello;
    for (int i = 1; i <= 3; ++i)
    {
      queue_request.clear();
      Tell(YG_MATCH_FAILED, R"({"code":"app_not_ready"})");
      CHECK(OmcKitFind::Searching() == (i < 3) && Cup::Read().failed == (i == 3));
      private_event = -1;
      MockClock::time += std::chrono::seconds(11);
      OmcKitFind::Poll();
      CHECK(queue_request.empty() == (i == 3));
    }
    CHECK(Cup::Read().text == line);
    mock_transport = YG_TRANSPORT_LOCAL;
    Stop();
  }
  app_hello = before;
  Search();
  Tell(YG_MATCH_FAILED, R"({"code":"app_update_required"})");
  CHECK(Cup::Read().failed && Cup::Read().text == "Update YouGame to play tournament matches.");
  Stop();
  app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})";
  Search();
  Tell(YG_MATCH_FAILED, R"({"code":"cup_account","error":"This match belongs to another account. You're signed in as Bo."})");
  CHECK(Cup::Read().text == "This match belongs to another account. You're signed in as Bo.");
  Stop();

  // YouGame alone judges the length. The kit takes 6 to 12 letters as they are.
  // This checks the kit with a stand-in library. The real one takes 6 to 12 letters.
  CHECK(Cup::Normalize("kfqb-txwz") == "KFQBTXWZ" && Cup::Normalize(" KFQ BTX ") == "KFQBTX");
  CHECK(Cup::Normalize("KFQBTXWZKFQB").size() == 12 && Cup::Normalize("KFQBTXWZKFQBT").empty());
  CHECK(Cup::Normalize("KFQBT").empty() && Cup::Normalize("KFQBTA").empty() && Cup::Normalize("KFQBT2").empty());
  CHECK(Cup::Grouped("KFQBTX") == "KFQ-BTX" && Cup::Grouped("KFQBTXWZ") == "KFQB-TXWZ" && Cup::Grouped("").empty());
  for (const std::string code : {"KFQBTXW", "KFQBTXWZ", "KFQBTXWZKFQB"})
  {
    Search((R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":")" + code + "\"}").c_str());
    CHECK(find_method == "queue" && Has((R"("cup":")" + code + "\"").c_str()) && Has(R"("mode":"cup")"));
    CHECK(!Has("\"room\"") && !Has("room_code"));
    Stop();
  }

  // A target that isn't exactly a cup code never becomes any search.
  for (const char* bad : {R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQ-BT"})",
                          R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBT"})",
                          R"({"mode":"cup","pool":"omc-0:pplus","cup":"KFQBTX"})",
                          R"({"mode":"cup","pool":"omc-0:pplus-cup"})"})
  {
    Search(bad);
    CHECK(find_method.empty() && Cup::Read().failed && !OmcKitFind::Searching());
    Stop();
  }

  // Through the app: the account, never a guest beside it. An app that can't carry a cup says so first.
  mock_transport = YG_TRANSPORT_STDIO;
  app_hello = R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"}})";
  Search();
  CHECK(find_method.empty() && Cup::Read().text == "Update YouGame to play tournament matches.");
  Stop();
  app_hello = R"({"app":true,"signedIn":true,"omcCup":1,"netBroker":{"mode":"yougame"}})";
  Search();
  CHECK(find_method == "queue" && Has(R"("account":"auto")") && !Has("guest"));
  Tell(YG_MATCH_FAILED, R"({"code":"signedOut"})");
  CHECK(Cup::Read().failed && Cup::Read().text.starts_with("Sign in to YouGame") && !OmcKitFind::Searching());
  Stop();
  mock_transport = YG_TRANSPORT_LOCAL;
  app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"yougame"}})";

  // Found, but YouGame named no set: stop. Never a match that nobody counts.
  status.host = true;
  status_json = R"({"cup":{"match":"m1","games":[]}})";
  Search();
  private_event = 0;
  legacy_group = true;  // the fake library hands over a link
  OmcKitFind::Poll();
  CHECK(legacy_releases == 1 && Cup::Read().failed && Cup::Read().text == "Couldn't open this match. Try the code again.");
  Stop();
  for (const char* cup : {R"("cup":{"match":"m1","games":[0,2]})", R"("cup":{"match":"m1","games":[0,0,0]})",
                          R"("cup":{"games":[0,1]})"})
  {
    status_json = std::string("{") + SET + "," + cup + "}";
    Search();
    private_event = 0;
    OmcKitFind::Poll();
    CHECK(Cup::Read().failed && !detail::receipt.report);
    Stop();
  }

  // Back after a drop at 1-1 in a best of five: the score and the names are there before the link.
  legacy_group = false;
  status_json = std::string("{") + SET + R"(,"cup":{"match":"m1","games":[0,1],"names":["Ada","Bo"],"live":"https://staging.yougame.co/api/omc/live"}})";
  Search();
  private_event = 0;
  ticket_mode = "casual";  // a cup match comes from the queue, never as a friend's room
  room = true;  // the fake library hands over a ticket
  OmcKitFind::Poll();
  room = false;
  const auto set = Cup::Read();
  CHECK(!set.failed && set.required == 3 && set.wins[0] == 1 && set.wins[1] == 1 && set.last_winner == 1);
  CHECK(set.names[0] == "Ada" && set.names[1] == "Bo" && detail::receipt.best_of == 5 && detail::receipt.count == 2);
  CHECK(OmcKitFind::SendFeedback() && feedback_draft.empty());  // no match yet: nothing to add
  status.state = "choosing";
  status.peer.name = "Bo";
  status.peer.build = "Orca 0.9.137\nx";
  callbacks.note(callbacks.ctx, "connected", "");
  OmcKitFind::Poll();
  CHECK(claimed && GameSession::Active() && detail::LiveBase() == "https://staging.yougame.co/api/omc/live");

  // The match goes on, but its inputs go only to the site this search went to.
  {
    constexpr std::string_view staging = "https://staging.yougame.co", production = "https://yougame.co";
    const std::string ours = detail::LiveBase();
    CHECK(detail::LiveOnSite(ours, staging) && !detail::LiveOnSite(ours, production));
    CHECK(detail::LiveOnSite("https://yougame.co/api/omc/live", production));
    CHECK(!detail::LiveOnSite("http://yougame.co/api/omc/live", "http://yougame.co"));
    for (const char* other :
         {"https://yougame.co/api/omc/live", "https://live.example/api/omc/live", "http://staging.yougame.co/api/omc/live",
          "https://staging.yougame.co.example/api/omc/live", "https://staging.yougame.co@live.example/api/omc/live",
          "https://staging.yougame.co:8443/api/omc/live", "https://staging.yougame.com/api/omc/live",
          "https://staging-yougame.co/api/omc/live", "https://x.staging.yougame.co/api/omc/live",
          "https://live.example/https://staging.yougame.co/api/omc/live", "https://staging.yougame.co",
          "https://staging.yougame.co/", "//staging.yougame.co/api/omc/live"})
    {
      CHECK(!detail::SetLive(other, staging) && detail::LiveBase().empty());
      CHECK(GameSession::Active() && InMatch() && !Cup::Read().failed);
    }
    CHECK(detail::SetLive("", staging) && detail::LiveBase().empty());
    CHECK(detail::SetLive(ours, staging) && detail::LiveBase() == ours);
  }

  // The players' link breaks. The kit starts nothing by itself: the game asks again with its code.
  queue_request.clear();
  callbacks.note(callbacks.ctx, "playing", "");
  callbacks.note(callbacks.ctx, "over", "left:timeout");
  status.state = "idle";
  private_event = -1;
  OmcKitFind::Poll();
  OmcKitFind::Poll();
  CHECK(queue_request.empty() && !OmcKitFind::Searching());
  GameSession::Release();
  callbacks.note(callbacks.ctx, "meeting", "");
  CHECK(detail::LiveBase().empty());  // the next match isn't a cup match: nobody watches it
  // Unranked, a friend and Ranked never get the address, though the last cup match's is still remembered.
  for (const auto games : {OmcKitMenu::Games::Single, OmcKitMenu::Games::Open, OmcKitMenu::Games::BestOfThree})
  {
    {
      std::lock_guard guard(detail::event_lock);
      CHECK(detail::live_base == "https://staging.yougame.co/api/omc/live");
      detail::game.games = games;
    }
    CHECK(detail::LiveBase().empty());
  }
  {
    std::lock_guard guard(detail::event_lock);
    detail::game.games = OmcKitMenu::Games::Single;
  }
  callbacks.note(callbacks.ctx, "over", "left:quit");

  CHECK(OmcKitFind::SendFeedback() && feedback_opened == 2);
  CHECK(feedback_draft.find("Opponent's game: Orca 0.9.137x\nMatch: 20") != std::string::npos);
  CHECK(feedback_draft.find("Bo\n") == std::string::npos && feedback_draft.find("KFQ") == std::string::npos);
  // The same as fields: only what is known, and never a room.
  CHECK(feedback_match.starts_with("-|-|orca|0.9.137x|-|20") && feedback_match.ends_with("Z"));
  for (const auto& [build, fields] : {std::pair{"BO 0.2.64", "|brawl-online|0.2.64|-|"}, std::pair{"orca 0.9.134", "|orca|0.9.134|-|"},
                                      std::pair{"orca-direct 1.2", "|orca-direct|1.2|-|"}, std::pair{"fork", "|fork|-|-|"},
                                      std::pair{"Some_Fork 1.0", "|-|-|-|"}, std::pair{"", "|-|-|-|"}})
  {
    {
      std::lock_guard guard(detail::event_lock);
      detail::last_match.peer_build = build;
    }
    CHECK(OmcKitFind::SendFeedback() && feedback_match.find(fields) != std::string::npos);
  }
  // Another connection's "signed out" is no sign-out. The player's own is, and then no report names the match.
  const auto* const hello = app_hello;
  for (const auto& [answer, named] : {std::pair{R"({"app":true,"signedIn":true})", true},
                                      std::pair{R"({"app":false,"signedIn":false})", true},
                                      std::pair{R"({"app":true,"signedIn":false,"playerPending":true})", true},
                                      std::pair{R"({"app":true,"signedIn":false})", false}})
  {
    app_hello = answer;
    mock_ready(nullptr);
    CHECK(OmcKitFind::SendFeedback() && feedback_match.empty() != named && feedback_draft.empty() != named);
  }
  app_hello = hello;

  // The other player never came back. The verdict arrives while this one waits.
  MockClock::time += std::chrono::seconds(1);
  Search();
  CHECK(find_method == "queue" && Has(R"("cup":"KFQBTX")"));
  MockClock::time += std::chrono::seconds(1);
  Tell(-1, R"({"queued":true,"set_result":{"id":"0123456789abcdef0123456789abcdef","status":"organizer","why":"gone"}})");
  CHECK(Cup::Read().text == "The organizer will decide this match." && Cup::Read().failed && !OmcKitFind::Searching());
  Stop();

  constexpr char OTHER[] = R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"WXZKFQ"})";
  constexpr char UNRANKED[] = R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})";
  constexpr char RESULT[] = R"("set_result":{"id":"0123456789abcdef0123456789abcdef","status":")";

  // A match can be over in more than one way. YouGame's own sentence says which.
  // Right after it the next code and an ordinary Find both start, with no wait.
  for (const char* sentence : {"You won this match.", "You lost this match."})
    for (const char* next : {OTHER, UNRANKED})
    {
      Search();
      Tell(YG_MATCH_FAILED, std::string(R"({"code":"cup_over","error":")") + sentence + "\"}");
      CHECK(Cup::Read().failed && Cup::Read().text == sentence && !OmcKitFind::Searching());
      private_event = -1;
      Search(next);
      CHECK(OmcKitFind::Searching() && find_method == "queue" && !Cup::Read().failed);
      CHECK(next == OTHER ? Has(R"("cup":"WXZKFQ")") : Has(R"("mode":"unranked")") && !Has("\"cup\""));
      Later(status_json);  // the old answer is still in the status
      CHECK(OmcKitFind::Searching() && !Cup::Read().failed);
      Stop();
    }

  EndSession();
  // The set is played, but the match is gone at YouGame before its verdict: the library's sentence, no endless wait.
  Meet("[0,1]");
  mock_reports = 0;
  CHECK(Cup::CountWin(0) && !mock_reports);
  CHECK(!Cup::CountWin(0) && mock_reports == 1 && mock_report == std::vector<int>({0, 1, 0, 0}));
  Later(R"({"phase":"matched","code":"cup_over","error":"This match has ended. Check your bracket."})");
  CHECK(!Cup::Read().terminal && Cup::Read().text == "Waiting for the match result.");  // still linked
  Part();
  Later(R"({"phase":"failed","code":"cup_over","error":"This match has ended. Check your bracket."})");
  CHECK(Cup::Read().terminal && !Cup::Read().failed && Cup::Read().text == "This match has ended. Check your bracket.");
  CHECK(!detail::awaiting_verdict);
  Search(OTHER);
  CHECK(OmcKitFind::Searching() && Has(R"("cup":"WXZKFQ")") && Cup::Read().text.empty());
  Stop();

  // An address on another site: the match is on as ever, nobody watches, and the log says so once without the address.
  constexpr char AT_STAGING[] = "https://staging.yougame.co/api/omc/live", AT_PRODUCTION[] = "https://yougame.co/api/omc/live";
  for (const auto& [site, address, sent] :
       {std::tuple{1, +AT_STAGING, true}, std::tuple{1, +AT_PRODUCTION, false},
        std::tuple{0, +AT_PRODUCTION, true}, std::tuple{0, +AT_STAGING, false},
        std::tuple{1, "https://live.example/api/omc/live", false},
        std::tuple{1, "https://staging.yougame.co.example/api/omc/live", false},
        std::tuple{1, "http://staging.yougame.co/api/omc/live", false}})
  {
    const std::string live = std::string(R"(,"live":")") + address + '"';
    mock_site = site;
    const auto log = Logged([&] { Meet("[0,1]", live.c_str()); });
    CHECK(Has(site ? R"("staging":true)" : R"("staging":false)"));
    CHECK(detail::LiveBase() == (sent ? address : ""));
    CHECK(Cup::Read().wins[0] == 1 && Cup::Read().wins[1] == 1);
#ifndef _WIN32
    constexpr std::string_view off = "live viewing: off, the match named an address on another site";
    const auto line = log.find(off);
    CHECK((line == log.npos) == sent && (sent || log.find(off, line + 1) == log.npos));
    CHECK(log.find("/api/omc/live") == log.npos && log.find("example") == log.npos);
#endif
    Part();
  }
  mock_site = -1;

  // What the player is asked before they leave: only while leaving would cost them something.
  Meet("[0,1]");
  CHECK(std::string_view(Cup::LeaveQuestion(generation)).starts_with("Leave this tournament match?"));
  CHECK(!Cup::LeaveQuestion(generation - 1) && !Cup::LeaveQuestion(0));
  Part();
  Cup::Rejoin(++generation);
  CHECK(std::string_view(Cup::LeaveQuestion(generation)).starts_with("Stop rejoining your tournament match?"));
  Cup::Notice(generation, "This match is over.", true);
  CHECK(!Cup::LeaveQuestion(generation));
  Meet("[0,1]");  // back in it: the ordinary question again
  CHECK(std::string_view(Cup::LeaveQuestion(generation)).starts_with("Leave this tournament match?"));
  CHECK(Cup::CountWin(0) && Cup::LeaveQuestion(generation) && !Cup::CountWin(0));
  CHECK(!Cup::LeaveQuestion(generation));  // played: the report is on its way
  Part();
  Later(std::string("{") + RESULT + R"(confirmed"}})");
  CHECK(Cup::Read().terminal && Cup::Read().text == "Match confirmed." && !detail::awaiting_verdict);

  // The organizer decides while a game runs. The players finish, and the report still goes out once.
  Meet("[0,1]");
  mock_reports = 0;
  Later(std::string("{") + RESULT + R"(organizer","why":"late"}})");
  CHECK(!Cup::Read().terminal && Cup::CountWin(1) && !mock_reports);
  CHECK(!Cup::CountWin(1) && mock_reports == 1 && mock_report == std::vector<int>({0, 1, 1, 1}));
  CHECK(Cup::Read().terminal && Cup::Read().text == "The organizer will decide this match.");
  Part();
  Later(std::string("{") + RESULT + R"(organizer","why":"late"}})");
  CHECK(!detail::awaiting_verdict && mock_reports == 1);
  // Without a finished set there is nothing to come back to after a lost link.
  Meet("[0,1]");
  Later(std::string("{") + RESULT + R"(organizer","why":"late"}})");
  Part();
  Cup::Rejoin(generation);
  CHECK(Cup::Read().terminal && Cup::Read().text == "The organizer will decide this match.");

  // The code box after a match: filled while the set is open, and empty once it isn't.
  const auto box = [] {
    const auto next = Cup::NextCode();  // what the menu's line goes by
    const auto code = Cup::TakeAppCode();
    CHECK(next == code);
    return code;
  };
  constexpr char CODE[] = "KFQBTX", SECOND[] = "WXZKFQ";
  const auto played = [&](const char* games) {  // leaves the set open, as a lost link does
    Meet(games);
    CHECK(box() == CODE);
    callbacks.note(callbacks.ctx, "over", "left:timeout");
    status.state = "idle";
    OmcKitFind::Poll();
    OmcKitFind::Poll();
    GameSession::Release();
    EndSession();
    CHECK(!InMatch() && !OmcKitFind::Searching() && box() == CODE);
  };
  Cup::ForgetAll();
  CHECK(box().empty());
#ifndef _WIN32
  const auto written = Logged([&] {
#endif
    // The player leaves on purpose between two games: the box has the code, and it brings them back in at 1-1.
    Meet("[0,1]");
    GameSession::Release();
    status.state = "idle";
    callbacks.note(callbacks.ctx, "over", "You left the match");
    EndSession();
    OmcKitFind::Poll();
    CHECK(!InMatch() && !OmcKitFind::Searching() && box() == CODE && box() == CODE);  // as often as it opens
    Meet("[0,1]");
    CHECK(Has(R"("cup":"KFQBTX")") && Cup::Read().wins[0] == 1 && Cup::Read().wins[1] == 1);
    Part();
    // Leaving the wait for the other player keeps it too.
    Search();
    Stop();
    CHECK(box() == CODE);

    // The 5 minutes are over without the other player: the game stops waiting, and the box has the code.
    played("[0,1]");
    Search();
    MockClock::time += std::chrono::minutes(6);
    Tell(-1, R"({"queued":true})");
    CHECK(OmcKitFind::Searching());
    Stop();
    CHECK(box() == CODE && std::string_view(Cup::RETURN_OVER).find("Enter") == std::string_view::npos);
#ifndef _WIN32
  });
  CHECK(written.find(CODE) == written.npos && written.find("KFQ-BTX") == written.npos);
#endif

  // Decided while the player waits, after they left, or by the last game: gone.
  for (const char* verdict : {"confirmed", "organizer"})
    for (const bool waiting : {true, false})
    {
      played("[0,1]");
      if (waiting)
        Search();
      Later(std::string("{") + (waiting ? R"("queued":true,)" : "") + RESULT + verdict + "\"}}");
      CHECK(!OmcKitFind::Searching() && box().empty());
      Stop();
    }
  played("[0,1]");
  Later(R"({"phase":"failed","code":"cup_over","error":"This match has ended. Check your bracket."})");
  CHECK(box().empty());
  Meet("[0,1]");
  CHECK(box() == CODE && Cup::CountWin(0) && !Cup::CountWin(0) && box().empty());
  Part();

  // Refused for good: gone. A refusal that isn't about the code leaves it.
  for (const auto& [code, gone] : {std::pair{"cup_unknown", true}, {"cup_over", true}, {"cup_taken", true},
                                   {"cup_account", true}, {"cup_replaced", true}, {"accountChanged", true},
                                   {"cup_early", false}, {"cup_wait", false}, {"cup_ticket", false},
                                   {"clock", false}, {"something_new", false}})
  {
    Search();
    CHECK(box() == CODE);
    Tell(YG_MATCH_FAILED, std::string(R"({"code":")") + code + "\"}");
    private_event = -1;
    CHECK(!OmcKitFind::Searching() && box() == (gone ? "" : CODE));
    Stop();
  }

  // Another code takes its place, and an ordinary search leaves it alone.
  played("[0,1]");
  Search(UNRANKED);
  Stop();
  CHECK(box() == CODE);
  Search(OTHER);
  Stop();
  CHECK(box() == SECOND);
  // A new code from the app comes first, once. Its hello can repeat a code: that never replaces the open one.
  Cup::SetAppCode(CODE);
  CHECK(box() == CODE && box() == SECOND);
  Cup::SetAppCode(CODE);
  CHECK(box() == SECOND);
  // Nor does it bring a decided match's code back. The app's next code does come.
  Meet("[0,1]");
  CHECK(Cup::CountWin(0) && !Cup::CountWin(0));
  Cup::SetAppCode(CODE);
  CHECK(box().empty());
  Cup::SetAppCode(SECOND);
  CHECK(box() == SECOND && box().empty());
  Part();

  // The player signs out: gone. An app that only went away says nothing about that.
  const auto* const answered = app_hello;
  for (const auto& [answer, gone] : {std::pair{R"({"app":false,"signedIn":false})", false},
                                     std::pair{R"({"app":true,"signedIn":false,"playerPending":true})", false},
                                     std::pair{R"({"app":true,"signedIn":false})", true}})
  {
    app_hello = R"({"app":true,"signedIn":true})";
    mock_ready(nullptr);
    Cup::Keep(CODE);
    app_hello = answer;
    mock_ready(nullptr);
    CHECK(box() == (gone ? "" : CODE));
  }
  app_hello = answered;

  // Why the link ended, in the words for a set that goes on. The driver's own reason stays as it is.
  constexpr char DRIFT[] = "This match doesn't count: the two games drifted apart (frame 812)";
  constexpr char LOST[] = "Connection lost. Rejoining your match...";
  const auto ends = [&](const char* why, const std::string& line, const char* reason, const char* back) {
    callbacks.note(callbacks.ctx, "playing", "");
    callbacks.note(callbacks.ctx, "over", why);
    const auto over = GameSession::Read();
    CHECK(over && over->outcome.text == line && over->outcome.reason == reason);
    status.state = "idle";
    OmcKitFind::Poll();
    OmcKitFind::Poll();
    GameSession::Release();
    EndSession();
    Cup::Rejoin(++generation);
    CHECK(Cup::Read().text == back);
  };
  for (const auto& [why, line, reason] :
       {std::tuple{+DRIFT, "The two games drifted apart. Rejoining your match...", "ended"},
        std::tuple{"left:pick-timeout", "The other player didn't pick in time. Rejoining your match...", "pick-timeout"},
        std::tuple{"left:picks", "You didn't pick in time. Rejoining your match...", "picks"}})
  {
    Meet("[0,1]");
    ends(why, line, reason, line);
    CHECK(!Cup::Read().failed && !Cup::Read().terminal && Cup::Read().wins[0] == 1 && Cup::Read().wins[1] == 1);
    Cup::Rejoin(++generation);  // the next lost link has its own reason
    CHECK(Cup::Read().text == LOST);
  }
  Meet("[0,1]");
  ends("left:timeout", omc_left_text("timeout"), "timeout", LOST);
  // The organizer took over meanwhile: nothing to rejoin, so the line doesn't say so.
  Meet("[0,1]");
  Later(std::string("{") + RESULT + R"(organizer","why":"late"}})");
  ends(DRIFT, "The two games drifted apart.", "ended", "The organizer will decide this match.");
  // Every other match keeps its lines, even with a tournament match still open.
  Meet("[0,1]");
  ends("left:timeout", omc_left_text("timeout"), "timeout", LOST);
  for (const auto& [why, line] : {std::pair{+DRIFT, +DRIFT}, std::pair{"left:pick-timeout", omc_left_text("pick-timeout")},
                                  std::pair{"left:picks", omc_left_text("picks")}})
  {
    callbacks.note(callbacks.ctx, "meeting", "");
    callbacks.note(callbacks.ctx, "connected", "");
    callbacks.note(callbacks.ctx, "over", why);
    CHECK(detail::MatchEnd().outcome.text == line);
  }

  // The library keeps sending a finished report in the background, for hours in rare cases. Its status
  // still says "matched". Cancel leaves that alone, and the next code and Find start at once.
  for (const char* next : {OTHER, UNRANKED})
  {
    Meet("[0,1]");
    CHECK(Cup::CountWin(0) && !Cup::CountWin(0));
    Part();
    const auto matched = std::string(R"({"phase":"matched",)") + RESULT + R"(pending"}})";
    Later(matched);
    CHECK(!Cup::Read().terminal && Cup::Read().text == "Waiting for the match result.");
    const int before = cancels;
    OmcKitFind::Cancel();
    CHECK(cancels == before && !OmcKitFind::Searching());
    Search(next);
    CHECK(OmcKitFind::Searching() && find_method == "queue" && Has(next == OTHER ? R"("cup":"WXZKFQ")" : R"("mode":"unranked")"));
    Later(matched);
    CHECK(OmcKitFind::Searching());
    // The old match's late verdict never ends the new search.
    Later(std::string("{") + RESULT + R"(organizer","why":"gone"}})");
    CHECK(OmcKitFind::Searching() && !Cup::Read().failed && !Cup::Read().terminal);
    const int searching = cancels;
    OmcKitFind::Cancel();
    CHECK(cancels == searching + 1 && !OmcKitFind::Searching());
    Stop();
  }

  // Brawl Online opens its code box again after a match: its cleanup (the player pressed B while waiting, or
  // the verdict came), then the next code in the same frame. The finished set was reported once, and stays so.
  for (const bool decided : {false, true})
  {
    Meet("[0,1]");
    mock_reports = 0;
    CHECK(Cup::CountWin(0) && !Cup::CountWin(0) && mock_reports == 1);
    callbacks.note(callbacks.ctx, "playing", "");
    callbacks.note(callbacks.ctx, "over", "Match over");
    status.state = "idle";
    OmcKitFind::Poll();
    Later(std::string(R"({"phase":"matched",)") + RESULT + (decided ? R"(confirmed"}})" : R"(pending"}})"));
    CHECK(Cup::Read().terminal == decided && !Cup::Read().failed);
    CHECK(Cup::Read().text == (decided ? "Match confirmed." : "Waiting for the match result."));
    wanted = false;
    OmcKit::GameSession::Release();
    CHECK(!OmcKit::GameSession::Owned());
    Search(OTHER);
    CHECK(OmcKitFind::Searching() && Has(R"("cup":"WXZKFQ")") && Cup::Read().text.empty());
    Later(std::string(R"({"phase":"matched",)") + RESULT + R"(confirmed"}})");
    CHECK(OmcKitFind::Searching() && !Cup::Read().failed && !Cup::Read().terminal);
    CHECK(mock_reports == 1 && mock_report == std::vector<int>({0, 1, 0, 0}));
    Stop();
    EndSession();
  }

  // A tournament match after a watched one, without a live address of its own: nothing is sent.
  Meet(R"([0,1],"live":"https://staging.yougame.co/api/omc/live")");
  CHECK(detail::LiveBase() == "https://staging.yougame.co/api/omc/live");
  Part();
  Meet("[0,1]");
  {
    std::lock_guard guard(detail::event_lock);
    CHECK(detail::live_base.empty());
  }
  CHECK(detail::LiveBase().empty());
  Part();

  // Live viewing says each thing once a game, and nothing but the status.
  detail::LiveLog live;
  CHECK(live.Line(false, false, 202).empty() && live.Line(false, false, 0).empty());  // the other side hasn't signed
  CHECK(live.Line(false, false, 200) == "live viewing: the site accepted this game");
  CHECK(live.Line(false, false, 200).empty() && live.Line(true, false, -3).empty());  // renewed, one piece again
  CHECK(live.Line(true, false, 200) == "live viewing: the site took the first inputs");
  CHECK(live.Line(true, false, 200).empty());
  CHECK(live.Line(true, false, 409) == "live viewing: the site refused the inputs, HTTP 409");
  CHECK(live.Line(false, false, 404).empty());
  detail::LiveLog refused;
  CHECK(refused.Line(false, false, 400) == "live viewing: the site refused this game, HTTP 400");
  CHECK(refused.Line(false, true, 200).empty());  // closed, never open
  detail::LiveLog offline;
  CHECK(offline.Line(false, false, 0).empty() && offline.Line(false, false, 0).empty());
  CHECK(offline.Line(false, false, 202).empty());  // reached after all: the count starts again
  CHECK(offline.Line(false, false, 0).empty() && offline.Line(false, false, 0).empty());
  CHECK(offline.Line(false, false, 0) == "live viewing: no connection to the site");
  for (int i = 0; i < 6; ++i)
    CHECK(offline.Line(i % 2, false, 0).empty());  // once a game
  CHECK(offline.Line(false, false, 200) == "live viewing: the site accepted this game");
  Detach();
  return 0;
}
