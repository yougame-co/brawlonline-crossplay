// The YouGame app's GameCube adapter in a Dolphin fork. Only InputCommon/GCAdapter.cpp includes this
// whole; the file that calls yg_init calls UseApp() just before it.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A game the app starts may not open a USB device itself (the app's sandbox on Windows), and only one
// program can have the adapter open. The app has it open and shares each raw report
// (yg_adapter_latest), so GCAdapter.cpp reads those in place of its USB transfer and everything after
// the read stays Dolphin's. Exactly one program reads the adapter: once the app shares it, this game
// never opens it. Started alone, or by an app that shares none, the game opens it as before.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <type_traits>

struct GCPadStatus;

namespace YouGameAdapter
{
// Installed by Dolphin's pad manager. A private mapping never changes the SI device type.
struct FirstPad
{
  bool (*choose)();  // scanning thread, only when free to change controllers
  GCPadStatus (*read)();
  void (*suspend)() = nullptr;  // discard any outstanding comparison and held inputs
};
inline std::atomic<const FirstPad*> s_first_pad{nullptr};

constexpr int REPORT_SIZE = 37;

// What a game says of its match. A plain bool does too: true is Running.
enum class Match
{
  None,
  Running,
  Picking,  // the players choose; no match yet
};

// yg_adapter_latest and yg_adapter_rumble, by pointer: InputCommon is linked before the library.
struct Calls
{
  int (*latest)(unsigned char* report, uint64_t* reports) = nullptr;
  int (*rumble)(const unsigned char* on) = nullptr;
  Match (*match)() = nullptr;
  const std::atomic<bool>* match_locked = nullptr;
};
inline std::atomic<const Calls*> s_calls{nullptr};

// Any thread, once, before yg_init:
//   YouGameAdapter::UseApp<yg_adapter_latest, yg_adapter_rumble, InMatch>();
// InMatch: the game's own word on its match (a Match, or a bool), for the matches
// Core::WantsDeterminism() doesn't know (it is Dolphin's netplay and movies only). Called on the
// scanning thread, so it may take a lock.
template <int (*Latest)(unsigned char*, uint64_t*), int (*Rumble)(const unsigned char*),
          auto InMatch = nullptr, const std::atomic<bool>* MatchLocked = nullptr>
void UseApp()
{
  static constexpr Calls calls{Latest, Rumble, [] {
    if constexpr (std::is_null_pointer_v<decltype(InMatch)>)
      return Match::None;
    else
      return static_cast<Match>(InMatch());
  }, MatchLocked};
  s_calls.store(&calls, std::memory_order_release);
}

// The app started this game and hands it the adapter. Not in an Orca session: there the app sends the
// adapter's controllers as "controllers" messages, and one controller must never count twice.
inline bool AppLaunch()
{
  static const bool app = [] {
    const char* const stdio = std::getenv("YOUGAME_STDIO");
    const char* const orca = std::getenv("ORCA_SESSION");
    return stdio && !std::strcmp(stdio, "1") && !(orca && *orca && std::strcmp(orca, "0"));
  }();
  return app;
}

// 1 a live report, 0 the app has the adapter but nothing to read, -1 the app shares none.
inline int Latest(unsigned char* report, uint64_t* reports)
{
  const Calls* const calls = AppLaunch() ? s_calls.load(std::memory_order_acquire) : nullptr;
  return calls ? calls->latest(report, reports) : -1;
}

// In a match the emulated ports stay what they were when it began: another device in one, or one that
// says it is empty, changes this player's machine and not the other's, and the games drift apart. A
// controller pulled out is at rest, and plays on when it is back. While the players pick, a port may
// still get a controller (without one nobody could pick), but it never loses one.
// One value, so a port's word can't be written over by one from just before the match:
// bits 0 to 3, what the game last saw in each port, and which of the two is on.
constexpr unsigned PORTS_PICKING = 0x10, PORTS_RUNNING = 0x20;
// Publish the source with the connection and lock. Switching back from a real controller
// needs a centered origin once, even if the adapter had a trigger held at connection.
constexpr unsigned PORT_MAPPED = 0x40, PORT_RECENTER = 0x80;
inline std::atomic<unsigned> s_ports{0};
inline const FirstPad* MappedPad(int port)
{
  return port == 0 && (s_ports.load() & PORT_MAPPED) ? s_first_pad.load() : nullptr;
}
inline std::atomic<bool> s_ports_fixed{false};  // PORTS_RUNNING, for Ports::Update's caller

// A game's own online matches. Called on the SI thread too: atomic reads only.
inline std::atomic<bool (*)()> s_own_match{nullptr};
inline void SetOwnMatch(bool (*in_match)())
{
  s_own_match.store(in_match, std::memory_order_release);
}

// The scan can lag a match start. Never call Calls::match on the SI thread:
// that callback may take the kit lock while its owner waits for the CPU.
inline bool FirstPadLocked(bool deterministic)
{
  if (deterministic || (s_ports.load() & PORTS_RUNNING))
    return true;
  const auto* calls = s_calls.load(std::memory_order_acquire);
  if (calls && calls->match_locked && calls->match_locked->load())
    return true;
  const auto own = s_own_match.load(std::memory_order_acquire);
  return own && own();
}

// Scanning thread, each pass. connected(port) -> bool: a controller is there now.
template <typename Connected>
void LookForMatch(Connected connected, bool automatic = false, bool deterministic = false)
{
  const Calls* const calls = s_calls.load(std::memory_order_acquire);
  bool (*const own)() = s_own_match.load(std::memory_order_acquire);
  Match match = calls && calls->match ? calls->match() : Match::None;
  if (own && own())
    match = Match::Running;
  unsigned there = 0;  // plugged in just now: the game may not have asked yet
  for (int port = 0; port < 4; ++port)
    there |= connected(port) ? 1u << port : 0u;
  const FirstPad* const pad = s_first_pad.load();
  const bool locked = match == Match::Running || deterministic;
  const bool eligible = automatic && pad && !locked && !(there & 1);
  if (!eligible && pad && pad->suspend)
    pad->suspend();
  const bool mapped = eligible && pad->choose();
  unsigned was = s_ports.load(), is;
  do
  {
    is = was & 0xf;
    if (pad && (locked ? bool(was & PORT_MAPPED) : mapped))
    {
      is |= 1 | PORT_MAPPED;
      is |= (was & PORT_MAPPED) ? (was & PORT_RECENTER) : PORT_RECENTER;
    }
    if (match == Match::Picking)
      is |= there | PORTS_PICKING;
    else if (match == Match::Running)
      is |= (was & PORTS_RUNNING ? 0u : there) | PORTS_RUNNING;
  } while (!s_ports.compare_exchange_weak(was, is));
  s_ports_fixed = match == Match::Running;
}

// What the emulated port says. now: a controller is there now.
inline bool PortConnected(int port, bool now)
{
  const unsigned bit = 1u << port;
  unsigned was = s_ports.load();
  for (;;)
  {
    unsigned is = was;
    if (!(was & PORTS_RUNNING))
    {
      if (now)
        is |= bit;
      else if (!(was & PORTS_PICKING))
        is &= ~bit;
    }
    if (is == was || s_ports.compare_exchange_weak(was, is))
      return (is & bit) != 0;
  }
}

// The game has a controller in this port that it must not lose now, there or not.
inline bool PortHeld(int port)
{
  const unsigned ports = s_ports.load();
  return (ports & (PORTS_PICKING | PORTS_RUNNING)) && (ports & (1u << port));
}

enum class Reader
{
  Game,  // this game opens the adapter, as Dolphin does
  Wait,  // just started by the app: its word is still coming
  App,   // the app has it, for the rest of the run
};

inline Reader WhoReads(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
{
  // The app says so within moments of the start; one that doesn't know this says nothing.
  constexpr auto WORD_FROM_APP = std::chrono::seconds(3);
  static std::atomic<bool> s_app{false};
  static const auto s_first = now;
  if (!AppLaunch())
    return Reader::Game;
  if (s_app.load() || Latest(nullptr, nullptr) >= 0)
  {
    s_app.store(true);
    return Reader::App;
  }
  return now - s_first < WORD_FROM_APP ? Reader::Wait : Reader::Game;
}

// Read thread: the next report, waited for as a USB read is. False: none within the timeout, or the
// adapter is not there now.
inline bool Read(unsigned char* report, std::chrono::milliseconds timeout)
{
  static uint64_t s_read = 0;
  const auto until = std::chrono::steady_clock::now() + timeout;
  for (;;)
  {
    uint64_t reports = 0;
    const int live = Latest(report, &reports);
    if (live == 1 && reports != s_read)
    {
      s_read = reports;
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (live != 1 || std::chrono::steady_clock::now() >= until)
      return false;
  }
}

// `payload` is the adapter's own rumble command: 0x11, then each port's motor.
inline void Rumble(const unsigned char* payload)
{
  const Calls* const calls = s_calls.load(std::memory_order_acquire);
  if (calls && calls->rumble)
    calls->rumble(payload + 1);
}

// The app sets the ports before the start, from what it saw then. An adapter it had not opened yet, or
// one plugged in later, has its controllers on ports that read something else. So once a controller is
// on the app's adapter, every port reads the adapter (what the app itself sets when it sees one), and
// each gets its earlier setting back when the adapter has been without a controller for a while. A
// port the player changes in between keeps the player's setting. Scanning thread only.
//   get(port) -> int, set(port, int): the player's own setting. locked: a match is running, where
//   another device in a port would change the emulated machine.
class Ports
{
public:
  template <typename Get, typename Set>
  void Update(bool controller, bool locked, int adapter, Get get, Set set,
              std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
  {
    constexpr auto GONE = std::chrono::seconds(3);
    if (controller)
      m_seen = now;
    if (locked)
      return;
    if (controller && !m_taken)
    {
      m_taken = true;
      for (int port = 0; port < 4; ++port)
      {
        const int device = get(port);
        if (device == adapter)
          continue;
        m_before[port] = device;
        set(port, adapter);
      }
    }
    else if (!controller && m_taken && now - m_seen >= GONE && !(s_ports.load() & PORTS_PICKING))
    {
      GiveBack(adapter, get, set);
    }
  }

  template <typename Get, typename Set>
  void GiveBack(int adapter, Get get, Set set)
  {
    for (int port = 0; port < 4; ++port)
    {
      if (m_before[port] && get(port) == adapter)
        set(port, *m_before[port]);
      m_before[port].reset();
    }
    m_taken = false;
  }

private:
  std::array<std::optional<int>, 4> m_before;
  bool m_taken = false;
  std::chrono::steady_clock::time_point m_seen{};
};
}  // namespace YouGameAdapter
