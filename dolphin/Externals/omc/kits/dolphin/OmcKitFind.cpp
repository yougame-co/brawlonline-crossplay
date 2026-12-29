// Find on YouGame for the OMC Dolphin kit (OmcKitFind.h).
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitFind.h"
#if defined(BO_SHARED_POOL) && defined(OMC_KIT_BO_VERSION)
#include "BoYouGameCard.h"
#endif
#include "OmcKitSet.h"
#if __has_include("OmcKitCup.h")
#include "OmcKitCup.h"
#define OMC_KIT_CUP 1
#endif
#include "OmcKitPoolInternal.h"
#include "OmcKitPoolYouGame.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Core/Core.h"
#if OMC_KIT_BRAWL_ONLINE && __has_include("Common/Logging/Log.h")
#include "Common/Logging/Log.h"
#endif
#include "InputCommon/GCPadStatus.h"
#include "OmcKit.h"
#include "OmcKitEvents.h"
#include "OmcKitLog.h"
#if OMC_KIT_BRAWL_ONLINE
#include "BrawlOnline/Online/User.h"
#include "profiles/BrawlOnlineApp.h"
#include "profiles/BrawlOnlineCardRanked.h"
#include "profiles/BrawlOnlineCodes.h"
#ifdef BO_YOUGAME_CARD
#include "profiles/BrawlOnlineDirect.h"
#endif
#include "profiles/BrawlOnlinePair.h"
#endif
#include "omc/archive.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "../../src/evidence.h"
#include "VideoCommon/OnScreenDisplay.h"
#if OMC_KIT_DOLPHIN_GUARD
#include "Core/System.h"
#endif

// The game's own yougame.h client, which asks the app for its pads (AppPad, below). 0 (OmcKit.cmake's
// OMC_KIT_YG_CLIENT OFF): the fork compiles yougame.h's implementation and calls yg_init itself, with
// "pads controls" first in its caps line; AppPad then reads that client's pads.
#ifndef OMC_KIT_YG_CLIENT
#define OMC_KIT_YG_CLIENT 1
#endif

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#if OMC_KIT_YG_CLIENT
#define YOUGAME_IMPLEMENTATION  // in this translation unit only
#endif
#include <yougame_online.h>  // OmcKit.cmake's forwarding header (it includes yougame.h)
#include "../../../yougame/yougame_dolphin_adapter.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace OmcKitFind
{
static bool CupSignIn(bool refused = false);  // below, with the other sign-in questions
static bool SendFind(const char* mode, std::string target);
#if OMC_KIT_BRAWL_ONLINE && defined(YG_MATCH_ROOM_LOBBY)
static bool RetryRoomMode(const char* status);
#endif

namespace
{
#ifdef OMC_KIT_TEST_CLOCK
using Clock = OMC_KIT_TEST_CLOCK;
#else
using Clock = std::chrono::steady_clock;
#endif
constexpr auto QUEUE_WAIT = std::chrono::seconds(60);
#if defined(YG_MATCH_PAIR_ID) && YG_MATCH_PAIR_ID
// Find-thread only. A training search can end before it submits anything
// to Native. Its pending ID and unused key then survive until cancel/find.
bool s_pair_reserved = false;
#endif
constexpr unsigned MAX_RETRIES = 7;  // 1, 2, 4, 8, 16, 32, 60 s
constexpr unsigned NOT_READY_TRIES = 3;  // the library waits 8 s for the app in each
constexpr auto HOLD = std::chrono::seconds(60);  // a found match waits this long for the game
// A join by room code that nobody answers: the library keeps a friend's room open for as long as it is
// asked to (right for a host), so the joiner's side gives up here, with the reason.
constexpr auto ROOM_WAIT = std::chrono::seconds(60);
// The modes the library's find() takes (yougame_online.h).
const char* const MODES[] = {QUEUE, "friend", "room", "invite"};

// Both yg_init and the first match call can create the native session.
// Keep the explicit Watch root when the frontend knows it before Attach.
WatchBuild s_watch_build;
void ReplayRoot(const std::filesystem::path& root = {})
{
  static std::once_flag once;
  std::call_once(once, [&] {
    if (root.empty())
      yg_online_replay_root(OmcKit::DataDir().c_str());
    else
      yg_online_replay_root(reinterpret_cast<const char*>(root.u8string().c_str()));
  });
}

const yg_match_api* Match()
{
  if (OmcKit::Watching())
    return nullptr;
  static const yg_match_api* const api = [] {
    ReplayRoot();
    const yg_match_api* found = yg_online_match();
    return found && found->next ? found : nullptr;  // version 2 (next) or nothing
  }();
  return api;
}
Notice s_notice = nullptr;
bool s_sent = false;  // a search reached the library. Before that it is never asked anything here.
#if OMC_KIT_CUP && defined(YG_MATCH_CUP)
int s_sent_staging = -1;  // what that search said about the site, -1 for nothing
#endif
void* s_user = nullptr;
struct Race
{
  uint64_t generation;
  OmcKitPool::CheckGeneration still_here, leave;
  bool Waiting() const { return still_here(generation); }
};
// Before admission the game owns the wait. Retry temporary failures there, or on changed access.
// An admitted search owns its route (and privacy decision) through every retry.
enum class Route { Pending, Account, Guest, PrivateGuest, NoBroker, OldLibrary };
struct Access
{
  Route route;
  uint64_t connection;
  bool Guest() const { return route == Route::Guest || route == Route::PrivateGuest; }
  bool operator==(const Access&) const = default;
};
// The game reads these under its own lock. Only the UI thread writes
// them. Publish the pending decision before marking a generation seen.
std::atomic<uint64_t> s_seen_generation{0}, s_pending_generation{0};
std::atomic<uint64_t> s_other_version{0};
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
bool s_team_signed_out = false;
#endif
uint64_t s_connection = 0;
bool s_refreshing_account = false;  // signedIn arrived before its fresh hello
Clock::time_point s_guest_after{};  // a site rate limit covers the next generation too
enum class AccountSource { None, App, Native };
struct Generation
{
  uint64_t id = 0;
  Clock::time_point since{};
  std::optional<Access> refused;
  bool tried = false;
  bool retry_notice = false;
  bool saw_not_here = false;
  bool refreshed_account = false;
  bool can_hide_error = true;
  unsigned backoff = 0;
  unsigned not_ready = 0;  // app_not_ready answers in a row
  std::optional<Clock::time_point> retry_at;
  Clock::time_point hold_until{};
  AccountSource account = AccountSource::None;

  void StopRetry()
  {
    refused.reset();
    retry_at.reset();
  }
} s_generation;
// One request owns the queue attempt, any retry and the held ticket. Keep
// the original options so each attempt takes a fresh driver admission snapshot.
struct Search
{
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD)
  uint64_t direct_offer = 0;
#endif
  uint64_t generation = 0;  // retained across a queue restart after losing a peer
  std::optional<Race> race;
  std::optional<Race> room_owner;  // keep the room, release each game's driver separately
  std::string room_error, hosted_room, reserved_room;
#if OMC_KIT_POOL_FIRST
  bool pool_first = false;
#endif
  bool shared = false;
  bool admitted = false;
  bool private_guest = false;
  bool automatic = false;
  bool selected_guest = false;
  bool group_wait = false;
  bool room_closed = false;
  bool code_shared_logged = false;
  bool code_checked = false;  // YouGame's answer named the four letters that were asked for
  bool team_candidate = false;  // signed app before the four-letter lookup
  bool team_offered = false;   // private, one-player-per-computer offer at lookup
  bool signed_teams = false;    // only the private four-computer request
  bool room_retried = false;
  bool paired = false;
  bool cup = false;  // a tournament match's own code, never any other search
  std::string cup_line;  // the last waiting line given to the game's screen
  bool signing_in = false;  // its code waits for the sign-in in the browser
  bool pair_ready = false, pair_confirmed = false;
  std::string pair_tag;
  std::optional<Clock::time_point> disconnected;
  bool said_disconnected = false;
  std::string guest_name;
  std::optional<std::string> game_name;
  Access access{};
  std::optional<Generation> typed_room;  // a room code the player typed: its own account discovery
  std::string account_target;  // the typed join without the guest options, for a room that needs an account
  bool asked_account = false;
  bool native_group = false;
  Outcome outcome;
  std::string mode, target, phase;
  unsigned retries = 0;
  std::string journal;  // at most MAX_RETRIES lines before handoff
  bool booting = false;
  std::optional<Clock::time_point> retry_at;
  Clock::time_point since;
};
Search s_search;
OmcKitPool::detail::Owner s_pool;
using PoolEvent = OmcKitPool::detail::Owner::Event;
// The SI thread can check Searching() without reading the rest of the UI state.
std::atomic<SearchState> s_state{SearchState::Idle};
bool s_said_getting_ready = false;
bool s_joining_room = false;  // the search is Join's room code (ROOM_WAIT)
Clock::time_point s_join_at;
// The library says an invited friend in that room is still getting the build ("preparing":true in its status,
// the app's roomPreparing push): the room waits for them, and ROOM_WAIT restarts once they are done. The library
// bounds it (each word 60 s, 15 minutes at most).
bool s_room_preparing = false;
// Bound startup and account discovery, without shortening the driver's boot deadline.
constexpr auto FP_WAIT = std::chrono::seconds(5);
OmcKit::Admission s_queued;
yg_match_event s_event;
omc_link s_link;

// Calls whose argument lists differ between Dolphin versions (as in OmcKit.cpp).
template <typename... A>
Core::State StateOf(A&... a)
{
  return Core::GetState(a...);
}
template <typename S>
Core::State StateNow(S& s)
{
  if constexpr (requires { Core::GetState(s); })
    return Core::GetState(s);
  else
    return StateOf();
}

// The app can offer Watch before the first core boot. Use the running package's
// identity supplied at startup, never the previous driver's display name.
std::function<void()> s_boot_offline;
bool s_quitting = false;  // Poll's thread only
#if OMC_KIT_YG_CLIENT
void AppReplay(void*, const char* json);
void StartupReply(const char* json, size_t length);
void AppRoom(const char* json, const char* from);  // below Log
void AppHello(const char* json);                   // below Log
void CupSignedIn(bool ok);                         // below CupRefused
#endif

// The kit owns one yougame.h client. App launches use the stdio relay. Standalone
// builds with a listing let the SDK probe the tray app and fall back to the
// in-process host. BO starts it from an explicit search. Only Poll runs yg_update.
#if OMC_KIT_YG_CLIENT
EmbedLine s_embed_line = nullptr;
std::once_flag s_client_once;
std::atomic<bool> s_client{false};
std::mutex s_start_lock;  // Serialize the SI thread's yg_init with UI registration.
// From loading to the match's end no emulated port may change, and none may empty while the players
// pick (yougame_dolphin_adapter.h). Nothing holds while meeting, as OmcKit::InMatch would say: a game
// started straight into a match meets from its first second, before its adapter is there. Takes the
// kit's lock: never on the CPU thread.
YouGameAdapter::Match AdapterMatch()
{
  switch (OmcKit::State())
  {
  case OmcKit::DriverState::Choosing:
    return YouGameAdapter::Match::Picking;
  case OmcKit::DriverState::Loading:
  case OmcKit::DriverState::Playing:
    return YouGameAdapter::Match::Running;
  default:
    return YouGameAdapter::Match::None;
  }
}
enum class WatchCaps { None, Initial, Late };
WatchCaps s_watch_caps = WatchCaps::None;
#endif
#if OMC_KIT_BRAWL_ONLINE
std::atomic<bool> s_online_requested{false};
#ifdef BO_YOUGAME_CARD
// Poll thread. A ticket or mpCode can report sign-out before the app
// pushes the change. Only a fresh hello may authorize another search.
void ClearDirectOffer(bool signed_out = false)
{
  OmcKit::PPOM::app_direct_signed_out = signed_out;
  OmcKit::PPOM::app_direct_offer = 0;
  OmcKit::PPOM::app_direct_code.Clear();
}
#endif
// YouGame started this game and waits on its pipe. Its hello can carry a tournament code before any search.
bool AppStarted()
{
  static const bool app = [] {
    const char* const stdio = std::getenv("YOUGAME_STDIO");
    return stdio && !std::strcmp(stdio, "1");
  }();
  return app;
}
#endif
#if OMC_KIT_YG_CLIENT
// A report never names the match of a player who signed out. An app that is only gone, or still looking
// for its player, says nothing about that. Poll's thread.
void ReportAccount(const char* hello)
{
  static bool was_in = false, was_app = false;
  int in = 0, pending = 0, app = 1;
  if (!yg_json_bool(hello, "signedIn", &in) || (yg_json_bool(hello, "playerPending", &pending) && pending))
    return;
  yg_json_bool(hello, "app", &app);
  if (was_in && !in && was_app == (app != 0))
  {
    OmcKit::detail::ForgetPlayed();
#if OMC_KIT_CUP
    OmcKit::Cup::ForgetAll();
#endif
  }
  if (in || was_app == (app != 0))
  {
    was_in = in != 0;
    was_app = app != 0;
  }
}
#endif
void StartClient()
{
#if OMC_KIT_BRAWL_ONLINE
  s_online_requested = true;
#endif
#if OMC_KIT_YG_CLIENT
  if (OmcKit::detail::watch_startup)
  {
    // Don't consume call_once before InstallWatch. A CLI-only frontend using
    // the Qt parser must still get pads and Stop if it never installs Watch.
    static const auto until = Clock::now() + std::chrono::seconds(1);
    if (Clock::now() < until)
      return;
    OmcKit::detail::watch_startup = false;
  }
  std::call_once(s_client_once, [] {
    const char* const stdio = std::getenv("YOUGAME_STDIO");
    const bool app_launch = stdio && !std::strcmp(stdio, "1");
    yg_config config{};
    if (!app_launch)
    {
      // The SDK reserves both launch markers for the app, even on older bridges.
      const char* const bridge = std::getenv("YOUGAME_BRIDGE");
      if ((stdio && *stdio) || (bridge && *bridge))
        return;
#if defined(YOUGAME_GAME_SLUG) && defined(YOUGAME_STAGING)
      config.game_slug = YOUGAME_GAME_SLUG;
#ifdef OMC_KIT_BO_VERSION
      config.game_version = OMC_KIT_BO_VERSION;
#endif
      constexpr int staging = YOUGAME_STAGING ? 1 : 0;
#else
      constexpr int staging = 0;
#endif
      if (!yg_valid_slug(config.game_slug))
      {
        if (std::getenv("OMC_KIT_LOG"))
          std::fprintf(stderr, "[omc-kit] no standalone listing, skipping tray connection\n");
        return;
      }
      config.staging = yg_online_staging_resolve(staging);
#ifdef YOUGAME_TESTING
      yg__test_socket_root = ".";  // SDK fixture socket in the test's private directory
#endif
    }
    std::lock_guard guard(s_start_lock);
    ReplayRoot();
    config.engine = "omc-dolphin";
    // Native .38 sends config.caps just after hello. Keep the common
    // ClientCaps definition identical across the kit's translation units.
    const char* client_caps = OmcKit::ClientCaps();
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_DIRECT && YOUGAME_STAGING
    static const std::string direct_caps = std::string(client_caps) + " omcdirect";
    if (AppStarted())
      client_caps = direct_caps.c_str();
#endif
    config.caps = client_caps;
    config.on_quit = [](void*) { s_quitting = true; };
    if (s_boot_offline)
    {
      static const std::string caps = std::string(client_caps) + " replays";
      config.caps = caps.c_str();
      config.on_replay_request = AppReplay;  // yougame.h advertises replays in hello
      s_watch_caps = WatchCaps::Initial;
    }
    // A friend's room from the app: hello's "room" (Play with a friend, an invite, a friend's lobby)
    // or a "join" push while the game runs (the party moved, an invite accepted). Both run in yg_update,
    // so on Poll's thread.
    config.on_ready = [](void*) {
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
      s_team_signed_out = false;
#endif
      ++s_connection;
      s_refreshing_account = false;
      ReportAccount(yg_hello_json());
      AppHello(yg_hello_json());
    };
    config.on_player = [](void*) {
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
      s_search.team_candidate = false;
#endif
      s_refreshing_account = false;
      ReportAccount(yg_hello_json());
      AppHello(yg_hello_json());
    };
    config.on_push = [](void*, const char* type, const char* json) {
#if OMC_KIT_BRAWL_ONLINE
      // The launch hello can still name the previous player until the next refresh.
      if (type && (!std::strcmp(type, "signedOut") || !std::strcmp(type, "accountChanged") ||
                   !std::strcmp(type, "signInExpired")))
      {
        OmcKit::PPOM::ranked_offer = 0;
#ifdef BO_YOUGAME_CARD
        ClearDirectOffer(std::strcmp(type, "accountChanged") != 0);
#if YOUGAME_STAGING
        s_team_signed_out = true;
        s_search.team_candidate = false;
#endif
#endif
      }
#endif
#if !YG_SIGNED_IN_AUTO_HELLO
      // Earlier SDKs refresh on netReady, but only forward signedIn.
      // Use the same hello with the original game, version and capabilities.
      if (type && !std::strcmp(type, "signedIn") &&
          yg_transport_kind() == YG_TRANSPORT_LOCAL && yg_connected())
      {
        s_refreshing_account = true;
        yg__send_hello_line(4);  // SDK delivers netReady after updating its cached hello
      }
      else if (type && !std::strcmp(type, "netReady"))
        s_refreshing_account = false;
#endif
      if (type && (!std::strcmp(type, "signedIn") || !std::strcmp(type, "signInFailed") ||
                   !std::strcmp(type, "signInExpired")))
        CupSignedIn(!std::strcmp(type, "signedIn"));
      if (type && !std::strcmp(type, "join"))
        AppRoom(json, "push");
      // yg_init copied its callbacks. Only late installs need the generic push.
      else if (s_watch_caps == WatchCaps::Late && type && !std::strcmp(type, "replayRequest"))
        AppReplay(nullptr, json);
    };
    config.on_line = [](void*, const char* line, size_t length) {
      if (!s_quitting && length >= 3 && !std::memcmp(line, "yg ", 3))
        StartupReply(line + 3, length - 3);
      // The SDK also forwards the raw quit line. Don't request a second,
      // window-driven shutdown (which can wait for the guest's power button).
      if (!s_quitting && s_embed_line && length >= 6 && !std::memcmp(line, "embed ", 6))
        s_embed_line(line, length);
    };
    config.host = yg_online_host();  // yougame_online.h's pattern; NULL without the library
    if (app_launch && std::getenv("OMC_KIT_LOG"))
      std::fprintf(stderr, "[omc-kit] stdio relay available: %s\n",
                   config.host && config.host->relay && config.host->heard ? "yes" : "no");
    // The app's GameCube adapter, for InputCommon/GCAdapter.cpp.
    YouGameAdapter::UseApp<yg_adapter_latest, yg_adapter_rumble, AdapterMatch,
                           &OmcKit::detail::pad_match_locked>();
    if (yg_init(&config) == 0)
      s_client = true;
  });
#endif
}

// Orca's mapping of a standard pad to a GameCube pad, copied as is (Orca's
// Source/Core/Core/Orca/UX/Controllers.cpp: MapStandardPad, AxisByte, EightBitAxis, ClampByte;
// Copyright 2026 YouGame), so a player's pad plays the same in the kit as in Orca. Orca takes the app
// helper's pad as -1..1 axes (int16 / 32767, / 32768 below zero) with Y down and W3C buttons; yg_pad
// carries the same int16s with Y up and XInput bits, so the only change is reading those:
//   W3C south (XInput A) -> A      W3C west (XInput X)  -> B     W3C east (XInput B) -> X
//   W3C north (XInput Y) -> Y      LB or RB             -> Z     Start               -> Start
//   D-pad -> D-pad                 LT / RT -> analog L / R, digital L / R from half travel
//   left stick -> main stick       right stick -> C-stick, centred inside 0.2 of a full push
u8 ClampByte(int v)
{
  return static_cast<u8>(std::clamp(v, 0, 255));
}
// Box controllers (B0XX, HayBox) send exact GameCube stick bytes on a 257-step lattice of int16
// (Orca's comment has the details); on it, the byte the device sent, else nothing.
std::optional<int> EightBitAxis(float v)
{
  for (const double scale : {32767.0, 32768.0})
  {
    const double s = static_cast<double>(v) * scale;
    const double whole = std::round(s);
    if (std::abs(s - whole) > 0.004)
      continue;
    const int i = static_cast<int>(whole);
    const int m = ((i % 257) + 257) % 257;
    if (m == 128 || m == 129)
      return (i + 32768) / 257;  // i + 32768 >= 0: floor
  }
  return std::nullopt;
}
// -1..1 to a GameCube axis byte; `invert` for Y (the pad's down is the GC's -). Never 0.
u8 AxisByte(float v, bool invert)
{
  if (!std::isfinite(v))
    return GCPadStatus::MAIN_STICK_CENTER_X;
  const float c = std::clamp(v, -1.0f, 1.0f);
  if (const auto byte = EightBitAxis(c))
    return static_cast<u8>(std::clamp(invert ? 255 - *byte : *byte, 1, 255));
  const float s = invert ? -c : c;
  return ClampByte(GCPadStatus::MAIN_STICK_CENTER_X +
                   static_cast<int>(std::lround(s * GCPadStatus::MAIN_STICK_RADIUS)));
}
constexpr float C_STICK_DEAD_ZONE = 0.2f;  // Brawl needs the C-stick back at neutral for each attack
constexpr float TRIGGER_CLICK = 0.5f;      // digital L/R from half the trigger's travel

// The helper's axis value as Orca receives it: int16 / 32767 (/ 32768 below zero), Y down.
float Axis(int raw)
{
  return static_cast<float>(raw) / (raw < 0 ? 32768.0f : 32767.0f);
}

GCPadStatus MapAppPad(const yg_pad& pad)
{
  GCPadStatus status;
  const auto held = [&pad](unsigned bit) { return (pad.buttons & bit) != 0; };
  if (held(YG_PAD_A))
    status.button |= PAD_BUTTON_A;
  if (held(YG_PAD_X))
    status.button |= PAD_BUTTON_B;
  if (held(YG_PAD_B))
    status.button |= PAD_BUTTON_X;
  if (held(YG_PAD_Y))
    status.button |= PAD_BUTTON_Y;
  if (held(YG_PAD_LB) || held(YG_PAD_RB))
    status.button |= PAD_TRIGGER_Z;
  if (held(YG_PAD_START))
    status.button |= PAD_BUTTON_START;
  if (held(YG_PAD_UP))
    status.button |= PAD_BUTTON_UP;
  if (held(YG_PAD_DOWN))
    status.button |= PAD_BUTTON_DOWN;
  if (held(YG_PAD_LEFT))
    status.button |= PAD_BUTTON_LEFT;
  if (held(YG_PAD_RIGHT))
    status.button |= PAD_BUTTON_RIGHT;
  const float left = pad.lt / 255.0f, right = pad.rt / 255.0f;
  status.triggerLeft = ClampByte(static_cast<int>(std::lround(left * 255)));
  status.triggerRight = ClampByte(static_cast<int>(std::lround(right * 255)));
  if (left >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_L;
  if (right >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_R;
  // yg_pad's Y is up: negated back to the helper's down-positive value Orca maps.
  status.stickX = AxisByte(Axis(pad.lx), false);
  status.stickY = AxisByte(Axis(-int(pad.ly)), true);
  const float cx = Axis(pad.rx), cy = Axis(-int(pad.ry));
  if (cx * cx + cy * cy >= C_STICK_DEAD_ZONE * C_STICK_DEAD_ZONE)
  {
    status.substickX = AxisByte(cx, false);
    status.substickY = AxisByte(cy, true);
  }
  status.isConnected = true;
  return status;
}

// The running game's driver exists, so OmcKit::Matched can take the match.
bool DriverReady()
{
  return OmcKit::HasDriver();
}

// $OMC_KIT_LOG (as in OmcKit.cpp): one stderr line per step and per reason. Never a code, room or
// address: what kind of code, what the search did, and the reason the player saw.
bool Logging()
{
  static const bool on = std::getenv("OMC_KIT_LOG") != nullptr;
  return on;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void Log(const char* format, ...)
{
  if (!Logging())
    return;
  char line[1024];
  va_list args;
  va_start(args, format);
  const int n = std::vsnprintf(line, sizeof line, format, args);
  va_end(args);
  std::fprintf(stderr, "[omc-kit] find: %s\n", n >= 0 && size_t(n) < sizeof line ?
               OmcKit::detail::LogText(line) : "[redacted]");
  std::fflush(stderr);
}

// The value of a string field at the top of a JSON object; "" when it's missing, isn't a string, or
// holds an escape (a room code or an invite id never does).
std::string TopString(const char* json, const char* key)
{
  if (!json)
    return {};
  std::string value;  // the last one, as most readers take a repeated key
  int depth = 0;
  int want = 0;  // at the top: 0 a key next, 1 this key's value next, 2 another value next
  for (const char* c = json; *c; ++c)
  {
    if (*c == '"')
    {
      const char* const from = ++c;
      bool escaped = false;
      for (; *c && *c != '"'; ++c)
        if (*c == '\\')
          escaped = true, c += c[1] ? 1 : 0;
      if (!*c)
        return {};
      if (depth != 1)
        continue;
      if (want == 1)
      {
        value = escaped ? std::string() : std::string(from, c);
        want = 2;
        continue;
      }
      if (want == 0)
        want = (!escaped && std::string_view(from, c - from) == key) ? 1 : 2;
      continue;
    }
    if (*c == '{' || *c == '[')
    {
      if (depth == 1 && want == 1)
        value.clear(), want = 2;
      ++depth;
    }
    else if (*c == '}' || *c == ']')
      --depth;
    else if (depth == 1 && *c == ',')
      want = 0;
    else if (depth == 1 && want == 1 && *c != ':' && !std::isspace(static_cast<unsigned char>(*c)))
      value.clear(), want = 2;
  }
  return depth == 0 ? value : std::string();
}

#if OMC_KIT_YG_CLIENT
// The app's site from its hello ("siteUrl": https://staging.yougame.co in the staging app), for Find:
// AppFields. Set on Poll's thread, read on Find's.
std::mutex s_app_lock;
std::string s_app_site;
bool s_pin_on_hello = false;  // Poll thread only, before even a launch invite
#if OMC_KIT_BRAWL_ONLINE
bool SetsAvailable();

static bool CardOffersRanked(const char* json)
{
#if !YOUGAME_STAGING
  return false;
#endif
  if (!AppStarted() || yg_transport_kind() != YG_TRANSPORT_STDIO || !json || !SetsAvailable())
    return false;
  int pending = 0, in = 0, app = 0;
  double version = 0;
  // Page launches can omit signedIn. A malformed flag must never fall back
  // to the account from an earlier hello or to a guest placeholder.
  const auto account = TopString(json, "account");
  const auto has = [&](const char* field) { return yg_json_raw(json, field, nullptr, 0) >= 0; };
  const bool identified = has("signedIn") ? yg_json_bool(json, "signedIn", &in) && in : !account.empty();
  auto site = TopString(json, "siteUrl");
  if (site.empty())
  {
    // AppFields retains the last site across partial hello refreshes.
    std::lock_guard guard(s_app_lock);
    site = s_app_site;
  }
  if (!identified || account == "guest" ||
      site == "https://yougame.co" || site == "https://www.yougame.co" ||
      (has("app") && (!yg_json_bool(json, "app", &app) || !app)) ||
      (has("playerPending") && (!yg_json_bool(json, "playerPending", &pending) || pending)) ||
      !yg_json_number(json, "omcNativeRanked", &version) || version != 1)
    return false;
  char broker[16]{};
  yg_json_string(json, "netBroker.mode", broker, sizeof broker);
  if (std::strcmp(broker, "yougame") && std::strcmp(broker, "internet"))
    return false;
  char modes[1024]{};
  const long length = yg_json_raw(json, "omcMenuModes", modes, sizeof modes);
  if (length < 2 || size_t(length) >= sizeof modes || modes[0] != '[' || modes[length - 1] != ']')
    return false;
  const long count = yg_json_count(json, "omcMenuModes");
  for (long i = 0; i < count; ++i)
  {
    char mode[4]{};
    const auto path = "omcMenuModes." + std::to_string(i);
    if (yg_json_string(json, path.c_str(), mode, sizeof mode) == 3 && !std::strcmp(mode, "bo3"))
      return true;
  }
  return false;
}
#endif

#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD)
static bool CardOffersDirect(const char* json)
{
#if YOUGAME_STAGING && YOUGAME_DIRECT && YG_MATCH_ACCOUNT_AUTO
  if (!AppStarted() || !json || yg_transport_kind() != YG_TRANSPORT_STDIO || !GuestDirect())
    return false;
  int flag = 0;
  double version = 0;
  const auto site = TopString(json, "siteUrl");
  const auto has = [&](const char* field) { return yg_json_raw(json, field, nullptr, 0) >= 0; };
  if (!yg_json_bool(json, "signedIn", &flag) || !flag || TopString(json, "account") == "guest" ||
      (has("app") && (!yg_json_bool(json, "app", &flag) || !flag)) ||
      (has("playerPending") && (!yg_json_bool(json, "playerPending", &flag) || flag)) ||
      !yg_json_number(json, "netBroker.version", &version) || version != 1 ||
      site == "https://yougame.co" || site == "https://www.yougame.co")
    return false;
  char broker[16]{}, modes[1024]{};
  const long len = yg_json_raw(json, "omcMenuModes", modes, sizeof modes);
  if (len < 2 || size_t(len) >= sizeof modes || modes[0] != '[' || modes[len - 1] != ']' ||
      yg_json_string(json, "netBroker.mode", broker, sizeof broker) < 0 ||
      (std::strcmp(broker, "yougame") && std::strcmp(broker, "internet")))
    return false;
  const long count = yg_json_count(json, "omcMenuModes");
  bool offered = false;
  for (long i = 0; i < count; ++i)
  {
    char mode[16]{};
    const auto path = "omcMenuModes." + std::to_string(i);
    const auto n = yg_json_string(json, path.c_str(), mode, sizeof mode);
    if (n < 0)
      return false;
    offered |= n == 6 && !std::strcmp(mode, "direct");
  }
  return offered;
#else
  return false;
#endif
}
#endif

void AppHello(const char* json)
{
#if OMC_KIT_BRAWL_ONLINE
#ifdef BO_YOUGAME_CARD
  static uint64_t next_direct_offer = 0;
  int signed_in = 0;
  ClearDirectOffer(AppStarted() && json && yg_json_bool(json, "signedIn", &signed_in) && !signed_in);
  if (CardOffersDirect(json))
    OmcKit::PPOM::app_direct_offer = ++next_direct_offer;
#endif
  static uint64_t next_offer = 0;
  OmcKit::PPOM::ranked_offer = CardOffersRanked(json) ? ++next_offer : 0;
#endif
  if (std::string site = TopString(json, "siteUrl"); !site.empty())
  {
    std::lock_guard g(s_app_lock);
    s_app_site = std::move(site);
  }
  if (s_pin_on_hello && !EnableOmc1())
    Log("app: no trusted OMC1 issuer for this hello");
#if OMC_KIT_CUP
  if (const auto code = TopString(json, "omcCupCode"); !code.empty())
    OmcKit::Cup::SetAppCode(code);  // never logged
  if (s_search.cup && Searching())
    return;
#endif
  // A refreshed hello must not replace a live guest search with a stale invite. A typed room code
  // still gives way to a room from the app.
  if (!s_search.access.Guest() || !Searching() || s_search.typed_room)
    AppRoom(json, "hello");
}

// The room the app last handed over, with its invite id: YouGame may name the same room twice (hello
// and its re-ask, or on_ready and on_player), and a new invite into a room is a fresh acceptance.
std::string s_app_room;
// A room the app handed over before a game is on (the app pushes it as Dolphin opens, on its game list): kept,
// the newest one, and joined once the game runs (Poll). Searching from the game list would find the match and
// then let it go when the game takes longer than HOLD to load (seen: 3 minutes).
std::string s_kept_room, s_kept_key, s_kept_mode;
void AppRoom(const char* json, const char* from)
{
  if (s_quitting || OmcKit::Watching() || OmcKit::detail::shared_launch)
    return;
  const std::string room = TopString(json, "room");
  if (room.empty())
    return;
  const auto mode = TopString(json, "inviteMode");
  const std::string key = room + "\n" + TopString(json, "invite") + "\n" + mode;
  if (key == s_app_room || key == s_kept_key)
    return;
  if (!GameRunning())
  {
    s_kept_room = room;
    s_kept_mode = mode;
    s_kept_key = key;
    Log("app: a friend's room (%s), kept until the game is on", from);
    return;
  }
  s_kept_room.clear();
  s_kept_key.clear();
  Log("app: a friend's room (%s)", from);
  if (JoinRoom(room, mode))  // a refused one (a match on) is taken again when the app names it again
    s_app_room = key;
}
// The kept room, once the game is on and its driver is up (as HandOver waits for): a found match is handed over
// at once rather than held through the game's load.
void JoinKeptRoom()
{
  if (s_kept_room.empty() || !GameRunning() || !DriverReady())
    return;
  const std::string room = std::move(s_kept_room), key = std::move(s_kept_key);
  s_kept_room.clear();
  s_kept_key.clear();
  Log("app: the game is on: joining the friend's room it handed over");
  if (JoinRoom(room, s_kept_mode))
    s_app_room = key;
}
#endif

enum class NoticeLog { Text, Redacted, AlreadyLogged };

// Library statuses and failures can include names, room codes or sign-in instructions.
// Only fixed messages are safe to copy, even when the phase is "queue".
NoticeLog LibraryNotice(std::string_view text)
{
  for (const auto* line : {"Looking for an opponent...", "Pick a friend in YouGame...",
                           "Waiting for your friend...", "Opponent found. Starting the match...",
                           "Sign in to YouGame in your browser...", "No match found.",
                           "Couldn't reach the other player. Searching again...",
                           "The other player left. Searching again...", omc_left_text("quit"),
                           omc_left_text("timeout"), omc_left_text("unreachable"),
                           "Couldn't reach YouGame. Check your connection.",
                           "YouGame is busy. Try again in a moment.", "Couldn't go online. Try again."})
    if (text == line)
      return NoticeLog::Text;
  return NoticeLog::Redacted;
}

bool GameShowsSearch()
{
#if OMC_KIT_BRAWL_ONLINE
  // PPOM already has a search screen. Keep the separate Online menu's notices.
  return s_search.shared || s_search.race;
#else
  return false;
#endif
}

void Say(const std::string& text, bool important, NoticeLog log = NoticeLog::Text)
{
  if (log != NoticeLog::AlreadyLogged && Logging())
  {
    std::fprintf(stderr, "[omc-kit] notice: %s\n",
                 log == NoticeLog::Text ? OmcKit::detail::LogText(text.c_str()) : "[redacted]");
    std::fflush(stderr);
  }
  if (GameShowsSearch())
    return;
  OSD::AddMessage(text, important ? OSD::Duration::VERY_LONG : OSD::Duration::NORMAL,
                  important ? OSD::Color::RED : OSD::Color::YELLOW);
  if (s_notice)
    s_notice(s_user, text.c_str(), important);
}

void RetryLine(const OmcKit::detail::LinkStatus& end)
{
#if OMC_KIT_BRAWL_ONLINE
  if (s_search.shared && end.outcome.reason == "pick-timeout")
  {
    OSD::AddMessage("Your opponent ran out of time to choose.", OSD::Duration::NORMAL, OSD::Color::YELLOW);
    return;
  }
#else
  (void)end;
#endif
  Say(s_search.outcome.text + ". Searching again...", false);
}

// One claimed read at a time, on Poll's thread. No borrowed SDK strings.
struct ReplayRead
{
  std::string id;
  size_t size;
  long long startup_request = 0;
  Clock::time_point deadline{};
};
std::optional<ReplayRead> s_read;

bool AtMenu()
{
  if (s_quitting || OmcKit::Watching() || Searching() || s_pool.Locked() ||
      OmcKit::Attached() || OmcKit::InMatch())
    return false;
#if OMC_KIT_DOLPHIN_GUARD
  return StateNow(Core::System::GetInstance()) == Core::State::Uninitialized;
#else
  return Core::GetState() == Core::State::Uninitialized;
#endif
}

// A present value of the wrong type is not an omitted compatibility check.
bool Matches(const char* json, const char* field, std::string_view expected, bool optional = false)
{
  char value[256];
  const long n = yg_json_string(json, field, value, sizeof value);
  if (n < 0)
    return optional && yg_json_raw(json, field, nullptr, 0) < 0;
  return n > 0 && size_t(n) < sizeof value && std::string_view(value, n) == expected;
}

// Canonical base64 only. Keep the declared size bound before decoding.
bool Decode(const char* json, const char* field, size_t limit, std::string& bytes)
{
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  bytes.resize((limit + 2) / 3 * 4);
  const long length = yg_json_string(json, field, bytes.data(), bytes.size() + 1);
  if (length <= 0 || size_t(length) > bytes.size() || length % 4)
    return false;
  bytes.resize(length);
  const size_t digits = length - bytes.ends_with('=') - bytes.ends_with("==");
  unsigned bits = 0, count = 0;
  size_t out = 0;
  for (size_t i = 0; i < digits; ++i)
  {
    const size_t v = alphabet.find(bytes[i]);
    if (v == std::string_view::npos)
      return false;
    bits = (bits << 6) | unsigned(v);
    count += 6;
    if (count >= 8)
    {
      count -= 8;
      bytes[out++] = char(bits >> count);
    }
  }
  bytes.resize(out);
  return out <= limit && !(bits & ((1u << count) - 1));
}

template <size_t N>
bool ReadHex(const char* json, const char* field, uint8_t (&out)[N])
{
  constexpr std::string_view digits = "0123456789abcdef";
  char text[2 * N + 1];
  if (yg_json_string(json, field, text, sizeof text) != 2 * N)
    return false;
  for (size_t i = 0; i < N; ++i)
  {
    const auto hi = digits.find(text[2 * i]), lo = digits.find(text[2 * i + 1]);
    if (hi == digits.npos || lo == digits.npos)
      return false;
    out[i] = static_cast<uint8_t>(hi * 16 + lo);
  }
  return true;
}

using OmcKit::detail::SharedId;

bool Pair(const char* json, const char* field)
{
  char array[512];
  const long n = yg_json_raw(json, field, array, sizeof array);
  return n > 0 && size_t(n) < sizeof array && array[0] == '[' && yg_json_count(array, "") == 2;
}

// The fork's validator, else the built-in one for P+ (and Brawl Online, which plays it).
int SafeSetup(const char* profile, const char* mode, const uint8_t* setup, size_t len)
{
  if (s_watch_build.safe_setup)
    return s_watch_build.safe_setup(profile, mode, setup, len);
  return !std::strcmp(profile, OMC_BPP0_PROFILE) && !omc_bpp0_check(mode, setup, len, nullptr, 0, 3);
}

// A queue match's shared replay: the online library confirms the receipt, trades the
// votes and sends the file only once both peers signed, retrying on its own. An older
// library without the uploader publishes nothing (one line on stderr).
const OmcKit::detail::ArchiveTransport* QueueArchive()
{
  static const OmcKit::detail::ArchiveTransport transport{
      [](void* scope, const uint8_t* setup, size_t len) -> int {
        const auto& s = *static_cast<const OmcKit::detail::ArchiveScope*>(scope);
        return SafeSetup(s.profile.c_str(), s.mode.c_str(), setup, len);
      },
      [](void*, const uint8_t* vote, size_t vote_len, const uint8_t* file, size_t bytes) -> int {
        return yg_online_archive_vote(vote, vote_len, file, bytes);
      }};
  static const OmcKit::detail::ArchiveTransport private_transport{
      transport.safe_setup, transport.handoff, false};
  if (s_search.private_guest)
    return &private_transport;  // the veto also applies to a fork-provided archive
  if (yg_online_symbol("yougame_online_archive_vote"))
    return &transport;
  static std::once_flag said;
  std::call_once(said, [] {
    std::fprintf(stderr, "[omc-kit] Shared replays off: this YouGame online library is too old to upload "
                         "them.\n");
  });
  return nullptr;
}

// replayRead returns two hex signatures and a base64, voucher-free receipt.
// The requested match is independent of both the file and the reply.
// Return only static check names, never a field supplied by the reader.
const char* VerifyShared(const char* json, const std::string& id, std::string_view bytes)
{
  char manifest[4097], signatures[512];
  const auto m = yg_json_raw(json, "manifest", manifest, sizeof manifest);
  const auto s = yg_json_raw(json, "signatures", signatures, sizeof signatures);
  if (!SharedId(id))
    return "shared id";
  if (m <= 0 || size_t(m) >= sizeof manifest)
    return "manifest";
  if (s <= 0 || size_t(s) >= sizeof signatures || signatures[0] != '[' ||
      yg_json_count(signatures, "") != 2)
    return "signatures";
  const auto flag = [&](const char* key) {
    int value;
    return yg_json_bool(manifest, key, &value) && value;
  };
  double version = 0, agreement = 0, minor = 0, length = 0;
  char release[65];
  const auto n = yg_json_string(manifest, "engineRelease", release, sizeof release);
  if (n < 0 || size_t(n) >= sizeof release ||
      std::string_view(release, n) != s_watch_build.engine_release)
    return "engineRelease";
  if (!yg_json_number(manifest, "v", &version) || version != 1)
    return "manifest version";
  if (!yg_json_number(manifest, "agreement", &agreement) || agreement != 0)
    return "agreement";
  if (!yg_json_number(manifest, "minor", &minor) || !(minor >= 1 && minor <= 4) ||
      minor != std::floor(minor))
    return "protocol minor";
  if (!yg_json_number(manifest, "bytes", &length) || length != bytes.size())
    return "manifest bytes";
  if (!Matches(manifest, "match", id.substr(7)))
    return "manifest match";
  if (!Matches(manifest, "audience", "public"))
    return "audience";
  if (!flag("setupSafe"))
    return "setupSafe";
  if (!Pair(manifest, "shareReplay") || !flag("shareReplay.0") || !flag("shareReplay.1"))
    return "shareReplay";

  std::string receipt;
  omc_receipt result{};
  omc_archive policy{};
  uint8_t sig[2][64], match[16], digest[32], expected[32];
  if (!ReadHex(signatures, "0", sig[0]) || !ReadHex(signatures, "1", sig[1]))
    return "signature encoding";
  if (!Pair(manifest, "declarations") || !ReadHex(manifest, "declarations.0", policy.declarations[0]) ||
      !ReadHex(manifest, "declarations.1", policy.declarations[1]))
    return "declarations";
  if (!Decode(json, "receipt", 32768, receipt))
    return "receipt encoding";
  if (omc_receipt_read(&result, receipt.data(), receipt.size()) || result.kind != OMC_COMPLETE)
    return "complete receipt";
  if (!ReadHex(manifest, "match", match) || std::memcmp(match, result.match, sizeof match))
    return "receipt match";
  if (!ReadHex(manifest, "receipt", expected) || std::memcmp(expected, result.id, sizeof expected))
    return "receipt id";
  omc_sha256(receipt.data(), receipt.size(), digest);
  if (std::memcmp(expected, digest, sizeof digest))
    return "receipt digest";
  omc_sha256(bytes.data(), bytes.size(), digest);
  if (!ReadHex(manifest, "sha256", expected) || std::memcmp(expected, digest, sizeof digest))
    return "file digest";

  policy.size = sizeof policy;
  policy.minor = static_cast<uint8_t>(minor);
  policy.public_audience = policy.share_replay[0] = policy.share_replay[1] = 1;
  std::memcpy(policy.profile, result.profile, sizeof policy.profile);
  std::memcpy(policy.mode, result.mode, sizeof policy.mode);
  struct SetupCheck
  {
    const omc_receipt& receipt;
    bool safe = true;
  } check{result};
  policy.ctx = &check;
  policy.safe_setup = [](void* ctx, const uint8_t* setup, size_t len) -> int {
    auto& setup_check = *static_cast<SetupCheck*>(ctx);
    const auto& r = setup_check.receipt;
    setup_check.safe = SafeSetup(r.profile, r.mode, setup, len);
    return setup_check.safe;
  };
  if (omc_archive_verify(&policy, receipt.data(), receipt.size(),
                         reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), sig))
    return check.safe ? "omc_archive_verify" : "safe_setup";
  return nullptr;
}

size_t WatchLimit()
{
  return (yg_transport_kind() == YG_TRANSPORT_LOCAL ? 5 : 8) * 1024 * 1024;
}

const char* LoadWatch(const char* json, const ReplayRead& read)
{
  std::string bytes;
  const bool shared = read.id.starts_with("shared:");
  if (!Matches(json, "kind", "file"))
    return "kind";
  if (!Matches(json, "format", "omr"))
    return "format";
  if (!Matches(json, "id", read.id, !shared))
    return "reply id";
  if (!Matches(json, "encoding", "identity", true))
    return "encoding";
  if (!Decode(json, "base64", read.size ? read.size : WatchLimit(), bytes))
    return "file base64";
  if (read.size && bytes.size() != read.size)
    return "offer size";
  if (shared)
  {
    if (const char* failed = VerifyShared(json, read.id, bytes))
      return failed;
  }
  const auto release = shared ? std::optional<std::string_view>(s_watch_build.engine_release) :
                                std::nullopt;
  const bool loaded = OmcKit::detail::SelectReplay(bytes, release) == OmcKit::Launch::Watch;
  if (!loaded && AtMenu())
    OmcKit::Detach();  // clear the failed selection before the frontend timer sees a second error
  return loaded ? nullptr : "SelectReplay";
}

void ReplayFailed(bool shared, const char* check)
{
  if (shared)
  {
    std::fprintf(stderr, "[omc-kit] WatchShared failed: %s\n", check);
    std::fflush(stderr);
    // The app can still be retrying its fallback push. This launch is over.
    if (auto& launch = OmcKit::detail::shared_launch)
      launch->Fail();
    Say("Couldn't verify this shared replay.", true, NoticeLog::AlreadyLogged);
  }
  else
    Say("Couldn't open this replay.", true);
}

void FinishRead(const char* json, const char* error)
{
  if (s_quitting || !s_read)
    return;
  const bool shared = s_read->id.starts_with("shared:");
  // The player may have started a game or search while the app read the file.
  if (!error)
    error = !s_boot_offline || !AtMenu() ? "frontend busy" : LoadWatch(json, *s_read);
  s_read.reset();
  if (error)
    return ReplayFailed(shared, error);
  const auto boot = s_boot_offline;  // a nested Qt event can destroy the window
  boot();
  OmcKit::detail::shared_launch.reset();
}

void ReplayLoaded(void*, const yg_result* result)
{
  if (result && result->ok)
    FinishRead(result->result_json, nullptr);
  else
    FinishRead(nullptr, result ? "replayRead refused" : "replayRead queue");
}

#if OMC_KIT_YG_CLIENT
// The app preclaims for three seconds after caps. yg_replay_read holds calls
// behind the page's hello (up to 15 seconds). Only this preclaimed stdio read
// may go immediately, using the SDK's shared counter, writer and on_line.
bool StartupRead(const std::string& id)
{
  const auto request = yg_next_id();
  const std::string line = "yg {\"id\":" + std::to_string(request) +
                           ",\"type\":\"replayRead\",\"replayId\":\"" + id + "\"}";
  if (request <= 0 || yg_write_line(line.data(), line.size()) != 0)
    return false;
  s_read = ReplayRead{id, 0, request, Clock::now() + std::chrono::seconds(60)};
  return true;
}

void StartupReply(const char* json, size_t length)
{
  if (!s_read || !s_read->startup_request)
    return;
  double re;
  if (!yg_json_number(json, "re", &re) || re != s_read->startup_request)
    return;
  int ok = 0;
  if (!yg_json_bool(json, "ok", &ok) || !ok)
    return FinishRead(nullptr, "replayRead refused");
  std::string result(length, '\0');
  const auto n = yg_json_raw(json, "result", result.data(), result.size());
  if (n <= 0 || size_t(n) >= result.size())
    return FinishRead(nullptr, "replayRead result");
  FinishRead(result.c_str(), nullptr);
}
#endif

// Consult only the running application's hello, never the offered replay.
// A reconnect may change the reply, so don't cache fallback values.
WatchBuild RunningBuild()
{
  auto build = s_watch_build;
  if (!build.id.empty() && !build.sha256.empty())
    return build;
  const char* hello = yg_hello_json();
  if (!hello)
    return build;
  const auto field = [hello](std::initializer_list<const char*> names) -> std::string {
    char value[256];
    for (const auto* name : names)
    {
      const auto n = yg_json_string(hello, name, value, sizeof value);
      if (n > 0 && size_t(n) < sizeof value && size_t(n) == std::strlen(value))
        return value;
    }
    return {};
  };
  const auto id = field({"build.id", "buildId", "build_id"});
  if (!id.empty() && !build.id.empty() && id != build.id)
    return build;
  if (build.id.empty())
    build.id = id;
  if (build.sha256.empty())
    build.sha256 = field({"build.sha256", "buildSha256", "build_sha256"});
  return build;
}

void AppReplay(void*, const char* json)
{
  // Match the desktop app's 8 MiB file limit. Its local channel has an 8 MiB
  // limit on the *encoded* reply, including the enclosing JSON.
  const size_t limit = WatchLimit();
  char id[256];
  const long n = yg_json_string(json, "id", id, sizeof id);
  const auto build = RunningBuild();
  double size;
  if (!s_boot_offline || OmcKit::detail::shared_launch || s_read || !AtMenu() ||
      n <= 0 || size_t(n) != std::strlen(id) ||
      !Matches(json, "format", "omr") || !Matches(json, "build.id", build.id) ||
      !Matches(json, "build.sha256", build.sha256, true) ||
      !Matches(json, "build.netplay_key", s_watch_build.netplay_key, true) ||
      !Matches(json, "engine_release", s_watch_build.engine_release, true) ||
      !yg_json_number(json, "size", &size) || !(size > 0 && size <= limit) || size != std::floor(size))
    return;
  if (yg_replay_claim(id) <= 0)
    return;
  s_read = ReplayRead{id, size_t(size)};
  if (yg_replay_read(id, ReplayLoaded, nullptr) <= 0)
    ReplayLoaded(nullptr, nullptr);
}

std::string Trimmed(const std::string& code)
{
  const char* const space = " \t\r\n";
  const size_t from = code.find_first_not_of(space);
  return from == std::string::npos ? std::string() :
                                     code.substr(from, code.find_last_not_of(space) - from + 1);
}
// Play by code's second kind of code. The YouGame site's private room codes are 6 to 12 of [a-z0-9]
// (its ROOM_CODE_RE; it makes 8): lowercased here, spaces and dashes dropped, as a player may read one
// off the screen. "" when it isn't one. The omc code (udp.h) is 63 characters, so the two never overlap.
std::string RoomCode(const std::string& code)
{
  std::string room;
  for (const char c : code)
  {
    if (c == ' ' || c == '-')
      continue;
    if (c >= 'A' && c <= 'Z')
      room += static_cast<char>(c - 'A' + 'a');
    else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
      room += c;
    else
      return std::string();
  }
  return room.size() >= 6 && room.size() <= 12 ? room : std::string();
}
// A private code from omc-client (matchmaker/README.md, "Private matches"): ID[@rendezvous], the ID 11
// digits of the join-code alphabet and a check digit (the first byte of SHA-256 of the 11, mod 32), shown
// XXXX-XXXX-XXXX. omc-client builds show one and their players meet at a rendezvous; a kit build's short
// code is the YouGame room code and it doesn't join rendezvous codes, so telling it
// apart keeps it out of a room search that would wait 60 s for nobody. Only in the shape those builds
// show it (the dashes, or an "@rendezvous"), so a YouGame room code of 12 characters is never taken for
// one. The ID read as omcfmt.ParsePrivateCode reads it (case, O for 0, I and L for 1).
bool PrivateCode(const std::string& code)
{
  static const char DIGITS[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
  const size_t at = code.find('@');
  const std::string shown = code.substr(0, at);
  if (at == std::string::npos && !(shown.size() == 14 && shown[4] == '-' && shown[9] == '-'))
    return false;
  std::string id;
  for (char c : shown)
  {
    if (c == ' ' || c == '-')
      continue;
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    c = c == 'O' ? '0' : (c == 'I' || c == 'L') ? '1' : c;
    if (!std::strchr(DIGITS, c) || !c)
      return false;
    id += c;
  }
  if (id.size() != 12)
    return false;
  omc_sha256_ctx h;
  uint8_t sum[32];
  omc_sha256_init(&h);
  omc_sha256_update(&h, id.data(), 11);
  omc_sha256_final(&h, sum);
  return DIGITS[sum[0] & 31] == id[11];
}
const char* const NOT_A_CODE = "That code isn't one this game can join: check it and try again.";

// Failed searches have no seat worker. Keep the UI poll independent of disk
// latency too, and drain the outstanding searches on shutdown.
class SearchJournals
{
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<std::pair<std::string, std::string>> queue;
  bool stop = false;
  unsigned dropped = 0;
  std::thread worker{[this] {
    for (;;)
    {
      std::unique_lock guard(mutex);
      wake.wait(guard, [this] { return stop || !queue.empty(); });
      if (queue.empty())
        return;
      auto [root, lines] = std::move(queue.front());
      queue.pop_front();
      guard.unlock();
      if (omc_save_search_log(root.c_str(), lines.c_str()))
        std::fprintf(stderr, "omc: could not save search journal\n");
    }
  }};

public:
  void Save(std::string root, std::string lines)
  {
    std::lock_guard guard(mutex);
    if (queue.size() == 16)
    {
      queue.pop_front();
      lines += "journal dropped=" + std::to_string(++dropped) + "\n";
    }
    queue.emplace_back(std::move(root), std::move(lines));
    wake.notify_one();
  }
  ~SearchJournals()
  {
    {
      std::lock_guard guard(mutex);
      stop = true;
      wake.notify_one();
    }
    worker.join();
  }
};

void EndJournal(const char* outcome)
{
  if (s_search.journal.empty() && std::strcmp(outcome, "update_required"))
    return;
  s_search.journal += std::string("search outcome=") + outcome + "\n";
  static SearchJournals journals;
  journals.Save(OmcKit::DataDir(), std::move(s_search.journal));
  s_search.journal.clear();
}

void Fail(const std::string& text, NoticeLog log = NoticeLog::Text, Result result = OMC_SEARCH_FAILED,
          const std::string& current = {}, const std::string& minimum = {})
{
  s_pending_generation = 0;
  s_state = SearchState::Ended;
  s_search.outcome = {result, text, current, minimum,
                      result == OMC_UPDATE_REQUIRED ? "update_required" : "failed"};
  OmcKit::detail::EndResume(s_search.outcome);
  EndJournal(result == OMC_UPDATE_REQUIRED ? "update_required" : "failed");
  s_joining_room = false;
#if OMC_KIT_CUP
  if (s_search.cup)
    OmcKit::Cup::Notice(s_search.generation, text, true);
#endif
  if (!text.empty())
    Say(text, true, log);
}

int RandomDelay(int low_ms, int high_ms)
{
  static std::mt19937 rng(std::random_device{}());
  return std::uniform_int_distribution<int>(low_ms, high_ms)(rng);
}

int Jitter(int seconds)
{
  return RandomDelay(750 * seconds, 1250 * seconds);
}

void CupRefused(std::string_view code, int64_t wait_ms = 0, const std::string& sentence = {});

void Retry(const std::string& reason, NoticeLog log = NoticeLog::Text, int64_t minimum_ms = 0)
{
  if (s_search.cup)
    return CupRefused("offline", minimum_ms);
  if (s_search.paired || s_search.mode != QUEUE || s_search.retries >= MAX_RETRIES)
    return Fail(reason, log);
  if (!s_search.retries)
    s_search.journal.clear();  // keep only the latest run of consecutive retries
  const int seconds = std::min(60, 1 << s_search.retries++);
  const auto ms = std::max<int64_t>(minimum_ms, Jitter(seconds));
  s_search.retry_at = Clock::now() + std::chrono::milliseconds(ms);
  s_search.journal += "search retry=" + std::to_string(s_search.retries) +
                      " delay_ms=" + std::to_string(ms) + "\n";
  Say(reason + " Retrying in " + std::to_string((ms + 500) / 1000) + " s.", false, log);
}

// Build labels may use major.minor. Compare a missing patch as zero.
using Version = std::array<unsigned, 3>;
std::optional<Version> ParseVersion(std::string_view text)
{
  if (text.empty() || text.size() > 32)
    return {};
  Version parts{};
  const char* p = text.data();
  const char* end = p + text.size();
  for (size_t i = 0; i < parts.size(); ++i)
  {
    const auto [next, ec] = std::from_chars(p, end, parts[i]);
    if (ec != std::errc{} || (next - p > 1 && *p == '0'))
      return {};
    if (next == end && i > 0)
      return parts;
    if (next == end || *next != '.')
      return {};
    p = next + 1;
  }
  return {};
}

std::string BuildVersion(std::string_view build)
{
  while (!build.empty())
  {
    const size_t space = build.find_first_of(" \t");
    auto word = build.substr(0, space);
    if (word.starts_with('v'))
      word.remove_prefix(1);
    if (ParseVersion(word))
      return std::string(word);
    if (space == build.npos)
      break;
    build.remove_prefix(space + 1);
  }
  return {};
}

// Only fixed labels and recognized status codes belong here. Never pass a
// player name, ticket or the app's free-form error to either log.
void SharedLog(const std::string& line)
{
  std::fprintf(stderr, "[omc-kit] %s\n", line.c_str());
#if OMC_KIT_BRAWL_ONLINE && defined(NOTICE_LOG_FMT)
  NOTICE_LOG_FMT(NETPLAY, "[omc-kit] {}", line);
#endif
}

void LogRoute(const char* step, bool name)
{
  const char* route = s_search.automatic ? (!std::strcmp(step, "request") ? "auto" :
                                           s_search.selected_guest ? "guest" : "account") :
                      s_search.private_guest ? "private_guest" :
                      s_search.access.Guest() ? "guest" : "account";
  SharedLog(std::string("shared ") + step + " route=" + route + " player_name=" + (name ? "yes" : "no"));
}

// This game's page as a player types it: the listing and site the app named, else the build's own.
std::string GamePage()
{
  std::string site = "yougame.co", slug;
#ifdef YOUGAME_GAME_SLUG
  slug = YOUGAME_GAME_SLUG;
#endif
#ifdef YOUGAME_STAGING
  if (yg_online_staging_resolve(YOUGAME_STAGING))
    site = "staging.yougame.co";
#endif
#if OMC_KIT_YG_CLIENT
  if (const char* const stdio = std::getenv("YOUGAME_STDIO"); stdio && !std::strcmp(stdio, "1"))
  {
    const char* const game = std::getenv("YOUGAME_GAME");
    slug = game ? game : "";
    std::lock_guard g(s_app_lock);
    constexpr std::string_view https = "https://";
    std::string_view named = s_app_site;
    if (named.starts_with(https))
      named.remove_prefix(https.size());
    if (named.ends_with(".yougame.co") && named != "www.yougame.co" &&
        named.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == named.npos)
      site = named;
    else if (!named.empty())
      site = "yougame.co";
  }
#endif
  const bool plain = !slug.empty() && slug.size() <= 80 &&
                     slug.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == slug.npos;
  return plain ? site + "/g/" + slug : site;
}

std::string OutOfDate()
{
#if OMC_KIT_BRAWL_ONLINE
  // Not started from the app: this copy didn't come from a YouGame page, and Brawl Online's own server
  // words it the same way ("Close Dolphin and update to ...").
  if (const char* const stdio = std::getenv("YOUGAME_STDIO"); !stdio || std::strcmp(stdio, "1"))
    return "This version is out of date. Close Dolphin and update Brawl Online.";
#endif
  return "This version is out of date. Get the new one at " + GamePage() + ".";
}

// "newer_version" in the library's status: this copy still plays, so the line comes once and nothing
// stops. It can arrive at any time after a search went out and is no event of its own.
void NewerVersion()
{
  static bool shown = false;
  static Clock::time_point next;
  const auto now = Clock::now();
  if (shown || !s_sent || now < next || OmcKit::InMatch() || !Match())
    return;
  next = now + std::chrono::seconds(1);
#if OMC_KIT_BRAWL_ONLINE
  // Its own server already told this player to update. One line is enough.
  if (Online::Client::GetUser().GetAppState() == Online::AppState::UpdateRequired)
    return;
#endif
  char status[4096]{};
  const int n = Match()->status(status, sizeof status);
  int newer = 0;
  if (n <= 0 || size_t(n) >= sizeof status || !yg_json_bool(status, "newer_version", &newer) || !newer)
    return;
  shown = true;
  const auto line = OutOfDate();
  SharedLog("a newer version is out");
  OSD::AddMessage(line, OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
  if (s_notice && !GameShowsSearch())
    s_notice(s_user, line.c_str(), false);
}

// YouGame refused this copy itself. No later search with it can work.
bool OldCopy(std::string_view code)
{
  return code == "update_required" || code == "old_build" || code == "build_replaced";
}

// Ends the search for the player too: the line, then the menu. The game's own search doesn't go on
// behind it. A tournament match shows the line itself.
void EndSearch(const std::string& line, Result result = OMC_SEARCH_FAILED,
               const std::string& current = {}, const std::string& minimum = {})
{
  if (GameShowsSearch() && !s_search.cup)
    OSD::AddMessage(line, OSD::Duration::VERY_LONG, OSD::Color::RED);  // Say leaves that screen to the game
  Fail(line, NoticeLog::Text, result, current, minimum);
#if OMC_KIT_BRAWL_ONLINE
  // The same call as the player's own cancel. Never under one of the client's locks: this is Poll's thread.
  if (!s_search.cup && s_search.race && s_search.race->Waiting())
    Online::Client::Cleanup();
#endif
}

bool FinalRefusal(std::string_view code)
{
  for (const char* known : {
           "signed_out", "signedOut", "sign_in", "ranked_signed_out", "accountChanged",
           "app_closed", "search_replaced", "replaced", "forbidden", "notYet", "badRequest", "bad_request",
           "bad_options", "bad_lobby", "no_game", "no_pool", "pool_ambiguous", "no_slug", "no_broker",
           "library_old", "library_missing", "update_required", "version_differs", "orca_outdated",
           "unknown_build", "old_build", "build_replaced", "native_build_bad", "native_build_unknown",
           "native_mode_unknown", "native_mode_lobby", "native_mode_players", "test_build",
           "test_build_mode", "branch_net", "branch_offline", "game_unavailable", "multiplayer_off",
           "native_offline", "platform_unavailable", "agent_wall", "search_unavailable", "clock"})
    if (code == known)
      return true;
  return false;
}

// What a player who entered a tournament match's code reads for each refusal that ends the search.
const char* CupText(std::string_view code)
{
  constexpr const char* update = "Update your game to play tournament matches.";
  constexpr const char* sign_in = "Sign in to YouGame with the account you entered the tournament with.";
  static constexpr std::pair<std::string_view, const char*> lines[] = {
      {"cup_unknown", "That match code isn't right. Check it and try again."},
      {"cup_early", "This match isn't open yet."},
      {"cup_over", "This match is over."},
      {"cup_taken", "Someone else is using this code. Ask the organizer for a new one."},
      {"cup_account", "This match belongs to another account. Sign in with the account you entered the tournament with."},
      {"cup_ticket", "YouGame couldn't verify this tournament match. Try your code again."},
      {"cup_wait", "Too many tries. Try again in a minute."},
      {"cup_same_key", "Both players are using the same copy of the game's player data. Each needs their own."},
      {"cup_replaced", "Your code was replaced. Enter the new one."},
      {"clock", "Check your computer's clock, then try again."},
      {"build_mismatch", "Your game files are different. Both players need the same version."},
      {"app_old", "Update YouGame to play tournament matches."},
      {"app_update_required", "Update YouGame to play tournament matches."},
      {"search_unavailable", "Tournament matches are unavailable right now. Ask the organizer."},
      {"no_broker", "Can't reach YouGame. Check your connection and try the code again."},
      {"accountChanged", "The player changed. Enter the code again."},
      {"replaced", "This match is open in another copy of the game."},
      {"search_replaced", "This match is open in another copy of the game."},
      {"set_missing", "Couldn't open this match. Try the code again."},
      {"signed_out", sign_in}, {"signedOut", sign_in}, {"sign_in", sign_in}, {"ranked_signed_out", sign_in},
      {"update_required", update}, {"version_differs", update}, {"library_old", update},
      {"library_missing", update}, {"unknown_build", update}, {"native_build_unknown", update}, {"native_mode_unknown", update}};
  for (const auto& [known, text] : lines)
    if (code == known)
      return text;
  return nullptr;
}

// A tournament match's search either waits for its own match or ends with the reason. It never
// becomes another search, and a signed-in player's refusal never turns them into a guest.
void CupRefused(std::string_view code, int64_t wait_ms, const std::string& sentence)
{
  if (code == "cup_account" && CupSignIn(true))
    return;
#if OMC_KIT_CUP
  // These say the code itself won't open the match for this player. After any other one it still can.
  for (const char* gone : {"cup_unknown", "cup_over", "cup_taken", "cup_account", "cup_replaced", "accountChanged"})
    if (code == gone)
      OmcKit::Cup::Forget(TopString(s_search.target.c_str(), "cup"), code == "cup_over");
#endif
  const char* const text = CupText(code);
  if (!text)
    for (const char* known : {"offline", "transient", "busy", "rate", "limit", "rate_limited", "too_many_requests",
                              "429", "notHere", "app_not_ready", "matchmaking_paused", "search_expired"})
      if (code == known)
      {
        const bool offline = code == "offline" || code == "transient";
        const int seconds = std::min(8, 1 << std::min(3u, s_search.retries++));
        const auto ms = std::max<int64_t>(wait_ms, Jitter(seconds));
        s_search.retry_at = Clock::now() + std::chrono::milliseconds(ms);
        SharedLog("cup search: " + std::string(code) + ", trying again");
#if OMC_KIT_CUP
        s_search.cup_line = offline ? "Can't reach YouGame. Trying again..." : "YouGame is busy. Trying again...";
        OmcKit::Cup::Notice(s_search.generation, s_search.cup_line, false);
#else
        (void)offline;
#endif
        return;
      }
  // An unrecognized code can be anything, even a name. Never log it.
  SharedLog("cup search: " + std::string(text ? code : "other"));
  // Only YouGame knows which account it refused and how a match ended, so its line says it.
  const bool named = (code == "cup_account" || code == "cup_over") && !sentence.empty() && sentence.size() <= 200;
  Fail(named ? sentence : text ? text : "Couldn't open this match. Try again, or ask the organizer.",
       NoticeLog::AlreadyLogged);
  if (text)
    s_search.outcome.reason = code;
}

#if OMC_KIT_YG_CLIENT
// The sign-in for a tournament code is over: the same code goes out as that account, or the search ends.
void CupSignedIn(bool ok)
{
  if (!std::exchange(s_search.signing_in, false) || !Searching())
    return;
  if (!ok)
    return CupRefused("signedOut");
  s_search.retry_at = Clock::now();
}
#endif

void SharedUnavailable(std::string_view reason, int64_t wait_ms = 0)
{
  if (s_search.cup)
    return CupRefused(reason, wait_ms);
  // Even a short, alphanumeric code can be a player name. Log only
  // recognized reasons and keep unknown failures out of the game error path.
  const bool temporary = reason == "notHere" || reason == "busy" || reason == "offline" ||
                         reason == "matchmaking_paused" || reason == "app_not_ready" ||
                         reason == "transient" || reason == "search_expired";
  const bool terminal = FinalRefusal(reason);
  if (!temporary && !terminal)
    reason = "other";
  // The public key reservation is single-use. Even a temporary failure
  // must reach the partner first. BO logs the fallback once in SharedSearch.
  if (s_search.paired)
    return Fail({}, NoticeLog::AlreadyLogged);
  SharedLog("shared search: " + std::string(reason) + (s_search.private_guest ? " no_broker_guest" : ""));
  // An account can sign out between hello and the ticket. Ask Native to resolve it once
  // more. Never force a guest ticket, including on a busy store or a pending app.
  if (s_search.automatic && (!s_search.admitted || s_search.race) &&
      (reason == "signed_out" || reason == "signedOut" || reason == "sign_in") &&
      !std::exchange(s_generation.refreshed_account, true))
    wait_ms = std::max<int64_t>(wait_ms, 500);
  // A wait from the broker takes precedence over every code, including
  // codes that normally require the player to act.
  if (s_search.shared && (wait_ms || !terminal))
  {
    s_generation.refused = s_search.access;
    const auto now = Clock::now();
    s_generation.hold_until = now + std::chrono::milliseconds(wait_ms);
    if (s_search.access.Guest())
      s_generation.hold_until = std::max(s_generation.hold_until, s_guest_after);
    const bool first_not_here = reason == "notHere" && !std::exchange(s_generation.saw_not_here, true);
    if (first_not_here)
      s_generation.backoff = 0;
    if (!wait_ms)
    {
      if (first_not_here)
        wait_ms = 2000;
      else if (temporary)
      {
        wait_ms = Jitter(std::min(30u, 5u << s_generation.backoff));
        s_generation.backoff = std::min(3u, s_generation.backoff + 1);
      }
      else
        wait_ms = 30000;  // unknown refusal, give the service time to recover
    }
    s_generation.retry_at = std::max(s_generation.hold_until, now + std::chrono::milliseconds(wait_ms));
    // An unknown refusal may need the player to act. Keep the game's
    // connection error visible even while the next request is in flight.
    s_generation.can_hide_error = temporary && reason != "offline";
    s_pending_generation = s_generation.can_hide_error ? s_generation.id : 0;
    s_state = SearchState::Ended;
    if (!std::exchange(s_generation.retry_notice, true))
      Say("Still looking for players. Retrying YouGame...", false, NoticeLog::AlreadyLogged);
    return;
  }
  // A missing local route can become available on a fresh hello. A final
  // ticket refusal (especially accountChanged) ends this generation.
  if (s_search.shared && (reason == "no_broker" || reason == "library_old" || reason == "library_missing"))
    s_generation.refused = s_search.access;
  const char* line = "Cross-play is unavailable. Searching this game's own players.";
  const bool sign_in = reason == "signed_out" || reason == "signedOut" || reason == "sign_in" ||
                       reason == "ranked_signed_out";
  if (sign_in)
    line = "Sign in to YouGame for cross-play. Searching this game's own players.";
  else if (reason == "no_broker")
    line = "Can't reach YouGame. Searching this game's own players.";
  else if (reason == "clock")
    line = CupText(reason);
#if OMC_KIT_BRAWL_ONLINE
  SharedLog(line);
  // Only the player can fix these, so they read it even while the game goes on with its own players.
  // A search for the app's players alone has no others, so that line doesn't promise any.
  if (sign_in)
    line = "Sign in to YouGame to play across games.";
  if (sign_in || reason == "clock")
    OSD::AddMessage(line, OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
  Fail({}, NoticeLog::AlreadyLogged);
#else
  Fail(line, NoticeLog::AlreadyLogged);
#endif
}

std::string_view Refusal(std::string_view code, std::string_view text)
{
  if ((code.empty() || code == "bad_options") && text.find("set its YouGame slug") != text.npos)
    return "no_slug";
  if (code == "unreachable" || code == "closed" || code == "timeout")
    return "offline";
  if (!code.empty())
    return code;  // SharedUnavailable maps every unrecognized code to "other"
  // Older SDKs report only the player-facing text.
  if (text.starts_with("No pool"))
    return "no_pool";
  if (text.starts_with("Matchmaking is paused"))
    return "matchmaking_paused";
  if (text.starts_with("Online matches are off") || text.starts_with("The creator turned online"))
    return "multiplayer_off";
  if (text.starts_with("Busy.") || text == "YouGame is busy. Try again in a moment.")
    return "busy";
  if (text.starts_with("Sign in") || text.starts_with("Please sign in"))
    return "signed_out";
  if (text == "YouGame couldn't check this copy yet. Try again in a moment.")
    return "notHere";
  if (text.find("reach YouGame") != text.npos || text == "Offline")
    return "offline";
  return "other";
}

// The app says nobody is signed in there. A name that isn't back yet is no sign-out.
static bool HelloSignedOut()
{
  const char* const hello = yg_hello_json();
  int signed_in = 1, pending = 0;
  return !s_refreshing_account && yg_json_bool(hello, "signedIn", &signed_in) && !signed_in &&
         !(yg_json_bool(hello, "playerPending", &pending) && pending);
}

// What a player who typed a room code sees for these failure codes. The site's own text covers the
// rest. It answers a wrong code, a closed room and one a guest can't enter alike.
// One line covers all of these refusals, so it has to be true for each of them.
const char* RoomRefusal(std::string_view code)
{
  if (code == "no_room")
    return "Couldn't join a room with that code. Check it with your friend. "
           "Their game must be open, and the room 1v1 with no password.";
  if (code == "room_full")
    return "That room is full. Ask your friend to make a new one.";
  if (code == "room_closed")
    return "Your friend left the room. Ask them for a new code.";
  if (code == "removed")
    return "The host removed you from this room.";
  if (code == "build_mismatch")
    return "Your game versions don't match. Update both games and try again.";
  if (code == "account_required")
    return "This room needs a YouGame account. Sign in to YouGame, then try again.";
  if (code == "replaced")
    return "You joined this room in another copy of the game. Close that one and try again.";
  // RoomCode checked the code's shape, so this can also be the build's own options.
  if (code == "bad_options")
    return "This game couldn't use that code. Check it, or update the game and try again.";
  if (code == "unsupported")
    return "This game can't join that room. Update the game and try again.";
  return nullptr;
}

// One line without control characters: a site's text goes on every fork's own screen.
std::string OneLine(std::string_view text)
{
  std::string line;
  for (const unsigned char c : text)
    if (c > 32 && c != 127)
      line += static_cast<char>(c);
    else if (!line.empty() && line.back() != ' ')
      line += ' ';
  return Trimmed(line);
}

// The v2 API has phase/text and a JSON status, with no need for a larger event.
// A partner can send the same fields in the failure text when status isn't retained.
void Failed()
{
  char status[2048] = {};
  const int n = Match()->status(status, sizeof status);
  if (n <= 0 || size_t(n) >= sizeof status)
    status[0] = 0;
  else
    status[n] = 0;
  const auto field = [&](const char* key) {
    auto value = TopString(s_event.text, key);
    return value.empty() ? TopString(status, key) : value;
  };
  const std::string phase = s_event.phase;
  std::string code = TopString(status, "code");
  if (code.empty())
    code = TopString(s_event.text, "code");  // legacy partner without a retained status code
  const std::string text = s_search.typed_room ? OneLine(s_event.text) : Trimmed(s_event.text);
  if (s_search.paired && code == "pair_timeout")
  {
    // Only Rooms knows whether the friend arrived. Keep BO's search up
    // in both cases. A new attempt requires a fresh host id and both keys.
    const auto reason = TopString(status, "reason");
    Fail({}, NoticeLog::AlreadyLogged);
    s_search.outcome.reason = reason == "partner_missing" || reason == "no_opponents" ?
                                  reason : "pair_timeout";
    return;
  }
  // Native exposes retry_after. Older adapters may forward retryAfter in the event.
  int64_t wait_ms = 0;
  for (const char* source : {status, s_event.text})
    for (const char* key : {"retryAfter", "retry_after"})
    {
      double seconds = 0;
      if (yg_json_number(source, key, &seconds) && seconds > 0 && seconds <= 86400)
        wait_ms = std::max(wait_ms, int64_t(std::ceil(seconds * 1000)));
    }
  auto minimum = field("minimum_version");
  if (minimum.empty())
    minimum = field("min_version");
  // Older adapters forward the HTTP refusal line, or just the required version.
  constexpr std::string_view marker = "426 Update required: ";
  const auto at = text.find(marker);
  const bool update = phase == "update_required" || OldCopy(code) || field("error") == "update_required";
  if (minimum.empty() && at != text.npos)
    minimum = text.substr(at + marker.size());
  if (minimum.empty() && update)
    minimum = text;
  auto current = BuildVersion(OmcKit::Build());
  if (current.empty())
    current = field("current_version");
  const auto required = ParseVersion(minimum), ours = ParseVersion(current);
  const bool newer = required && ours && *required > *ours;
  // The partner of a 2v2 pair has to hear of a refusal first (SharedUnavailable).
  if ((update || newer) && !s_search.paired)
  {
    if (!newer)
      current = minimum = {};
    SharedLog("search ended: " + std::string(OldCopy(code) ? code : "update_required"));
    if (!s_search.shared || (s_search.mode != "room" && s_search.mode != "create_room"))
      return EndSearch(OutOfDate(), OMC_UPDATE_REQUIRED, current, minimum);
    // The game's own room stays open for its own players. Its screen shows the line.
    Fail({}, NoticeLog::AlreadyLogged, OMC_UPDATE_REQUIRED, current, minimum);
    s_search.outcome.room_notice = OutOfDate();
    return;
  }
  if (code == "app_not_ready" && s_search.shared && s_search.mode == QUEUE && !s_search.paired)
  {
    if (++s_generation.not_ready >= NOT_READY_TRIES)
    {
      SharedLog("search ended: app_not_ready");
#if OMC_KIT_YG_CLIENT
      // An app that doesn't know this copy answers the same way. For a game that was started on its own a tournament
      // code works with the app closed: its own library then asks YouGame.
      int app = 0;
      if (s_search.cup && yg_transport_kind() == YG_TRANSPORT_LOCAL && yg_json_bool(yg_hello_json(), "app", &app) && app)
        EndSearch("Close the YouGame app and try again.");
      else
#endif
        EndSearch("YouGame isn't ready. Restart the YouGame app, then search again.");
      s_search.outcome.reason = code;
      return;
    }
  }
  else
    s_generation.not_ready = 0;
  if (s_search.cup)
  {
    const bool quiet = code.empty() && (phase == "transient" || phase == "idle" || phase == QUEUE);
    return CupRefused(quiet ? "transient" : Refusal(code, text),
                      wait_ms, OneLine(field("error")));
  }
  // Native owns the Direct "waiting" retry and fresh nonce. A failure
  // here is final for this side of the race. Never reissue as a queue.
  if (s_search.shared && s_search.mode != QUEUE)
  {
#if OMC_KIT_BRAWL_ONLINE && defined(YG_MATCH_ROOM_LOBBY)
    if (code == "room_mode" && s_search.mode == "room" && RetryRoomMode(status))
      return;
#endif
#if OMC_KIT_BRAWL_ONLINE
    if (s_search.mode == "direct" && s_search.race)
    {
#ifdef BO_YOUGAME_CARD
      if (code == "signedOut" && s_search.direct_offer &&
          s_search.direct_offer == OmcKit::PPOM::app_direct_offer.load())
        ClearDirectOffer(true);
#endif
      OmcKit::PPOM::direct_refusal.Remember(s_search.race->generation, code);
    }
#endif
    // A host can start a new create on no_room. Only the retained
    // machine code from Native is authoritative for that decision.
    const bool known = code == "room_full" || code == "build_mismatch" || code == "removed" ||
                       code == "rate" || code == "room_mode" || code == "missing_fingerprint" ||
                       code == "unsupported_version" || code == "search_unavailable" ||
                       code == "busy" || code == "room_closed" || code == "account_required" ||
                       (code == "no_room" && TopString(status, "code") == code) ||
                       (s_search.mode == "create_room" && TopString(status, "code") == code &&
                        (code == "room_code_taken" || code == "room_host_disabled" || code == "room_host_unavailable"));
    if (known && s_search.mode == "create_room")
      SharedLog("private host declined: " + code + ". Brawl Online room stays open.");
    else if (known && s_search.mode == "room")
      SharedLog("private room declined: " + code);
    else
      SharedLog("private search declined");
    Fail({}, NoticeLog::AlreadyLogged);
#if OMC_KIT_BRAWL_ONLINE
    // The host's own lobby stays open either way. Only a reason that lasts is worth a line there.
    const bool passing = code.empty() || code == "busy" || code == "rate" || code == "no_room" ||
                         code == "room_closed" || code == "search_unavailable";
    if (!passing && (s_search.mode == "create_room" || (!known && s_search.mode == "room")))
      s_search.outcome.room_notice = OmcKit::PPOM::PlainRoomNotice(TopString(status, "error"));
    if (!passing && s_search.mode == "create_room" && s_search.outcome.room_notice.empty())
      s_search.outcome.room_notice = OmcKit::PPOM::HostRefused;
#endif
    if (s_search.group_wait && code == "room_closed")
      s_search.room_closed = true;
    if (code == "busy" || (code == "rate" && s_search.mode == "create_room"))
      s_search.outcome.retry_after_ms = wait_ms;
    if (known)
      s_search.outcome.reason = code;
    return;
  }
  if (s_search.shared && (code == "rate" || code == "limit" || code == "rate_limited" ||
      code == "too_many_requests" || code == "429" || (code.empty() && text.starts_with("Too many requests"))))
  {
    // With no explicit wait, stagger clients sharing a public address.
    if (!wait_ms)
      wait_ms = RandomDelay(60000, 75000);
    if (s_search.access.Guest() || s_search.selected_guest)
      s_guest_after = Clock::now() + std::chrono::milliseconds(wait_ms);
    if (!s_search.admitted)
      return SharedUnavailable("busy", wait_ms);
    return Retry("YouGame is busy.", NoticeLog::Text, wait_ms);
  }
  if (s_search.shared && (s_search.paired || !s_search.admitted || (s_search.automatic && s_search.race)))
    return SharedUnavailable(phase == "update_required" ? "update_required" : Refusal(code, text), wait_ms);
  // The open app is signed out, so it carried no network for this game. The library blames the copy.
  // Nothing changes until the player signs in, so this ends the search instead of trying again.
  if (code.empty() && text.find("isn't available for this copy") != text.npos && HelloSignedOut())
    return Fail(s_search.asked_account ? RoomRefusal("account_required") :
                "Sign in to YouGame to play online. Open the YouGame app, sign in, then try again.");
  if (s_search.typed_room)
  {
    // The room needs an account. Ask once more without the guest options, as before guests could
    // join: the library then opens its sign-in and carries on with this room.
    if (code == "account_required" && s_search.access.Guest())
    {
      s_search.access = {};
      s_search.guest_name.clear();
      s_search.game_name.reset();
      s_search.asked_account = true;
      Log("join: the room needs an account");
      SendFind("room", s_search.account_target);
      return;
    }
    if (const char* line = RoomRefusal(s_search.asked_account && code == "signedOut" ? "account_required" : code))
      return Fail(line);
  }
  const char* const unknown = s_search.typed_room ?
      "Couldn't join that room. Try again, or ask your friend for a new code." : "No match found.";

  // Never echo a raw version payload. A failed idle event is the native library's
  // network failure. An idle status from the friend picker is a cancellation.
  const std::string reason = text.empty() || text.front() == '{' || at != text.npos ?
                                 unknown : text;
  if (code == "transient" || code == "unreachable" || code == "timeout" ||
      (code.empty() && (phase == "transient" || phase == "idle" || phase == QUEUE)))
    return Retry(reason, LibraryNotice(reason), wait_ms);
  Fail(reason, LibraryNotice(reason));
}

void Release()
{
  const omc_link link = s_link;
  s_link = {};
  if (link.done)
    link.done(link.ctx);  // after the ticket was taken this also ends the match in the library
}

// While a found match waits for the game (booting, reading its files for the fingerprint), the link is
// still read: its packets are dropped (the other side resends HELLO and SYNC until it hears back), but the
// link's own buffer never fills, so it never ends the match as a game that isn't reading.
void Drain()
{
  uint8_t packet[OMC_PACKET];
  for (int i = 0; s_link.read && i < 256 && s_link.read(s_link.ctx, packet, 0); ++i)
  {
  }
}

// Fits the game's 15-character display field. Only for a placeholder
// assigned by the game, never a substitute for an account's private name.
constexpr std::string_view GAME_NAME_FALLBACK = "Opponent";

// A game sign-out or a new player must not inherit an admitted search.
// This is a display check only. A name cannot establish account ownership.
bool SameGameName()
{
  if (!s_search.game_name)
    return true;
  std::string account;
  return Trimmed(OmcKit::detail::GuestName(account)) == *s_search.game_name;
}

// Older Native versions ignore player_name and put "Player" in the driver's
// local display field. Replace only that line on guest tickets, in place.
// Newer Native also sends the display name in the signed guest queue request.
// This local replacement never changes the signed placement.
// Report only whether the driver will receive a non-placeholder name.
bool PrepareDisplayName()
{
  if (s_event.ticket_len > sizeof s_event.ticket)
    return false;
  constexpr std::string_view key = "OMC_PLAYER_NAME=";
  std::string_view ticket(s_event.ticket, s_event.ticket_len);
  auto pos = ticket.find(key);
  if (pos == ticket.npos || (pos && ticket[pos - 1] != '\n'))
    return false;
  pos += key.size();
  const auto end = ticket.find('\n', pos);
  if (end == ticket.npos)
    return false;
  const auto named = [](std::string_view name) {
    return !name.empty() && name != "Player" && name != "Guest" && name != GAME_NAME_FALLBACK;
  };
  const auto name = ticket.substr(pos, end - pos);
  const auto size = s_search.automatic && !s_search.selected_guest ? 0 : s_search.guest_name.size();
  const auto len = ticket.size() - (end - pos) + size;
  if (!size || len > sizeof s_event.ticket || name == s_search.guest_name)
    return named(name);
  std::memmove(s_event.ticket + pos + size, s_event.ticket + end, ticket.size() - end);
  std::memcpy(s_event.ticket + pos, s_search.guest_name.data(), size);
  s_event.ticket_len = len;
  return named(s_search.guest_name);
}

bool SetsAvailable()
{
#ifdef YG_MATCH_SETS
  const auto* api = Match();
  return api && api->status && api->set_report && api->set_abort;
#else
  return false;
#endif
}

// UI thread only. Observation never controls the direct player link. Status
// may outlive the match, so compare the id before logging the server verdict.
#ifdef YG_MATCH_SETS
std::string s_verdict_id;
Clock::time_point s_check_verdict{};
bool s_saw_pending = false;
bool s_signed_set = false;  // the app's BO3, independent of the next search
bool s_cup_set = false;  // its verdict can come without our report, even after a lost link
std::string s_cup_code;  // the code that set came from, never logged
#endif

void CheckSetVerdict()
{
#ifdef YG_MATCH_SETS
  if (s_signed_set && OmcKit::detail::report_refused.exchange(false))
  {
    OSD::AddMessage("Couldn't submit the ranked set. Result unconfirmed.",
                    OSD::Duration::VERY_LONG, OSD::Color::RED);
    s_signed_set = false;
    return;
  }
  if ((!OmcKit::detail::awaiting_verdict && !s_cup_set) || s_verdict_id.empty() ||
      Clock::now() < s_check_verdict || !SetsAvailable())
    return;
  s_check_verdict = Clock::now() + std::chrono::milliseconds(250);
  char status[8192]{}, id[33]{}, value[16]{};
  const int n = Match()->status(status, sizeof status);
#if OMC_KIT_CUP
  if (s_cup_set && n > 0 && size_t(n) < sizeof status && !Searching() && !OmcKit::InMatch() &&
      yg_json_string(status, "set_result.id", nullptr, 0) <= 0 && TopString(status, "code") == "cup_over")
  {
    // The match ended while this computer was offline.
    SharedLog("cup set: over");
    s_cup_set = false;
    OmcKit::detail::awaiting_verdict = false;
    OmcKit::Cup::Forget(s_cup_code, true);
    const auto text = OneLine(TopString(status, "error"));
    OmcKit::Cup::Over(s_verdict_id, text.empty() || text.size() > 200 ? CupText("cup_over") : text);
    return;
  }
#endif
  if (n <= 0 || size_t(n) >= sizeof status ||
      yg_json_string(status, "set_result.id", id, sizeof id) != 32 || s_verdict_id != id ||
      yg_json_string(status, "set_result.status", value, sizeof value) <= 0)
    return;
  const std::string_view verdict(value);
#if OMC_KIT_CUP
  if (s_cup_set)
  {
    const bool pending = verdict == "pending";
    if (pending && std::exchange(s_saw_pending, true))
      return;
    // Whatever isn't confirmed is the organizer's to decide. A cup has no void.
    const char* const known = pending ? "pending" : verdict == "confirmed" ? "confirmed" : "organizer";
    SharedLog(std::string("cup set: ") + known);
    if (!pending)
    {
      s_cup_set = false;
      OmcKit::detail::awaiting_verdict = false;
      OmcKit::Cup::Forget(s_cup_code, true);
    }
    OmcKit::Cup::Verdict(id, known, OmcKit::InMatch());
    if (!pending && s_search.cup && Searching())
    {
      // Decided while this player waited for the other one to come back.
      Match()->cancel();
      Fail(verdict == "confirmed" ? "This match is over." : "The organizer will decide this match.",
           NoticeLog::AlreadyLogged);
    }
    return;
  }
#endif
  if (verdict == "pending")
  {
    if (!std::exchange(s_saw_pending, true))
    {
      SharedLog("shared set: pending");
      if (s_signed_set)
        OSD::AddMessage("Waiting for ranked set confirmation.", OSD::Duration::NORMAL, OSD::Color::YELLOW);
    }
  }
  else if (verdict == "confirmed" || verdict == "void" || (!s_signed_set && verdict == "organizer"))
  {
    SharedLog("shared set: " + std::string(verdict));
    if (s_signed_set)
    {
      OSD::AddMessage(verdict == "confirmed" ? "Ranked set confirmed." : "Ranked set voided.",
                      OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
      s_signed_set = false;
    }
    OmcKit::detail::awaiting_verdict = false;
  }
#endif
}

bool ArmRankedSet()
{
#ifdef YG_MATCH_SETS
  if (!SetsAvailable())
    return false;
  const auto* api = Match();
  char status[8192]{}, id[33]{};
  const int n = api->status(status, sizeof status);
  double best = 0, wins = 0, expires = 0;
  if (n <= 0 || size_t(n) >= sizeof status ||
      yg_json_string(status, "set.id", id, sizeof id) != 32 ||
      std::string_view(id).find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos ||
      !yg_json_number(status, "set.bestOf", &best) || best != 3 ||
      !yg_json_number(status, "set.winsRequired", &wins) || wins != 2 ||
      !yg_json_number(status, "set.expires", &expires) || expires <= 0)
    return false;
  s_verdict_id = id;
  s_check_verdict = {};
  s_saw_pending = false;
  s_cup_set = false;
#if OMC_KIT_BRAWL_ONLINE
  s_signed_set = s_search.access.route == Route::Account &&
                 yg_json_raw(s_search.target.c_str(), "own_mm", nullptr, 0) < 0;
#endif
  OmcKit::detail::ArmSet({id, api->set_report, api->set_abort, SharedLog});
  SharedLog("shared set: best of 3");
  return true;
#else
  return false;
#endif
}

bool CupAvailable()
{
#if OMC_KIT_CUP && defined(YG_MATCH_CUP)
  return SetsAvailable();
#else
  return false;
#endif
}

// The set and the score so far, exactly as YouGame gave them. Slot 0 is the first player and hosts.
bool ArmCup()
{
#if OMC_KIT_CUP && defined(YG_MATCH_CUP)
  if (!SetsAvailable())
    return false;
  const auto* api = Match();
  char status[8192]{}, id[33]{};
  const int n = api->status(status, sizeof status);
  double best = 0, wins = 0, expires = 0;
  if (n <= 0 || size_t(n) >= sizeof status ||
      yg_json_string(status, "set.id", id, sizeof id) != 32 ||
      std::string_view(id).find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos ||
      !yg_json_number(status, "set.bestOf", &best) || (best != 3 && best != 5) ||
      !yg_json_number(status, "set.winsRequired", &wins) || wins != (best + 1) / 2 ||
      !yg_json_number(status, "set.expires", &expires) || expires <= 0 ||
      yg_json_string(status, "cup.match", nullptr, 0) <= 0)
    return false;
  const long played = yg_json_count(status, "cup.games");
  if (played < 0 || played >= best)
    return false;
  std::vector<int> games;
  for (long i = 0; i < played; ++i)
  {
    double slot = -1;
    if (!yg_json_number(status, ("cup.games." + std::to_string(i)).c_str(), &slot) || (slot != 0 && slot != 1))
      return false;
    games.push_back(static_cast<int>(slot));
  }
  std::array<std::string, 2> names;
  for (size_t i = 0; i < names.size(); ++i)
  {
    char name[257]{};
    const auto size = yg_json_string(status, i ? "cup.names.1" : "cup.names.0", name, sizeof name);
    if (size > 0 && size_t(size) < sizeof name)
      names[i] = OneLine(name);
  }
  if (!OmcKit::Cup::Arm({id, api->set_report, api->set_abort, SharedLog}, static_cast<unsigned>(best),
                        static_cast<unsigned>(wins), games, names))
    return false;
  s_verdict_id = id;
  s_check_verdict = {};
  s_saw_pending = false;
  s_signed_set = false;
  s_cup_set = true;
  s_cup_code = TopString(s_search.target.c_str(), "cup");
  char live[201]{};
  const auto live_size = yg_json_string(status, "cup.live", live, sizeof live);
  // The library picks the site it signs in to by the same rule.
  const char* const site = yg_online_staging_resolve(s_sent_staging) ? "https://staging.yougame.co" : "https://yougame.co";
  if (!OmcKit::detail::SetLive(live_size > 0 && size_t(live_size) < sizeof live ? live : "", site))
    SharedLog("live viewing: off, the match named an address on another site");
  SharedLog("cup set: best of " + std::to_string(int(best)) + ", " + std::to_string(played) + " games so far");
  return true;
#else
  return false;
#endif
}

// The seat is held while the player waits for their opponent. Tell the game's screen who and how long.
void CupWaiting(int event)
{
#if OMC_KIT_CUP
  char status[8192]{};
  const int n = Match()->status(status, sizeof status);
  if (event == YG_MATCH_FAILED || n <= 0 || size_t(n) >= sizeof status)
    return;
  if (const auto identity = TopString(status, "identity"); !identity.empty())
    s_search.selected_guest = identity == "guest";
  int queued = 0;
  if (!yg_json_bool(status, "queued", &queued) || !queued)
    return;
  s_search.since = Clock::now();
  s_search.retries = 0;
  if (!std::exchange(s_search.admitted, true))
    SharedLog("cup search: waiting for the opponent");
  char name[257]{};
  const auto size = yg_json_string(status, "cup.opponent", name, sizeof name);
  const auto opponent = size > 0 && size_t(size) < sizeof name ? OneLine(name) : std::string{};
  std::string line = "Waiting for " + (opponent.empty() ? std::string("your opponent") : opponent);
  if (double until = 0; yg_json_number(status, "cup.until", &until) && until > 0)
  {
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (const double left = (until - double(now)) / 60000; left > 0 && left < 24 * 60)
      line += " (" + std::to_string(int(std::ceil(left))) + " min left)";
  }
  if (line != s_search.cup_line)
    OmcKit::Cup::Notice(s_search.generation, s_search.cup_line = line, false);
#else
  (void)event;
#endif
}

void HandOver()
{
  if (!DriverReady())
  {
    Drain();
    if (GameRunning() && !s_said_getting_ready)
    {
      s_said_getting_ready = true;
      Say("Match found. Getting the game ready (reading your game files)...", false);
    }
    if (Clock::now() - s_search.since < HOLD)
      return;
    Release();
    return Fail(GameRunning() ? "The match was let go: this game can't play it." :
                                "The match was let go: no game was started in time.");
  }
  if (!SameGameName())
  {
    Release();
    return Fail("The player changed. Search again.");
  }
  if (s_search.shared && TopString(s_search.target.c_str(), "mode") == "bo3" && !ArmRankedSet())
  {
    Release();
    return SharedUnavailable("set_missing");
  }
  if (s_search.cup && !ArmCup())
  {
    Release();
    return CupRefused("set_missing");
  }
  s_state = SearchState::Linking;
  const omc_link link = s_link;
  s_link = {};  // the kit's from here, whatever Matched answers
  if (s_search.mode == QUEUE)
    OmcKit::detail::ArmQueueArchive(QueueArchive());
  const auto source = s_search.mode == QUEUE ? OmcKit::MatchSource::Queue :
                      s_search.shared ? OmcKit::MatchSource::GamePrivate : OmcKit::MatchSource::Private;
  if (s_search.shared)
  {
    const bool named = PrepareDisplayName();
    LogRoute("handoff", named);
  }
  else if (s_search.typed_room && s_search.access.Guest())
  {
    // The library may have found its own saved sign-in. That player keeps their account's name.
    char status[2048]{};
    const int n = Match()->status(status, sizeof status);
    if (n > 0 && size_t(n) < sizeof status && TopString(status, "identity") == "guest")
      PrepareDisplayName();
  }
  if (!OmcKit::Matched(s_event.ticket, s_event.ticket_len, &link, &s_queued, s_search.journal, source))
  {
    // Matched already released the link. A failed handoff is not a deliberate void.
    OmcKit::detail::EndSet("handoff failed");
    Fail("Couldn't start the match: this game can't play it.");
  }
  else
    s_search.journal.clear();
}
}  // namespace

ReplayRequest EnableWatch(WatchBuild build, std::function<void()> boot_offline)
{
  if (boot_offline && build.data_dir.empty())
  {
    const auto root = OmcKit::DataDir();
    build.data_dir = std::u8string(root.begin(), root.end());
  }
#if OMC_KIT_YG_CLIENT
  std::lock_guard guard(s_start_lock);
#endif
  OmcKit::detail::watch_startup = false;
  if (!boot_offline)
  {
    s_boot_offline = {};
    return nullptr;
  }
  if (!build.data_dir.is_absolute())
    return nullptr;
  if (const auto* id = std::getenv("YOUGAME_BUILD_ID"); id && build.id.empty())
    build.id = id;
  if (const auto* sha = std::getenv("YOUGAME_BUILD_SHA256"); sha && build.sha256.empty())
    build.sha256 = sha;
  ReplayRoot(build.data_dir);
  s_watch_build = std::move(build);
  s_boot_offline = std::move(boot_offline);
#if OMC_KIT_YG_CLIENT
  if (s_client && s_watch_caps == WatchCaps::None)
  {
    constexpr char line[] = R"(yg {"caps":["replays"]})";
    if (yg_write_line(line, sizeof(line) - 1) == 0)
      s_watch_caps = WatchCaps::Late;
  }
#endif
  return AppReplay;
}

bool WatchShared(const std::string& id)
{
  const auto& launch = OmcKit::detail::shared_launch;
  if (!s_boot_offline || s_read || !AtMenu() || !SharedId(id) ||
      (launch && (launch->failed || launch->id != id)))
    return false;
#if OMC_KIT_YG_CLIENT
  if (launch && yg_transport_kind() == YG_TRANSPORT_STDIO)
    return StartupRead(id);
#endif
  s_read = ReplayRead{id, 0};  // no push offer, take the size from the signed manifest
  if (yg_replay_read(id.c_str(), ReplayLoaded, nullptr) > 0)
    return true;
  ReplayLoaded(nullptr, nullptr);
  return false;
}

void SetEmbedLine(EmbedLine handler)
{
#if OMC_KIT_YG_CLIENT
  s_embed_line = handler;
#else
  (void)handler;
#endif
}

void SetNotice(Notice notice, void* user)
{
  s_notice = notice;
  s_user = user;
}

[[maybe_unused]] static bool PinSite(std::string_view site);

bool EnableOmc1()
{
#if OMC_KIT_V4
  const auto* api = Match();
  if (!api || !api->enable_omc1 || !api->take_omc1)
    return false;
#if OMC_KIT_YG_CLIENT
  // No app site yet. Only the kit-owned stdio client can finish this opt-in
  // inside AppHello, before it forwards the room. Never guess a default site.
  if (!s_client || !yg_ready())
  {
    const char* stdio = std::getenv("YOUGAME_STDIO");
    if (!stdio || std::strcmp(stdio, "1"))
      return false;
    s_pin_on_hello = true;
    return true;
  }
#endif
  if (!yg_connected())
    return false;
  // Ed25519 results keys from each site's /.well-known/omc/issuer.json.
  // Match exact app origins only. Find options, manifests and invites cannot
  // select an issuer or supply a key. Refresh these pins on signer rotation.
  return PinSite(TopString(yg_hello_json(), "siteUrl"));
#else
  return false;
#endif
}

static bool PinSite(std::string_view site)
{
  if (site == "https://staging.yougame.co")
  {
    constexpr uint8_t key[32] = {
        0x5d, 0x50, 0x21, 0xa2, 0xae, 0x4f, 0xca, 0xf2, 0x4d, 0x24, 0x46, 0x04, 0xd5, 0xdb, 0x14, 0x0b,
        0xae, 0x82, 0x8d, 0x3b, 0x57, 0xaf, 0x72, 0x15, 0xb6, 0x6c, 0xe4, 0x77, 0x74, 0xec, 0x56, 0xcf};
    return EnableOmc1("staging.yougame.co", key);
  }
  if (site == "https://yougame.co")
  {
    constexpr uint8_t key[32] = {
        0xd8, 0xe5, 0xb5, 0x4f, 0xa3, 0xfc, 0xff, 0x59, 0xf2, 0x07, 0xd8, 0x94, 0x5f, 0x40, 0xa0, 0x8c,
        0x1b, 0x21, 0x5b, 0x50, 0x88, 0x79, 0xc3, 0xa6, 0x1b, 0x50, 0xd1, 0xd2, 0xb3, 0x7d, 0xdd, 0xb5};
    return EnableOmc1("yougame.co", key);
  }
  return false;
}

bool EnableOmc1(const char* issuer, const uint8_t* public_key)
{
#if OMC_KIT_V4
  const auto* api = Match();
  if (!issuer || !*issuer || !public_key || !api || !api->enable_omc1 || !api->take_omc1 ||
      api->enable_omc1(issuer, public_key, OMC_WIRE_MINOR_V4) != 1)
    return false;
#if OMC_KIT_YG_CLIENT
  s_pin_on_hello = false;  // An explicit pin supersedes a pending default.
#endif
  return true;
#else
  (void)issuer;
  (void)public_key;
  return false;
#endif
}

bool Available()
{
  return Match() != nullptr;
}

bool GameRunning()
{
#if OMC_KIT_DOLPHIN_GUARD
  const Core::State state = StateNow(Core::System::GetInstance());
#else
  const Core::State state = Core::GetState();
#endif
  return state == Core::State::Running || state == Core::State::Paused;
}

bool Searching()
{
  const SearchState state = s_state;
  return state == SearchState::Searching || state == SearchState::Matched;
}

SearchState State()
{
  return s_state;
}

const Outcome& LastResult()
{
  return s_search.outcome;
}

void ClearResult()
{
  s_search.outcome = {};
}

// `text` as a JSON string, at most `max` bytes of it (cut at a whole UTF-8 character).
static std::string JsonString(std::string text, size_t max)
{
  if (text.size() > max)
  {
    size_t n = max;
    while (n && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)
      --n;
    text.resize(n);
  }
  std::string out = "\"";
  for (const char c : text)
  {
    if (c == '"' || c == '\\')
      out += '\\', out += c;
    else if (static_cast<unsigned char>(c) < 0x20)
    {
      char esc[8];
      std::snprintf(esc, sizeof esc, "\\u%04x", static_cast<unsigned char>(c));
      out += esc;
    }
    else
      out += c;
  }
  return out + "\"";
}
// `key`: `value` (a JSON value) first in the options object, unless the object already names `key`
// (the game's own value wins) or isn't an object the kit can read.
static std::string WithKey(const std::string& target, const char* key, const std::string& value)
{
  const std::string quoted = std::string("\"") + key + "\"";
  const size_t open = target.find_first_not_of(" \t\r\n");
  if (open == std::string::npos || target[open] != '{' || target.find(quoted) != std::string::npos)
    return target;
  const size_t next = target.find_first_not_of(" \t\r\n", open + 1);
  const bool empty = next != std::string::npos && target[next] == '}';
  return target.substr(0, open + 1) + quoted + ":" + value + (empty ? "" : ",") +
         target.substr(open + 1);
}
// What the site wants from every kit seat, merged into find()'s options without the game naming it:
// "omc_fingerprint" puts the seat in its replay-equivalence group (the fingerprint the driver offers for
// every mode), and "copy_build" names the build in the pool's build-pair record (the name this build's
// HELLO gives, Options::build; up to 256 characters). Never used for matching beyond that. And
// "omc_profile", the driver's profile: the library asks YouGame for the seat's identity under it, and the
// driver checks that identity against its own profile, so a seat asked under the library's default
// (slug@0) is dropped and the receipt signed by a guest key that links to nothing.
// When the app started the game: the listing it launched ("slug", the app's YOUGAME_GAME) and its site
// ("staging", from hello's siteUrl). The library uses the same stdio session through yg_host::relay.
static std::string AppFields(std::string out)
{
#if OMC_KIT_YG_CLIENT
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  if (!stdio || std::strcmp(stdio, "1"))
    return out;
  const char* const game = std::getenv("YOUGAME_GAME");
  const std::string slug = game ? game : "";
  const bool slug_ok = !slug.empty() && slug.size() <= 128 &&
                       std::all_of(slug.begin(), slug.end(), [](unsigned char c) {
                         return std::isalnum(c) || c == '-' || c == '_' || c == '.';
                       });
  if (slug_ok)
    out = WithKey(out, "slug", "\"" + slug + "\"");
  std::string site;
  {
    std::lock_guard g(s_app_lock);
    site = s_app_site;
  }
  // yougame.co (with or without www) is production; any other https site the app names (staging, a
  // preview) is staging=true. A third production host would need adding here.
  const bool production = site == "https://yougame.co" || site == "https://www.yougame.co";
  if (!site.empty() && site.rfind("https://", 0) == 0)
    out = WithKey(out, "staging", production ? "false" : "true");
  Log("as the app's game (%s), on %s", slug_ok ? "slug from the app" : "no slug from the app",
      site.empty() ? "the build's own site (the app hasn't said its site yet)" :
      production   ? "yougame.co" :
                     "staging");
#endif
  return out;
}

// The app started the game and hasn't said its site yet: Find waits for its hello (up to FP_WAIT) rather
// than going out as the build's own site.
static bool AwaitingApp()
{
#if OMC_KIT_YG_CLIENT
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  if (!stdio || std::strcmp(stdio, "1"))
    return false;
  std::lock_guard g(s_app_lock);
  return s_app_site.empty();
#else
  return false;
#endif
}

// These two string options belong to the driver. Remove an old value from the target before
// adding the snapshot. Never leave duplicate keys for the online library to interpret.
static bool DropKey(std::string& target, const std::string& key)
{
  const std::string quoted = "\"" + key + "\"";
  const size_t at = target.find(quoted);
  if (at == std::string::npos)
    return true;
  const size_t colon = target.find_first_not_of(" \t\r\n", at + quoted.size());
  if (colon == std::string::npos || target[colon] != ':')
    return false;
  const size_t value = target.find_first_not_of(" \t\r\n", colon + 1);
  if (value == std::string::npos || target[value] != '"')
    return false;
  size_t end = value + 1;
  while (end < target.size() && target[end] != '"')
    end += target[end] == '\\' ? 2 : 1;
  if (end >= target.size())
    return false;
  const size_t next = target.find_first_not_of(" \t\r\n", end + 1);
  const size_t prev = target.find_last_not_of(" \t\r\n", at - 1);
  if (next == std::string::npos || prev == std::string::npos)
    return false;
  if (target[next] == ',')
    target.erase(at, next + 1 - at);
  else if (target[next] == '}')
  {
    const size_t from = target[prev] == ',' ? prev : at;
    target.erase(from, next - from);
  }
  else
    return false;
  return target.find(quoted) == std::string::npos;
}

#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
// A broker can exist for a signed-out app. Require a settled app sign-in,
// including when a code lookup redirects to teams or the driver was loading.
static bool TeamAccount()
{
  if (!AppStarted() || s_team_signed_out || s_search.access.route != Route::Account ||
      s_search.access.connection != s_connection ||
      s_refreshing_account || !yg_ready() || !yg_connected() || yg_transport_kind() != YG_TRANSPORT_STDIO)
    return false;
  const char* hello = yg_hello_json();
  int in = 0, pending = 0, app = 0;
  // The game page supplies a per-game account field instead of signedIn.
  // Check only its presence. A display name never proves a sign-in.
  const auto has = [&](const char* field) { return yg_json_raw(hello, field, nullptr, 0) >= 0; };
  const bool signed_in = has("signedIn") ? yg_json_bool(hello, "signedIn", &in) && in :
                                           yg_json_string(hello, "account", nullptr, 0) > 0;
  char broker[16]{};
  yg_json_string(hello, "netBroker.mode", broker, sizeof broker);
  return (!std::strcmp(broker, "yougame") || !std::strcmp(broker, "internet")) &&
         !(yg_json_bool(hello, "app", &app) && !app) &&
         TopString(hello, "siteUrl") == "https://staging.yougame.co" &&
         signed_in && TopString(hello, "account") != "guest" &&
         (!has("playerPending") || (yg_json_bool(hello, "playerPending", &pending) && !pending));
}

// Only Native's own runtime answer opens signed four-seat codes. No
// inference from version or lobby.
static bool TeamTransport()
{
#if defined(OMC_KIT_TEST_CLOCK) && defined(OMC_TEST_SIGNED_TEAM_TRANSPORT)
  return mock_signed_team_transport;
#elif defined(YG_MATCH_SIGNED_TEAMS)
  return yg_online_signed_teams() == 1;
#else
  return false;
#endif
}

static bool TeamOffer()
{
  if (!TeamTransport())
    return false;
  const char* hello = yg_hello_json();
  double rooms = 0;
  if (!hello || !yg_json_number(hello, "omcNativeRooms", &rooms) || rooms != 1)
    return false;
  // Only the exact upload's private offer counts. Neither random-2v2 nor
  // room-2v2-local is an offer of this mode.
  char list[1024]{};
  const long size = yg_json_raw(hello, "omcMenuModes", list, sizeof list);
  if (size < 2 || size_t(size) >= sizeof list || list[0] != '[' || list[size - 1] != ']')
    return false;
  const long count = yg_json_count(hello, "omcMenuModes");
  bool found = false;
  for (long i = 0; i < count; ++i)
  {
    const auto path = "omcMenuModes." + std::to_string(i);
    char mode[9]{};
    const auto n = yg_json_string(hello, path.c_str(), mode, sizeof mode);
    if (n < 0)
      return false;
    found |= n == 8 && !std::strcmp(mode, "room-2v2");
  }
  return found;
}

static bool TeamAllowed()
{
  return s_search.team_candidate && s_search.team_offered && TeamAccount() && TeamOffer();
}

static bool CheckTeamRequest()
{
  if (TeamAllowed())
    return true;
  // A local refusal can precede Search installing its race. Associate
  // it with this generation to stop the host retrying the refused create.
  const bool account = s_search.team_candidate && TeamAccount();
  s_search.generation = s_generation.id;
  Fail({}, NoticeLog::AlreadyLogged);
  s_search.outcome.reason = account ? "unsupported_version" : "account_required";
  s_search.outcome.room_notice = account ? OmcKit::PPOM::BuildRefusal("unsupported_version") :
                                           "Sign in to YouGame to play 2v2.";
  return false;
}
#endif

static bool SendFind(const char* mode, std::string target)
{
  s_queued = OmcKit::QueueAdmission();
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD)
  // Recheck after the game loads and on every retry. Only the app can
  // broker this ticket. A disconnect never changes it into a guest Find.
  if (s_search.mode == "direct" && AppStarted())
  {
    const auto* hello = yg_ready() && yg_connected() ? yg_hello_json() : nullptr;
    if (!hello)
    {
      Fail("The app disconnected.", NoticeLog::AlreadyLogged);
      return false;
    }
    if (!s_search.shared || !s_search.automatic || s_search.access.route != Route::Account ||
        s_search.access.connection != s_connection || s_refreshing_account || !s_search.direct_offer ||
        s_search.direct_offer != OmcKit::PPOM::app_direct_offer.load() || !CardOffersDirect(hello))
    {
      Fail("Sign in to YouGame to play Direct.", NoticeLog::AlreadyLogged);
      return false;
    }
  }
#endif
  if (!SameGameName())
  {
    Fail("The player changed. Search again.");
    return false;
  }
  const size_t open = target.find_first_not_of(" \t\r\n");
  if (open == std::string::npos || target[open] != '{' ||
      !DropKey(target, "omc_fingerprint") || !DropKey(target, "omc_engine_release"))
  {
    if (s_search.shared && !s_search.admitted)
      SharedUnavailable("bad_options");
    else
      Fail("Couldn't read the matchmaking options.");
    return false;
  }
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
  if (s_search.shared && s_search.group_wait && s_search.mode != QUEUE &&
      TopString(target.c_str(), "mode") == "2v2")
  {
    if (!CheckTeamRequest())
      return false;
    // Use a fresh private ticket even on the same-generation mode retry.
    // Never copy proposal, guest identity or local-seat fields from a lookup.
    const bool create = s_search.mode == "create_room";
    const auto key = create ? "room_code" : "room";
    const auto code = TopString(target.c_str(), key);
    const size_t prefix = !create && code.starts_with('Y') ? 1 : 0;
    const bool alias = code.size() == 4 && code.find_first_not_of(OmcKit::PPOM::RoomLetters, prefix) == code.npos;
    const bool returning = !create && code.size() >= 6 && code.size() <= 12 &&
                           code.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == code.npos;
    const auto& routes = OmcKit::PPOM::routes;
    const auto route = std::find_if(std::begin(routes), std::end(routes), [](const auto& r) {
      return r.enabled && r.mode == Online::Matchmaking::Mode::Twos && r.seats == 4;
    });
    if ((!alias && !returning) || route == std::end(routes))
    {
      Fail({}, NoticeLog::AlreadyLogged);
      return false;
    }
    target = WithKey(route->Json(), key, JsonString(code, 12));
    target = WithKey(target, "staging", "true");
    target = WithKey(target, "guest", "false");
    target = WithKey(target, "seats", "1");
    s_search.signed_teams = true;
    s_search.guest_name.clear();
    s_search.private_guest = false;
  }
#endif
  std::string out = AppFields(target);
  if (s_search.group_wait)
  {
    // A standalone manifest may list no modes. Without this declaration
    // Native defaults to two players and cannot negotiate OMC1.
    out = WithKey(out, "players", "4");
    out = WithKey(out, "modes", TopString(target.c_str(), "mode") == "ffa" ?
                              R"([{"id":"ffa","players":4,"seatsPerComputer":1}])" :
                              R"([{"id":"2v2","players":4,"seatsPerComputer":1}])");
    const bool room = s_search.mode != QUEUE;
    out = WithKey(out, "queue", room ? "\"private\"" : "\"casual\"");
    if (room)
    {
      out = WithKey(out, "room_lobby", "true");
#if OMC_KIT_BRAWL_ONLINE && defined(OMC_KIT_BO_FIND_PAIR) && OMC_KIT_BO_FIND_PAIR
      // Test builds only (OMC_KIT_BO_FIND_PAIR).
      // App invites and room IDs are not a four-letter BO code.
      if (s_search.shared && !s_search.signed_teams && TopString(target.c_str(), "mode") == "2v2")
      {
        const bool create = s_search.mode == "create_room";
        const auto code = TopString(target.c_str(), create ? "room_code" : "room");
        // A typed YouGame code starts with Y. A mirrored BO code has four consonants.
        const size_t prefix = !create && code.starts_with('Y') ? 1 : 0;
        if (code.size() == 4 && code.find_first_not_of(OmcKit::PPOM::RoomLetters, prefix) == code.npos)
          out = WithKey(out, "omc_find_pair", "1");
      }
#endif
#if OMC_KIT_ROOM_READY && defined(YG_MATCH_ROOM_READY)
      out = WithKey(out, "room_ready", "true");
#endif
    }
  }
  if (!s_queued.profile.empty() && target.find("\"profile\"") == std::string::npos)
    out = WithKey(out, "omc_profile", JsonString(s_queued.profile, 128));
  // Native needs this snapshot at find() to prove the seat on OMC0 accept.
  // HELLO checks the release even when the gameplay fingerprint is unavailable.
  if (!s_queued.fingerprint.empty())
    out = WithKey(out, "omc_fingerprint", "\"" + s_queued.fingerprint + "\"");
  if (!s_search.group_wait && !s_queued.engine_release.empty() && TopString(target.c_str(), "mode") != "bo3" && !s_search.cup &&
      !(s_search.shared && s_search.mode != QUEUE))
    out = WithKey(out, "omc_engine_release", JsonString(s_queued.engine_release, 64));
  if (const std::string build = OmcKit::Build(); !build.empty() &&
      !(s_search.group_wait && s_search.mode != QUEUE))
    out = WithKey(out, "copy_build", JsonString(build, 256));
  if (s_joining_room)
    s_join_at = Clock::now();  // time spent reading gameplay files does not count against the room
  s_search.since = Clock::now();
  s_search.phase.clear();  // no library status yet, including on a retry
  s_search.selected_guest = false;
  if (s_search.shared)
    LogRoute("request", !s_search.guest_name.empty() &&
                        (!s_search.game_name || *s_search.game_name == s_search.guest_name));
#if defined(YG_MATCH_PAIR_ID) && YG_MATCH_PAIR_ID
  s_pair_reserved = false;  // Native consumes or discards the reservation on every Find
#endif
#if OMC_KIT_CUP && defined(YG_MATCH_CUP)
  if (!yg_json_bool(out.c_str(), "staging", &s_sent_staging))
    s_sent_staging = -1;
#endif
  Match()->find(mode, out.c_str());
  s_sent = true;
  Log("search sent: %s", mode);
  return true;
}

static void Reset(bool busy = false)
{
  s_other_version = 0;
  if (s_pool.Active())
    s_pool.Stop(busy);
  else if (s_state == SearchState::Matched)
    Release();
  else if (Searching() && !s_search.booting && !s_search.retry_at && Match())
    Match()->cancel();
  OmcKit::detail::EndResume({OMC_CANCELLED, {}, {}, {}, "cancelled"});
  EndJournal("cancelled");
  s_state = SearchState::Idle;
  s_search = {};
  s_joining_room = false;
}

// Only release the link this generation handed to the driver. An unrelated
// direct-code match can have taken over while Find was still searching.
static void LostRace()
{
  s_pending_generation = 0;
  const bool linked = s_state == SearchState::Linking ||
                      (s_search.room_owner && s_state == SearchState::Playing);
  const bool paired = linked || s_state == SearchState::Matched;
  if (linked)
  {
    if (OmcKit::InMatch())
      OmcKit::Leave();
    OmcKit::QueueAdmission();  // unlink now, so link.done can report the failed start
    if (s_search.group_wait && s_search.mode != QUEUE && Match())
      Match()->cancel();  // done() retires only the mesh, not the private room
  }
  Reset(true);  // the pool also owes a signed release after commit
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, paired ? "didnt-start" : "busy"};
}

// Ordinary Find keeps the original target. In addition to single-seat Unranked,
// BO's own waits can use the agreed casual pools and private ticket fields.
static bool SharedOptions(const char* json, const char*& find_mode)
{
  if (!json)
    return false;
  if (!std::strcmp(json, "{}"))
    return true;
  const auto mode = TopString(json, "mode");
  const auto pool = TopString(json, "pool");
  long fields = yg_json_count(json, "");
#if OMC_KIT_CUP
  if (mode == "cup")
    return CupAvailable() && fields == 3 && pool == "omc-0:pplus-cup" &&
           !TopString(json, "cup").empty() && OmcKit::Cup::Normalize(TopString(json, "cup")) == TopString(json, "cup");
#endif
  int players = 2;
#if OMC_KIT_BRAWL_ONLINE
  const auto has = [&](const char* key) { return yg_json_raw(json, key, nullptr, 0) >= 0; };
  if (mode == "bo3" && !SetsAvailable())
    return false;  // an older library: BO's own Ranked search continues
  const bool paired = has("pair");
  if (paired)
  {
#ifdef YG_MATCH_PAIR
    char id[33]{}, partner[65]{};
    if (mode != "2v2" || yg_json_count(json, "pair") != 2 ||
        yg_json_string(json, "pair.id", id, sizeof id) != 32 ||
        yg_json_string(json, "pair.partner", partner, sizeof partner) != 64 ||
        !OmcKit::PPOM::PairHex(id, 32) || !OmcKit::PPOM::PairHex(partner, 64))
      return false;
    --fields;
#else
    return false;
#endif
  }
  const bool direct = has("direct") || has("connect_code");
#ifdef BO_YOUGAME_CARD
  // A signed Direct target never qualifies as a guest or an ordinary queue.
  if (has("bo_offer") || (direct && (AppStarted() || has("account"))))
  {
#if YG_MATCH_ACCOUNT_AUTO && YOUGAME_STAGING
    if (AppStarted() && GuestDirect() &&
        OmcKit::PPOM::IsAppDirect(json, TopString(json, "direct"), OmcKit::PPOM::app_direct_offer.load()))
    {
      find_mode = "direct";
      return true;
    }
#endif
    return false;
  }
#endif
  const bool create = has("create_room") || has("room_code");
  const bool join = has("room");
  if (direct || create || join || mode != "unranked")
  {
    bool known = false;
    for (const auto& route : OmcKit::PPOM::routes)
      if (mode == route.name && pool == route.pool)
      {
        players = route.seats;
        known = true;
        break;
      }
    // Only the app's public singles set can have no parallel game search.
    const bool app_set = mode == "bo3" && !has("own_mm") && !direct && !create && !join &&
                         !paired && OmcKit::PPOM::AppOnly(false);
    if (app_set && has("omc_engine_release"))
      return false;
    if (!known || (!app_set && TopString(json, "own_mm") != "brawlonline") ||
        direct + create + join + paired > 1)
      return false;
    if (mode == "ffa" && !create && !join)
      return false;  // never a public search
    if (direct && (mode != "unranked" || TopString(json, "direct").empty() ||
                   TopString(json, "connect_code").empty()))
      return false;
    int host = 0;
    if (create && ((has("create_room") && (!yg_json_bool(json, "create_room", &host) || !host)) ||
                   (has("room_code") && TopString(json, "room_code").empty())))
      return false;
    if (join && TopString(json, "room").empty())
      return false;
    if (direct || create || join)
    {
      if (!GuestDirect())
        return false;
#ifdef YG_MATCH_ROOM_LOBBY
      const bool group_room = (mode == "2v2" || mode == "ffa") && (join || (create && has("room_code")));
#else
      constexpr bool group_room = false;
#endif
      if (mode != "unranked" && !group_room)
        return false;
      find_mode = direct ? "direct" : create ? "create_room" : "room";
      fields -= direct ? 2 : create ? has("create_room") + has("room_code") : 1;
    }
  }
#else
  if (mode != "unranked")
    return false;
#endif
  for (const char* key : {"mode", "pool", "own_mm", "ask_sign_in", "ranked", "omc_profile",
                          "profile", "omc_engine_release", "omc_fingerprint", "copy_build"})
    if (yg_json_raw(json, key, nullptr, 0) >= 0)
      --fields;
  for (const auto& [key, expected] : {std::pair{"players", players}, {"seats", 1},
                                      {"omc_major", players > 2 ? 1 : 0}})
  {
    if (yg_json_raw(json, key, nullptr, 0) < 0)
      continue;
    double number = 0;
    if (!yg_json_number(json, key, &number) || number != expected)
      return false;
    --fields;
  }
  int ranked = 0;
  if (fields || (yg_json_raw(json, "ranked", nullptr, 0) >= 0 &&
                 (!yg_json_bool(json, "ranked", &ranked) || ranked)))
    return false;
  if (players > 2)
    return true;
  if (pool.empty())
    return yg_json_raw(json, "pool", nullptr, 0) < 0;
  return !pool.starts_with("omc-1:") && !pool.starts_with("OMC1:");
}

// The app sets one of these on a game it starts. Set but empty is the same as not set.
[[maybe_unused]] static bool LaunchMarked()
{
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  const char* const bridge = std::getenv("YOUGAME_BRIDGE");
  return (stdio && *stdio) || (bridge && *bridge);
}

static Access SharedAccess(Generation& seen = s_generation)
{
#if OMC_KIT_YG_POOL || OMC_KIT_TEST_ONLINE
  const auto* host = yg_online_host();
  if (!yg_online_pool() || !host || !host->relay || !host->heard)
    return {Route::OldLibrary, s_connection};
  const auto transport = yg_transport_kind();
  const bool stdio = transport == YG_TRANSPORT_STDIO || LaunchMarked();
  const bool connected = yg_ready() && yg_connected();
  const char* hello = connected ? yg_hello_json() : nullptr;
  char mode[16]{};
  yg_json_string(hello, "netBroker.mode", mode, sizeof mode);
  const bool broker = !std::strcmp(mode, "yougame") || !std::strcmp(mode, "internet");
  int signed_in = 0, pending = 0;
  const bool known = yg_json_bool(hello, "signedIn", &signed_in);
  const bool waiting = s_refreshing_account || (connected && (!hello || !*hello)) ||
                       (yg_json_bool(hello, "playerPending", &pending) && pending);
  // Native can take over a dropped app channel. Its signedIn:false
  // describes its own account, so only the original source can clear the veto.
  int app = 0;
  const auto source = yg_json_bool(hello, "app", &app) && !app ?
                          AccountSource::Native : AccountSource::App;
  auto& account = seen.account;
  if (!stdio && known && !signed_in && !waiting)
  {
    if (account == source)
      account = AccountSource::None;
    return {account == AccountSource::None ? Route::Guest : Route::PrivateGuest, s_connection};
  }
  if (signed_in || (broker && !waiting))
    account = source;
  if (stdio && ((connected && !broker && !waiting) || (!connected && seen.refused)))
    return {Route::NoBroker, s_connection};
  if (broker && !waiting)
    return {Route::Account, s_connection};
  if ((stdio || transport != YG_TRANSPORT_NONE) && Clock::now() - seen.since < FP_WAIT)
    return {Route::Pending, s_connection};
  if (stdio)
    return {Route::NoBroker, s_connection};  // never try to leave the sandbox
  if (waiting && account == AccountSource::None)
    account = source;
  return {account == AccountSource::None ? Route::Guest : Route::PrivateGuest, s_connection};
#else
  return {Route::OldLibrary, s_connection};
#endif
}

// A cup seat can belong to an account. Only a player YouGame calls signed out may ask without one,
// and the library still looks for its own saved sign-in first ("account":"auto").
static bool CupGuest()
{
  if (s_search.access.route != Route::Account)
    return s_search.access.route == Route::Guest;
  return HelloSignedOut();
}

// The app carries a cup search only when its hello says so. An older one would drop the code.
static bool AppTakesCup()
{
  if (yg_transport_kind() != YG_TRANSPORT_STDIO)
    return true;
  const char* const hello = yg_hello_json();
  int app = 0, yes = 0;
  double version = 0;
  return (yg_json_bool(hello, "app", &app) && !app) || (yg_json_bool(hello, "omcCup", &yes) && yes) ||
         (yg_json_number(hello, "omcCup", &version) && version >= 1);
}

// YouGame gives a tournament match to an account only. Without the app, a signed-out player's code waits while
// they sign in on YouGame's page in the browser. The library's own hello says both. While that still reads its
// store ("storePending") the code goes out, and only a refusal as a guest asks. Once for each code entered.
static bool CupSignIn(bool refused)
{
#if OMC_KIT_CUP && OMC_KIT_YG_CLIENT && !defined(BO_YOUGAME_CARD)
  const char* const hello = yg_hello_json();
  int app = 1, pending = 0;
  if (!yg_ready() || !yg_json_bool(hello, "app", &app) || app || !HelloSignedOut() ||
      (!refused && yg_json_bool(hello, "storePending", &pending) && pending) ||
      std::exchange(s_search.asked_account, true))
    return false;
  s_search.signing_in = true;
  SharedLog("cup search: signing in first");
  OmcKit::Cup::Notice(s_search.generation, s_search.cup_line = "Sign in to YouGame in your browser...", false);
  yg_call("signIn", "{}", 30, [](void*, const yg_result* r) {
    if (!s_search.signing_in || !Searching())
      return;
    if (!r->ok)
      return CupSignedIn(!std::strcmp(r->code, "alreadySignedIn"));
    char url[128]{}, code[32]{};  // the browser can open behind the game, or not at all
    if (yg_json_string(r->result_json, "code.verify_url", url, sizeof url) > 0 &&
        yg_json_string(r->result_json, "code.user_code", code, sizeof code) > 0)
      OmcKit::Cup::Notice(s_search.generation, s_search.cup_line = OneLine(
          std::string("Sign in to YouGame in your browser, or open ") + url + " and enter the code " + code), false);
  }, nullptr);
  return true;
#else
  (void)refused;
  return false;
#endif
}

static bool GuestOptions()
{
  const bool room = s_search.typed_room.has_value();
  if (const auto now = Clock::now(); !room && !s_search.cup && now < s_guest_after)
  {
    SharedUnavailable("busy", std::chrono::ceil<std::chrono::milliseconds>(s_guest_after - now).count());
    return false;
  }
  auto& out = s_search.target;
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD)
  if (s_search.mode == "direct" && AppStarted())
  {
    // Drop only the internal offer id. Preserve guest:false and the peer.
    s_search.direct_offer = OmcKit::PPOM::app_direct_offer.load();
    if (!s_search.direct_offer || TopString(out.c_str(), "bo_offer") != std::to_string(s_search.direct_offer) ||
        !DropKey(out, "bo_offer"))
      return false;
    s_search.automatic = true;
    out = WithKey(out, "staging", "true");
    return true;
  }
#endif
  if (!s_search.cup || CupGuest())
    out = WithKey(out, "guest", "true");
  if (room || s_search.automatic)  // a saved sign-in comes before a guest
    out = WithKey(out, "account", "\"auto\"");
  if (!room)
    out = WithKey(out, "mode", "\"unranked\"");
  // Without a compiled listing Native reads its own manifest and reports
  // no_slug if neither source names the game.
#if defined(YOUGAME_GAME_SLUG) && defined(YOUGAME_STAGING)
  // WithKey never overwrites a field. Leave room for AppFields to use
  // the launching app's listing and site at send time.
#if OMC_KIT_YG_CLIENT
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  const bool app_launch = stdio && !std::strcmp(stdio, "1");
#else
  constexpr bool app_launch = false;
#endif
  if (!app_launch && yg_valid_slug(YOUGAME_GAME_SLUG))
  {
    out = WithKey(out, "slug", JsonString(YOUGAME_GAME_SLUG, 80));
#ifdef OMC_KIT_BO_VERSION
    // The Linux AppDir and standalone test zips omit yougame-native.json.
    out = WithKey(out, "version", JsonString(OMC_KIT_BO_VERSION, 64));
#endif
    out = WithKey(out, "staging", yg_online_staging_resolve(YOUGAME_STAGING) ? "true" : "false");
  }
#if OMC_KIT_BRAWL_ONLINE && YOUGAME_STAGING
  if (app_launch)
    out = WithKey(out, "staging", "true");  // keep BO test searches on staging
#endif
#endif
  auto& name = s_search.guest_name;
  std::string account;
  name = Trimmed(OmcKit::detail::GuestName(account));
  s_search.private_guest = !s_search.automatic && s_search.access.route == Route::PrivateGuest;
  if (name.size() > 256 || std::any_of(name.begin(), name.end(),
                                      [](unsigned char c) { return c < 32 || c == 127; }))
    name.clear();
  // The bracket names both players of a cup match, so it needs no sign-in to the game's own service.
  if (!account.empty())
  {
    if (name.empty() && !s_search.cup)
    {
      SharedLog(room ? "room code: game_signed_out" : "shared search: game_signed_out");
      Fail("Sign in to " + account + " to play across games.", NoticeLog::AlreadyLogged);
      return false;
    }
    s_search.game_name = name;
    // A partner can assign a placeholder at signup. Keep the player online,
    // leave the queue label to the site and use a short label in HELLO.
    if (name == "Guest" || name == "Player")
    {
      name = GAME_NAME_FALLBACK;
      return true;
    }
  }
  if (!name.empty())
    out = WithKey(out, "player_name", JsonString(name, 256));
  return true;
}

// A typed room code waits for the account answer, then joins as that account. Only a player who is
// signed out joins as a guest: an account that can't be used right now is never swapped for one.
// Ask this before any other wait: it also remembers an account whose app closes while the game loads.
static bool AwaitingAccount()
{
  return s_search.typed_room && SharedAccess(*s_search.typed_room).route == Route::Pending;
}

static bool ChooseRoomSeat()
{
  if (!s_search.typed_room)
    return true;
  const auto access = SharedAccess(*s_search.typed_room);
  if (access.route != Route::Guest)
    return true;
  s_search.access = access;
  s_search.account_target = s_search.target;
  return GuestOptions();
}

static void ClaimRace()
{
  auto race = std::exchange(s_search.race, std::nullopt);
  if (!race)
    return;
#if OMC_KIT_POOL_FIRST
  OmcKit::detail::claiming_search = s_search.pool_first;
#endif
  const bool claimed = race->leave(race->generation);
  s_pending_generation = 0;
#if OMC_KIT_POOL_FIRST
  OmcKit::detail::claiming_search = false;
#endif
  if (claimed && s_search.group_wait && s_search.mode != QUEUE)
  {
    s_search.room_owner = std::move(race);
    s_pending_generation = s_search.room_owner->generation;
  }
  if (!claimed)
    LostRace();
  else if (s_search.shared)
    SharedLog("shared queue: took game queue");
}

// The initial "queue" event precedes the POST. Only a confirmed socket
// (or a proposal/placement on an older library) can retire the game's wait.
static bool Admitted(int event)
{
  if (s_search.cup)
  {
    s_other_version = 0;
    CupWaiting(event);
    return true;
  }
  if (s_search.mode != QUEUE || event == YG_MATCH_FAILED)
  {
    s_other_version = 0;
    return true;
  }
  const std::string_view phase = event == YG_MATCH_STATUS ? std::string_view(s_event.phase) :
                                                               std::string_view(s_search.phase);
  char status[2048]{};
  const int n = Match()->status(status, sizeof status);
  int queued = 0;
  const bool reported = n > 0 && size_t(n) < sizeof status && yg_json_bool(status, "queued", &queued);
  // The server times the notice. Native can update the count without
  // another phase event. An older library simply has no count.
  double others = 0;
  const bool show = s_search.shared && event != YG_MATCH_READY && phase == QUEUE &&
                    reported && queued && yg_json_number(status, "other_version", &others) &&
                    others >= 1 && others <= UINT32_MAX && others == std::floor(others);
  s_other_version = show ? s_search.generation : 0;
  // The library omits identity in its final matched snapshot for queues. Remember the
  // selected seat while queued. A missing answer must never reveal a private name.
  if (s_search.automatic && n > 0 && size_t(n) < sizeof status)
  {
    const auto identity = TopString(status, "identity");
    if (!identity.empty())
      s_search.selected_guest = identity == "guest";
  }
  // Native suppresses duplicate status events. An open queue can be quiet
  // indefinitely. Only time out an attempt while its socket isn't open.
  if (reported && queued)
  {
    s_search.since = Clock::now();
    s_search.retries = 0;
  }
  if (!s_search.shared)
    return true;
  if (s_search.admitted)
  {
    // Native owns reconnects. A lost socket never hands the search back to
    // the game's queue or calls take again. Give a brief drop time to heal.
    if (reported && !queued && phase == QUEUE && event != YG_MATCH_READY)
    {
      if (!s_search.disconnected)
        s_search.disconnected = Clock::now();
      if (!s_search.said_disconnected && Clock::now() - *s_search.disconnected >= FP_WAIT)
      {
        s_search.said_disconnected = true;
        Say("Reconnecting to YouGame...", false);
      }
    }
    else
    {
      s_search.disconnected.reset();
      if (std::exchange(s_search.said_disconnected, false) && queued)
        Say("Looking for an opponent...", false);
    }
    return true;
  }
  const bool placement = event == YG_MATCH_READY || phase == "room" ||
                         phase == "connecting" || phase == "linking";
  if (!placement && !(reported ? queued : phase == "proposed"))
    return true;
  s_search.admitted = true;
  if (s_search.private_guest)
    SharedLog("shared search: no_broker_guest");
  SharedLog("shared queue: admitted");
#if OMC_KIT_POOL_FIRST
  if (TopString(s_search.target.c_str(), "own_mm") != "brawlonline")
  {
    if (event == YG_MATCH_READY)
      s_state = SearchState::Matched;  // a lost take owes exactly one release
    s_search.pool_first = true;
    ClaimRace();
    if (!s_search.pool_first)
      return false;
  }
#endif
  // A live queue can cover a lost game server again, even after an unknown refusal.
  if (s_search.race)
    s_pending_generation = s_search.race->generation;
  Say("Looking for an opponent...", false);
  return true;
}

static bool Attempt()
{
  s_search.retry_at.reset();
  const bool booting = !OmcKit::HasDriver();
  s_search.booting = AwaitingAccount() || booting || (!s_search.shared && AwaitingApp());
  s_search.since = Clock::now();
  if (!s_search.shared || s_search.admitted)
    Say(booting ? "Waiting for the game to read its gameplay files..." :
        s_search.mode == QUEUE ? "Looking for an opponent..." :
        s_search.mode == "invite" ? "Pick a friend in YouGame..." : "Waiting for your friend...",
        false);
  return s_search.booting || (ChooseRoomSeat() && SendFind(s_search.mode.c_str(), s_search.target));
}

#if OMC_KIT_BRAWL_ONLINE
static bool PrepareGroup()
{
#if defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
  // Check before opting into the group driver, including on a typed redirect.
  if (s_search.shared && s_search.group_wait && s_search.mode != QUEUE &&
      TopString(s_search.target.c_str(), "mode") == "2v2" && !CheckTeamRequest())
    return false;
#endif
  if (s_search.group_wait && !EnableOmc1())
  {
    // Standalone BO can start without an app hello. Use only Native's own
    // environment selection, never a site or issuer supplied in a target.
    bool pinned = false;
#if OMC_KIT_V4 && OMC_KIT_YG_CLIENT
    if (yg_transport_kind() != YG_TRANSPORT_STDIO && !LaunchMarked() &&
        TopString(yg_hello_json(), "siteUrl").empty())
    {
#ifdef YOUGAME_STAGING
      constexpr int staging = YOUGAME_STAGING;
#else
      constexpr int staging = -1;
#endif
      pinned = PinSite(yg_online_staging_resolve(staging) ? "https://staging.yougame.co" : "https://yougame.co");
    }
#endif
    if (!pinned)
    {
      SharedUnavailable("no_pool");
      return false;
    }
  }
  return true;
}

#ifdef YG_MATCH_ROOM_LOBBY
// A 409 took no seat. Keep the alias and BO cancellation callback.
// Native can redirect a short unranked join to a group room.
static bool RetryRoomMode(const char* status)
{
  const auto mode = TopString(status, "room_mode");
  if (s_search.room_retried || TopString(s_search.target.c_str(), "room").size() != 4 ||
      TopString(s_search.target.c_str(), "mode") != "unranked" ||
      (mode != "2v2" && mode != "ffa"))
    return false;
  for (const auto& route : OmcKit::PPOM::routes)
  {
    if (route.name != mode)
      continue;
    auto target = s_search.target;
    for (const char* key : {"mode", "pool", "players", "omc_major"})
      if (!DropKey(target, key))
        return false;
    target = WithKey(target, "mode", JsonString(route.name, 16));
    target = WithKey(target, "pool", JsonString(route.pool, 64));
    s_search.target = WithKey(target, "players", std::to_string(route.seats));
    s_search.room_retried = true;
    s_search.group_wait = route.seats == 4;
    if (PrepareGroup())
      SendFind("room", s_search.target);
    return true;
  }
  return false;
}
#endif
#endif

static bool StartFind(const char* mode, const char* target_json, bool shared, bool typed_room = false)
{
  if (s_quitting || OmcKit::Watching() || OmcKit::detail::shared_launch)
    return false;
  if (OmcKit::InMatch())
  {
    Say("A match is already on.", true);
    return false;
  }
#if OMC_KIT_CUP
  // A friend's room or another Find never takes a player out of the match they wait for. Only they do.
  if (!shared && s_search.cup && Searching())
  {
    Log("find: refused, a tournament match is waiting");
    OSD::AddMessage("You're waiting for your tournament match. Leave it first to play someone else.",
                    OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
    return false;
  }
#endif
  if (s_pool.Locked())
    return false;  // recover the previous decision before any seat reuse
  if (!shared)
  {
#if OMC_KIT_BRAWL_ONLINE
    StartClient();
#endif
    s_pending_generation = 0;
    s_generation.StopRetry();
  }
#ifdef YG_MATCH_SETS
  // Native exposes only one result. Read it once more before a new search
  // can replace it, even on the pool path and inside the 250 ms poll window.
  if (s_signed_set)
  {
    s_check_verdict = {};
    CheckSetVerdict();
    if (OmcKit::detail::awaiting_verdict.exchange(false))
      OSD::AddMessage("Previous ranked set still unconfirmed.", OSD::Duration::NORMAL, OSD::Color::YELLOW);
    s_signed_set = false;
  }
#endif
  Reset();
  const bool paired = shared && yg_json_raw(target_json, "pair", nullptr, 0) >= 0;
  const bool cup = shared && TopString(target_json, "mode") == "cup";
  // An app-only set must never fall through to the ordinary pool or a guest ticket.
  const bool app_set = shared && TopString(target_json, "mode") == "bo3" &&
                       yg_json_raw(target_json, "own_mm", nullptr, 0) < 0;
  if (!paired && !cup && !app_set && s_pool.Installed() && mode && !std::strcmp(mode, QUEUE))
  {
    s_queued = OmcKit::QueueAdmission();
    using Start = OmcKitPool::detail::Owner::Start;
    const auto path = s_pool.Begin(target_json ? target_json : "{}", s_queued);
    if (path == Start::Failed)
    {
      if (shared)
        SharedUnavailable("no_pool");
      else
        Fail("Couldn't start the pool search.");
      return false;
    }
    if (path == Start::Pool)
    {
      s_search.mode = QUEUE;
      s_state = SearchState::Searching;
      return true;
    }
  }
  if (shared)
  {
    s_search.shared = true;
    s_search.paired = paired;
    s_search.cup = cup;
#ifdef BO_YOUGAME_CARD
    if (cup && yg_transport_kind() != YG_TRANSPORT_STDIO)
    {
      Fail("Open the YouGame app to play a tournament match.");
      return false;
    }
#endif
#if OMC_KIT_CUP
    if (cup)
      OmcKit::Cup::Keep(TopString(target_json, "cup"));  // the way back in, until the match is decided
#endif
    s_search.access = SharedAccess();
    if (s_search.access.route == Route::Pending)
    {
      s_generation.tried = false;
      return false;
    }
    if (!Match() || s_search.access.route == Route::OldLibrary ||
        s_search.access.route == Route::NoBroker)
    {
      SharedUnavailable(!Match() ? "library_missing" :
                        s_search.access.route == Route::OldLibrary ? "library_old" : "no_broker");
      return false;
    }
    if (cup && !AppTakesCup())
    {
      CupRefused("app_old");
      return false;
    }
  }
  if (!Match())
  {
    Fail("Find needs YouGame's online library (yougame_online) next to this program.");
    return false;
  }
  bool known = shared && mode && (!std::strcmp(mode, "direct") || !std::strcmp(mode, "create_room"));
  for (const char* name : MODES)
    known = known || (mode && !std::strcmp(mode, name));
  if (!known)
  {
    Fail(std::string("Find: the YouGame library takes queue, friend, room or invite, not \"") +
         (mode ? mode : "") + "\".", NoticeLog::Redacted);
    return false;
  }
  s_state = SearchState::Searching;
  s_search.mode = mode;
#ifdef YG_MATCH_SETS
  // A late verdict on the last match never ends the search for another one.
  if (cup && TopString(target_json, "cup") != s_cup_code)
    s_cup_set = false;
#endif
  CheckSetVerdict();
  OmcKit::detail::awaiting_verdict = false;  // Native replaces the result on a new Find
#ifdef YG_MATCH_SETS
  s_cup_set = s_cup_set && cup;  // another search ends the wait for the organizer's verdict
#endif
  s_search.target = target_json ? target_json : "{}";
#if OMC_KIT_BRAWL_ONLINE
#if defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
  if (shared && (s_search.mode == "create_room" || s_search.mode == "room"))
  {
    s_search.team_candidate = TeamAccount();
    s_search.team_offered = s_search.team_candidate && TeamOffer();
  }
#endif
  const auto group_mode = TopString(s_search.target.c_str(), "mode");
  s_search.group_wait = shared && (group_mode == "2v2" || group_mode == "ffa");
  if (!PrepareGroup())
    return false;
#endif
#if OMC_KIT_POOL_FIRST
  // Rooms excludes equal own_mm values when the game pairs its own copies.
  // Keep the shared pool and sign-in policy, including on every retry.
  if (shared && TopString(target_json, "own_mm") != "brawlonline" && !DropKey(s_search.target, "own_mm"))
  {
    SharedUnavailable("bad_options");
    return false;
  }
#endif
#if OMC_KIT_BRAWL_ONLINE
  if (app_set)
  {
    if (!OmcKit::PPOM::ranked_offer.load() || s_search.access.route != Route::Account)
    {
      SharedUnavailable("ranked_signed_out");
      return false;
    }
    s_search.target = WithKey(s_search.target, "guest", "false");
    return Attempt();
  }
#endif
  // A parallel BO search retains the older guest set protocol.
  const bool ranked_set = shared && TopString(s_search.target.c_str(), "mode") == "bo3";
#if OMC_KIT_BRAWL_ONLINE && YG_MATCH_ACCOUNT_AUTO
  // For the other queues Native checks both the app and the saved game account.
  s_search.automatic = shared && s_search.mode == QUEUE && !ranked_set && !paired;
#endif
  if (shared && (paired || ranked_set || s_search.mode != QUEUE || s_search.automatic || s_search.access.Guest()) &&
      !GuestOptions())
    return false;
#if YG_MATCH_GUEST_ROOM
  if (typed_room)
    s_search.typed_room.emplace().since = Clock::now();
#else
  (void)typed_room;  // this library joins a room with an account only
#endif
  return (cup && CupSignIn()) || Attempt();
}

bool Find(const char* mode, const char* target_json)
{
  return StartFind(mode, target_json, false);
}

// A room by its id, typed (RoomCode's) or from the app (as the app gave it): through the library's
// find("room"). The id is only [A-Za-z0-9_-], so quoting it needs no escapes.
static bool EnterRoom(const std::string& room, std::string* why, const std::string& mode, bool typed)
{
  auto target = "{\"room\":\"" + room + "\"}";
  if (!mode.empty())
    target = WithKey(target, "mode", JsonString(mode, 64));
  if (!Searching())
    s_search.typed_room.reset();  // the last code's reason isn't this one's
  std::string reason;
  if (!Available())
    reason = "That's a YouGame room code, and this build has no YouGame online library: on the same "
             "network, use the other player's long code.";
  else if (OmcKit::InMatch())
    reason = "A match is already on.";
  else if (StartFind("room", target.c_str(), false, typed))
  {
    s_joining_room = true;
    s_room_preparing = false;
    s_join_at = Clock::now();
    Log("join: a room code, %zu characters", room.size());
    return true;
  }
  else
  {
    if (why)  // Find put its reason on screen
      *why = s_search.typed_room && !s_search.outcome.text.empty() ? s_search.outcome.text :
                                                                     "Couldn't join that room.";
    return false;
  }
  Say(reason, true);
  if (why)
    *why = reason;
  return false;
}

bool Join(const std::string& code, std::string* why)
{
  if (s_quitting)
    return false;
  const std::string text = Trimmed(code);
  std::string reason;
  if (omc_code_valid(text.c_str()))
  {
    if (s_pool.Locked())
      return false;
    if (s_pool.Active())
      Reset();
    Log("join: an omc code");
    if (OmcKit::JoinCode(text, &reason))
      return true;
  }
  else if (PrivateCode(text))
  {
    reason = "This game can't join that kind of code. Ask the other player for a YouGame room code, "
             "or their long code if you're on the same network.";
    Log("join: an omc-client rendezvous code (the kit joins YouGame room codes, not these)");
  }
  else if (const std::string room = RoomCode(text); room.empty())
  {
    reason = NOT_A_CODE;
    // Why it isn't one, without the code: its length and whether it has a character neither code uses.
    bool other = false;
    for (const char c : text)
      other = other || !(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-');
    Log("join: not a code (%zu characters%s; a room code is 6-12 letters and digits, an omc code 63)",
        text.size(), other ? ", has other characters" : "");
  }
  else
    return EnterRoom(room, why, {}, true);
  Say(reason, true);
  if (why)
    *why = reason;
  return false;
}

bool GuestRoomCodes()
{
#if YG_MATCH_GUEST_ROOM && (OMC_KIT_YG_POOL || OMC_KIT_TEST_ONLINE)
  return true;
#else
  return false;  // this library joins a room with an account only
#endif
}

std::string PairKey()
{
#ifdef YG_MATCH_PAIR
  if (Searching() || OmcKit::InMatch())
    return {};
  StartClient();  // select the game's site before Native creates its session
  const auto* api = Match();
  if (!api)
    return {};
#if defined(YG_MATCH_PAIR_ID) && YG_MATCH_PAIR_ID
  // This is a new training search. Cancel only its abandoned predecessor,
  // before reserving this search's key. A late ID must never be reused.
  if (std::exchange(s_pair_reserved, false))
    api->cancel();
#endif
  char key[65]{};
  if (yg_online_pair_key(key) != 1)
    return {};
#if defined(YG_MATCH_PAIR_ID) && YG_MATCH_PAIR_ID
  s_pair_reserved = true;
#endif
  return key;
#else
  return {};
#endif
}

int PollPairId(char out[33])
{
  if (!out)
    return -1;
  out[0] = 0;
#if defined(YG_MATCH_PAIR_ID) && YG_MATCH_PAIR_ID
  return yg_online_pair_id(out);
#else
  return -1;
#endif
}

PairState PairStatus(uint64_t generation)
{
  if (s_generation.id != generation || !s_generation.tried)
    return {};
  if (!s_search.paired || !s_search.race || s_search.race->generation != generation ||
      s_state == SearchState::Ended || s_state == SearchState::Idle)
    return {{}, true};
  return {s_search.pair_ready ? s_search.pair_tag : std::string{}, false};
}

void ConfirmPair(uint64_t generation)
{
  if (s_search.race && s_search.race->generation == generation && s_search.pair_ready)
    s_search.pair_confirmed = true;
}

std::string HostedRoom(uint64_t generation)
{
  return generation && generation == s_search.generation ? s_search.hosted_room : std::string{};
}

bool ShowHostedCode(uint64_t generation, const std::string& code)
{
  if (!generation || generation != s_search.generation || s_search.booting || s_search.retry_at ||
      s_search.room_closed || s_state == SearchState::Ended || s_state == SearchState::Idle ||
      s_search.hosted_room.empty() || code.size() != 4 || !Match())
    return false;
  // Native withdraws its welcome on a drop, even without a new phase event.
  // A retained ticket by itself (including an older library) proves nothing.
  char status[8192]{};
  const int n = Match()->status(status, sizeof status);
  int welcomed = 0;
  return n > 0 && size_t(n) < sizeof status && yg_json_bool(status, "room_welcomed", &welcomed) &&
         welcomed && TopString(status, "room") == s_search.hosted_room && TopString(status, "room_code") == code;
}

bool CreateFailed(uint64_t generation)
{
  return generation && generation == s_search.generation && s_state == SearchState::Ended &&
         s_search.mode == "create_room" && s_search.hosted_room.empty() && s_search.reserved_room.empty();
}

bool RoomClosed(uint64_t generation)
{
  return generation && generation == s_search.generation && s_search.room_closed;
}

std::string RoomLobby(uint64_t generation, std::string& mode, RoomControls& controls)
{
#ifdef YG_MATCH_ROOM_LOBBY
  if (!generation || generation != s_generation.id || !s_search.group_wait ||
      s_search.mode == QUEUE || s_search.booting || !Match())
    return {};
  controls.signed_teams = s_search.signed_teams;
  mode = TopString(s_search.target.c_str(), "mode");
  char status[8192]{}, lobby[4096]{};
  const int n = Match()->status(status, sizeof status);
  if (n <= 0 || size_t(n) >= sizeof status)
    return {};
  status[n] = 0;
  auto error = TopString(status, "room_error");
  if (error != s_search.room_error && !error.empty())
    SharedLog("private room command refused");
  s_search.room_error = std::move(error);
#if defined(YG_MATCH_ROOM_START) || defined(OMC_KIT_ROOM_START)
  controls.host_start = true;
  controls.error = s_search.room_error;
#if OMC_KIT_ROOM_READY && defined(YG_MATCH_ROOM_READY)
  controls.room_ready = true;
#endif
#else
  controls = {};
#endif
  const auto size = yg_json_raw(status, "lobby", lobby, sizeof lobby);
  if (size > 0 && size_t(size) < sizeof lobby && lobby[0] == '{')
    return std::string(lobby, size);
#endif
  return {};
}

bool RoomPeerLeft()
{
  if (!Match())
    return false;
  char status[8192]{};
  const int n = Match()->status(status, sizeof status);
  return n > 0 && size_t(n) < sizeof status && !TopString(status, "room_left").empty();
}

bool RoomCommand(uint64_t generation, const char* command, int64_t revision, int team,
                 const std::string& id)
{
#ifdef YG_MATCH_ROOM_LOBBY
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
  if (s_search.signed_teams && !TeamAllowed())
    return false;
#endif
  if (generation && generation == s_generation.id && !s_search.room_closed &&
      s_search.group_wait && s_search.mode != QUEUE &&
      yg_online_room_command(command, revision, team, id.empty() ? nullptr : id.c_str()) == 1)
    return true;
  SharedLog("private room command unavailable");
#endif
  return false;
}

bool GuestDirect()
{
#ifdef YG_MATCH_GUEST_DIRECT
  return yg_online_guest_direct() == 1;
#else
  return false;
#endif
}

bool JoinRoom(const std::string& room, const std::string& mode)
{
  // As the app gave it (Orca's mpTicket takes it unchanged): only checked that quoting needs no escapes.
  bool plain = !room.empty() && room.size() <= 64;
  for (const char c : room)
    plain = plain && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-');
  if (!plain || mode.size() > 64)
  {
    Log("join: the app's room isn't a room id (%zu characters)", room.size());
    return false;
  }
  Log("join: a room from the app");
  return EnterRoom(room, nullptr, mode, false);
}

std::string AppPlayer()
{
#if OMC_KIT_BRAWL_ONLINE && OMC_KIT_YG_CLIENT
  if (!s_quitting && yg_transport_kind() == YG_TRANSPORT_STDIO && yg_ready() && yg_connected())
  {
    auto name = Trimmed(yg_player_name());
    return name.empty() || name == "Player" || name == "Guest" ? "Challenger" : name;
  }
#endif
  return {};
}

bool QuitRequested()
{
  return s_quitting;
}

void ShutdownClient()
{
  // A frontend can shut down directly without another Poll (and hence
  // without on_quit). Send LEAVE while the handed-off link is still live.
  if (OmcKit::InMatch())
    OmcKit::Leave();
  if (const auto drain = OmcKit::detail::drain_live.load())
    drain();
  s_pool.Shutdown();
#if OMC_KIT_YG_CLIENT
#if OMC_KIT_BRAWL_ONLINE
  OmcKit::PPOM::ranked_offer = 0;
#ifdef BO_YOUGAME_CARD
  ClearDirectOffer();
#endif
#endif
  if (s_client.exchange(false))
    yg_shutdown();
#endif
}

void Poll()
{
  if (s_quitting)
    return;
#if OMC_KIT_BRAWL_ONLINE
  // Any other start contacts nothing before the player searches.
  if (AppStarted())
    StartClient();
  else if (!s_online_requested)
    return;
#else
  // Even a cold Watch needs the app's stdio controls. Watch still refuses
  // rooms, matchmaking and live pads.
  StartClient();
#endif
  CheckSetVerdict();
  auto& launch = OmcKit::detail::shared_launch;
  if (launch && !launch->id.empty() && s_boot_offline)
  {
#if OMC_KIT_YG_CLIENT
    if (!s_client)
      return ReplayFailed(true, "stdio client");
#else
    if (!yg_connected())
      return;  // the fork owns yg_init and may still be starting up
#endif
    // The app already claimed this ID. Send the read before pumping pushes.
    if (WatchShared(launch->id))
      launch->id.clear();
    else if (launch && !launch->failed)
      ReplayFailed(true, "startup read");
  }
#if OMC_KIT_YG_CLIENT
  if (s_client)
    yg_update();
#if OMC_KIT_BRAWL_ONLINE
  if (s_quitting || !yg_connected() || !yg_ready())
    OmcKit::PPOM::ranked_offer = 0;
#ifdef BO_YOUGAME_CARD
  if (s_quitting || !yg_connected() || !yg_ready() || HelloSignedOut())
  {
    if (OmcKit::PPOM::app_direct_offer.load())
      ClearDirectOffer(!s_quitting && yg_connected() && yg_ready() && HelloSignedOut());
  }
  else if (const auto offer = OmcKit::PPOM::app_direct_code.TakeRequest())
  {
    // SDK replies run on this same thread. Ignore a late answer after a
    // new request or an account change, even when both accounts can play.
    static long long code_call = 0;
    static uint64_t code_offer = 0;
    code_offer = offer;
    code_call = yg_call("mpCode", "{}", 15, [](void*, const yg_result* r) {
      if (code_call <= 0 || r->id != code_call || code_offer != OmcKit::PPOM::app_direct_offer.load())
        return;
      if (r->ok)
        OmcKit::PPOM::app_direct_code.Answer(code_offer, TopString(r->result_json, "code"));
      else if (r->code && !std::strcmp(r->code, "signedOut"))
        ClearDirectOffer(true);
    }, nullptr);
  }
  if (Searching() && s_search.mode == "direct" && AppStarted() &&
      (!s_search.direct_offer || s_search.direct_offer != OmcKit::PPOM::app_direct_offer.load() ||
       s_search.access.connection != s_connection))
    Cancel();
#endif
#endif
  if (s_read && s_read->startup_request && (!yg_connected() || Clock::now() >= s_read->deadline))
    FinishRead(nullptr, yg_connected() ? "replayRead timeout" : "stdio closed");
  if (s_quitting)
  {
    // Outside SDK callbacks, while the driver's transport is still live.
    // Cancel releases a held ticket. Leave uses the normal match decision
    // (or cancels a replay) and leaves Detach to the emulation thread.
    Cancel();
    OmcKit::Leave();
    if (s_pool.HandedOff())
      s_pool.End(s_state != SearchState::Playing);
    return;
  }
#endif
#if OMC_KIT_BRAWL_ONLINE && defined(BO_YOUGAME_CARD) && YOUGAME_STAGING
  if (Searching() && s_search.signed_teams && !TeamAllowed())
    return Cancel();
#endif
  if (OmcKit::Watching())
    return;
#if OMC_KIT_POOL_FIRST
  // Detach clears the game snapshot, including a pending Release.
  if (s_search.pool_first && Searching() && !DriverReady())
    return Cancel();
#endif
  // A game-owned screen can cancel after the CPU saw the drop, before
  // this tick, or while the replacement ticket is meeting its peer.
  if (OmcKit::detail::ResumeCancelled())
  {
    if (Searching() || OmcKit::detail::PendingResume())
      return Cancel();
    return LostRace();  // a replacement link already reached the driver
  }
  s_pool.Idle();
  NewerVersion();
#if OMC_KIT_YG_CLIENT
  JoinKeptRoom();
#endif
  if (s_state == SearchState::Ended)
  {
    if (!s_generation.retry_at)
      s_pending_generation = 0;
    s_search.race.reset();
    s_state = SearchState::Idle;
  }
  if (s_search.room_owner && !s_search.room_owner->Waiting())
    return LostRace();
  if (s_search.race)
  {
    if (!s_search.race->Waiting())
      return LostRace();
    if (!s_pool.Active() && s_state == SearchState::Linking)
    {
      const auto driver = OmcKit::State();
      if (driver >= OmcKit::DriverState::Choosing && driver <= OmcKit::DriverState::Playing)
      {
        s_search.pair_ready = s_search.paired;
        if (!s_search.paired || s_search.pair_confirmed)
          ClaimRace();
      }
    }
  }
  if (s_pool.RecoveringStop() && !Searching())
  {
    // Cancel and Busy are immediate for the UI. A raced yes still needs
    // recovery and possibly a didnt-start, even with no active search.
    OmcKitPool::Go ignored;
    s_pool.Poll(ignored);
  }
  if (s_pool.Locked() && !s_pool.RecoveringStop() && s_state != SearchState::Playing)
  {
    const auto driver = OmcKit::State();
    if (driver != OmcKit::DriverState::Playing && s_pool.ServerBusy())
      return OmcKitPool::Busy();
    if (s_pool.HandedOff())
    {
      // Keep listening for a peer's failed start through HELLO. It may
      // arrive before the link drops, or only on a recovered claim.
      if (driver != OmcKit::DriverState::Playing)
      {
        OmcKitPool::Go ignored;
        // A local cancel or permanent refusal beats a concurrent failed-start
        // notification. Let the terminal path release the claim in that case.
        const auto end = driver == OmcKit::DriverState::Over || driver == OmcKit::DriverState::Idle ?
                             OmcKit::detail::MatchEnd() : OmcKit::detail::LinkStatus{};
        if (end.waiting_for_menu)
          return;  // don't relist a failed start while its guest is still exiting
        // A match that played owes a normal exit, even if it ended between polls.
        const bool terminal = end.phase == OmcKit::DriverState::Playing || end.Refused() ||
            (end.outcome.result == OMC_MATCH_ENDED &&
             (!end.from_queue || end.outcome.reason == "ended"));
        auto event = terminal ? PoolEvent::Waiting : s_pool.Poll(ignored);
        // The peer's LEAVE packet can beat the failed-start decision.
        if (event == PoolEvent::Waiting && !terminal &&
            end.phase != OmcKit::DriverState::Playing && end.outcome.result == OMC_MATCH_ENDED)
          event = s_pool.PeerLeft();
        if (event == PoolEvent::Released || event == PoolEvent::Stopped)
        {
          if (OmcKit::InMatch())
            OmcKit::Leave();
          OmcKit::QueueAdmission();  // release the consumed link before the next go
          s_state = event == PoolEvent::Released ? SearchState::Searching : SearchState::Ended;
          s_search.outcome = end.RetryNotice();
          if (event == PoolEvent::Stopped)
            OmcKit::detail::EndResume(s_search.outcome);
          else if (end.ResumeQueue())
            RetryLine(end);
          return;
        }
      }
      if (driver >= OmcKit::DriverState::Choosing && driver <= OmcKit::DriverState::Playing)
      {
        s_pool.Connected();
        if (!s_pool.HandedOff())  // the fork reported Busy at its atomic handoff
          return;
      }
    }
  }
#if OMC_KIT_V4
  if (s_search.native_group && OmcKit::InMatch() && Match())
  {
    // Native can still report a terminal relay or transport failure. Never
    // consume a second handoff or present a second notice for that failure.
    yg_match_event event{};
    omc_link unexpected{};
    const int kind = Match()->next(&event, &unexpected);
    if (kind == YG_MATCH_FAILED)
    {
      // roomClosed can follow a void while the driver still owns the game.
      // Preserve its machine code across driver cleanup and the menu wait.
      if (s_search.group_wait && s_search.mode != QUEUE)
      {
        char status[8192]{};
        const int n = Match()->status(status, sizeof status);
        s_search.room_closed = n > 0 && size_t(n) < sizeof status &&
                               TopString(status, "code") == "room_closed";
      }
      // A terminal socket failure has no next offer. Let the BO room
      // resume its own roster and retry the mirror after the driver ends.
      s_search.room_owner.reset();
      OmcKit::detail::GroupTransportLost();
    }
    else if (kind == YG_MATCH_STATUS && s_search.group_wait && s_search.mode != QUEUE &&
             !std::strcmp(event.phase, "room"))
    {
      // Native retired this private game's mesh and is recovering the same
      // seat. End the old driver, keeping Find even if HELLO was still running.
      if (!s_search.room_owner)
        s_search.room_owner = std::exchange(s_search.race, std::nullopt);
      OmcKit::detail::GroupTransportLost();
    }
    if (unexpected.done)
      unexpected.done(unexpected.ctx);
  }
#endif
  if (OmcKit::InMatch())
  {
    s_generation.StopRetry();
    if (Searching())
    {
      s_pending_generation = 0;
      Reset();  // a direct-code match took over
    }
    if (s_search.outcome.result != OMC_NONE)
      ClearResult();
    s_state = OmcKit::State() == OmcKit::DriverState::Playing ? SearchState::Playing :
                                                              SearchState::Linking;
    return;
  }
  if (s_state == SearchState::Linking || s_state == SearchState::Playing)
  {
    const auto end = OmcKit::detail::MatchEnd();
    // Keep the old attempt intact and do not consume a ready replacement
    // until the CPU has ended rollback and observed the guest's menu.
    if (end.waiting_for_menu && GameRunning() && DriverReady())
      return;
    s_search.native_group = false;
    if (s_search.room_owner)
    {
      // Native keeps the socket and handles the verdict. Release the old
      // callbacks before taking a fresh grant, without sending another Find.
      s_queued = OmcKit::QueueAdmission();
      s_search.race = std::exchange(s_search.room_owner, std::nullopt);
      s_search.phase = "room";
      s_state = SearchState::Searching;
      ClearResult();
      return;
    }
    s_search.outcome = end.outcome;
    const bool played = end.phase == OmcKit::DriverState::Playing || s_state == SearchState::Playing;
    if (!s_search.paired && s_search.mode == QUEUE && end.ResumeQueue() && GameRunning() && DriverReady())
    {
      // Transition once per lost pairing. Release the old link before relisting
      // the joint seat or submitting the original native options again.
      s_search.retries = 0;
      s_state = SearchState::Searching;
      s_search.outcome = end.RetryNotice();
      if (s_pool.HandedOff())
      {
        OmcKit::QueueAdmission();
        const auto event = played ? s_pool.VoidMatch() : s_pool.PeerLeft();
        if (event == PoolEvent::Stopped)
        {
          s_state = SearchState::Ended;
          return OmcKit::detail::EndResume(s_search.outcome);
        }
      }
      else if (!SendFind(QUEUE, s_search.target))
        return;
      RetryLine(end);
      return;
    }
    if (s_pool.HandedOff())
      s_pool.End(!played);
    s_state = SearchState::Ended;
    if (s_search.outcome.result == OMC_NONE)
      s_search.outcome = {OMC_MATCH_ENDED, OmcKit::StatusLine(), {}, {}, "ended"};
#if OMC_KIT_CUP
    // Before the game took it over, only its search screen can say why the match didn't start.
    if (s_search.cup && s_search.race)
      OmcKit::Cup::Notice(s_search.generation, s_search.outcome.text, true);
#endif
    OmcKit::detail::EndResume(s_search.outcome);
    if (!s_search.outcome.text.empty())
      Say(s_search.outcome.text, true, end.outcome.result == OMC_NONE ?
          LibraryNotice(s_search.outcome.text) : NoticeLog::Text);
    return;
  }
  if (s_pool.Active() && Searching())
  {
    OmcKitPool::Go go;
    switch (s_pool.Poll(go))
    {
    case PoolEvent::Waiting:
      return;
    case PoolEvent::Released:
      s_state = SearchState::Searching;
      s_search.outcome = {OMC_PEER_LEFT, omc_left_text("quit"), {}, {}, "peer_left"};
      return;
    case PoolEvent::Busy:
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "busy"};
      OmcKit::detail::EndResume(s_search.outcome);
      return;
    case PoolEvent::Stopped:
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
      OmcKit::detail::EndResume(s_search.outcome);
      return;
    case PoolEvent::Committed:
      ClearResult();
      s_state = SearchState::Matched;
      return;
    case PoolEvent::Ready:
      s_state = SearchState::Linking;
#if OMC_KIT_V4
      if (!go.group)
#endif
        OmcKit::detail::ArmQueueArchive(QueueArchive());
      if (!(
#if OMC_KIT_V4
          go.group ? OmcKit::MatchedV4(*go.group, go.links, &s_queued, OmcKit::MatchSource::Queue) :
#endif
          OmcKit::Matched(go.ticket.data(), go.ticket.size(), &go.link, &s_queued, {},
                          OmcKit::MatchSource::Queue)))
      {
        s_pool.End(true);
        Fail("Couldn't start the match: this game can't play it.");
        return;
      }
      return;
    }
  }
  if (s_state == SearchState::Matched)
    return HandOver();
  if (!Searching() || s_search.signing_in)
    return;
  if (s_search.retry_at && (Clock::now() < *s_search.retry_at || !Attempt()))
    return;
  if (s_search.booting)
  {
    const auto waited = Clock::now() - s_search.since;
    const bool ready = DriverReady();
    if (AwaitingAccount() || (!ready && waited < HOLD) || (AwaitingApp() && waited < FP_WAIT))
      return;
    s_search.booting = false;
    if (!ready)
      return Fail("Couldn't start the search. The game wasn't ready in time.");
    if (!ChooseRoomSeat() || !SendFind(s_search.mode.c_str(), s_search.target))
      return;
  }
  const int event = Match()->next(&s_event, &s_link);
  // The phase may stay "room" throughout admission and a later collision.
  // Native can change status() without delivering another phase event.
  const bool creating = s_search.mode == "create_room";
  const bool returning = s_search.mode == "room" && TopString(s_search.target.c_str(), "room").size() > 4;
  const bool joining = s_search.mode == "room" && !returning;
  if (s_search.shared && (creating || returning || joining))
  {
    char status[8192]{};
    const int n = Match()->status(status, sizeof status);
    if (n > 0 && size_t(n) < sizeof status)
    {
      const auto alias = TopString(status, "room_code");
      const bool same_code = returning || alias == TopString(s_search.target.c_str(), creating ? "room_code" : "room");
      // Native withholds the creator's alias between reservation and welcome.
      // A wrong alias, a guest, or a ready match still needs the usual check.
      int welcomed = 0;
      const bool withheld = creating && alias.empty() && event != YG_MATCH_READY &&
                            yg_json_bool(status, "room_welcomed", &welcomed) && !welcomed;
      const auto id = TopString(status, "room");
      if (withheld && s_search.reserved_room.empty())
        s_search.reserved_room = id;
      const bool wrong_room = !s_search.reserved_room.empty() && !id.empty() && id != s_search.reserved_room;
      s_search.code_checked = s_search.code_checked || (same_code && !wrong_room);
      if (!s_search.code_checked && !withheld && event != YG_MATCH_FAILED && !id.empty())
      {
        // Another room, or a site that doesn't know codes. Never wait there for a stranger.
        SharedLog("private room: the answer doesn't name the code, left");
        Release();
        Match()->cancel();
        Fail({}, NoticeLog::AlreadyLogged);
        s_search.outcome.reason = "search_unavailable";
#if OMC_KIT_BRAWL_ONLINE
        if (creating)
          s_search.outcome.room_notice = OmcKit::PPOM::HostRefused;
#endif
        return;
      }
      if ((creating || s_search.group_wait) && !returning && s_search.hosted_room.empty() && !alias.empty() &&
          same_code && !wrong_room && event != YG_MATCH_FAILED)
        s_search.hosted_room = id;
      // A long-id return has no alias requirement. Only the matching ticket
      // confirms recovery, never the initial "room" phase or a refusal.
      if (returning && event != YG_MATCH_FAILED && TopString(status, "code").empty() &&
          TopString(status, "room") == TopString(s_search.target.c_str(), "room"))
        s_search.hosted_room = TopString(status, "room");
      int shared = 0;
      if (!s_search.code_shared_logged && same_code && yg_json_bool(status, "code_shared", &shared) && shared)
      {
        s_search.code_shared_logged = true;
        SharedLog("Another host has the same room code. Brawl Online room stays open.");
      }
    }
  }
  if (!Admitted(event))
    return;
  switch (event)
  {
  case YG_MATCH_STATUS:
  {
    // Signing in shows the browser's address and code. Keep those on screen only.
    if (!s_search.shared || !std::strcmp(s_event.phase, QUEUE) ||
        !std::strcmp(s_event.phase, "proposed") || !std::strcmp(s_event.phase, "room"))
      Log("status: %s", s_event.phase);
    // Native v3 reports a withdrawn offer or held room by returning to the queue.
    // This search stays live. Record the lost pairing before forwarding its retry notice.
    const bool requeued = s_search.mode == QUEUE && !std::strcmp(s_event.phase, QUEUE) &&
        (s_search.phase == "proposed" || s_search.phase == "room" ||
         s_search.phase == "connecting" || s_search.phase == "linking");
    // BO still shows training. Dispatch would turn a withdrawn proposal
    // into a red line even though neither party member has left.
    if (requeued && !s_search.paired && !s_search.cup)
      s_search.outcome = {OMC_PEER_LEFT, omc_left_text("quit"), {}, {}, "peer_left"};
    s_search.phase = s_event.phase;
#if OMC_KIT_V4
    if (s_search.phase == "matched" && Match()->take_omc1)
    {
      omc_config_v4 c{};
      omc_callbacks_v4 io{};
      c.struct_size = sizeof c;
      c.roster.struct_size = sizeof c.roster;
      io.struct_size = sizeof io;
      unsigned char minor = 0;
      const int taken = Match()->take_omc1(&c, &io, &minor);
      if (taken < 0)
        return Fail("Couldn’t open the match. Please try again.");
      if (taken == 1)
      {
        ClearResult();
        s_joining_room = false;
        if (s_search.shared &&
            (!s_search.group_wait || !SameGameName() ||
             !OmcKit::detail::SharedGroup(c, TopString(s_search.target.c_str(), "mode"),
                                         s_search.mode != QUEUE, s_search.signed_teams)))
        {
          if (io.done)
            io.done(io.ctx);
          return SharedUnavailable("bad_lobby");
        }
        if (s_search.paired)
          s_search.pair_tag = OmcKit::detail::PairTag(c);
        const auto source = s_search.group_wait ? OmcKit::MatchSource::GameGroup :
                            s_search.mode == QUEUE ? OmcKit::MatchSource::Queue :
                                                     OmcKit::MatchSource::Private;
        // Native may supply a placeholder for a guest. Never fill in a
        // hidden account name or replace the site's chosen display name.
        if (s_search.group_wait && (!s_search.automatic || s_search.selected_guest) &&
            !s_search.guest_name.empty() && (!c.name || !*c.name || !std::strcmp(c.name, "Player")))
          c.name = s_search.guest_name.c_str();
        if (!OmcKit::MatchedV4(c, io, &s_queued, source))
          return Fail("This game can’t start the group match.");
        if (s_search.group_wait && s_search.mode == QUEUE)
          SharedLog("shared 2v2: four seats linked");
        s_search.native_group = true;
        s_state = SearchState::Linking;
        s_search.journal.clear();
        return;
      }
    }
#endif
    if (s_search.phase == "idle" && s_search.mode == "invite")
    {
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
      return;
    }
    if (s_search.phase == "update_required")
    {
      Failed();
      Match()->cancel();
      return;
    }
    s_search.since = Clock::now();
    const bool signing_in = s_search.phase == "signing_in";
    if (signing_in)
      s_join_at = Clock::now();  // the wait starts once the player has signed in
    if (s_joining_room)
    {
      char status[2048];
      const int n = Match()->status(status, sizeof status);
      const bool preparing =
          n > 0 && size_t(n) <= sizeof status && std::string(status, size_t(n)).find("\"preparing\":true") != std::string::npos;
      if (preparing != s_room_preparing)
        Log("join: %s", preparing ? "a friend is still getting the game; the room waits" : "the friend is done preparing");
      if (preparing || s_room_preparing)
        s_join_at = Clock::now();
      s_room_preparing = preparing;
    }
    if (s_event.text[0] && (!s_search.shared || s_search.admitted))
    {
      if (s_search.shared && requeued)
        Say("Couldn't reach the other player. Searching again...", false);
      else if (!s_search.shared || s_search.phase != QUEUE)
        Say(s_event.text, signing_in, LibraryNotice(s_event.text));
    }
    break;
  }
  case YG_MATCH_READY:
    if (s_search.group_wait)
    {
      Release();
      return SharedUnavailable("bad_lobby");
    }
    ClearResult();
    Log("match found");
    s_state = SearchState::Matched;
    s_joining_room = false;
    s_said_getting_ready = false;
    s_search.since = Clock::now();
#if OMC_KIT_CUP
    if (s_search.cup)
      OmcKit::Cup::Notice(s_search.generation, s_search.cup_line = "Opponent found. Starting the match...", false);
#endif
    if (!GameRunning())
      Say("Match found: start the game within 60 seconds to play it.", true);
    HandOver();
    break;
  case YG_MATCH_FAILED:
    if (!s_search.shared)
      Log("search failed (phase %s)", s_event.phase);
    Failed();
    break;
  default:
    // next() need not retain the last status in s_event on an empty poll.
    if (s_search.mode == QUEUE &&
        (s_search.phase.empty() || s_search.phase == QUEUE || s_search.phase == "waiting" ||
         s_search.phase == "searching" || s_search.phase == "queued") &&
        Clock::now() - s_search.since >= QUEUE_WAIT)
    {
      Match()->cancel();
      if (s_search.shared && !s_search.admitted)
        return SharedUnavailable("offline");
      return Retry("The queue didn't respond within 60 seconds.");
    }
    if (s_joining_room && !s_room_preparing && s_search.phase != "signing_in" &&
        s_search.phase != "connecting" && s_search.phase != "linking" &&
        Clock::now() - s_join_at >= ROOM_WAIT)
    {
      Match()->cancel();
      Log("join: nobody answered in that room in %d s (phase %s)", int(ROOM_WAIT.count()), s_search.phase.c_str());
      // In the room with nobody there, or never in it (YouGame didn't answer the room search).
      Fail(s_search.phase == "room" ?
              "Nobody was in that room after 60 seconds. Check the code with the other player, or "
              "have them open their room again." :
              "YouGame didn't open that room within 60 seconds. Check your connection and try again.");
    }
    break;
  }
}

void Cancel()
{
  // A cancel also retires an unclaimed generation waiting for a retry.
  s_pending_generation = 0;
  s_generation.StopRetry();
  s_generation.tried = true;
  if (OmcKit::detail::PendingResume())
  {
    if (s_pool.HandedOff() && OmcKit::detail::MatchEnd().phase == OmcKit::DriverState::Playing)
      s_pool.End(false);
    OmcKit::QueueAdmission();  // release the finished ticket without submitting another
  }
  else if (!Searching())
    return;
  const bool game_search = GameShowsSearch();  // Reset clears the search owner.
  Reset();
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
  Log("stopped by the player");
  if (!game_search)
    Say("Stopped searching.", false);
}

bool SendFeedback()
{
#if OMC_KIT_YG_CLIENT
  if (s_quitting || OmcKit::Watching())
    return false;
  StartClient();
  std::string draft;
#if OMC_KIT_FEEDBACK_MATCH
  yg_set_feedback_match(nullptr);  // no match, or a value that doesn't fit: never an older one
#endif
  if (const auto last = OmcKit::detail::Played(); last.at)
  {
    // A build label comes from the other computer. Keep it short, plain and on one line.
    const auto label = [](std::string_view build) {
      std::string out;
      for (const unsigned char c : build)
        if (out.size() < 64 && (std::isalnum(c) || std::strchr(" ._+-():", c)) && c && c < 127)
          out += static_cast<char>(c);
      return out.empty() ? std::string("unknown") : out;
    };
    char when[32]{};
    const std::time_t at = last.at;
    if (const std::tm* utc = std::gmtime(&at))
      std::strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", utc);
    draft = "\n\nMy game: " + label(OmcKit::Build()) + "\nOpponent's game: " + label(last.peer_build) +
            "\nMatch: " + when;
#if OMC_KIT_FEEDBACK_MATCH
    // The same as fields YouGame can read. Never a room: a private room's id is also the code to get in.
    // A build is the game's name, then maybe a version: "BO 0.2.65", "orca 0.9.134".
    const auto split = [&label](std::string_view build) {
      const auto space = build.find(' ');
      std::string name;
      for (const unsigned char c : build.substr(0, space))
        name += static_cast<char>(std::tolower(c));
      if (name == "bo")
        name = "brawl-online";
      std::pair<std::string, std::string> game;
      // yougame.h's rule for a client. Our own words for "no name" are none either.
      if (!name.empty() && name.size() <= 32 && name != "unknown" &&
          name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == name.npos)
        game.first = name;
      if (!game.first.empty() && space != build.npos && space + 1 < build.size())
        game.second = label(build.substr(space + 1));
      return game;
    };
    const auto given = [](const std::string& text) { return text.empty() ? nullptr : text.c_str(); };
    const std::string build = OmcKit::Build();
    const auto mine = split(build), theirs = split(last.peer_build);
    yg_feedback_match match{};
    match.client = given(mine.first);
    match.client_version = given(mine.second);
    match.opponent_client = given(theirs.first);
    match.opponent_version = given(theirs.second);
    match.match_at = when;
    yg_set_feedback_match(&match);
#endif
  }
  const auto answer = +[](void*, const yg_result* result) {
    // YouGame's own line first: one form a minute, or open YouGame to send it.
    if (result && result->feedback.player_message && *result->feedback.player_message)
      Say(result->feedback.player_message, true, NoticeLog::AlreadyLogged);
    else if (!result || !result->ok)
      Say("Couldn't open the feedback form. Try again in a moment.", true);
  };
  if (yg_open_feedback(YG_FEEDBACK_BUG, draft.c_str(), answer, nullptr) > 0)
    return true;
  Say("Couldn't open the feedback form. Try again in a moment.", true);
#endif
  return false;
}

void Receipt(void*, const uint8_t* bytes, size_t len)
{
  if (Match())
    Match()->receipt(bytes, len);
}

bool AppPad(int seat, GCPadStatus* out)
{
  if (OmcKit::Watching())
    return false;
#if OMC_KIT_BRAWL_ONLINE
  // Controller configuration and offline games must never start a Native host.
  if (!s_online_requested)
    return false;
#if OMC_KIT_YG_CLIENT
  if (!s_client)
    return false;
#endif
#else
  StartClient();
#endif
  yg_pad pad;
  // The library keeps the app's last line: a seat stays until a line leaves it out (the pad left),
  // so there is no timeout to neutral here.
  if (!out || seat < 0 || seat >= YG_PAD_SEATS || yg_pads_latest(seat, &pad, nullptr) != 1)
    return false;
  *out = MapAppPad(pad);
  return true;
}
}  // namespace OmcKitFind

namespace OmcKitPool
{
bool OtherVersion(uint64_t generation)
{
  return generation && OmcKitFind::s_other_version == generation;
}

bool Pending(uint64_t generation)
{
  using namespace OmcKitFind;
  if (!generation)
    return false;
  if (s_seen_generation == generation)
    return s_pending_generation == generation;

  // A DNS failure can beat the first 16 ms UI tick. Give that tick a
  // bounded chance to decide. Never hide an error behind a stalled UI.
  static thread_local uint64_t first_seen = 0;
  static thread_local Clock::time_point until;
  if (first_seen != generation)
  {
    first_seen = generation;
    until = Clock::now() + std::chrono::milliseconds(250);
  }
  return Clock::now() < until;
}

void Search(uint64_t generation, CheckGeneration still_here, CheckGeneration leave,
            const char* target_json)
{
  using namespace OmcKitFind;
  if (s_search.race && s_state != SearchState::Ended && s_search.race->generation != generation)
    LostRace();
  if (generation != s_generation.id)
  {
    s_generation = {.id = generation, .since = Clock::now()};
    s_pending_generation = 0;
  }
  if (!generation || Searching() || s_pool.Locked())
    return;
  const bool in_match = OmcKit::InMatch();
  if (in_match && s_search.race)
    return;  // default order keeps the wait through HELLO
  if (!still_here || !leave || !OmcKit::HasDriver() || in_match || !still_here(generation))
  {
    s_pending_generation = 0;
    s_seen_generation = generation;
    s_generation.StopRetry();
    return;
  }
  StartClient();
  if (s_generation.tried)
  {
    if (!s_generation.refused)
      return;
    // A broker can disappear during a long explicit wait. Keep the
    // retry, but stop hiding the game's own connection error immediately.
    const auto access = SharedAccess();
    if (access.route == Route::NoBroker || access.route == Route::OldLibrary)
    {
      s_pending_generation = 0;
      return;
    }
    const auto now = Clock::now();
    if (now < s_generation.hold_until || access.route == Route::Pending)
      return;
    const bool due = s_generation.retry_at && now >= *s_generation.retry_at;
    if (!due && access == *s_generation.refused)
      return;
  }
#if OMC_KIT_YG_POOL
  if (!s_pool.Installed())
    InstallYouGame();
  if (s_pool.Locked())
    return;  // previous seat being recovered
#endif
  const char* find_mode = QUEUE;
  const bool shared = SharedOptions(target_json, find_mode);
  const bool cup = target_json && TopString(target_json, "mode") == "cup";
  s_pending_generation = shared && s_generation.can_hide_error ? generation : 0;
  s_seen_generation = generation;
  // Leave the current game wait untouched while the SDK resolves a cold
  // hello. Do not repeatedly Reset the previous outcome during this wait.
  if (shared && (cup || !s_pool.Installed()) && SharedAccess().route == Route::Pending)
    return;
  s_generation.tried = true;
  s_generation.StopRetry();
  if (cup && !shared)
  {
    s_pending_generation = 0;
#if OMC_KIT_CUP
    // Never on into another search. Without the library's cup calls only an update helps.
    OmcKit::Cup::Notice(generation, CupText(CupAvailable() ? "cup_unknown" : "update_required"), true);
#endif
    return;
  }
#if OMC_KIT_BRAWL_ONLINE
  if (!shared)
    return;  // a malformed private target must never fall through to ordinary Find
#endif
  if (!StartFind(find_mode, target_json, shared))
  {
    if (s_generation.tried && !s_generation.retry_at)
      s_pending_generation = 0;
    return;
  }
  s_search.race = Race{generation, std::move(still_here), std::move(leave)};
  s_search.generation = generation;
#if OMC_KIT_POOL_FIRST
  if (shared && s_pool.Active() && TopString(target_json, "own_mm") != "brawlonline")
  {
    s_pool.Follow({});  // a registered member already owns the listing
    s_search.pool_first = true;
    ClaimRace();
    return;
  }
#endif
  if (s_pool.Active())
    s_pool.Follow({.still_here = [] { return s_search.race && s_search.race->Waiting(); },
                   .leave = ClaimRace});
}

bool Install(Service& service, DualSearch dual)
{
  using namespace OmcKitFind;
  StartClient();  // Load may reopen a saved alias before the first Poll
  if (Searching() || OmcKit::InMatch() || !s_pool.Install(service, std::move(dual)))
    return false;
  if (s_pool.Locked())
  {
    s_queued = s_pool.Held().admission;
    s_search = {};
    s_search.mode = QUEUE;
    s_state = SearchState::Searching;
  }
  return true;
}

void Busy()
{
  using namespace OmcKitFind;
  s_pending_generation = 0;
  s_generation.StopRetry();
#if OMC_KIT_POOL_FIRST
  if (s_search.pool_first)
  {
    if ((Searching() || s_state == SearchState::Linking) &&
        OmcKit::State() != OmcKit::DriverState::Playing)
      LostRace();
    return;
  }
#endif
  if (s_pool.HandedOff() || (s_search.race && s_state == SearchState::Linking))
    return DidntStart();
  if ((!s_pool.Active() && !s_search.race) || !Searching())
    return;
  if (s_search.race)
    return LostRace();
  Reset(true);
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "busy"};
}

void DidntStart()
{
  using namespace OmcKitFind;
#if OMC_KIT_POOL_FIRST
  if (s_search.pool_first && (s_state == SearchState::Linking || s_state == SearchState::Matched))
    return Busy();
#endif
  if (s_search.race && (s_state == SearchState::Linking || s_state == SearchState::Matched) &&
      OmcKit::State() != OmcKit::DriverState::Playing)
    return LostRace();
  if (!s_pool.Active() || !s_pool.Locked() || s_state == SearchState::Playing ||
      OmcKit::State() == OmcKit::DriverState::Playing)
    return;
  if (s_pool.HandedOff() && OmcKit::InMatch())
    OmcKit::Leave();
  Reset();
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "didnt-start"};
}
}  // namespace OmcKitPool
