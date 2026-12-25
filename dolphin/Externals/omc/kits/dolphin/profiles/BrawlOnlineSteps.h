// Ranked's BS1 snapshots on OMC0 SELECT. The ordinary P+ proposal remains the commit.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "BrawlOnline/Rollback/GameplaySession.h"

namespace OmcKit::PPOM
{
// Project+ ranked ruleset, in server order. Later games use *all* nine.
inline constexpr std::array<uint8_t, 5> Starters{9, 33, 1, 46, 4};
inline constexpr std::array<uint8_t, 9> Stages{35, 31, 12, 45, 9, 33, 1, 46, 4};

struct Step
{
  uint8_t game = 0, port = 0, fighter = 0xff, costume = 0, css = 0xff;
  uint16_t ping = 0xffff;
  uint8_t answer = 0, stage = 0xff;
  std::vector<uint8_t> actions;

  std::vector<uint8_t> Bytes() const
  {
    std::vector<uint8_t> bytes{0x42, 0x53, 1, game, port, fighter, costume, css,
                               uint8_t(ping >> 8), uint8_t(ping), answer, stage,
                               uint8_t(actions.size())};
    bytes.insert(bytes.end(), actions.begin(), actions.end());
    return bytes;
  }

  // Repeated SELECTs can arrive out of order. A lock is final. Keep a valid
  // prefix when another snapshot is truncated, stale or changes a decision.
  bool Accept(std::span<const uint8_t> b, uint8_t number, uint8_t sender,
              bool (*valid)(uint8_t))
  {
    if (b.size() < 13 || b[0] != 0x42 || b[1] != 0x53 || b[2] != 1 || !number ||
        b[3] != number || b[4] != sender || sender > 1 || b[12] > 2 ||
        b.size() != 13u + b[12] || (b[5] != 0xff && !valid(b[5])))
      return false;
    const uint16_t ms = uint16_t(b[8] << 8 | b[9]);
    const auto legal = [](uint8_t s) {
      return std::find(Stages.begin(), Stages.end(), s) != Stages.end();
    };
    if ((ms != 0xffff && (ms > 9999 || number != 1)) || b[10] > 2 ||
        (b[10] && ms == 0xffff) || (b[11] != 0xff && !legal(b[11])) ||
        !std::all_of(b.begin() + 13, b.end(), legal) ||
        (fighter != 0xff && (b[5] != fighter || b[6] != costume || b[7] != css)) ||
        (ping != 0xffff && ms != ping) || (answer && b[10] != answer) ||
        (stage != 0xff && b[11] != stage) || b[12] < actions.size() ||
        !std::equal(actions.begin(), actions.end(), b.begin() + 13))
      return false;
    *this = {number, sender, b[5], b[6], b[7], ms, b[10], b[11], {b.begin() + 13, b.end()}};
    return true;
  }
};

// Both the driver frame callback and GP_FETCH_STEP run on the emulated CPU.
// Keep these snapshots off the IO thread and out of BO's native session.
struct Steps
{
  using Clock = std::chrono::steady_clock;
  Step mine, peer;
  Gprb::Session::LockIn lock;
  Clock::time_point since;
  double median_ms = -1;
  uint32_t samples = 0;
  bool begun = false, can_lock = false, restart = false;
  uint8_t previous_stage = 0xff, previous_winner = 0xff, previous_peer = 0xff;

  void Begin(uint8_t game, uint8_t port, uint8_t winner = 0xff, uint8_t stage = 0xff,
             bool desync = false)
  {
    previous_peer = peer.fighter;
    previous_stage = stage;
    previous_winner = winner;
    restart = desync;
    mine = {};
    mine.game = game;
    mine.port = port;
    peer = {};
    begun = can_lock = false;
    since = Clock::now();
    // A draw keeps both characters. A restart waits for START with those
    // same characters. Otherwise a new lock must come from this game's CSS.
    if (winner == 0xfe && !desync)
      Lock(lock);
    else if (!desync)
      lock = {};
  }

  void Lock(const Gprb::Session::LockIn& choice)
  {
    if (!restart)
      lock = choice;
    lock.game = mine.game;
    lock.ready = true;
    mine.fighter = lock.char_kind;
    mine.css = lock.css;
    mine.costume = lock.costume;
  }

  bool TimedOut() const
  {
    return !peer.game && Clock::now() - since >= std::chrono::seconds(15);
  }
};
inline thread_local Steps steps;
}  // namespace OmcKit::PPOM
