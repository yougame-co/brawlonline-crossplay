// Signed Direct for the YouGame test card. The site owns the local code.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnlineSearch.h"

#include <atomic>
#include <mutex>
#include <string_view>
#include <utility>

namespace OmcKit::PPOM
{
// Only a fresh, signed app hello can authorize a Direct search.
inline std::atomic<uint64_t> app_direct_offer{0};
inline std::atomic<bool> app_direct_signed_out{false};

inline const char* DirectUnavailable()
{
  return app_direct_signed_out.load() ? "Sign in to the YouGame app to play Direct." :
                                        "Direct isn't available right now. Try again.";
}

// The keypad has already normalized the peer. Reject anything outside its
// alphabet before copying it to JSON. Never use the card's random guest code
// to identify the app player, even if it happens to match the peer.
inline SharedTarget AppDirectTarget(uint64_t generation, const std::string& peer, unsigned source = 0)
{
  const auto hash = peer.find('#');
  if (!generation || source > 2 || !YOUGAME_DIRECT || hash < 1 || hash > 4 ||
      (hash == 1 && peer.size() > 5) || peer.size() > 8 ||
      peer.size() <= hash + 1 || peer.size() > hash + 5 || peer[hash + 1] == '0' ||
      peer.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != hash ||
      peer.find_first_not_of("0123456789", hash + 1) != peer.npos)
    return {};

  // No parallel BO matchmaker, guest fallback, or implicit choice of
  // opponent game. Ambiguous codes must be resolved by the player.
  auto json = std::string(R"({"mode":"unranked","pool":"omc-0:pplus","ask_sign_in":false,"account":"auto","guest":false,"direct":")") +
              peer + R"("})";
  if (source)
  {
    json.pop_back();
    json += source == 1 ? R"(,"opponent_game":"yougame"})" : R"(,"opponent_game":"brawl-online"})";
  }
  return {generation, Online::Matchmaking::Mode::Direct, 2, peer, std::move(json)};
}

// Bind a queued request to the same hello as its issuer question. This
// field is internal and is stripped before Native receives the target.
inline SharedTarget OfferedDirectTarget(uint64_t generation, uint64_t offer, const std::string& peer,
                                        unsigned source = 0)
{
  auto target = AppDirectTarget(generation, peer, source);
  if (!offer || !target.generation)
    return {};
  target.target_json.pop_back();
  target.target_json += R"(,"bo_offer":")" + std::to_string(offer) + R"("})";
  return target;
}

// Only accept the exact internal request. In particular, a duplicate key,
// local connect_code, player_name or room must not change its meaning.
inline bool IsAppDirect(std::string_view json, const std::string& peer, uint64_t offer)
{
  for (unsigned source : {0u, 1u, 2u})
  {
    const auto target = OfferedDirectTarget(1, offer, peer, source);
    if (target.generation && target.target_json == json)
      return true;
  }
  return false;
}
// The game asks only on the Direct character screen. The SDK callback
// runs on Poll's thread. Never put this code in BO history or a room.
class AppDirectCode
{
public:
  std::string Read()
  {
    std::lock_guard guard(m_mutex);
    const auto offer = app_direct_offer.load();
    if (offer != m_offer)
    {
      m_code.clear();
      m_offer = offer;
      m_requested = offer != 0;
    }
    return m_code;
  }

  uint64_t TakeRequest()
  {
    std::lock_guard guard(m_mutex);
    return std::exchange(m_requested, false) && m_offer == app_direct_offer.load() ? m_offer : 0;
  }

  void Answer(uint64_t offer, const std::string& code)
  {
    std::lock_guard guard(m_mutex);
    if (offer == m_offer && offer == app_direct_offer.load() && AppDirectTarget(offer, code).generation)
      m_code = code;
  }

  void Clear()
  {
    std::lock_guard guard(m_mutex);
    m_offer = 0;
    m_requested = false;
    m_code.clear();
  }

private:
  std::mutex m_mutex;
  uint64_t m_offer = 0;
  bool m_requested = false;
  std::string m_code;
};
inline AppDirectCode app_direct_code;
}  // namespace OmcKit::PPOM
