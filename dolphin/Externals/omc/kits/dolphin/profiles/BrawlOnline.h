// BO's PPOM variant of brawl-pplus@0. Included by BrawlPPlus.cpp only in a BO build.
// The game's GameBridge keeps reading LOCAL and writing SESSION. No second network session.
// Copyright 2026 Dolphin Emulator Project, YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/User.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "OmcKitSession.h"
#include "OmcKitCup.h"
#include "BrawlOnlineSteps.h"

namespace OmcKit
{
class BrawlOnline final : public BrawlPPlus
{
public:
  std::string GuestName(std::string& account) const override
  {
    account = "Brawl Online";
    const auto& user = Online::Client::GetUser();
    return user.IsLoggedIn() ? user.GetUserInfo().display_name : std::string{};
  }

  BrawlOnline()
  {
    game_owned = true;
    kit_private_setup = true;
    replay_main_button_ = ReplayMainButton;
  }

  // PPOnline redirects boot to ONLINE with With Friends selected. Repeated A
  // opens the Direct keypad. Follow the fork's test_offline_versus_results.py
  // instead: Back, Up to Group, Group, Brawl. The normal VS setup follows.
  static u16 ReplayMainButton(u32 frame)
  {
    constexpr u16 up = 0x0008;
    constexpr std::array<u16, 4> buttons{PAD_BUTTON_B, up, PAD_BUTTON_A, PAD_BUTTON_A};
    constexpr u32 ready = 120, interval = 68, hold = 4;
    if (frame < ready)
      return 0;
    const u32 elapsed = frame - ready;
    const u32 step = elapsed / interval;
    return step < buttons.size() && elapsed % interval < hold ? buttons[step] : 0;
  }

#if OMC_KIT_BO_SKIP_FRAME
  void Configure(omc_drv_config* c) override
  {
    BrawlPPlus::Configure(c);
    c->clean = [](u8* pad) {
      // A typed Wii row must survive cleaning on both input paths. Keep
      // only canonical gfPadType words on links that negotiated this rule.
      const auto type = pad[PAD_TYPE];
      const bool wii = type >= 1 && type <= 3 && !pad[0x3c] && !pad[0x3d] && !pad[0x3e];
      omc_bpp0_clean(pad);
      if (wii && Kit::SkipNegotiated())
        pad[PAD_TYPE] = type;
    };
  }
#endif

  void Connected(const omc_session* session, bool from_queue) override
  {
    BrawlPPlus::Connected(session, from_queue);
    games_ = OmcKitMenu::Games::Single;
    session_ = session;
    desyncs_ = 0;
    runback_ = false;
#if OMC_KIT_BO_SKIP_FRAME
    skip_sent_ = false;
    can_skip_ = !from_queue && GameOwnsSetup() && omc_can_skip(session);
#endif
    ranked_ = false;
    PPOM::steps = {};
    lobby_ = {};
    lobby_.game = 1;
    lobby_.last_winner = 0xff;
  }

  const char* PauseRule() const override
  {
    return games_ == OmcKitMenu::Games::Open ? "0" : BrawlPPlus::PauseRule();
  }

#if OMC_KIT_BO_SKIP_FRAME
  void Restored(uint32_t frame) override
  {
    BrawlPPlus::Restored(frame);
    // No frame beyond a submitted cutoff runs. OMC cancelled the pending
    // action on this load. PPOM's quitBy and quitRunback roll back in RAM.
    skip_sent_ = false;
  }

  int Over(uint32_t frame, omc_result* result) override
  {
    // The ordinary detector owns Q, rollback of Q, and same-frame KO priority.
    const int over = BrawlPPlus::Over(frame, result);
    if (over || !can_skip_ || skip_sent_ || !AtQuitCutoff(frame) || !OpenGame())
      return over;

    // PPOM's pause handler samples only its pauser, including Wii remotes.
    // Its latch covers Q through Q+10 inclusive. Q is outside the seven-frame
    // prediction window. OMC will wait for the *last* inputs to become final.
    const auto base = Online::GameBridge::SessionAddress();
    const auto by = base && Online::GameBridge::SessionSize() > Online::GameBridge::SESSION_QUIT_RUNBACK ?
                        guest->U8(base + Online::GameBridge::SESSION_QUIT_BY) : 0;
    if ((by == 1 || by == 2) && QuitIsFinal())
    {
      SetPauser(static_cast<u8>(by - 1));
      skip_again_ = guest->U8(base + Online::GameBridge::SESSION_QUIT_RUNBACK) != 0;
      skip_sent_ = kit->SkipGame(frame, skip_again_);
    }
    if (!skip_sent_)
      can_skip_ = false;  // invalid PPOM or refused cutoff: take ordinary LEAVE
    return 0;
  }
#endif

  bool OpenGame() const
  {
    return GameOwnsSetup() && games_ == OmcKitMenu::Games::Open && GameSession::Active();
  }

  bool PendingSkip(const Guest&) override
  {
    if (!OpenGame())
      return false;
#if OMC_KIT_BO_SKIP_FRAME
    return can_skip_;
#else
    // Without that option BO's own grace period stays.
    return !QuitIsFinal(10);
#endif
  }

  bool Skipped(bool runback) override
  {
    if (!OpenGame())
      return false;
#if OMC_KIT_BO_SKIP_FRAME
    skip_sent_ = false;
#endif
    runback_ = runback;
    // Keep PPOM on the pause screen until the new SETUP is ready. Its
    // afterMatch then goes straight into the rematch without visiting CSS.
    lobby_.in_match = runback;
    return Advance(false);
  }

  void Ended(const char* how) override
  {
    BrawlPPlus::Ended(how);
    if (!GameSession::Active())
      PPOM::steps = {};
  }

  bool ConfigureGroup(omc_config_v4& c, omc_callbacks_v4& io) override
  {
    if (!BrawlPPlus::ConfigureGroup(c, io))
      return false;
    games_ = OmcKitMenu::Games::Single;
    session_ = nullptr;
    desyncs_ = 0;
    runback_ = false;
#if OMC_KIT_BO_SKIP_FRAME
    skip_sent_ = can_skip_ = false;
#endif
    ranked_ = false;
    PPOM::steps = {};
    lobby_ = {};
    lobby_.game = 1;
    return true;
  }

  std::any GroupLobby(const GroupStatus& group) const override
  {
    if (!RoomOrQueueGroup(group.roster) || group.local >= 4)
      return {};
    auto lobby = TwosLobby(group);
    for (u8 i = 0; i < 4; ++i)
    {
      if (group.peers[i].proposed)
        lobby.ready_ports |= 1u << i;
      std::array<u8, PICKS_BYTES> bytes{};
      if (kit->PeerPick(i, bytes.data(), bytes.size(), nullptr) == bytes.size())
      {
        const auto pick = DecodePicks(bytes);
        if (pick.ready)
        {
          lobby.players[i].char_kind = pick.character;
          lobby.players[i].costume = Colour(pick.character, pick.costume);
        }
      }
    }
    return lobby;
  }

  bool NextGame(omc_event_type end, const omc_result* r) override
  {
    if (!GameOwnsSetup() || games_ == OmcKitMenu::Games::Single || !GameSession::Active())
      return false;
#if OMC_KIT_BO_SKIP_FRAME
    // The driver's "between" note ("quit" or "restart") follows this
    // callback. Only the agreed action can set the new lobby here.
    if (end == OMC_SKIPPED)
      return !r && can_skip_ && skip_sent_ && Skipped(skip_again_);
#endif
    if (games_ == OmcKitMenu::Games::BestOfThree && end == OMC_DESYNC)
    {
      lobby_.desynced = true;
      if (++desyncs_ == 3)
      {
        lobby_.desync_cancelled = true;
        menu_setup = lobby_;
        detail::EndSet("cancel");
        return false;
      }
      return Advance(true);
    }
    if (end != OMC_RESULT || !r || r->n_ports != 2)
      return false;
    const auto& a = r->ports[0];
    const auto& b = r->ports[1];
    if (a.port > 1 || b.port > 1 || a.port == b.port ||
        !((a.placement == 1 && b.placement == 1) ||
          (a.placement == 1 && b.placement == 2) || (a.placement == 2 && b.placement == 1)))
      return false;
    const u8 winner = a.placement == b.placement ? 0xfe : a.placement == 1 ? a.port : b.port;
    if (games_ == OmcKitMenu::Games::Cup)
    {
      // A draw advances the local lock number only. The same loser
      // chooses again, or the host draws again if nobody has won yet.
      if (winner < 2)
      {
        lobby_.last_winner = winner;
        ++lobby_.session_wins[winner];
        lobby_.stage_pickers = 1u << (1 - winner);
        if (!Cup::CountWin(winner))
        {
          menu_setup = lobby_;
          return false;
        }
      }
      return Advance(false);
    }
    lobby_.last_winner = winner;
    if (winner < 2)
    {
      const bool clinch = ranked_ && lobby_.session_wins[winner] == 1;
      if (ranked_ && !detail::SetWin(winner, clinch))
      {
        // Never present a clinch that Native refused. End the link normally,
        // without inventing a draw, a loss or a set-abort.
        lobby_.last_winner = 0xff;
        menu_setup = lobby_;
        return false;
      }
      ++lobby_.session_wins[winner];
      if (clinch)
      {
        menu_setup = lobby_;
        return false;
      }
    }
    if (!ranked_)
      lobby_.stage_pickers = winner == 0 ? 2 : winner == 1 ? 1 : 3;
    return Advance(false);
  }

  size_t Picks(uint8_t* out, size_t cap) override
  {
    if (!GameOwnsSetup())
      return BrawlPPlus::Picks(out, cap);
    // A search lock, a previous game and a pending stage are never final.
    const auto state = GameSession::Read();
    if (!state || state->phase != OmcKitMenu::Phase::Connected)
      return 0;
    if (state->games == OmcKitMenu::Games::Cup && games_ != state->games)
    {
      const auto bracket = Cup::Read();
      if (!bracket.required || bracket.terminal)
        return 0;
      bracket.Restore(lobby_);
    }
    games_ = state->games;
    kit->SecondPick(GameSession::SecondPick(games_));
    if (runback_ && games_ == OmcKitMenu::Games::Open)
    {
      picked_ = last_pick_;
      pad_port_ = last_pad_;
      return BrawlPPlus::Picks(out, cap);
    }
    auto lock = Gprb::Session::GetLocalLock();
    const bool strikes = games_ == OmcKitMenu::Games::BestOfThree;
    ranked_ = strikes || games_ == OmcKitMenu::Games::Cup;  // no pause or quit chord
    if (strikes && !RankedPick(lock, state->host ? 0 : 1))
      return 0;
    const bool preview = !lock.ready || lock.game != lobby_.game;
    const bool picker = (games_ == OmcKitMenu::Games::Open || games_ == OmcKitMenu::Games::Cup) &&
                        lobby_.stage_pickers && (lobby_.stage_pickers & 1 ? state->host : !state->host);
    // The loser locks in the fighter first. Its stage select opens once the other player's pick is in.
    const bool stage_open = picker && !preview && state->group.roster.n_ports != 4 &&
                            lock.stage_pick == Gprb::Session::STAGE_PENDING;
    if (stage_open)
      lock.stage_pick = NO_STAGE;
    if ((preview && state->group.roster.n_ports != 4) || !ValidCharacter(lock.char_kind) ||
        (lock.stage_pick != NO_STAGE && !ValidStage(lock.stage_pick)))
      return 0;

    picked_ = {};
    picked_.ready = true;
    picked_.character = lock.char_kind;
    picked_.stage = lock.stage_pick;
    if (games_ == OmcKitMenu::Games::Open || games_ == OmcKitMenu::Games::Cup)
    {
      if (picker && picked_.stage == NO_STAGE && !stage_open)
        return 0;
      if (!picker)
        picked_.stage = NO_STAGE;
    }
    if (lock.costume & Gprb::PeerData::COSTUME_ALT_Z)
      picked_.costume = ALT_Z;
    else if (lock.costume & Gprb::PeerData::COSTUME_ALT_R)
      picked_.costume = ALT_R;
    else if (const auto files = CostumeFiles(*guest, lock.char_kind); lock.costume < files.size())
      picked_.costume = files[lock.costume];
    if (preview)
    {
      // OMC1 SELECT carries the same encoding as a proposal. Only the latter
      // commits a fighter. A search lock (game zero) is still just a coin.
      const auto bytes = EncodePicks(picked_, state->group.local);
      kit->SendPick(bytes.data(), bytes.size());
      picked_ = {};
      return 0;
    }
    if (stage_open)
    {
      // Another game may take no START before it has seen our fighter, and it forgets it with the link. So the
      // fighter goes ahead as a SELECT, never a proposal: the stage is still to come. The session drops
      // repeats, sends the newest one until the match is set up, and starts anew with each link.
      const auto bytes = EncodePicks(picked_, state->host ? 0 : 1);
      kit->SendPick(bytes.data(), bytes.size());
      picked_ = {};
      return 0;
    }
    if (lock.port_values[0] & 1)  // PPOM PV_TAG, PV_LAYOUT
      std::copy_n(lock.port_values.begin() + 12, picked_.layout.size(), picked_.layout.begin());
    pad_port_ = lock.local_pad < 4 ? lock.local_pad : 0;
#if OMC_KIT_BO_SKIP_FRAME
    if (can_skip_ && games_ == OmcKitMenu::Games::Open && lock.local_pad >= 4 && lock.local_pad < 8)
      pad_port_ = lock.local_pad;
#endif
    return BrawlPPlus::Picks(out, cap);
  }

  size_t Setup(const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len,
               uint8_t* out, size_t cap) override
  {
    if (GameOwnsSetup() && games_ == OmcKitMenu::Games::BestOfThree &&
        (!AgreedPick({mine, mine_len}, PPOM::steps.mine) ||
         !AgreedPick({theirs, theirs_len}, PPOM::steps.peer)))
    {
      detail::EndSet("cancel");
      return 0;
    }
    if (GameOwnsSetup() && (games_ == OmcKitMenu::Games::Open || games_ == OmcKitMenu::Games::Cup))
    {
      if (mine_len != PICKS_BYTES || theirs_len != PICKS_BYTES)
        return 0;
      std::array<u8, PICKS_BYTES> host;
      std::copy_n(mine, host.size(), host.begin());
      const auto picker = lobby_.stage_pickers;
      if (games_ == OmcKitMenu::Games::Cup)
      {
        const auto abstains = [](const uint8_t* pick) {
          return pick[PICK_STAGE] == 0xff && pick[PICK_STAGE + 1] == 0xff;
        };
        if ((!picker || picker == 2) && !abstains(mine))
          return 0;
        if ((!picker || picker == 1) && !abstains(theirs))
          return 0;
      }
      // Initial random stage. Thereafter use only the designated player's choice.
      const auto stage = runback_ ? last_stage_ :
                         !picker ? PPOM::Stages[std::random_device{}() % PPOM::Stages.size()] :
                         (picker & 1) ? DecodePicks({mine, mine_len}).stage :
                                        DecodePicks({theirs, theirs_len}).stage;
      if (!ValidStage(stage))
        return 0;
      host[PICK_STAGE] = 0;
      host[PICK_STAGE + 1] = static_cast<u8>(stage);
      return BrawlPPlus::Setup(host.data(), host.size(), theirs, theirs_len, out, cap);
    }
    return BrawlPPlus::Setup(mine, mine_len, theirs, theirs_len, out, cap);
  }

  int Load(const uint8_t* bytes, size_t len) override
  {
    if (!GameOwnsSetup())
      return BrawlPPlus::Load(bytes, len);
    // Multi-port local playback retains the ordinary replay path.
    const auto local = kit->LocalPorts();
    const auto group = kit->Group();
    const bool twos = group.roster.n_ports != 0;
    if (twos && (!RoomOrQueueGroup(group.roster) || group.local >= 4 || local != (1u << group.local)))
      return 1;
    if (!twos && local != 1 && local != 2)
      return local == 3 && !picked_.ready ? BrawlPPlus::Load(bytes, len) : 1;
    const auto& steps = PPOM::steps;
    if (!picked_.ready || BrawlPPlus::Load(bytes, len) || PlayedPorts(*next_) != (twos ? 15u : 3u) ||
        (games_ != OmcKitMenu::Games::Single && picked_.stage != NO_STAGE &&
         picked_.stage != StageKind(*next_)) ||
        (games_ == OmcKitMenu::Games::Cup && !lobby_.stage_pickers &&
         std::find(PPOM::Stages.begin(), PPOM::Stages.end(), StageKind(*next_)) == PPOM::Stages.end()) ||
        (games_ == OmcKitMenu::Games::BestOfThree &&
                    (steps.mine.game != lobby_.game || steps.mine.port != (local == 2) ||
                     next_->ports[steps.mine.port].character != steps.mine.fighter ||
                     next_->ports[steps.peer.port].character != steps.peer.fighter ||
                     StageKind(*next_) != steps.mine.stage || steps.mine.stage != steps.peer.stage)))
    {
      if (ranked_)
        detail::EndSet("cancel");
      return 1;
    }
#if OMC_KIT_BO_SKIP_FRAME
    if (can_skip_ && games_ == OmcKitMenu::Games::Open)
    {
      // Validate the agreed SETUP on both machines. A runback may change
      // the seed and game number, never the stage, fighters or controls.
      for (unsigned i = 0; i != 2; ++i)
      {
        auto& prev = previous_[i];
        const auto& seat = next_->ports[i];
        if (runback_ && (last_stage_ != StageKind(*next_) || prev.character != seat.character ||
                         prev.costume != seat.costume ||
                         !std::equal(prev.layout.begin(), prev.layout.end(), next_->pad_layout[i])))
          return 1;
        if (!runback_)
        {
          prev.character = seat.character;
          prev.costume = seat.costume;
          std::copy_n(next_->pad_layout[i], prev.layout.size(), prev.layout.begin());
        }
      }
    }
#endif
    if (twos)
    {
      if (bool(next_->init_block[INIT_TEAMS]) != (group.roster.ports[0].team_id != NO_TEAM))
        return 1;
      lobby_ = TwosLobby(group);
      lobby_.ready_ports = 15;
    }
    else
    {
      lobby_.desynced = lobby_.in_match = false;
      last_stage_ = static_cast<u8>(StageKind(*next_));
      if (games_ == OmcKitMenu::Games::Open)
      {
        last_pick_ = picked_;
        last_pick_.stage = last_stage_;
        last_pick_.costume = next_->ports[local == 1 ? 0 : 1].costume;
        last_pad_ = pad_port_;
        runback_ = false;
      }
      lobby_.active = lobby_.connected = true;
      lobby_.local_port = local == 1 ? 0 : 1;
      lobby_.num_players = 2;
    }
    auto lobby = lobby_;
    lobby.setup_ready = lobby.remote_ready = true;
    lobby.stage = static_cast<u16>(StageKind(*next_));
    for (int i = 0; i < lobby.num_players; ++i)
    {
      const auto& port = next_->ports[i];
      auto& player = lobby.players[i];
      if (twos && port.team != player.team)
        return 1;
      player.present = true;
      player.char_kind = port.character;
      player.costume = Colour(port.character, port.costume);
      if (!std::equal(DEFAULT_LAYOUT.begin(), DEFAULT_LAYOUT.end(), next_->pad_layout[i]))
      {
        player.port_values[0] = 1;
        std::copy_n(next_->pad_layout[i], DEFAULT_LAYOUT.size(), player.port_values.begin() + 12);
      }
    }
    menu_setup = std::move(lobby);
    return 0;
  }

private:
  u8 Colour(u8 character, u8 costume) const
  {
    return costume == ALT_Z ? Gprb::PeerData::COSTUME_ALT_Z :
           costume == ALT_R ? Gprb::PeerData::COSTUME_ALT_R : CostumePlace(*guest, character, costume);
  }

  static bool RoomOrQueueGroup(const omc_roster_v4& roster)
  {
    return GroupMode(roster, "2v2") ||
           (roster.n_ports == 4 && roster.policy.friends == 1 && GroupMode(roster, "ffa"));
  }

  static Gprb::Session::Lobby TwosLobby(const GroupStatus& group)
  {
    Gprb::Session::Lobby lobby{};
    lobby.active = lobby.connected = true;
    lobby.teams = lobby.twos = group.roster.ports[0].team_id != NO_TEAM;
    lobby.game = 1;
    lobby.local_port = group.local;
    lobby.num_players = 4;
    for (u8 i = 0; i < 4; ++i)
    {
      lobby.players[i].present = true;
      lobby.players[i].team = lobby.twos_teams[i] = group.roster.ports[i].team_id;
    }
    return lobby;
  }

  bool Advance(bool restart)
  {
    if (lobby_.game == 255)  // PPOM reserves zero for a search lock
    {
      detail::EndSet("cancel");
      return false;
    }
    ++lobby_.game;
    if (games_ == OmcKitMenu::Games::BestOfThree)
      PPOM::steps.Begin(static_cast<u8>(lobby_.game), static_cast<u8>(lobby_.local_port),
                        lobby_.last_winner, last_stage_, restart);
    menu_setup = lobby_;
    return true;
  }

  static bool AgreedPick(std::span<const u8> bytes, const PPOM::Step& expected)
  {
    const auto pick = DecodePicks(bytes);
    return bytes.size() == PICKS_BYTES && pick.ready && bytes[PICK_PORT] == expected.port &&
           pick.character == expected.fighter && pick.stage == PPOM::steps.mine.stage;
  }

  bool RankedPick(Gprb::Session::LockIn& lock, u8 port)
  {
    auto& s = PPOM::steps;
    if (!s.mine.game)
      s.Begin(1, port);
    auto& mine = s.mine;
    omc_stats stats{};
    stats.struct_size = sizeof stats;
    if (session_ && !omc_get_stats(session_, &stats))
    {
      s.median_ms = stats.rtt_median_us / 1000.0;
      s.samples = stats.rtt_count;
    }
    if (mine.fighter == 0xff && s.can_lock && lock.ready && lock.game == mine.game &&
        ValidCharacter(lock.char_kind))
      s.Lock(lock);

    std::array<u8, PICKS_BYTES> incoming{};
    bool final = false;
    const size_t n = kit->TheirPick(incoming.data(), incoming.size(), &final);
    const std::span<const u8> bytes(incoming.data(), std::min(n, incoming.size()));
    if (!final && n <= incoming.size())
      s.peer.Accept(bytes, mine.game, 1 - port, ValidCharacter);
    const bool timed_out = s.TimedOut();
    if (timed_out || (final && (!s.peer.game || !AgreedPick(bytes, s.peer))) ||
        (s.peer.stage != 0xff && mine.stage != 0xff && s.peer.stage != mine.stage) ||
        ((s.restart || s.previous_winner == 0xfe) && s.peer.fighter != 0xff &&
         s.peer.fighter != s.previous_peer))
    {
      // Silence can be a transport failure. Discard the local receipt before
      // Leave, so the quit callback cannot turn a timeout into a set abort.
      detail::EndSet(timed_out ? "setup timeout" : "cancel");
      kit->Leave("The players could not agree on the game setup");
      return false;
    }
    const auto snapshot = mine.Bytes();
    if (!kit->SendPick(snapshot.data(), snapshot.size()) || mine.stage == 0xff ||
        mine.fighter == 0xff || s.peer.fighter == 0xff || (!final && s.peer.stage == 0xff))
      return false;
    // A final proposal also acknowledges our last strike. SELECT may now stop.
    if (final)
      s.peer.stage = mine.stage;
    lock = s.lock;
    lock.stage_pick = mine.stage;
    return true;
  }

  const omc_session* session_ = nullptr;  // sampled only under the driver's frame lock
  u8 desyncs_ = 0, last_stage_ = 0xff;
#if OMC_KIT_BO_SKIP_FRAME
  bool skip_again_ = false;
  std::array<OmcKit::Picks, 2> previous_{};
#endif
  bool runback_ = false;
  OmcKit::Picks last_pick_;
  int last_pad_ = 0;
  OmcKitMenu::Games games_ = OmcKitMenu::Games::Single;
  Gprb::Session::Lobby lobby_{};
};
}  // namespace OmcKit
