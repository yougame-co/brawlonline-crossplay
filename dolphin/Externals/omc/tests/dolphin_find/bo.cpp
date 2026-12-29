// Real profile, kit host callbacks and menu snapshot, without a game or network.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineSession.h"
#include "BrawlOnline/Online/User.h"
#include "profiles/BrawlOnlinePair.h"
#include "profiles/BrawlOnlineCodes.h"
#include "profiles/BrawlOnlineApp.h"
#include "profiles/BrawlOnlineCardRanked.h"
#include "OmcProfile.h"
#include "OmcKitEvents.h"
#include "OmcKitCup.h"
#include "OmcKitSet.h"
#include "profiles/BrawlOnlineSteps.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "check.h"
#include "room_refusals.h"
#include "omc/brawl_pplus0.h"
#include "omc/record.h"
#include "omc/udp.h"
#include "match_camera.h"
#include "pick_clock.h"
#include "yougame_online.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

static void (*clean_pad)(uint8_t*);
static int skip_offers;
static bool skip_agreed;
static std::vector<std::pair<uint32_t, omc_skip_action>> submissions;
extern "C" int observe_skip_offer(omc_session* session)
{
  CHECK(session);
  ++skip_offers;
  return 0;
}
extern "C" int observe_can_skip(const omc_session*) { return skip_agreed; }
extern "C" int observe_skip(omc_session*, uint32_t frame, omc_skip_action action)
{
  CHECK(skip_agreed);
  submissions.emplace_back(frame, action);
  return 0;
}

static uint32_t second_pick;
extern "C" void observe_second_pick(omc_session*, uint32_t us) { second_pick = us; }

static omc_drv_host callbacks;
static omc_drv_config driver_config;
static OmcKit::Profile* profile;
static omc_drv_status status;
OmcKit::Profile* omc_kit_make_BrawlPPlus();
namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {
    {"BrawlPPlus", [] { return profile = omc_kit_make_BrawlPPlus(); }}};
const int omc_kit_profile_count = 1;
}
#undef omc_drv_new
extern "C" omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char**);
extern "C" omc_drv* capture(const omc_drv_config* c, const omc_drv_host* h, const char** why)
{
  callbacks = *h;
  driver_config = *c;
  clean_pad = c->clean;
  return omc_drv_new(c, h, why);
}
extern "C" void snapshot(const omc_drv*, omc_drv_status* out) { *out = status; }

struct Probe final : OmcKit::Guest
{
  mutable unsigned writes = 0;
  bool Read(uint32_t, void*, uint32_t) const override { return false; }
  bool Write(uint32_t, const void*, uint32_t) const override
  {
    ++writes;
    return true;
  }
  void CodeChanged(uint32_t) const override {}
};

// Direct by connect code, as if its route were on.
static constexpr OmcKit::PPOM::SearchRoute direct_on{Online::Matchmaking::Mode::Direct, 2, "unranked",
                                                     "omc-0:pplus", true};
static bool room;
static const char* ticket_mode = "private";
static bool legacy_group;
static int legacy_releases;
static int private_event;
static const char* private_phase = "waiting";
static int leaves;
static std::string find_method, queue_request;
#undef omc_drv_leave
extern "C" void omc_drv_leave(omc_drv*);
extern "C" void observe_leave(omc_drv* driver)
{
  ++leaves;
  if (room)
    return omc_drv_leave(driver);
  callbacks.note(callbacks.ctx, "over", "left:quit");
}

static yg_match_api& TestMatchApi()
{
  static yg_match_api api{
      [](yg_match_event* event, omc_link* link) -> int {
        if (legacy_group)
        {
          *link = {};
          link->done = [](void*) { ++legacy_releases; };
          return YG_MATCH_READY;
        }
        if (private_event)
        {
          *event = {};
          if (private_event < 0)
            return 0;  // quiet interval between Native requests
          std::strcpy(event->phase, private_event == YG_MATCH_STATUS ? private_phase : "failed");
          std::strcpy(event->text, "Library-only notice");
          return private_event;
        }
        CHECK(room);
        *link = {nullptr, [](void*, const void*, size_t) {},
                 [](void*, uint8_t*, uint32_t) -> size_t { return 0; }, nullptr};
        const std::string ticket = "OMC_SECRET=" + std::string(32, '0') +
                                   "\nOMC_MACHINE=" + std::to_string(!status.host) + "\nOMC_MODE=" + ticket_mode + "\n";
        CHECK(ticket.size() <= sizeof event->ticket);
        std::memcpy(event->ticket, ticket.data(), ticket.size());
        event->ticket_len = ticket.size();
        return YG_MATCH_READY;
      },
      [](const char* mode, const char* target) {
        if (room)
          CHECK(!std::strcmp(mode, "room"));
        find_method = mode;
        queue_request = target;
      },
      [](const char*, const unsigned char*, unsigned char) { return 1; },
      [](void*, void*, unsigned char*) { return 0; }};
  return api;
}

const yg_match_api* yg_online_match()
{
  ++mock_native_calls;
  return &TestMatchApi();
}

static bool ranked, committed;
static std::vector<uint8_t> sent_step, peer_step;
static int previews;
static uint8_t peer_fighter = 5;  // the room's other player's, as their live pick says
static bool any_pick;             // the test moves this player's own fighter about
// A loser's fighter, shown while its stage is open: the newest one, or a real driver that takes it.
static std::vector<uint8_t> stage_preview;
static omc_drv* stage_driver;
#undef omc_drv_select
extern "C" int omc_drv_select(omc_drv*, const void*, size_t);
extern "C" int room_select(omc_drv*, const void* data, size_t len)
{
  const auto* pick = static_cast<const uint8_t*>(data);
  if (!room && !ranked)
  {
    // Never a stage, and never the menu's "still to come" (0xfffe): the other game would read it as one.
    CHECK(len == 21 && !pick[0] && pick[1] == 1 && pick[2] == 1 && pick[3] == !status.host);
    CHECK(pick[19] == 0xff && pick[20] == 0xff);
    stage_preview.assign(pick, pick + len);
    return stage_driver ? omc_drv_select(stage_driver, data, len) : 0;
  }
  if (ranked)
  {
    sent_step.assign(pick, pick + len);
    return 0;
  }
  CHECK(room && len == 21 && !pick[1] && pick[3] == !status.host);
  CHECK(any_pick || (pick[4] == 3 && pick[5] == 2));
  ++previews;
  return 0;
}

extern "C" size_t room_preview(const omc_drv*, uint8_t* out, size_t cap, int* final)
{
  if (ranked)
  {
    CHECK(cap >= peer_step.size());
    *final = committed;
    std::copy(peer_step.begin(), peer_step.end(), out);
    return peer_step.size();
  }
  if (!room)
    return 0;
  uint8_t pick[21]{0, 0, 1, static_cast<uint8_t>(status.host), peer_fighter};
  CHECK(cap >= sizeof pick);
  std::memcpy(out, pick, sizeof pick);
  return sizeof pick;
}

// MatchSetup feeds the driver while it waits for the peer. Stand in for its
// proposal and the agreed mode, exercising the real profile callbacks.
static uint8_t setup_bytes[OMC_BPP0_MAX_SETUP];
static size_t setup_len;
static bool one_seed;  // the runs that are compared play one match: the host's random seed is the same in all
static omc_drv_plan gameplay;
using Clock = std::chrono::steady_clock;
static Clock::time_point ready_at;
static int start_polls;
extern "C" const omc_drv_plan* room_frame(omc_drv*, const void* pads)
{
  if (gameplay.n)
    return &gameplay;
  if (!std::strcmp(status.state, "loading"))
  {
    static const omc_drv_plan waiting{1, -1, 0, nullptr};
    CHECK(!pads);
    ++start_polls;
    // As in reach_start, the host supplies the barrier, the guest waits for it.
    if (start_polls == 1)
    {
      size_t len = 0;
      CHECK(callbacks.barrier(callbacks.ctx, setup_bytes, sizeof setup_bytes, &len) == 1);
      CHECK(bool(len) == bool(status.host));
    }
    if (!status.host && start_polls == 3)
      CHECK(!callbacks.start(callbacks.ctx, setup_bytes, setup_len));
    if (start_polls >= 4 && Clock::now() >= ready_at)
      status.state = "playing";
    return &waiting;
  }
  if (!room || setup_len)
    return nullptr;
  uint8_t mine[64]{}, theirs[64]{};
  void* ctx = callbacks.ctx;
  const auto n = callbacks.picks(ctx, mine, sizeof mine);
  CHECK(n == 21 && mine[1] && mine[3] == !status.host);
  CHECK(mine[4] == 3 && mine[5] == 2 && mine[n - 1] == 0x21);
  std::memcpy(theirs, mine, n);
  theirs[3] = status.host;
  theirs[4] = 5;
  if (!one_seed)
    theirs[7 + 8] = 0x0B;  // different C-stick action on the other port
  setup_len = callbacks.setup(ctx, status.host ? mine : theirs, n, status.host ? theirs : mine, n,
                              setup_bytes, sizeof setup_bytes);
  if (one_seed)
  {
    auto agreed = std::make_unique<omc_bpp0_setup>();
    CHECK(setup_len && !omc_bpp0_setup_decode(agreed.get(), setup_bytes, setup_len));
    agreed->session_seed = 0x2029;
    setup_len = omc_bpp0_setup_encode(agreed.get(), setup_bytes, sizeof setup_bytes);
  }
  CHECK(setup_len && !omc_bpp0_check(status.peer.mode, setup_bytes, setup_len, nullptr, 0, 3));
  status.ports = status.host ? 1 : 2;  // assigned only when SETUP arrives
  CHECK(!callbacks.load(ctx, setup_bytes, setup_len));
  callbacks.note(ctx, "loading", "");
  return nullptr;
}

extern "C" const omc_drv_plan* room_sample(omc_drv* d, const void* (*read)(void*), void* ctx)
{
  CHECK(gameplay.n && !std::strcmp(status.state, "playing"));
  const auto* row = read(ctx);
  CHECK(row);
  return room_frame(d, row);
}

// The camera in a room that the app hands over, on this player's side. The game plugin's own steps
// (match_camera.h) at the points where online_match.cpp calls them, on the camera and the screen setting
// in the test's memory, with the flag GameBridge writes at a frame's end.
struct RoomCamera
{
  static constexpr uint32_t ASPECT = 0x80010738, SCREEN = 0x80008838;
  static constexpr float WIDE = 16.0f / 9.0f, STANDARD = 4.0f / 3.0f;
  const OmcKit::Guest& g;
  bool standard;       // Options > Screen > Standard
  bool late = false;   // met in the very frame of the setup: the flag comes a frame later
  bool ours = false, in_match = false;
  int changes = 0;
  uint8_t flag = 0;

  RoomCamera(const OmcKit::Guest& guest, bool standard_, bool late_)
      : g(guest), standard(standard_), late(late_)
  {
    g.Set32(ASPECT, std::bit_cast<uint32_t>(standard ? STANDARD : WIDE));
    g.Set8(SCREEN, standard ? 0x40 : 0xC0);
  }
  bool ready() const { return true; }
  float aspect() const { return std::bit_cast<float>(g.U32(ASPECT)); }
  void set(int narrow)
  {
    g.Set32(ASPECT, std::bit_cast<uint32_t>(narrow ? STANDARD : WIDE));
    ++changes;
  }
  void FrameEnd()
  {
    flag = static_cast<uint8_t>((OmcKit::InMatch() ? MatchCamera::MATCH_ON : 0) |
                                (OmcKit::Cup::Running() ? MatchCamera::SET_ON : 0));
  }
  void Setup()  // hkMatchPlayers
  {
    MatchCamera::widen(*this, ours, late ? 0 : flag);
  }
  void MatchFrame()  // tickMatch
  {
    if (!in_match)
      MatchCamera::widen(*this, ours, flag);
    in_match = true;
    FrameEnd();
  }
  void Outside(bool main_menu)  // offMatch
  {
    if (MatchCamera::giveBack(ours, flag, main_menu))
    {
      ours = false;
      set(1);
      g.Set8(SCREEN, g.U8(SCREEN) & 0x7F);
    }
    in_match = false;
    FrameEnd();
  }
  bool Wide() const { return aspect() == WIDE; }
  bool Own() const { return aspect() == (standard ? STANDARD : WIDE); }
};

// Exercise the real feature offers, without a socket or the fixture driver's fake status.
struct LayoutLink
{
  using Packets = std::vector<std::vector<uint8_t>>;
  Packets packets[2];
  omc_session* sessions[2]{};

  LayoutLink(const char* build, bool offer, bool queue)
  {
    uint8_t shared[16]{}, fp[32]{};
    for (int i : {0, 1})
    {
      omc_config c{};
      c.struct_size = sizeof c;
      c.host = i == 0 ? status.host : !status.host;
      c.profile = OMC_BPP0_PROFILE;
      c.build = i ? build : "BO 0.2.65";
      c.engine_release = "fixture";
      c.secret = shared;
      c.secret_len = sizeof shared;
      c.input_bytes = OMC_BPP0_PAD_BYTES;
      c.first_frame = OMC_BPP0_START_FRAME;
      c.frame_us = 16683;
      c.hash_every = OMC_BPP0_EVERY;
      c.ctx = &packets[1 - i];
      c.send = [](void* ctx, const void* data, size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        static_cast<Packets*>(ctx)->emplace_back(bytes, bytes + len);
      };
      sessions[i] = omc_session_new(&c);
      CHECK(sessions[i] && !omc_offer_mode(sessions[i], OMC_BPP0_1V1, fp));
    }
    profile->OfferFeatures(sessions[0]);
    if (offer)
      CHECK(!omc_offer_pad_layouts(sessions[1]));
    for (int pass = 0; pass < 4; ++pass)
      for (int i : {0, 1})
      {
        if (pass)
        {
          for (const auto& packet : packets[i])
            omc_receive(sessions[i], packet.data(), packet.size(), omc_now_us());
          packets[i].clear();
        }
        int count;
        omc_update(sessions[i], omc_now_us(), &count);
      }
    for (auto* session : sessions)
    {
      omc_peer_info peer{};
      CHECK(!omc_peer(session, &peer) && bool(omc_pad_layouts(session)) == offer);
    }
    profile->Connected(sessions[0], queue);
  }

  ~LayoutLink()
  {
    for (auto* session : sessions)
      omc_session_free(session);
  }
};

static void RoomTest(bool friends, bool host, const char* screen = nullptr)
{
  using namespace OmcKit;
  room = true;
  status.host = host;
  const int own = !host, other = host;
  Core::System::GetInstance().ram.resize(0x600000);
  const auto& g = *profile->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  const auto scene = [&](const char* name) {
    CHECK(g.Write(0x80003000, name, static_cast<uint32_t>(std::strlen(name) + 1)));
  };
  // Distinct fighters in the two post-select records, stage, Rules and the record menu.
  g.Set32(0x805A00E0, 0x80004000);
  g.Set32(0x80004010, 0x80005000);
  g.Set32(0x80004014, 0x80006000);
  g.Set32(0x8000401C, 0x80007000);
  g.Set32(0x80004024, 0x80008000);
  g.Set8(0x800050B8 + 0x5C * own, 3);
  g.Set8(0x800050BD + 0x5C * own, 2);
  g.Set8(0x800050B8 + 0x5C * other, 5);
  g.Set8(0x80006025, 0);
  g.Set8(0x80008810, 3);
  g.Set8(0x8000701F, 2);  // last Special Versus row
  constexpr uint32_t cm = 0x804E0000;
  const auto add_line = [&](uint32_t offset, uint32_t value) {
    constexpr char text[] = "Input Buffer:  %d";
    g.Set16(cm + offset, 0x40);
    g.Set8(cm + offset + 2, 1);
    g.Set8(cm + offset + 6, 0x20);
    g.Set32(cm + offset + 8, value);
    CHECK(g.Write(cm + offset + 0x20, text, sizeof text));
  };
  g.Set8(cm + 8, 0);
  g.Set8(cm + 12, 0);
  if (host)
    add_line(0x100, 3);  // the guest's menu loads only at stage creation
  g.Set8(0x80007002, 1);
  g.Set8(0x80007004, 7);
  g.Set8(0x80007006, 10);
  g.Set8(0x80007008, 5);
  // The live table still has the previous game's layout. Only this seat picked tag 1.
  constexpr uint32_t config = 0x805B7480, tag = 0x80010000 + 0x124 + 0xE0;
  constexpr uint8_t layout[12]{2, 3, 4, 10, 11, 12, 0, 1, 12, 3, 2, 0x81};
  g.Set32(0x80004028, 0x80010000);
  g.Set16(tag, 'A');
  CHECK(g.Write(tag + 0x14, layout, sizeof layout));
  g.Set8(0x800050B8 + 0x5C * own + 0x18, friends ? 0x78 : 1);
  g.Set8(config + 12 * own + 8, 4);
  std::optional<RoomCamera> camera;
  one_seed = screen != nullptr;
  if (screen)
    camera.emplace(g, std::strcmp(screen, "wide") != 0, !std::strcmp(screen, "late"));
  CHECK(OmcKitFind::JoinRoom("friend-room"));
  OmcKitFind::Poll();
  CHECK(!profile->GameOwnsSetup() && !skip_offers);
  CHECK(profile->kit->Offered() == OMC_BPP0_FRIENDS "," OMC_BPP0_1V1);
  status.state = "choosing";
  status.peer.mode = friends ? OMC_BPP0_FRIENDS : OMC_BPP0_1V1;
  callbacks.note(callbacks.ctx, "connected", "");
  LayoutLink link(screen ? "orca 0.9.169" : "orca 0.9.170", !screen, false);
  const bool custom = !screen && !friends;
  CHECK(!GameSession::Claim());
  // Even a valid stale Unranked lock must not supply this room's pick.
  auto& lock = Gprb::Session::local;
  lock.ready = true;
  lock.game = 1;
  lock.char_kind = 7;
  lock.stage_pick = 1;
  uint8_t pending[64];
  CHECK(!callbacks.picks(callbacks.ctx, pending, sizeof pending));
  scene("muMenuMain");
  GCPadStatus pad{};
  for (int i = 0; i < 120; ++i)
  {
    profile->Boundary(g);
    CHECK(Pad(0, &pad) && !pad.button);
  }
  for (int button : {0x200, 8, 0x100, 0x100})
    for (int i = 0; i < 68; ++i)
    {
      profile->Boundary(g);
      CHECK(Pad(0, &pad) && pad.button == (i < 4 ? button : 0));
      if (camera)
        camera->Outside(true);
    }
  CHECK(!camera || (camera->Own() && !camera->changes));  // the menus keep the player's own
  scene("scSelctCharacter");
  // The local token is down on slot 3. The peer joins, then steers toward slot 5.
  g.Set32(0x80002400, 0x80009000);
  g.Set32(0x80009044 + 4 * own, 0x8000A000);
  g.Set32(0x80009044 + 4 * other, 0x8000B000);
  g.Set32(0x8000A1B4, 1);
  g.Set32(0x8000A1B8, 3);
  g.Set32(0x8000A1BC, 2);
  g.Set8(0x80585B30, 3);
  g.Set8(0x80585B50, 5);
  GCPadStatus physical{};
  physical.isConnected = true;
  physical.button = 0x400;
  physical.stickX = 37;
  auto sample = physical;
  Pad(0, &sample);  // the raw pad is saved even during scripted boot
  bool steered = false;
  for (int i = 0; i < 30; ++i)
  {
    profile->Boundary(g);
    GCPadStatus pads[2]{physical, {}};
    CHECK(Pad(0, &pads[0]) == !host);
    CHECK(Pad(1, &pads[1]));
    CHECK(pads[own].isConnected && pads[own].button == 0x400 && pads[own].stickX == 37);
    if (!i)
    {
      CHECK(pads[other].button == 0x100);
      g.Set32(0x8000B1B4, 1);
      g.Set8(0x8000B1F8, 1);
    }
    else
      steered |= pads[other].stickY > 128;
  }
  CHECK(previews == 1 && steered);
  scene("scSelStage");
  profile->Boundary(g);
  CHECK(!Pad(0, &pad) && !Pad(1, &pad));
  uint32_t regs[32]{};
  Cpu cpu{regs};
  regs[4] = 0x21;
  // Even a seat the select left a CPU plays as the player's, and it doesn't come back as one.
  g.Set8(0x800050B9 + 0x5C * own, 1);
  for (auto hook : profile->Hooks())
    if (hook.address == 0x806DCE94)
    {
      if (friends && !camera)
      {
        // First a standard match breaks off. No menu pass before the host picks friends rules.
        status.peer.mode = OMC_BPP0_1V1;
        profile->OnHook(hook.id, g, cpu);
        CHECK(g.U8(0x80007004) == 4 && !g.U8(0x80008810));
        profile->Ended("break-off");
        setup_len = 0;
        status.peer.mode = OMC_BPP0_FRIENDS;
        g.Set8(0x800050BD, 2);  // the same local costume again
        profile->Boundary(g);
      }
      profile->OnHook(hook.id, g, cpu);
    }
  if (camera)
  {
    camera->Setup();
    camera->FrameEnd();
  }
  auto setup = std::make_unique<omc_bpp0_setup>();
  CHECK(setup_len && !omc_bpp0_setup_decode(setup.get(), setup_bytes, setup_len));
  CHECK(setup->ports[own].character == 3 && setup->ports[other].character == 5);
  CHECK(custom ? !std::memcmp(setup->pad_layout[own], layout, 11) : setup->pad_layout[own][8] == 5);
  CHECK(setup->pad_layout[own][11] == 0x80 && setup->pad_layout[other][8] == (screen ? 5 : 0x0B));
  CHECK(setup->ports[0].stocks == (friends ? 7 : 4) && setup->ports[1].stocks == setup->ports[0].stocks);
  CHECK(g.U8(0x80007004) == setup->ports[0].stocks && g.U8(0x80007008) == (friends ? 5 : 8));
  CHECK(!g.U8(0x8000701F) && g.U8(0x80008810) == (friends ? 3 : 0));
  CHECK(g.U8(0x80006025) == !friends);
  CHECK(!g.U32(cm + 0x108) && g.U8(cm + 8) == host && g.U8(cm + 12) == host);
  add_line(0x140, 5);  // same name, later address, different original value
  CHECK(!profile->menu_setup.has_value() && !GameSession::Claim());
  // The real BO profile holds the countdown, then takes its first rollback
  // input at the game's frame boundary. The menu and countdown stay untouched.
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  g.Set32(0x80004008, 0x8000C000);  // melee mode
  g.Set32(0x8059FFAC, 0x8000D000);  // application
  g.Set32(0x80B8A428, 0x8000E000);  // stage
  g.Set32(0x805A0068, 0x8000F000);  // scheduler
  using namespace std::chrono_literals;
  auto last_field = Clock::now();
  Clock::duration longest{};
  auto field = [&] {
    const auto now = Clock::now();
    if (now - last_field > longest)
      longest = now - last_field;
    CHECK(longest <= 500ms);
    last_field = now;
  };
  // Reproduce a slow peer on the singles host. Only returning to the game's
  // VIWaitForRetrace (or a real countdown boundary) earns a field here.
  const bool slow = host && !friends;
  ready_at = last_field + (slow ? 3001ms : 0ms);
  status.state = "loading";
  scene("scMelee");
  constexpr uint32_t frame = 0x901812A0;
  g.Set32(frame + 4, 1);
  g.Set32(frame + 0x14, 2);
  auto& ppc = system.ppc;
  ppc.spr[SPR_LR] = 0x80001234;
  ppc.gpr[3] = 42;
  Cpu loop{ppc.gpr, &ppc.pc, &ppc.npc, &ppc.spr[SPR_LR], &ppc.spr[SPR_CTR]};
  for (auto hook : profile->Hooks())
  {
    if (hook.address != 0x800171B4)
      continue;
    for (int i = 1; ; ++i)
    {
      profile->OnHook(hook.id, g, loop);
      CHECK(i == start_polls && i < 400 && system.determinism.empty());
      CHECK(g.U32(frame + 4) == 1);
      if (ppc.npc == hook.address + 4)
        break;
      CHECK(ppc.npc == 0x801E892C && *loop.lr == hook.address);
      ppc.gpr[3] = 0;  // clobbered by the guest call
      if (slow)
        std::this_thread::sleep_for(16683us);
      field();
    }
  }
  CHECK(start_polls >= 4 && !std::strcmp(status.state, "playing"));
  CHECK(g.U8(config + 12 * own + 8) == (custom ? 12 : 5) && g.U8(config + 12 * own + 11) == 0x80);
  CHECK(g.U8(config + 12 * other + 8) == (screen ? 5 : 0x0B));
  uint8_t saved[12];
  CHECK(g.Read(tag + 0x14, saved, sizeof saved) && !std::memcmp(saved, layout, sizeof layout));
  CHECK(*loop.lr == 0x80001234 && ppc.gpr[3] == 42);
  CHECK(!g.U32(cm + 0x148) && g.U8(cm + 8) == 1 && g.U8(cm + 12) == 1);
  for (uint32_t f = 1; f + 1 < OMC_BPP0_START_FRAME; ++f)
  {
    g.Set32(frame + 4, f);
    if (camera)
      camera->MatchFrame();
    FrameBoundary();
    field();
    CHECK(system.determinism.empty());
  }
  if (camera)
  {
    // The first counted frame is next. One shape for both players, whatever each one chose, and the
    // game's memory is the same as if this player had always been on Wide.
    CHECK(camera->Wide() && (g.U8(RoomCamera::SCREEN) & 0x80));
    CHECK(camera->changes == (camera->standard ? 1 : 0));
    uint64_t sum = 0xcbf29ce484222325;
    for (const auto* memory : {&system.ram, &system.exram})
      for (uint8_t byte : *memory)
        sum = (sum ^ byte) * 0x100000001b3;
    std::printf("memory before the first counted frame: %016llx\n", static_cast<unsigned long long>(sum));
  }
  uint8_t inputs[OMC_MAX_PORTS * OMC_BPP0_PAD_BYTES]{};
  omc_drv_run first{OMC_BPP0_START_FRAME, inputs, 0, 1};
  gameplay = {1, -1, 1, &first};
  g.Set32(frame + 4, first.frame - 1);
  FrameBoundary();
  field();
  std::fprintf(stderr, "start polls=%d, longest field gap=%lld us\n", start_polls,
               static_cast<long long>(longest / 1us));
  CHECK(system.determinism == std::vector<bool>{true});
  // Polling between frames must not turn a tap into a held Start.
  g.Set32(0x80584084, 2);
  physical.button = 0x1400;
  CHECK(!Pad(0, &physical));
  uint8_t preview[OMC_BPP0_PAD_BYTES], actual[OMC_BPP0_PAD_BYTES];
  for (int i = 0; i < 60; ++i)
    CHECK(profile->PreviewPads(g, preview, sizeof preview) && preview[2] == 4);
  CHECK(profile->LocalPads(g, actual, sizeof actual) && !std::memcmp(actual, preview, sizeof actual));
  for (int i = 1; i < 50; ++i)
    CHECK(profile->LocalPads(g, actual, sizeof actual));
  CHECK(actual[2] == 0x14);
  // A private BO room remains ordinary Versus, even on fallback to plain 1v1.
  for (int port : {0, 1})
  {
    inputs[port * OMC_BPP0_PAD_BYTES + 2] = 0x10;
    profile->SetInputs(g, first.frame, inputs, false);
    CHECK(g.U32(0x805BAD00 + 0x40 * port) == 0x1000 && g.U32(0x80584084) == 2);
    inputs[port * OMC_BPP0_PAD_BYTES + 2] = 0;
  }
  physical.button = 0x400;
  CHECK(!Pad(0, &physical));
  if (camera)
  {
    // The room's next game, while the players are still linked: nothing is given back on the way.
    const int changes = camera->changes;
    for (const bool main_menu : {false, false, true})
      camera->Outside(main_menu);
    camera->Setup();
    camera->MatchFrame();
    CHECK(camera->Wide() && camera->changes == changes);
  }
  if (friends)
  {
    gameplay.load = first.frame;  // the test ring refuses the restore, ending the match
    FrameBoundary();
    CHECK(system.determinism == std::vector<bool>({true, false}));
  }
  else if (host)
    Leave();
  else
    OmcKitFind::ShutdownClient();  // frontend quit sends LEAVE before core teardown
  CHECK(leaves == 1);
  gameplay = {};
  status.state = "over";
  scene("scVsResult");
  FrameBoundary();
  if (host)  // the other case goes straight to the menu after a break-off
  {
    for (auto hook : profile->Hooks())
      if (hook.address == 0x800171B4)
        profile->OnHook(hook.id, g, loop);
    CHECK(!g.U8(0x8000701F) && g.U8(0x80007004) == setup->ports[0].stocks);
  }
  if (camera)
  {
    camera->Outside(false);
    camera->Outside(false);
    CHECK(camera->Wide());  // not before the main menu
  }
  CHECK(profile->GameOwnsSetup() && Pad(other, &pad) && pad.button == 0x100);
  CHECK(system.determinism == std::vector<bool>({true, false}));
  CHECK(Pad(own, &pad) == !host);
  add_line(0xC0, 7);  // appeared after the match, never borrowed
  scene("muMenuMain");
  FrameBoundary();
  if (camera)
  {
    camera->Outside(true);
    camera->Outside(true);
    CHECK(camera->Own() && camera->changes == (camera->standard ? 2 : 0));
    CHECK(bool(g.U8(RoomCamera::SCREEN) & 0x80) == !camera->standard);
  }
  CHECK(profile->GameOwnsSetup() && !Pad(0, &pad) && !Pad(1, &pad));
  for (auto hook : profile->Hooks())
    if (hook.address == 0x800171B4)
      profile->OnHook(hook.id, g, loop);
  CHECK(g.U8(0x80007004) == 7 && g.U8(0x80007008) == 5 && g.U8(0x8000701F) == 2);
  CHECK(g.U8(0x80008810) == 3 && !g.U8(0x80006025));
  CHECK(g.U32(cm + 0xC8) == 7 && g.U32(cm + 0x108) == (host ? 3u : 0u));
  CHECK(g.U32(cm + 0x148) == 5 && !g.U8(cm + 8) && !g.U8(cm + 12));
  CHECK(g.U8(0x800050B8 + 0x5C * own) == 3 && g.U8(0x800050B9 + 0x5C * own) == 0);
  callbacks.note(callbacks.ctx, "meeting", "");
  status.state = "choosing";
  status.peer.mode = OMC_BPP0_1V1;
  callbacks.note(callbacks.ctx, "connected", "");
  CHECK(GameSession::Claim());
  CHECK(callbacks.picks(callbacks.ctx, pending, sizeof pending) == 21 && pending[4] == 7);
  if (camera)
  {
    camera->FrameEnd();
    camera->Setup();
    camera->MatchFrame();
    CHECK(camera->Wide());
  }
  Detach();
  CHECK(system.determinism == std::vector<bool>({true, false}));
  // An undecided tournament set keeps the camera on the main menu too, also with its link gone.
  if (camera)
  {
    const int changes = camera->changes;
    Cup::Begin(9);
    CHECK(!InMatch() && !Cup::Running());
    detail::SetReceipt set;
    set.id = "set";
    set.report = [](const char*, const int*, size_t) { return 1; };
    set.abort = [](const char*) { return 1; };
    CHECK(Cup::Arm(set, 3, 2, {0}, {}) && Cup::Running());
    camera->FrameEnd();
    camera->Outside(true);
    Cup::Rejoin(9);
    for (int i = 0; i < 3; ++i)
      camera->Outside(true);
    CHECK(Cup::Running() && camera->Wide() && camera->changes == changes);
    Cup::Verdict("set", "confirmed");
    CHECK(!Cup::Running());
    camera->Outside(true);
    camera->Outside(true);
    CHECK(camera->Own() && camera->changes == changes + (camera->standard ? 1 : 0));
  }
}

// Brawl's Versus character select, as far as the room's players can touch it: hands that move with the
// stick, the plates (player, CPU, nobody), the name buttons and their list, three squares of the grid.
// The game reads both pads through the kit, as it does in Dolphin.
struct VersusSelect
{
  static constexpr uint32_t TASK = 0x80009000, AREAS = 0x8000A000, HANDS = 0x80014000;
  static constexpr uint32_t PLATE = 0x1D, NAME = 0x1C, NOBODY = 0x28;
  const OmcKit::Guest& g;
  const int own;
  GCPadStatus physical{};  // this player's controller
  uint16_t before[2]{};

  static uint32_t Area(int port) { return AREAS + 0x1000 * port; }
  static uint32_t Hand(int port) { return HANDS + 0x100 * port; }
  static float PlateX(int port) { return -22.5f + 15.0f * port; }
  float Get(uint32_t at) const { return std::bit_cast<float>(g.U32(at)); }
  uint32_t Kind(int port) const { return g.U32(Area(port) + 0x1B4); }
  uint32_t Fighter(int port) const { return g.U32(Area(port) + 0x1B8); }
  bool InHand(int port) const { return g.U8(Area(port) + 0x1F8) != 0; }
  // What READY TO FIGHT waits for on this seat, as the kit counts it.
  bool Ready(int port) const { return Kind(port) == 1 && Fighter(port) != NOBODY && !InHand(port); }

  VersusSelect(const OmcKit::Guest& guest, int own_port) : g(guest), own(own_port)
  {
    physical.isConnected = true;
    physical.stickX = physical.stickY = physical.substickX = physical.substickY = 128;
    g.Set32(0x80002400, TASK);
    for (int slot : {3, 5, 8})
      g.Set8(0x80585B00 + 0x10 * slot, static_cast<uint8_t>(slot));
    Open();
  }
  // As it opens from a set's second game on: both fighters down, every hand on its own plate.
  void Open()
  {
    for (int port = 0; port < 4; ++port)
    {
      g.Set32(TASK + 0x44 + 4 * port, Area(port));
      g.Set32(Area(port) + 0x1A8, Hand(port));
      g.Set32(Area(port) + 0x1B4, port < 2);
      g.Set32(Area(port) + 0x1B8, port == own ? 3 : port < 2 ? 5 : NOBODY);
      g.Set32(Area(port) + 0x1BC, port == own ? 2 : 0);
      g.Set8(Area(port) + 0x1F8, 0);
      Put(port, PlateX(port), -19.8f);
    }
  }
  void Put(int port, float x, float y)
  {
    g.Set32(Hand(port) + 0x90, std::bit_cast<uint32_t>(x));
    g.Set32(Hand(port) + 0x94, std::bit_cast<uint32_t>(y));
    Look(port);
  }
  // What the hand is over.
  void Look(int port)
  {
    const float x = Get(Hand(port) + 0x90), y = Get(Hand(port) + 0x94);
    uint32_t target = 0, button = 0, panel = 0, fighter = NOBODY;
    for (int i = 0; i < 4; ++i)
    {
      const float at = x - PlateX(i);
      if (y <= -17.8f && at > -7.3f && at <= 4)
        target = 1, button = at < -4 ? NAME : PLATE, panel = i;
    }
    if (y >= -5)
    {
      target = InHand(port) ? 7 : 6;
      struct { uint32_t slot; float x, y; } squares[] = {{3, 19.5f, 6.5f}, {5, 0.5f, 12.5f}, {8, -25, 6.5f}};
      for (const auto& square : squares)
        if (x > square.x - 1.5f && x < square.x + 1.5f && y > square.y - 1.5f && y < square.y + 1.5f)
          fighter = square.slot;
    }
    g.Set32(Hand(port) + 0x80, target);
    g.Set32(Hand(port) + 0xAC, button);
    g.Set32(Hand(port) + 0xB0, panel);
    if (InHand(port))
      g.Set32(Area(port) + 0x1B8, fighter);
  }
  void Play(int port, const GCPadStatus& pad)
  {
    const auto step = [](int at) {
      const int d = std::clamp(at - 128, -100, 100);
      return d > 28 ? (d - 28) / 72.0f : d < -28 ? (d + 28) / 72.0f : 0.0f;
    };
    if (Kind(port))
      Put(port, std::clamp(Get(Hand(port) + 0x90) + step(pad.stickX), -30.0f, 30.0f),
          std::clamp(Get(Hand(port) + 0x94) + step(pad.stickY), -21.5f, 16.0f));
    const uint16_t pressed = pad.button & ~before[port];
    before[port] = pad.button;
    const uint32_t button = g.U32(Hand(port) + 0xAC), panel = g.U32(Hand(port) + 0xB0);
    const uint32_t list = Area(port) + 0x200;
    if (pressed & 0x100)
    {
      if (g.U32(list))
        g.Set32(list, 0);
      else if (button == PLATE || (!Kind(port) && !button))
      {
        const int whose = button ? static_cast<int>(panel) : port;
        const uint32_t kind = Kind(whose) == 1 ? 2 : Kind(whose) == 2 ? 0 : 1;
        g.Set32(Area(whose) + 0x1B4, kind);
        if (kind == 1)  // a new player starts with the token in the hand
          g.Set8(Area(whose) + 0x1F8, 1);
      }
      else if (button == NAME)
        g.Set32(list, 1);
      else if (InHand(port) && Fighter(port) != NOBODY)
        g.Set8(Area(port) + 0x1F8, 0);
    }
    if (pressed & 0x200)
      g.Set8(Area(port) + 0x1F8, 1);
    if (pressed & 0x400)
      g.Set32(Area(port) + 0x1BC, g.U32(Area(port) + 0x1BC) + 1);
    Look(port);
  }
  void Frames(int count)
  {
    for (int i = 0; i < count; ++i)
    {
      GCPadStatus pads[2]{physical, physical};
      pads[1].button = 0;
      pads[1].stickX = pads[1].stickY = 128;
      OmcKit::Pad(0, &pads[0]);
      OmcKit::Pad(1, &pads[1]);
      for (int port : {0, 1})
        Play(port, pads[port]);
      profile->Boundary(g);
    }
  }
  void Tap(uint16_t button)
  {
    physical.button = button;
    Frames(3);
    physical.button = 0;
    Frames(3);
  }
};

// The plates of a room's select. "press": A on them, and everything beside them. "stuck": A on the own
// plate, then the other player changes fighter. "back": a seat that is a CPU or nobody. "menu": the records
// an offline game left.
static void PlateTest(const std::string& part, bool host)
{
  using namespace OmcKit;
  room = any_pick = true;
  status.host = host;
  const int own = !host, other = host;
  Core::System::GetInstance().ram.resize(0x600000);
  const auto& g = *profile->guest;
  g.Set32(0x80017508, 0x4BFFFCAC);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  g.Set32(0x805A00E0, 0x80004000);
  g.Set32(0x80004010, 0x80005000);
  const auto scene = [&](const char* name) {
    CHECK(g.Write(0x80003000, name, static_cast<uint32_t>(std::strlen(name) + 1)));
  };
  const auto record = [&](int port) { return 0x800050B8 + 0x5C * port; };
  scene("scSelctCharacter");
  VersusSelect select(g, own);
  if (part == "press")
  {
    // Offline the plates are the game's: player, CPU, nobody, player.
    select.Put(0, select.PlateX(0), -19.8f);
    for (uint32_t kind : {2, 0, 1})
    {
      select.Tap(0x100);
      CHECK(select.Kind(0) == kind);
    }
    select.Open();
  }
  if (part == "menu")
  {
    // A game against a CPU, both plates turned round.
    scene("muMenuMain");
    for (int port : {0, 1})
    {
      g.Set8(record(port), static_cast<uint8_t>(3 + port));
      g.Set8(record(port) + 1, 1);
      g.Set8(record(port) + 7, 9);
    }
  }
  CHECK(OmcKitFind::JoinRoom("friend-room"));
  OmcKitFind::Poll();
  status.state = "choosing";
  status.peer.mode = OMC_BPP0_1V1;
  callbacks.note(callbacks.ctx, "connected", "");
  uint8_t pending[64];
  CHECK(!callbacks.picks(callbacks.ctx, pending, sizeof pending));
  if (part == "menu")
  {
    profile->Boundary(g);
    // P1's own card stays with its fighter. The CPU on P2 was the opponent, never this player.
    CHECK(g.U8(record(own) + 1) == (host ? 0 : 3) && g.U8(record(own)) == (host ? 3 : 0x28));
    CHECK(g.U8(record(other) + 1) == 3 && g.U8(record(other)) == 0x28);
    CHECK(!host || g.U8(record(own) + 7) == 0);
    Detach();
    return;
  }
  select.Frames(30);
  CHECK(select.Ready(0) && select.Ready(1));
  auto& pad = select.physical;
  if (part == "press")
  {
    const auto kinds = [&] {
      return select.Kind(0) == 1 && select.Kind(1) == 1 && !select.Kind(2) && !select.Kind(3);
    };
    for (int panel : {own, other, 2, 3})
    {
      select.Put(own, select.PlateX(panel), -19.8f);
      select.Frames(2);
      for (int i = 0; i < 4; ++i)
        select.Tap(0x100);
      CHECK(kinds() && select.Ready(0) && select.Ready(1));
      // Onto the plate with A going down on the way, in every frame of it.
      for (int wait = 0; wait < 12; ++wait)
      {
        select.Put(own, select.PlateX(panel), -12.0f);
        select.Frames(2);
        pad.stickY = 0;
        select.Frames(wait);
        pad.button = 0x100;
        select.Frames(12 - wait);
        pad.button = 0;
        pad.stickY = 128;
        select.Frames(3);
        CHECK(kinds());
      }
      // The name button and its list.
      select.Put(own, select.PlateX(panel) - 6, -19.8f);
      select.Frames(2);
      select.Tap(0x100);
      CHECK(g.U32(select.Area(own) + 0x200) == 1);
      select.Tap(0x100);
      CHECK(!g.U32(select.Area(own) + 0x200) && kinds());
    }
    // B, X and the other buttons work on the plate too. An A that began there does nothing on the grid.
    select.Put(own, select.PlateX(own), -19.8f);
    select.Frames(2);
    const uint32_t costume = g.U32(select.Area(own) + 0x1BC);
    select.Tap(0x400);
    CHECK(g.U32(select.Area(own) + 0x1BC) == costume + 1);
    select.Tap(0x200);
    CHECK(select.InHand(own));
    pad.button = 0x100;
    select.Frames(3);
    select.Put(own, -25, 6.5f);
    select.Frames(5);
    CHECK(select.InHand(own) && kinds());
    pad.button = 0;
    select.Frames(2);
    select.Tap(0x100);
    CHECK(select.Ready(own) && select.Fighter(own) == 8 && kinds());
  }
  else if (part == "stuck")
  {
    // From the second game on both hands rest on their plates and the fighters lie ready.
    select.Tap(0x100);
    peer_fighter = 8;
    select.Frames(300);
    CHECK(select.Ready(own) && select.Ready(other) && select.Fighter(other) == 8);
  }
  else
  {
    CHECK(part == "back");
    for (uint32_t kind : {2, 0})
    {
      // The own seat, its hand on the grid. It waits for the controller's first touch.
      g.Set32(select.Area(own) + 0x1B4, kind);
      if (kind)
        select.Put(own, 19.5f, 6.5f);
      pad.stickX = 200;
      select.Frames(2);
      pad.stickX = 128;
      select.Frames(200);
      CHECK(select.Kind(own) == 1 && select.InHand(own));
      select.Put(own, 19.5f, 6.5f);
      select.Tap(0x100);
      CHECK(select.Ready(own) && select.Fighter(own) == 3);
      // The other player's seat, with their fighter down again afterwards.
      g.Set32(select.Area(other) + 0x1B4, kind);
      select.Frames(400);
      CHECK(select.Ready(own) && select.Ready(other) && select.Fighter(other) == peer_fighter);
    }
  }
  Detach();
}

// Exercise real Over, including the rollback path. PPOM writes these two
// bytes in its emulated pause handler. Only that handler sees the pauser.
static void SkipCutoff(bool restart)
{
  using namespace Online::GameBridge;
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  const auto& g = *profile->guest;
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  g.Set32(0x80002068, 0x80010000);
  g.Set32(0x80010000, 0x80011000);
  g.Set32(0x80002054, 0x80012000);
  g.Set32(0x805A00E0, 0x80013000);
  g.Set32(0x80013008, 0x80014000);
  CHECK(g.Write(0x80003000, "scMelee", sizeof "scMelee"));
  CHECK(g.Write(0x80011000, "StOperatorInfoMelee", sizeof "StOperatorInfoMelee"));
  session_address = 0x80020000;
  status.state = "playing";
  uint32_t regs[32]{};
  OmcKit::Cpu cpu{regs};
  regs[4] = OmcKit::PPOM::Lobby().stage;
  for (auto hook : profile->Hooks())
    if (hook.address == 0x806DCE94)
      profile->OnHook(hook.id, g, cpu);

  // Our controller is Wii pad 5, but the agreed two-player SETUP always
  // routes the first player's input to logical port 0. Only that pad can
  // supply the physical sample, even after an automatic restart.
  constexpr uint32_t pads = 0x805bad00;
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> row{};
  for (const auto type : std::array<uint8_t, 3>{1, 2, 3})
  {
    const uint32_t buttons = type == 1 ? 0x1960 : type == 2 ? 0x81340 : 0x91210;
    g.Set32(pads + 5 * 64, buttons);
    g.Set32(pads + 5 * 64 + 0x3c, type);
    for (auto hook : profile->Hooks())
      if (hook.address == 0x8002ba84)
        profile->OnHook(hook.id, g, cpu);
    CHECK(profile->LocalPads(g, row.data(), row.size()));
    CHECK(row[0x3f] == type);
    row[0x18] = 1;
    clean_pad(row.data());
    CHECK(!row[0x18] && row[0x3f] == type);
    profile->SetInputs(g, 200, row.data(), false);
    CHECK(g.U32(pads) == buttons && g.U32(pads + 0x3c) == type);
    row[0x3d] = 1;  // malformed type word
    clean_pad(row.data());
    CHECK(!row[0x3d] && !row[0x3f]);
  }
  skip_agreed = false;
  row[0x3f] = 3;
  clean_pad(row.data());
  CHECK(!row[0x3f]);  // old peer, queue, and group continue to get GC rows
  skip_agreed = true;
  constexpr uint32_t q = 217;
  submissions.clear();
  omc_result result{};
  auto run = [&](uint32_t f, uint8_t by, bool again, bool ko = false) {
    status.stats.frame = f + 1;
    status.stats.confirmed = f - 3;
    g.Set8(0x8001011B, by ? 0x30 : 0);
    g.Set8(0x80012074, ko);
    g.Set8(session_address + SESSION_QUIT_BY, by);
    g.Set8(session_address + SESSION_QUIT_RUNBACK, again);
    return callbacks.over(callbacks.ctx, f, &result);
  };
  // A KO on Q is a result. Roll the game back, predict a quit instead,
  // then retract that too. No decision may survive either correction.
  CHECK(run(q, 1, true, true) == 1);
  profile->Restored(q);
  CHECK(!run(q, 1, true));
  profile->Restored(q);
  CHECK(!run(q, 0, false));
  CHECK(!run(q + 10, 0, false) && submissions.empty());
  profile->Restored(q);
  CHECK(!callbacks.next_game(callbacks.ctx, OMC_SKIPPED, nullptr));
  for (unsigned i = 0; i < 10; ++i)
    CHECK(!run(q + i, 2, !restart, i == 3));  // later KO loses to Q
  CHECK(submissions.empty());
  CHECK(!run(q + 10, 2, !restart));
  CHECK(submissions.size() == 1 && submissions[0].first == q + 10);
  CHECK(submissions[0].second == (restart ? OMC_SKIP_BACK : OMC_SKIP_RESTART));
  CHECK(profile->WhoQuit() == OmcKit::Profile::Quit::There);
  profile->Restored(q + 9);
  CHECK(!callbacks.next_game(callbacks.ctx, OMC_SKIPPED, nullptr));
  CHECK(!run(q + 9, 2, false) && !run(q + 10, 2, restart));
  CHECK(submissions.size() == 2 && submissions.back().first == q + 10);
  CHECK(submissions.back().second == (restart ? OMC_SKIP_RESTART : OMC_SKIP_BACK));
  CHECK(!callbacks.next_game(callbacks.ctx, OMC_SKIPPED, &result));
  CHECK(callbacks.next_game(callbacks.ctx, OMC_SKIPPED, nullptr));
  CHECK(!callbacks.next_game(callbacks.ctx, OMC_SKIPPED, nullptr));
  CHECK(!leaves);
}

static void SessionTest()
{
  using namespace OmcKit;
  namespace Session = GameSession;
  using Online::Client::MatchState;
  void* ctx = callbacks.ctx;
  const omc_link link{nullptr, [](void*, const void*, size_t) {},
                      [](void*, uint8_t*, uint32_t) -> size_t { return 0; }, nullptr};
  const std::string ticket = "OMC_SECRET=" + std::string(32, '0') +
                             "\nOMC_MACHINE=0\nOMC_PLAYER_NAME=Fleet 21\n";
  CHECK(Matched(ticket.data(), ticket.size(), &link));
  std::any no_setup;
  MatchState idle;
  CHECK(!Session::Claim() && !PPOM::MatchState(idle) && PPOM::Lobby().game == 42);
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  callbacks.note(ctx, "over", "left:quit");
  const auto left = Session::Read();
  CHECK(left && left->outcome.reason == "quit" && left->text == "The other player left");
  Session::Release();
  // The game has already surrendered its original search. Its next
  // GET_MATCH_STATE must not see a disconnect and clean up the claim.
  callbacks.note(ctx, "meeting", "");
  detail::FollowQueueLink();
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  for (auto reason : {"left:timeout", "left:quit", "left:pick-timeout", "left:error"})
  {
    if (!std::strcmp(reason, "left:error"))
      callbacks.note(ctx, "playing", "");
    callbacks.note(ctx, "over", reason);
    MatchState waiting;
    CHECK(Session::Service() && !Session::Active() && PPOM::MatchState(waiting));
    CHECK(waiting.state == Online::Matchmaking::State::Matchmaking &&
          !waiting.match && !PPOM::Lobby().disconnected);
    callbacks.note(ctx, "meeting", "");
    detail::FollowQueueLink();
    CHECK(Session::Read()->phase == OmcKitMenu::Phase::Searching);
    status.peer.name = "Next";
    callbacks.note(ctx, "connected", "");
    MatchState next;
    CHECK(Session::Active() && PPOM::MatchState(next) && next.match);
    CHECK(next.match->players[status.host].display_name == "Next");
  }
  callbacks.note(ctx, "playing", "");
  callbacks.note(ctx, "over", "left:timeout");
  Session::Release();
  OmcKitFind::Poll();
  CHECK(!Session::Owned() && !OmcKitFind::Searching());
  // They quit while the opponent was silent. The match still ends as a lost connection, which takes
  // the game out of it, and no new search holds the game.
  callbacks.note(ctx, "meeting", "");
  detail::FollowQueueLink();
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  callbacks.note(ctx, "playing", "");
  detail::QuitBy(OmcKit::Profile::Quit::Here);
  detail::DriverNote("over", "left:timeout", true, {}, no_setup);
  {
    MatchState quit;
    CHECK(PPOM::MatchState(quit) && quit.session.phase == "ended" && PPOM::Lobby().disconnected);
    CHECK(quit.session.error == omc_left_text("timeout") && !detail::MatchEnd().ResumeQueue());
  }
  Session::Release();
  CHECK(!Session::Owned());
  for (bool host : {false, true})
  {
    status.host = host;
    status.peer.name = "Opponent";
    callbacks.note(ctx, "meeting", "");
    CHECK(!Session::Claim());
    callbacks.note(ctx, "connected", "");
    CHECK(Session::Claim() && Session::Service() && !Session::Claim());
    MatchState ms;
    const auto mode = Online::Matchmaking::Mode::Direct;
    CHECK(PPOM::MatchState(ms, false, 0, mode, "PLAY#314", "BO#23") &&
          ms.handoff == "started" && ms.session.phase == "running");
    CHECK(ms.match && ms.match->mode == static_cast<int>(mode));
    CHECK(ms.match && ms.match->is_host == host && ms.match->local_player_index == !host);
    CHECK(ms.match->players[!host].connect_code == "BO#23");
    CHECK(ms.match->players[host].connect_code == "PLAY#314");
    CHECK(ms.match->players.size() == 2 && ms.match->players[host].display_name == "Opponent");
    CHECK(ms.match->players[!host].display_name == "Fleet 21");
    CHECK(ms.match->players[!host].is_local && ms.match->players[!host].port == 1 + !host);
    CHECK(PPOM::Lobby().connected && PPOM::Lobby().local_port == !host && !PPOM::Lobby().setup_ready);
    callbacks.note(ctx, "over", host ? "Game over" : "left:timeout");
    CHECK(Session::Service() && PPOM::Lobby().disconnected == !host);
    MatchState end;
    CHECK(PPOM::MatchState(end) && end.session.phase == "ended" && end.session.detail["disconnected"]);
    callbacks.note(ctx, "meeting", "");
    callbacks.note(ctx, "connected", "");
    CHECK(Session::Read()->driver == DriverState::Over && !Session::Active());
    Session::Release();
    CHECK(!Session::Service() && !leaves && !Session::Owned());
  }
  CHECK(Session::Claim());
  detail::FollowQueueLink();
  Session::Release();
  Session::Release();
  CHECK(!Session::Read() && !Session::Claim() && !leaves);
  CHECK(!Session::Service() && leaves == 1 && !Session::Service() && leaves == 1);
  CHECK(!detail::MatchEnd().ResumeQueue());  // even a synchronous left:quit was our cancel
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(Session::Claim());
  Session::Release();
  callbacks.note(ctx, "over", "left:timeout");
  callbacks.note(ctx, "meeting", "");
  callbacks.note(ctx, "connected", "");
  CHECK(!Session::Service() && leaves == 1 && Session::Claim());
  Detach();
  CHECK(!Session::Owned() && !Session::Read() && !Session::Service());
}

static void WatchMenuTest(const char* file)
{
  // Local playback owns both ports and has no live PPOM lock or lobby.
  auto* replay = omc_record_load_file(file);
  CHECK(replay);
  size_t len = 0;
  const auto* setup = omc_record_setup(replay, &len);
  status.state = "loading";
  status.ports = 3;
  CHECK(setup && len && !callbacks.load(callbacks.ctx, setup, len));
  auto recorded = std::make_unique<omc_bpp0_setup>();
  CHECK(!omc_bpp0_setup_decode(recorded.get(), setup, len));
  omc_record_free(replay);
  Core::System::GetInstance().ram.resize(0x600000);
  const auto& g = *profile->guest;
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  const auto scene = [&](const char* name) {
    CHECK(g.Write(0x80003000, name, static_cast<uint32_t>(std::strlen(name) + 1)));
  };
  const auto frame = [&](int p1, int p2) {
    CHECK(profile->Boundary(g) == OmcKit::At::Outside);
    GCPadStatus a{}, b{};
    CHECK(OmcKit::Pad(0, &a) && OmcKit::Pad(1, &b));
    CHECK(a.isConnected && b.isConnected && a.button == p1 && b.button == p2);
  };
  // Repeated A on ONLINE opens Direct. Back out, move up to Group and select Brawl.
  constexpr int back = 0x200, up = 8, a = 0x100;
  scene("muMenuMain");
  for (int i = 0; i < 120; ++i)
    frame(0, 0);
  for (int button : {back, up, a, a})
    for (int i = 0; i < 68; ++i)
      frame(i < 4 ? button : 0, 0);
  scene("scSelctCharacter");
  for (int i = 0; i <= 203; ++i)
  {
    const bool first = (i >= 60 && i <= 63) || (i >= 140 && i <= 143);
    const bool second = (i >= 70 && i <= 73) || (i >= 150 && i <= 153);
    frame(i >= 200 ? 0x1000 : first ? a : 0, second ? a : 0);
  }
  scene("scSelStage");
  for (int i = 0; i <= 63; ++i)
    frame(i >= 60 ? a : 0, 0);
  // At the VS hook the recorded stage replaces the dummy stage, without SESSION.
  uint32_t regs[32]{};
  OmcKit::Cpu cpu{regs};
  regs[4] = 0xffff;
  for (auto hook : profile->Hooks())
    if (hook.address == 0x806DCE94)
      profile->OnHook(hook.id, g, cpu);
  CHECK(regs[4] == (uint32_t{recorded->init_block[0x12]} << 8 | recorded->init_block[0x13]));
  CHECK(!OmcKit::GameSession::Owned());
  OmcKit::Detach();
}

static std::vector<int> reported;
static std::vector<std::string> set_log;
static int aborts;
static bool refuse_report;
static void ArmSet()
{
  OmcKit::detail::ArmSet({"room-set",
      [](const char* id, const int* slots, size_t count) {
        CHECK(!std::strcmp(id, "room-set") && reported.empty());
        reported.assign(slots, slots + count);
        return refuse_report ? 0 : 1;
      },
      [](const char*) { return ++aborts; },
      [](const std::string& line) { set_log.push_back(line); }});
}

static void BracketSeriesTest(std::string_view which)
{
  using namespace OmcKit;
  using namespace OmcKit::PPOM;
  using Games = OmcKitMenu::Games;
  const auto target = CupTarget(4, " kfQ-B tx ");
  CHECK(target.cup && target.generation == 4 && target.seats == 2);
  CHECK(target.code.empty() && target.local_code.empty());
  CHECK(target.target_json == R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
  for (auto bad : {"", "KFQ", "KFQ#12", "KFQ1TX", "KFQATX", "KFQYTX", "KFQBTXWZKFQBT"})
    CHECK(!CupTarget(4, bad).generation);
  Cup::SetAppCode("kfq-btx");
  CHECK(Cup::TakeAppCode() == "KFQBTX" && Cup::TakeAppCode().empty());
  Cup::Begin(4);
  Cup::Notice(4, "This match is over.", true);
  CHECK(Cup::Read().failed && !Cup::Read().required);
  Cup::Begin(5);
  Cup::Notice(4, "stale refusal", true);
  CHECK(!Cup::Read().failed && Cup::Read().text.empty());
  const std::array<std::string, 2> names{"Ada", "Bo"};
  const auto arm = [&](unsigned best, unsigned need, const std::vector<int>& prefix) {
    return Cup::Arm({"bracket", [](const char* id, const int* games, size_t n) {
                        CHECK(!std::strcmp(id, "bracket") && reported.empty());
                        reported.assign(games, games + n);
                        return 1;
                      }, [](const char*) { return ++aborts; }},
                    best, need, prefix, names);
  };
  CHECK(!arm(1, 1, {}) && !arm(3, 3, {}) && !arm(5, 2, {}) && !arm(5, 3, {0, 2}));
  CHECK(!arm(3, 2, {1, 1}) && !arm(5, 3, {1, 0, 0, 0}));
  const bool five = which == "--bracket-five";
  const bool drop = which == "--bracket-drop" || which == "--bracket-desync";
  const bool conflict = which == "--bracket-conflict";
  CHECK(arm(five ? 5 : 3, five ? 3 : 2, {}));
  CHECK(GameSession::Claim(Games::Cup));
  Online::Client::MatchState display;
  CHECK(MatchState(display, false, 0, Online::Matchmaking::Mode::Direct));
  CHECK(display.match && display.match->players[0].display_name == names[0] &&
        display.match->players[1].display_name == names[1] &&
        display.match->players[1].connect_code.empty());
  void* ctx = callbacks.ctx;
  auto& lock = Gprb::Session::local;
  uint8_t mine[64]{}, theirs[64]{}, setup[OMC_BPP0_MAX_SETUP]{};
  std::vector<int> counted;
  // -1 is a draw, -2 an interrupted game. The host only chooses after a P2 win.
  const std::vector<int> games = five ? std::vector<int>{1, 0, 1, 0, 1} :
      drop ? std::vector<int>{0, -2, 1, 0} :
      which == "--bracket-three" ? std::vector<int>{-1, 0, -1, 1, 0} : std::vector<int>{0, 0};
  for (int winner : games)
  {
    const auto before = Lobby();
    const int picker = counted.empty() ? 0 : (1 << (1 - counted.back()));
    CHECK(before.stage_pickers == picker);
    lock = {};
    lock.ready = true;
    lock.char_kind = 3;
    lock.game = before.game;
    lock.stage_pick = picker == 1 ? 33 : 0xffff;
    const auto n = callbacks.picks(ctx, mine, sizeof mine);
    CHECK(n == 21 && mine[20] == (picker == 1 ? 33 : 0xff));
    CHECK(!std::strcmp(profile->PauseRule(), "1"));
    std::memcpy(theirs, mine, n);
    theirs[3] = 1;
    theirs[4] = 5;
    theirs[19] = picker == 2 ? 0 : 0xff;
    theirs[20] = picker == 2 ? 31 : 0xff;
    const auto len = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
    status.ports = 1;
    CHECK(len && !callbacks.load(ctx, setup, len));
    callbacks.note(ctx, "loading", "");
    const auto stage = Lobby().stage;
    CHECK(picker ? stage == (picker == 1 ? 33 : 31) :
                   std::find(Stages.begin(), Stages.end(), stage) != Stages.end());
    callbacks.note(ctx, "playing", "");
    if (winner == -2)
    {
      if (which == "--bracket-desync")
        CHECK(!callbacks.next_game(ctx, OMC_DESYNC, nullptr));
      callbacks.note(ctx, "over", which == "--bracket-desync" ? "desync" : "left:timeout");
      CHECK(!aborts && reported.empty() && !GameSession::Active());
      GameSession::Release();
      Cup::Rejoin(6);
      CHECK(Cup::Read().generation == 6 && arm(3, 2, counted));
      callbacks.note(ctx, "meeting", "");
      callbacks.note(ctx, "connected", "");
      CHECK(GameSession::Claim(Games::Cup));
      CHECK(Lobby().game == 2 && Lobby().session_wins[0] == 1 && Lobby().stage_pickers == 2);
      continue;
    }
    omc_result result{};
    result.n_ports = 2;
    result.ports[1].port = 1;
    result.ports[0].placement = winner == 1 ? 2 : 1;
    result.ports[1].placement = winner == 0 ? 2 : 1;
    if (winner >= 0)
      counted.push_back(winner);
    const bool again = callbacks.next_game(ctx, OMC_RESULT, &result);
    if (again)
    {
      callbacks.note(ctx, "between", "Match over");
      profile->Ended("Match over");
      CHECK(!aborts && reported.empty() && Lobby().game == before.game + 1);
    }
    else
      callbacks.note(ctx, "over", "Match over");
  }
  CHECK(Cup::Read().Complete() && reported == counted && !aborts && !GameSession::Active());
  Cup::Verdict("bracket", "pending");
  CHECK(!Cup::Read().terminal);
  if (conflict)
  {
    // Replay the other machine's claim independently. It rejoins at 1-0,
    // then reports two P2 wins. Neither client may decide the dispute.
    const auto first = reported;
    reported.clear();
    GameSession::Release();
    Cup::Begin(7);
    CHECK(arm(3, 2, {0}));
    status.host = 0;
    status.ports = 2;
    callbacks.note(ctx, "meeting", "");
    callbacks.note(ctx, "connected", "");
    CHECK(GameSession::Claim(Games::Cup));
    for (unsigned game = 2; game <= 3; ++game)
    {
      CHECK(Lobby().local_port == 1 && Lobby().game == game);
      lock.game = game;
      lock.stage_pick = game == 2 ? 31 : 0xffff;
      const auto n = callbacks.picks(ctx, theirs, sizeof theirs);
      CHECK(n == 21 && theirs[3] == 1 && theirs[20] == (game == 2 ? 31 : 0xff));
      std::memcpy(mine, theirs, n);
      mine[3] = 0;
      mine[4] = 5;
      mine[19] = game == 2 ? 0xff : 0;
      mine[20] = game == 2 ? 0xff : 33;
      const auto len = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
      CHECK(len && !callbacks.load(ctx, setup, len));
      callbacks.note(ctx, "loading", "");
      CHECK(Lobby().stage == (game == 2 ? 31 : 33));
      callbacks.note(ctx, "playing", "");
      omc_result r{};
      r.n_ports = 2;
      r.ports[1].port = 1;
      r.ports[0].placement = 2;
      r.ports[1].placement = 1;
      CHECK(bool(callbacks.next_game(ctx, OMC_RESULT, &r)) == (game == 2));
      if (game == 2)
      {
        callbacks.note(ctx, "between", "Match over");
        profile->Ended("Match over");
      }
    }
    callbacks.note(ctx, "over", "Match over");
    CHECK(first == std::vector<int>({0, 0}) && reported == std::vector<int>({0, 1, 1}));
    Cup::Verdict("bracket", first == reported ? "confirmed" : "organizer");
  }
  else
    Cup::Verdict("bracket", "confirmed");
  CHECK(Cup::Read().terminal && Cup::Read().text ==
        (conflict ? "The organizer will decide this match." : "Match confirmed."));
}

static void RankedTest(std::string_view which)
{
  using namespace OmcKit;
  using namespace OmcKit::PPOM;
  ranked = true;
  const auto valid = +[](uint8_t f) { return f < 10; };
  {
    // Orca writes these. Ours must take each one and write the same bytes for the same step.
    static constexpr const char* packets[][2] = {
#include "orca/steps.inc"
    };
    std::array<Step, 2> sides;
    std::string_view game;
    size_t locked = 0, struck = 0, settled = 0;
    for (const auto& [name, hex] : packets)
    {
      if (game != name)
        sides = {};
      game = name;
      std::vector<uint8_t> bytes;
      for (std::string_view h = hex; !h.empty(); h.remove_prefix(2))
        bytes.push_back(uint8_t(std::stoi(std::string(h.substr(0, 2)), nullptr, 16)));
      auto& side = sides[bytes[4]];
      CHECK(side.Accept(bytes, bytes[3], bytes[4], valid) && side.Bytes() == bytes);
      locked += side.fighter != 0xff;
      struck += !side.actions.empty();
      settled += side.stage != 0xff;
    }
    CHECK(std::size(packets) == 58 && locked && struck && settled);
  }
  Step peer;
  const std::vector<uint8_t> good{0x42, 0x53, 1, 1, 1, 5, 0, 7, 0, 181, 1, 0xff, 2, 4, 9};
  CHECK(peer.Accept(good, 1, 1, valid) && peer.Bytes() == good);
  CHECK(!peer.Accept(good, 2, 1, valid) && !peer.Accept(good, 1, 0, valid));
  for (size_t index : {0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14})
  {
    auto bad = good;
    bad[index] = index == 11 ? 0 : bad[index] + 1;
    CHECK(!peer.Accept(bad, 1, 1, valid) && peer.Bytes() == good);
  }
  auto short_list = good;
  short_list.pop_back();
  CHECK(!peer.Accept(short_list, 1, 1, valid));
  short_list[12] = 1;
  CHECK(!peer.Accept(short_list, 1, 1, valid));
  ArmSet();
  detail::EndSet("left:timeout");
  CHECK(!aborts && reported.empty() && set_log.back() == "shared set: link ended without a report");
  ArmSet();
  detail::EndSet("You left the match");
  detail::EndSet("left:quit");
  CHECK(aborts == 1 && set_log.back() == "shared set: abort accepted by library");
  aborts = 0;
  refuse_report = which == "--refused";
  ArmSet();
  CHECK(GameSession::Claim(OmcKitMenu::Games::BestOfThree));
  void* ctx = callbacks.ctx;
  auto& lock = Gprb::Session::local;
  uint8_t mine[64]{}, setup[OMC_BPP0_MAX_SETUP]{};
  const auto pick = [&] { return callbacks.picks(ctx, mine, sizeof mine); };
  CHECK(!pick() && sent_step == std::vector<uint8_t>({0x42, 0x53, 1, 1, 0, 0xff, 0, 0xff,
                                                     0xff, 0xff, 0, 0xff, 0}));
  if (which == "--missing")
  {
    steps.since -= std::chrono::seconds(16);
    CHECK(!pick() && leaves == 1 && !aborts && reported.empty());
    CHECK(set_log.back() == "shared set: link ended without a report");
    return;
  }
  const std::vector<int> winners = which == "--desync" ? std::vector<int>{-1,-1,-1} :
                                   which == "--sweep" ? std::vector<int>{0,0} :
                                                       std::vector<int>{0,2,1,0};
  for (size_t i = 0; i < winners.size(); ++i)
  {
    const auto game = static_cast<uint8_t>(i + 1);
    const bool repeat = steps.restart || steps.previous_winner == 0xfe;
    auto& own = steps.mine;
    CHECK(own.game == game);
    lock.ready = true;
    lock.game = game;
    lock.char_kind = repeat ? 8 : 3;
    steps.can_lock = true;
    if (!i)
      own.ping = 181, own.answer = 1;
    Step other;
    other.game = game;
    other.port = 1;
    other.fighter = 5;
    if (!i)
      other.ping = 72, other.answer = 1;
    committed = false;
    peer_step = other.Bytes();
    CHECK(!pick() && own.fighter == 3 && steps.peer.fighter == 5);
    lock.char_kind = 7;
    lock.ready = false;  // cannot take back a character
    if (!steps.restart)
    {
      own.actions = {1, 46};
      other.actions = {4, 9};
    }
    own.stage = 33;
    CHECK(!pick() && sent_step == own.Bytes());
    other.stage = which == "--conflict" ? 9 : 33;
    peer_step = other.Bytes();
    if (i == 1)
    {
      // A final proposal can reach us before the last stage acknowledgement.
      peer_step = {0, 1, 1, 1, 5};
      peer_step.resize(21);
      peer_step.back() = 33;
      committed = true;
    }
    const auto n = pick();
    if (which == "--conflict")
    {
      CHECK(!n && aborts == 1 && reported.empty());
      return;
    }
    CHECK(n == 21 && mine[4] == 3 && mine[20] == 33);
    std::vector<uint8_t> theirs(mine, mine + n);
    theirs[3] = 1;
    theirs[4] = 5;
    if (which == "--wrong-fighter")
    {
      theirs[4] = 6;
      CHECK(!callbacks.setup(ctx, mine, n, theirs.data(), n, setup, sizeof setup));
      CHECK(aborts == 1 && reported.empty());
      return;
    }
    const auto len = callbacks.setup(ctx, mine, n, theirs.data(), n, setup, sizeof setup);
    status.ports = 1;
    CHECK(len && !callbacks.load(ctx, setup, len));
    callbacks.note(ctx, "loading", "");
    callbacks.note(ctx, "playing", "");
    omc_result r{};
    r.n_ports = 2;
    r.ports[1].port = 1;
    r.ports[0].placement = winners[i] == 1 ? 2 : 1;
    r.ports[1].placement = winners[i] == 0 ? 2 : 1;
    const bool again = winners[i] < 0 ? callbacks.next_game(ctx, OMC_DESYNC, nullptr) :
                                       callbacks.next_game(ctx, OMC_RESULT, &r);
    CHECK(again == (i + 1 < winners.size()));
    if (again)
    {
      CHECK(reported.empty() && !aborts);
      callbacks.note(ctx, "between", "Match over");
      profile->Ended("Match over");
      if (i == 0 && which == "--ranked")
      {
        // Native owns the room socket. Its status can reconnect after the
        // original queue ticket expired without touching our player link.
        MockClock::time += std::chrono::seconds(310);
        status_json = R"({"phase":"reconnecting"})";
        OmcKitFind::Poll();
        MockClock::time += std::chrono::seconds(2);
        status_json = R"({"phase":"matched"})";
        OmcKitFind::Poll();
        CHECK(GameSession::Active() && !aborts && reported.empty());
      }
      const auto lobby = Lobby();
      CHECK(lobby.game == game + 1 && !lobby.stage_pickers && lobby.connected);
      CHECK(lobby.desynced == (winners[i] < 0));
      if (winners[i] == 2)
        CHECK(lobby.session_wins[0] == 1 && !lobby.session_wins[1]);
    }
  }
  callbacks.note(ctx, "over", "Match over");
  CHECK(!GameSession::Active());
  if (refuse_report)
  {
    CHECK(set_log.back() == "shared set: report refused by library" && !detail::awaiting_verdict);
    CHECK(detail::report_refused && reported == std::vector<int>({0,1,0}));
    CHECK(Lobby().session_wins[0] == 1 && Lobby().session_wins[1] == 1 && Lobby().last_winner == 0xff);
    detail::EndSet("You left the match");
    CHECK(!aborts && !detail::receipt.report);
    return;
  }
  if (which != "--desync")
  {
    CHECK(set_log.back() == "shared set: report accepted by library" && detail::awaiting_verdict);
    detail::EndSet("You left the match");
    CHECK(!aborts && detail::awaiting_verdict);
  }
  if (which == "--desync")
    CHECK(aborts == 1 && reported.empty() && Lobby().desync_cancelled);
  else if (which == "--sweep")
    CHECK(!aborts && reported == std::vector<int>({0,0}));
  else
    CHECK(!aborts && reported == std::vector<int>({0,1,0}));
}

#ifdef BO_YOUGAME_CARD
#include "profiles/BrawlOnlineDirect.h"
#endif
int main(int argc, char** argv)
{
  const auto idle = [] {
    GCPadStatus pad{};
    for (int tick = 0; tick < 200; ++tick)
    {
      OmcKitFind::Poll();
      CHECK(!OmcKitFind::AppPad(0, &pad));
      CHECK(!OmcKit::GameSession::Service());
      OmcKitPool::Search(0, {}, {}, "{}");
    }
    CHECK(!mock_starts && !mock_updates && !mock_native_calls && find_method.empty());
  };
  const bool offline = argc == 2 && !std::strcmp(argv[1], "--offline-start");
  if (argc == 2 && !std::strcmp(argv[1], "--settings-only"))
  {
    idle();  // no running core
    OmcKitFind::ShutdownClient();
    CHECK(!mock_native_calls && !mock_starts);
    return 0;
  }
  if (offline)
    idle();
  using Mode = Online::Matchmaking::Mode;
  const auto wait = OmcKit::PPOM::Target(7, Mode::Unranked, "");
  CHECK(wait.generation == 7 && wait.mode == Mode::Unranked && wait.seats == 2 && wait.code.empty());
  CHECK(wait.target_json == R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})");
  CHECK(!OmcKit::PPOM::Target(0, Mode::Unranked, "").generation);
  CHECK(!OmcKit::PPOM::Target(7, static_cast<Mode>(99), "").generation);
  using namespace OmcKitMenu;
  using OmcKit::DriverState;
  SConfig::GetInstance().game_id = "RSBE01";
  status.state = "idle";
  CHECK(OmcKit::Install({}, {.save = [](int64_t f) {
                              CHECK(f == OMC_BPP0_START_FRAME);
                              CHECK(Core::System::GetInstance().determinism == std::vector<bool>{true});
                            },
                            .load = [](uint32_t) { return false; }}));
  OmcKit::PatchHooks(Core::System::GetInstance());
  CHECK(profile && profile->game_owned && OmcKit::DriverProfile() == OMC_BPP0_PROFILE);
  if (argc == 2 && !std::strcmp(argv[1], "--app-start"))
  {
    // YouGame started the game: connected before any search, so its hello can bring a tournament code.
    mock_transport = YG_TRANSPORT_STDIO;
    app_hello = R"({"app":true,"signedIn":true,"omcCupCode":"KFQBTX","netBroker":{"mode":"yougame"}})";
    for (int tick = 0; tick < 200; ++tick)
      OmcKitFind::Poll();
    CHECK(mock_starts == 1 && mock_updates && mock_ready);
    mock_ready(nullptr);
    OmcKitFind::Poll();
    CHECK(OmcKit::Cup::TakeAppCode() == "KFQBTX");
    CHECK(find_method.empty() && queue_request.empty() && !OmcKitFind::Searching());
    CHECK(!OmcKit::InMatch() && !OmcKit::GameSession::Owned());
    OmcKitFind::ShutdownClient();
    OmcKit::Detach();
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]).starts_with("--app-ranked"))
  {
    using namespace OmcKit::PPOM;
    const std::string_view which = argv[1];
    mock_transport = YG_TRANSPORT_STDIO;
    OmcKitFind::Poll();
    CHECK(mock_ready && CardMenuState() == 4 && !CardRankedTarget(7).generation);
    const auto search = [](uint64_t generation, const std::string& target) {
      queue_request.clear();
      const auto offer = ranked_offer.load();
      OmcKitPool::Search(generation, [offer](uint64_t) { return offer == ranked_offer.load(); },
                         [](uint64_t) { return false; }, target.c_str());
    };
    const char* offered = R"({"account":"test","omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})";
    app_hello = offered;
    auto& api = TestMatchApi();
    const auto v5 = api;
    api.set_report = nullptr;
    mock_ready(nullptr);
    CHECK(CardMenuState() == 4);
    api = v5;
    api.set_abort = nullptr;
    mock_ready(nullptr);
    CHECK(CardMenuState() == 4);
    api = v5;
    mock_ready(nullptr);
    CHECK(CardMenuState() == 5 && !CardRankedTarget(0).generation);
    const auto target = CardRankedTarget(8);
    CHECK(target.generation == 8 && target.mode == Mode::Ranked && target.seats == 2 && target.code.empty());
    search(8, target.target_json);
    CHECK(find_method == "queue" && queue_request.find(R"("guest":false)") != std::string::npos);
    CHECK(queue_request.find(R"("mode":"bo3")") != std::string::npos &&
          queue_request.find(R"("pool":"omc-0:pplus-bo3")") != std::string::npos);
    CHECK(queue_request.find(R"("seats":1)") != std::string::npos);
    for (const auto* field : {"own_mm", "account", "channel", "engine_release", "joint_pool", "ranked"})
      CHECK(queue_request.find(field) == std::string::npos);
    OmcKitFind::Cancel();
    uint64_t generation = 8;
    CHECK(mock_push);
    for (const auto* event : {"signedOut", "accountChanged", "signInExpired"})
    {
      mock_ready(nullptr);
      search(++generation, target.target_json);
      CHECK(!queue_request.empty() && OmcKitFind::Searching());
      mock_push(nullptr, event, "{}");
      OmcKitFind::Poll();
      CHECK(CardMenuState() == 4 && !OmcKitFind::Searching());
      search(++generation, target.target_json);
      CHECK(queue_request.empty());  // the cached launch hello is still present
    }
    app_hello = R"({"signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})";
    mock_ready(nullptr);
    CHECK(CardMenuState() == 5);
    search(++generation, target.target_json);
    CHECK(!queue_request.empty());
    mock_ready(nullptr);  // a new connection, even if the new player can also play
    OmcKitFind::Poll();
    CHECK(CardMenuState() == 5 && !OmcKitFind::Searching());
    for (const char* denied : {
      R"({"siteUrl":"https://yougame.co","signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})",
      R"({"account":"guest","omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})",
      R"({"signedIn":"true","account":"test","omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})",
      R"({"app":false,"signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})",
      R"({"playerPending":"true","signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})",
      R"({"signedIn":true,"netBroker":{"mode":"yougame"},"omcMenuModes":["bo3"]})",
      R"({"signedIn":false,"account":"test","omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["bo3"]})",
      R"({"playerPending":true,"signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["bo3"]})",
      R"({"signedIn":true,"omcNativeRanked":true,"netBroker":{"mode":"yougame"},"omcMenuModes":["bo3"]})",
      R"({"signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":{"0":"bo3"}})",
      R"({"signedIn":true,"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo30"]})",
      R"({"signedIn":true,"omcNativeRanked":1,"omcMenuModes":["bo3"]})",
      R"({"omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["bo3"]})"})
    {
      app_hello = denied;
      mock_ready(nullptr);
      CHECK(CardMenuState() == 4 && !CardRankedTarget(9).generation);
      search(++generation, target.target_json);
      CHECK(queue_request.empty());
    }
    app_hello = offered;  // incomplete refresh after a production hello
    mock_ready(nullptr);
    CHECK(CardMenuState() == 4);
    app_hello = R"({"siteUrl":"https://staging.yougame.co","account":"test","omcNativeRanked":1,"netBroker":{"mode":"yougame"},"omcMenuModes":["unranked","bo3"]})";
    mock_transport = YG_TRANSPORT_LOCAL;
    mock_ready(nullptr);
    CHECK(CardMenuState() == 4);
    mock_transport = YG_TRANSPORT_STDIO;
    mock_ready(nullptr);
    CHECK(CardMenuState() == 5);
    for (const auto* invalid : {
        R"({"mode":"bo3","pool":"omc-0:pplus"})",
        R"({"mode":"bo3","pool":"omc-0:pplus-bo3","seats":2})",
        R"({"mode":"bo3","pool":"omc-0:pplus-bo3","channel":"other"})",
        R"({"mode":"bo3","pool":"omc-0:pplus-bo3","joint_pool":true})",
        R"({"mode":"bo3","pool":"omc-0:pplus-bo3","omc_engine_release":"other"})",
        R"({"mode":"bo3","pool":"omc-0:pplus-bo3","ranked":true})"})
    {
      search(++generation, invalid);
      CHECK(queue_request.empty());
    }
    app_hello = nullptr;
    OmcKitFind::Poll();
    CHECK(CardMenuState() == 4);
    app_hello = offered;
    mock_ready(nullptr);

    // A refused driver handoff already released the link. It cannot send a void.
    status_json = R"({"set":{"id":"0123456789abcdef0123456789abcdef","bestOf":3,"winsRequired":2,"expires":1800001800000}})";
    api.set_abort = [](const char*) { return ++aborts; };
    search(++generation, target.target_json);
    CHECK(queue_request.find(R"("staging":true)") != std::string::npos);
    legacy_group = true;  // empty link, no ticket
    OmcKitFind::Poll();
    legacy_group = false;
    CHECK(legacy_releases == 1 && !aborts && !mock_reports && !OmcKit::detail::receipt.report);

    // Exercise the real set-status bridge and link release with a synthetic ticket.
    static bool released = false;
    static const auto ready = v5.next;
    api.next = [](yg_match_event* event, omc_link* link) {
      const int result = ready(event, link);
      link->done = [](void*) {
        CHECK(mock_reports == 1 && mock_report == std::vector<int>({1, 0, 1}) && !aborts);
        released = true;
      };
      return result;
    };
    const bool refused = which == "--app-ranked-refused";
    if (refused)
      api.set_report = [](const char*, const int* games, size_t n) {
        ++mock_reports;
        mock_report.assign(games, games + n);
        return 0;
      };
    search(++generation, target.target_json);
    room = true;
    ticket_mode = "bo3";
    OmcKitFind::Poll();
    CHECK(OmcKit::detail::SetWin(1, false) && OmcKit::detail::SetWin(0, false) && !mock_reports);
    CHECK(OmcKit::detail::SetWin(1, true) == !refused && mock_reports == 1 && !released);
    OmcKit::Detach();
    CHECK(released && OmcKit::detail::awaiting_verdict == !refused);
    OSD::last.clear();
    const auto verdict = [](const char* json, bool waiting) {
      status_json = json;
      MockClock::time += std::chrono::seconds(1);
      OmcKitFind::Poll();
      CHECK(OmcKit::detail::awaiting_verdict == waiting && !aborts && mock_reports == 1);
    };
    const char* confirmed = R"({"set_result":{"id":"0123456789abcdef0123456789abcdef","status":"confirmed"}})";
    const char* pending = R"({"set_result":{"id":"0123456789abcdef0123456789abcdef","status":"pending"}})";
    if (refused)
    {
      verdict(confirmed, false);
      CHECK(OSD::last == "Couldn't submit the ranked set. Result unconfirmed.");
    }
    else
    {
      verdict(R"({"set_result":{"id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","status":"confirmed"}})", true);
      verdict(R"({"set_result":{"id":"0123456789abcdef0123456789abcdef","status":"organizer"}})", true);
      CHECK(OSD::last.empty());
      verdict(pending, true);
      CHECK(OSD::last == "Waiting for ranked set confirmation.");
      OSD::last.clear();
      verdict(pending, true);
      CHECK(OSD::last.empty());
      if (which == "--app-ranked-requeue" || which == "--app-ranked-late")
      {
        const bool late = which == "--app-ranked-late";
        status_json = late ? confirmed : pending;
        // Detach above proved that link.done ran. Give the next search a driver again.
        room = false;
        private_event = -1;
        CHECK(OmcKit::Install({}, {.save = [](int64_t) {}, .load = [](uint32_t) { return false; }}));
        OmcKit::PatchHooks(Core::System::GetInstance());
        search(++generation, target.target_json);
        CHECK(!queue_request.empty() && OmcKitFind::Searching() && !OmcKit::detail::awaiting_verdict);
        CHECK(OSD::last == (late ? "Ranked set confirmed." : "Previous ranked set still unconfirmed."));
      }
      else if (which == "--app-ranked-void")
      {
        verdict(R"({"set_result":{"id":"0123456789abcdef0123456789abcdef","status":"void"}})", false);
        CHECK(OSD::last == "Ranked set voided.");
      }
      else
      {
        verdict(confirmed, false);
        CHECK(OSD::last == "Ranked set confirmed.");
      }
    }
    OSD::last.clear();
    verdict(confirmed, false);
    CHECK(OSD::last.empty());
    OmcKit::Detach();
    OmcKitFind::ShutdownClient();
    return 0;
  }
#ifdef BO_YOUGAME_CARD
  if (argc == 2 && !std::strcmp(argv[1], "--app-direct"))
  {
    mock_transport = YG_TRANSPORT_STDIO;
    using namespace OmcKit::PPOM;
    const char* offered = R"({"app":true,"signedIn":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["unranked","direct"]})";
    app_hello = offered;
    OmcKitFind::Poll();
    CHECK(mock_ready && mock_client_caps.find(" omcdirect") != mock_client_caps.npos);
    mock_ready(nullptr);
    const auto offer = app_direct_offer.load();
    CHECK(offer && mock_code_body.empty() && app_direct_code.Read().empty());
    OmcKitFind::Poll();
    CHECK(mock_code_body == "{}" && sign_in_answer);
    yg_result reply{1, R"({"code":"A#42"})"};
    reply.id = 2;
    sign_in_answer(nullptr, &reply);
    CHECK(app_direct_code.Read().empty());
    reply.id = 1;
    sign_in_answer(nullptr, &reply);
    CHECK(app_direct_code.Read() == "A#42" && !app_direct_code.TakeRequest());
    uint64_t generation = 0;
    const auto search = [&](const std::string& target) {
      queue_request.clear();
      find_method.clear();
      OmcKitPool::Search(++generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                         target.c_str());
    };
    const auto first = OfferedDirectTarget(1, offer, "PLAY#314");
    search(first.target_json);
    CHECK(find_method == "direct" && queue_request.find(R"("direct":"PLAY#314")") != queue_request.npos);
    CHECK(queue_request.find("bo_offer") == queue_request.npos);
    CHECK(queue_request.find(R"("account":"auto")") != queue_request.npos);
    CHECK(queue_request.find(R"("guest":false)") != queue_request.npos);
    CHECK(queue_request.find(R"("staging":true)") != queue_request.npos);
    CHECK(queue_request.find("connect_code") == queue_request.npos && queue_request.find("player_name") == queue_request.npos);
    status_json = R"({"code":"choose_opponent_game"})";
    private_event = YG_MATCH_FAILED;
    OmcKitFind::Poll();
    CHECK(OmcKit::PPOM::direct_refusal.Asking(generation));
    CHECK(!OmcKit::PPOM::direct_refusal.Asking(generation + 1));
    private_event = -1;
    status_json.clear();
    for (unsigned source : {1u, 2u})
    {
      search(OfferedDirectTarget(generation + 1, offer, "PLAY#314", source).target_json);
      CHECK(find_method == "direct" && queue_request.find("PLAY#314") != queue_request.npos);
      CHECK(queue_request.find(source == 1 ? R"("opponent_game":"yougame")" :
                                           R"("opponent_game":"brawl-online")") != queue_request.npos);
      CHECK(queue_request.find(R"("guest":false)") != queue_request.npos);
      OmcKitFind::Cancel();
    }
    search(OmcKit::PPOM::DirectTarget(2, "PLAY#314", "BO#23").target_json);
    CHECK(queue_request.empty() && find_method.empty());
    search(OfferedDirectTarget(3, offer, "TEST#12").target_json);
    CHECK(find_method == "direct" && queue_request.find("TEST#12") != queue_request.npos);
    CHECK(queue_request.find("PLAY#314") == queue_request.npos);
    queue_request.clear();
    status_json = R"({"code":"code_required"})";
    private_event = YG_MATCH_FAILED;
    OmcKitFind::Poll();
    CHECK(!OmcKitFind::Searching() && queue_request.empty());
    private_event = -1;
    status_json.clear();
    mock_ready(nullptr);
    CHECK(app_direct_offer && app_direct_offer != offer && app_direct_code.Read().empty());
    // A late code refusal for the old player must not sign out this player.
    const yg_result expired{0, "", "signedOut"};
    sign_in_answer(nullptr, &expired);
    CHECK(app_direct_offer && !app_direct_signed_out);
    OmcKitFind::Poll();
    sign_in_answer(nullptr, &expired);
    CHECK(!app_direct_offer && app_direct_signed_out && app_direct_code.Read().empty());
    mock_ready(nullptr);
    CHECK(app_direct_offer && !app_direct_signed_out && app_direct_code.Read().empty());
    app_direct_code.Answer(offer, "A#42");
    CHECK(app_direct_code.Read().empty());
    search(first.target_json);
    CHECK(queue_request.empty() && find_method.empty());
    // The ticket may fail before a push. The cached hello still says signed in.
    const auto ticket = OfferedDirectTarget(1, app_direct_offer, "A#42");
    search(ticket.target_json);
    CHECK(find_method == "direct" && OmcKitFind::Searching());
    status_json = R"({"code":"signedOut"})";
    private_event = YG_MATCH_FAILED;
    OmcKitFind::Poll();
    CHECK(!OmcKitFind::Searching() && !app_direct_offer && app_direct_signed_out);
    CHECK(std::string_view(DirectUnavailable()).starts_with("Sign in"));
    private_event = -1;
    status_json.clear();
    search(ticket.target_json);
    CHECK(queue_request.empty() && find_method.empty());
    for (const auto* event : {"signedOut", "accountChanged", "signInExpired"})
    {
      mock_ready(nullptr);
      CHECK(!app_direct_signed_out);
      const auto fresh = OfferedDirectTarget(1, app_direct_offer, "A#42");
      search(fresh.target_json);
      CHECK(find_method == "direct" && OmcKitFind::Searching());
      mock_push(nullptr, event, "{}");
      OmcKitFind::Poll();
      CHECK(!OmcKitFind::Searching());
      CHECK(!app_direct_offer && app_direct_code.Read().empty());
      CHECK(app_direct_signed_out == (std::string_view(event) != "accountChanged"));
      search(fresh.target_json);  // stale hello still names the previous player
      CHECK(queue_request.empty() && find_method.empty());
    }
    for (const char* denied : {
        R"({"signedIn":true,"netBroker":{"version":1,"mode":"yougame"}})",
        R"({"signedIn":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct2"]})",
        R"({"signedIn":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":{"0":"direct"}})",
        R"({"signedIn":true,"netBroker":{"version":2,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"signedIn":true,"netBroker":{"version":1,"mode":"other"},"omcMenuModes":["direct"]})",
        R"({"account":"test","netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"account":"test","signedIn":false,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"account":"test","signedIn":1,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":1,"signedIn":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"signedIn":true,"playerPending":"false","netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"account":"guest","netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"signedIn":true,"playerPending":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":false,"signedIn":true,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})",
        R"({"app":true,"signedIn":true,"siteUrl":"https://yougame.co","netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})"})
    {
      app_hello = denied;
      mock_ready(nullptr);
      CHECK(!app_direct_offer);
      search(first.target_json);
      CHECK(queue_request.empty() && find_method.empty());
    }
    app_hello = R"({"app":true,"signedIn":false,"netBroker":{"version":1,"mode":"yougame"},"omcMenuModes":["direct"]})";
    mock_ready(nullptr);
    search(first.target_json);
    CHECK(queue_request.empty() && find_method.empty());
    OmcKitFind::ShutdownClient();
    OmcKit::Detach();
    return 0;
  }
#endif
  if (argc == 2 && !std::strcmp(argv[1], "--app-search"))
  {
    // Started from the app: "update required" (2) keeps the code page open, signed in stays signed in.
    using OmcKit::PPOM::MenuState;
    CHECK(MenuState(0) == 3 && MenuState(1) == 1 && MenuState(2) == 3);
    mock_transport = YG_TRANSPORT_STDIO;
    app_hello = R"({"app":true,"netBroker":{"mode":"yougame"}})";
    OmcKitPool::Search(wait.generation, [](uint64_t) { return true; },
                       [](uint64_t) { return false; }, wait.target_json.c_str());
    CHECK(mock_starts == 1 && mock_client_slug.empty());
    CHECK(find_method == "queue" && queue_request.find(R"("slug":"app-game")") != std::string::npos);
    CHECK(queue_request.find("test-game") == std::string::npos);
    CHECK(queue_request.find(R"("staging":true)") != std::string::npos);
    // An old copy: its page on the screen, and no search goes on, not even the game's own.
    auto generation = wait.generation;
    const auto search = [&] {
      OmcKitPool::Search(generation, [&](uint64_t g) { return g == generation; },
                         [](uint64_t) { return false; }, wait.target_json.c_str());
    };
    const auto refuse = [&](const char* code) {
      queue_request.clear();
      OSD::last.clear();
      Online::Client::cleanups = 0;
      status_json = std::string(R"({"code":")") + code + R"(","error":"Library-only notice"})";
      private_event = YG_MATCH_FAILED;
      OmcKitFind::Poll();
      private_event = -1;
      MockClock::time += std::chrono::minutes(2);
      OmcKitFind::Poll();
    };
    for (const std::string site : {"staging.yougame.co", "yougame.co"})
    {
      const std::string hello = R"({"app":true,"netBroker":{"mode":"yougame"},"siteUrl":"https://)" + site + R"("})";
      app_hello = hello.c_str();
      mock_ready(nullptr);
      for (const char* code : {"update_required", "old_build", "build_replaced"})
      {
        OmcKitFind::Cancel();
        ++generation;
        search();
        CHECK(OmcKitFind::Searching());
        refuse(code);
        CHECK(OSD::last == "This version is out of date. Get the new one at " + site + "/g/app-game.");
        CHECK(Online::Client::cleanups == 1 && !OmcKitPool::Pending(generation));
        search();
        CHECK(queue_request.empty() && !OmcKitFind::Searching() && Online::Client::cleanups == 1);
      }
      app_hello = nullptr;
    }
    app_hello = R"({"app":true,"netBroker":{"mode":"yougame"}})";
    ++generation;
    search();
    for (int i = 1; i <= 3; ++i)
    {
      refuse("app_not_ready");
      CHECK(Online::Client::cleanups == (i == 3) && OSD::last.empty() == (i < 3));
      search();
      CHECK(OmcKitFind::Searching() == (i < 3));
    }
    CHECK(OSD::last == "YouGame isn't ready. Restart the YouGame app, then search again.");
    // A newer version is out and this copy still plays: the line once, and the search goes on.
    OSD::last.clear();
    Online::Client::cleanups = 0;
    ++generation;
    search();
    status_json = R"({"queued":true,"newer_version":true})";
    // Brawl Online's server asked for the update already: no second line.
    Online::Client::GetUser().state = Online::AppState::UpdateRequired;
    MockClock::time += std::chrono::seconds(2);
    OmcKitFind::Poll();
    CHECK(OmcKitFind::Searching() && OSD::last.empty());
    Online::Client::GetUser().state = Online::AppState::LoggedIn;
    for (int i = 0; i < 3; ++i)
    {
      MockClock::time += std::chrono::seconds(2);
      OmcKitFind::Poll();
      CHECK(OmcKitFind::Searching() && !Online::Client::cleanups && OSD::last.empty() == (i != 0));
      if (!i)
        CHECK(OSD::last == "This version is out of date. Get the new one at yougame.co/g/app-game.");
      OSD::last.clear();
    }
    status_json.clear();
    // Cancelled just before the answer: the player's next search is left alone.
    ++generation;
    search();
    const auto old = std::exchange(generation, 0);
    refuse("old_build");
    CHECK(!Online::Client::cleanups && !OmcKitPool::Pending(old) && !OmcKitFind::Searching());
    OmcKitFind::Cancel();
    OmcKitFind::ShutdownClient();
    OmcKit::Detach();
    return 0;
  }
  if (offline)
  {
    idle();  // offline game attached
    const auto search = [&](bool active) {
      OmcKitPool::Search(wait.generation, [active](uint64_t) { return active; },
                         [](uint64_t) { return false; }, wait.target_json.c_str());
    };
    search(false);  // abandoned before the UI saw it
    idle();
    app_hello = R"({"app":false,"signedIn":false})";
    search(true);
    CHECK(mock_starts == 1 && mock_native_calls && find_method == "queue");
    CHECK(mock_client_slug == "test-game" && mock_client_staging == 1);
    CHECK(mock_client_version == "1.2.3" && queue_request.find(R"("version":"1.2.3")") != std::string::npos);
    CHECK(queue_request.find(R"("slug":"test-game")") != std::string::npos);
    CHECK(queue_request.find(R"("staging":true)") != std::string::npos);
    private_event = YG_MATCH_STATUS;
    OmcKitFind::Poll();
    search(true);
    CHECK(mock_updates == 1 && mock_starts == 1);
    OmcKitFind::Cancel();
    OmcKitFind::ShutdownClient();
    OmcKit::Detach();
    return 0;
  }
  if (argc == 2 && (!std::strcmp(argv[1], "--code-shared") || !std::strcmp(argv[1], "--room-renew")))
  {
    app_hello = R"({"app":false,"signedIn":false})";
    using namespace std::chrono_literals;
    using OmcKit::PPOM::RoomSearch;
    RoomSearch host;
    const auto now = RoomSearch::Clock::time_point{};
    unsigned claims = 0;
    const auto search = [&] {
      const auto& wait = host.Wait();
      CHECK(wait.generation && wait.code == "KFQB");
      OmcKitPool::Search(wait.generation, [](uint64_t) { return true; },
                         [&](uint64_t) { ++claims; return false; }, wait.target_json.c_str());
      CHECK(OmcKitPool::Pending(wait.generation));
    };
    // Feed the response fields visible through Native's status().
    // The room phase need not change when the POST completes or a second host arrives.
    host.Mirror("KFQB", now);
    search();
    CHECK(find_method == "create_room");
    private_phase = "room";
    private_event = YG_MATCH_STATUS;
    status_json = R"({"phase":"room"})";
    OmcKitFind::Poll();
    const auto first = host.Wait().generation;
    CHECK(OmcKitFind::HostedRoom(first).empty());
    CHECK(!OmcKitFind::ShowHostedCode(first, "KFQB"));  // old library
    private_event = -1;
    // The ticket can name the room before Native releases its alias. No phase event is required.
    status_json = R"({"room":"abc123def456","room_welcomed":false})";
    OmcKitFind::Poll();
    CHECK(OmcKitPool::Pending(first) && OmcKitFind::HostedRoom(first).empty());
    CHECK(!OmcKitFind::ShowHostedCode(first, "KFQB"));
    status_json = R"({"room":"abc123def456","room_code":"KFQB","room_welcomed":true})";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::ShowHostedCode(first, "KFQB"));
    CHECK(!OmcKitFind::ShowHostedCode(first + 1, "KFQB") && !OmcKitFind::ShowHostedCode(first, "BCDF"));
    for (const auto* changed : {R"({"room":"abc123def456","room_code":"KFQB","room_welcomed":false})",
                                R"({"room":"abc123def456","room_welcomed":false})",
                                R"({"room":"zzzzzzzzzzzz","room_code":"KFQB","room_welcomed":true})",
                                R"({"room":"abc123def456","room_code":"BCDF","room_welcomed":true})",
                                R"({"room":"abc123def456","room_code":"KFQB","room_welcomed":"true"})"})
    {
      status_json = changed;
      OmcKitFind::Poll();
      CHECK(!OmcKitFind::ShowHostedCode(first, "KFQB"));
      CHECK(OmcKitFind::HostedRoom(first) == "abc123def456");
    }
    status_json = R"({"room":"abc123def456","mode":"unranked","room_code":"KFQB","create_room":true,"until":1800001800000})";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::HostedRoom(first) == "abc123def456");
    CHECK(OmcKitFind::HostedRoom(first + 1).empty());
    CHECK(!OmcKitFind::ShowHostedCode(first, "KFQB"));  // no welcome field
    if (!std::strcmp(argv[1], "--room-renew"))
    {
      const auto before = cancels;
      host.Confirm(OmcKitFind::HostedRoom(first));
      queue_request.clear();
      MockClock::time += 29min + 35s;
      status_json = R"({"t":"room-code","room_code":"KFQB","until":1800003575000})";
      private_event = YG_MATCH_STATUS;
      OmcKitFind::Poll();
      MockClock::time += 60s;
      host.Mirror("KFQB", now + 30min + 35s);
      search();
      private_event = -1;
      OmcKitFind::Poll();
      CHECK(host.Matches(first) && OmcKitFind::HostedRoom(first) == "abc123def456");
      CHECK(queue_request.empty() && cancels == before && !claims && OSD::last.empty());
      OmcKitPool::Search(0, {}, {}, "{}");
      OmcKit::Detach();
      return 0;
    }
    status_json = R"({"t":"room-code","room_code":"KFQB","code_shared":true,"create_room":true})";
    OmcKitFind::Poll();
    OmcKitFind::Poll();
    CHECK(!claims && OmcKitPool::Pending(first) && OmcKitFind::Searching());
    // Even if Native clears status on failure before BO polls, the host can
    // return before its first ping. A silent outage never proves the seat gone.
    private_event = YG_MATCH_FAILED;
    status_json = R"({"code":"unreachable"})";
    OmcKitFind::Poll();
    host.Confirm(OmcKitFind::HostedRoom(first));
    host.Retry(now, OmcKitFind::LastResult().reason);
    host.Mirror("KFQB", now + 2s);
    search();
    CHECK(find_method == "room" && queue_request.find(R"("room":"abc123def456")") != std::string::npos);
    CHECK(queue_request.find("room_code") == std::string::npos && queue_request.find("create_room") == std::string::npos);
    CHECK(queue_request.find(R"("guest":true)") != std::string::npos);
    CHECK(OmcKitFind::HostedRoom(first).empty());
    status_json = R"({"code":"busy","retry_after":7})";
    OmcKitFind::Poll();
    const auto& busy = OmcKitFind::LastResult();
    CHECK(busy.reason == "busy" && busy.retry_after_ms == 7000);
    host.Retry(now + 2s, busy.reason, busy.retry_after_ms);
    host.Mirror("KFQB", now + 8s);
    CHECK(!host.Wait().generation);
    host.Mirror("KFQB", now + 9s);
    search();
    CHECK(find_method == "room");
    private_event = YG_MATCH_STATUS;
    status_json = R"({"phase":"room","room":"abc123def456"})";
    OmcKitFind::Poll();
    host.Confirm(OmcKitFind::HostedRoom(host.Wait().generation));
    status_json = R"({"room":"abc123def456","room_code":"KFQB","room_welcomed":false})";
    OmcKitFind::Poll();
    CHECK(!OmcKitFind::ShowHostedCode(host.Wait().generation, "KFQB"));
    status_json = R"({"room":"abc123def456","room_code":"KFQB","room_welcomed":true})";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::ShowHostedCode(host.Wait().generation, "KFQB"));
    host.Mirror("KFQB", now + 2min);
    CHECK(host.Wait().generation && !host.Expired(now + 2min));
    private_event = YG_MATCH_FAILED;
    status_json = R"({"error":"Room not found. Check the code with your friend.","code":"no_room"})";
    OmcKitFind::Poll();
    CHECK(!OmcKitPool::Pending(host.Wait().generation));
    host.Retry(now + 2min, OmcKitFind::LastResult().reason);
    host.Mirror("KFQB", now + 2min + 2s);
    search();
    CHECK(find_method == "create_room" && queue_request.find(R"("room_code":"KFQB")") != std::string::npos);
    // This time we are the second host. One log per host, no menu notice.
    status_json = R"({"room":"abc123abc123","mode":"unranked","room_code":"KFQB","create_room":true,"until":1800001800000,"code_shared":true})";
    private_event = YG_MATCH_STATUS;
    OmcKitFind::Poll();
    OmcKitFind::Poll();
    CHECK(!claims && OmcKitPool::Pending(host.Wait().generation) && OmcKitFind::Searching());
    OmcKitPool::Search(0, {}, {}, "{}");
    CHECK(OSD::last.empty() && OmcKitFind::LastResult().text.empty());
    OmcKit::Detach();
    return 0;
  }
  if (argc == 2 && (!std::strcmp(argv[1], "--private-direct") ||
                    !std::strcmp(argv[1], "--private-create_room") ||
                    !std::strcmp(argv[1], "--private-room")))
  {
    using namespace OmcKit::PPOM;
    app_hello = R"({"app":false,"signedIn":false})";
    const std::string method = argv[1] + std::strlen("--private-");
    RoomSearch rooms;
    if (method == "room")
      CHECK(rooms.Join("YKFB"));
    else if (method == "create_room")
      rooms.Mirror("KFQB", {});
    const auto target = method == "direct" ? DirectTarget(33, "PLAY#314", "BO#23", direct_on) : rooms.Wait();
    CHECK(target.generation);
    status.host = method != "room";
    unsigned claims = 0;
    OmcKitPool::Search(target.generation,
        [&](uint64_t g) { return g == target.generation; },
        [&](uint64_t g) {
          CHECK(g == target.generation);
          ++claims;
          return OmcKit::GameSession::Claim(Games::Open);
        }, target.target_json.c_str());
    CHECK(find_method == method && OmcKitPool::Pending(target.generation));
    CHECK(queue_request.find("omc_engine_release") == std::string::npos);
    room = true;  // the fake library now returns its private ticket
    OmcKitFind::Poll();
    CHECK(profile->GameOwnsSetup() && profile->kit->Offered() == OMC_BPP0_1V1);
    CHECK(skip_offers == 1);
    CHECK(!claims && !OmcKit::GameSession::Owned());
    status.state = "choosing";
    status.peer.mode = OMC_BPP0_1V1;
    status.peer.name = method == "direct" ? "Opponent" : "Robin \xC2\xB7 Cross-play";
    callbacks.note(callbacks.ctx, "connected", "");
    OmcKitFind::Poll();
    CHECK(claims == 1 && OmcKit::GameSession::Active());
    Online::Client::MatchState display;
    CHECK(OmcKit::PPOM::MatchState(display, false, 0, target.mode) && display.match);
    CHECK(display.match->players[status.host].display_name ==
          (method == "direct" ? status.peer.name : "Robin"));
    CHECK(!OmcKitPool::Pending(target.generation) && OmcKit::GameSession::Read()->games == Games::Open);
    OmcKit::GameSession::Release();
    OmcKit::Detach();
    return 0;
  }
#ifdef BO_YOUGAME_CARD
  if (argc == 2 && !std::strcmp(argv[1], "--private-teams"))
  {
    omc_config_v4 grant{};
    grant.mode = "2v2";
    auto& r = grant.roster;
    r.n_ports = r.n_peers = 4;
    r.policy.friends = 1;
    r.policy.queue = OMC_QUEUE_UNRANKED;
    r.policy.drop_policy = OMC_DROP_VOID_ALL;
    for (int i = 0; i < 4; ++i)
    {
      r.ports[i].port = r.ports[i].peer_id = i;
      r.ports[i].team_id = i / 2;
    }
    const auto valid = [&] { return OmcKit::detail::SharedGroup(grant, "2v2", true, true); };
    for (grant.local_peer = 0; grant.local_peer < 4; ++grant.local_peer)
      CHECK(valid());
    CHECK(!valid());
    grant.local_peer = 1;
    r.ports[2].team_id = 0;
    CHECK(!valid());
    r.ports[2].team_id = 1;
    r.ports[1].peer_id = 0;
    CHECK(!valid());
    r.ports[1].peer_id = 1;
    CHECK(valid());
    mock_transport = YG_TRANSPORT_STDIO;
    constexpr auto missing = R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    constexpr auto account = R"({"omcNativeRooms":1,"omcMenuModes":["unranked","room-2v2"],"app":true,"signedIn":true,"netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    constexpr auto guest = R"({"app":true,"signedIn":false,"netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    app_hello = account;
    uint64_t generation = 0;
    const auto search = [&](const std::string& json) {
      queue_request.clear();
      find_method.clear();
      private_event = 0;
      status_json.clear();
      OmcKitPool::Search(++generation, [](uint64_t) { return true; }, [](uint64_t) { return false; }, json.c_str());
    };
    const auto refused = [&](const char* answer) {
      queue_request.clear();
      find_method.clear();
      status_json = answer;
      private_event = YG_MATCH_FAILED;
      OmcKitFind::Poll();
      private_event = 0;
    };
    const auto ticket = [&](const char* method, const char* field) {
      CHECK(find_method == method && queue_request.find(field) != std::string::npos);
      for (const char* required : {R"("mode":"2v2")", R"("pool":"omc-1:pplus-2v2")", R"("guest":false)",
                                   R"("queue":"private")", R"("room_lobby":true)", R"("players":4)",
                                   R"("seats":1)", R"("seatsPerComputer":1)", R"("own_mm":"brawlonline")"})
        CHECK(queue_request.find(required) != std::string::npos);
      for (const char* absent : {"player_name", "account", "omc_find_pair", "casual", "omc_pair",
                                 "connect_code", R"("guest":true)", "omc_engine_release", "copy_build"})
        CHECK(queue_request.find(absent) == std::string::npos);
    };
    OmcKit::PPOM::RoomSearch room;
    room.Mirror("KFQB", {}, "2v2");
    const auto create = room.Wait().target_json;
    constexpr auto hint = R"({"code":"room_mode","room_mode":"2v2"})";
    OmcKit::PPOM::RoomSearch typed;
    CHECK(typed.Join("KFQB", true));
    const auto closed = [&] {
      search(create);
      CHECK(queue_request.empty() && !OmcKitPool::Pending(generation));
      search(typed.Wait().target_json);
      CHECK(find_method == "room" && queue_request.find("unranked") != std::string::npos);
      refused(hint);
      CHECK(queue_request.empty() && !OmcKitPool::Pending(generation));
    };
    closed();  // Native .38, even with the exact offer
    CHECK(OmcKitFind::LastResult().reason == "unsupported_version");
    mock_signed_team_transport = true;
    app_hello = missing;
    closed();
    for (const char* fields : {R"("omcNativeRooms":1)", R"("omcMenuModes":["room-2v2"])",
                               R"("omcNativeRooms":true,"omcMenuModes":["room-2v2"])",
                               R"("omcNativeRooms":1,"omcMenuModes":["room-2v2-local","random-2v2","2v2"])",
                               R"("omcNativeRooms":1,"omcMenuModes":{"0":"room-2v2"})",
                               R"("omcNativeRooms":1,"omcMenuModes":["room-2v2"],"account":"guest")"})
    {
      const auto no_offer = std::string("{") + fields + "," + (missing + 1);
      app_hello = no_offer.c_str();
      closed();
    }
    app_hello = missing;
    search(typed.Wait().target_json);
    app_hello = account;
    refused(hint);
    CHECK(queue_request.empty());  // cannot pick up a late offer mid-lookup
    search(typed.Wait().target_json);
    mock_signed_team_transport = false;
    refused(hint);
    CHECK(queue_request.empty());
    mock_signed_team_transport = true;
    search(typed.Wait().target_json);
    app_hello = missing;
    refused(hint);
    CHECK(queue_request.empty());
    app_hello = account;
    search(create);
    ticket("create_room", R"("room_code":"KFQB")");
    private_event = -1;
    app_hello = missing;
    OmcKitFind::Poll();
    CHECK(!OmcKitFind::Searching() && !OmcKitPool::Pending(generation));
    app_hello = account;
    search(create);
    ticket("create_room", R"("room_code":"KFQB")");
    refused(R"({"code":"account_required"})");
    CHECK(queue_request.empty() && !OmcKitPool::Pending(generation));
    app_hello = R"({"omcNativeRooms":1,"omcMenuModes":["unranked","room-2v2"],"app":null,"account":"test","netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    search(create);
    ticket("create_room", R"("room_code":"KFQB")");
    app_hello = R"({"signedIn":false,"account":"test","netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    search(create);
    CHECK(queue_request.empty());
    app_hello = R"({"player":{"name":"Player"},"netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    search(create);
    CHECK(queue_request.empty());
    app_hello = account;
    room.Confirm("abcd1234abcd");
    room.Retry({}, "unreachable");
    room.Mirror("KFQB", OmcKit::PPOM::RoomSearch::Clock::time_point{} + std::chrono::seconds(3), "2v2");
    search(room.Wait().target_json);
    ticket("room", R"("room":"abcd1234abcd")");
    for (const auto* invalid : {"abcd1234abcde", "abcd-234abcd"})
    {
      auto bad = room.Wait().target_json;
      bad.replace(bad.find("abcd1234abcd"), 12, invalid);
      search(bad);
      CHECK(queue_request.empty());
    }
    for (const auto* alias : {"KFQB", "YBCF"})
    {
      CHECK(room.Join(alias, true));
      search(room.Wait().target_json);
      CHECK(find_method == "room" && queue_request.find("unranked") != std::string::npos);
      refused(hint);
      ticket("room", (std::string(R"("room":")") + alias + '"').c_str());
      refused(hint);
      CHECK(queue_request.empty() && !OmcKitPool::Pending(generation));
    }
    search(room.Wait().target_json);
    app_hello = R"({"app":true,"signedIn":true,"playerPending":true,"netBroker":{"mode":"yougame"},"siteUrl":"https://staging.yougame.co"})";
    refused(hint);
    CHECK(queue_request.empty());
    app_hello = account;
    search(room.Wait().target_json);
    app_hello = guest;
    refused(hint);
    CHECK(queue_request.empty() && OmcKitFind::LastResult().reason == "account_required");
    search(create);
    CHECK(queue_request.empty() && OmcKitFind::LastResult().reason == "account_required");
    search(room.Wait().target_json);
    app_hello = account;
    refused(hint);
    CHECK(queue_request.empty());
    app_hello = R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"},"siteUrl":"https://yougame.co"})";
    search(create);
    CHECK(queue_request.empty());
    app_hello = account;
    search(room.Wait().target_json);
    refused(R"({"code":"room_mode","mode":"2v2"})");
    CHECK(queue_request.empty());
    search(room.Wait().target_json);
    CHECK(mock_push && mock_ready);
    mock_push(nullptr, "signedOut", "{}");
    refused(hint);
    CHECK(queue_request.empty());
    search(create);
    CHECK(queue_request.empty());
    for (const auto* event : {"accountChanged", "signInExpired", "signedOut"})
    {
      mock_ready(nullptr);
      search(create);
      ticket("create_room", R"("room_code":"KFQB")");
      private_event = -1;
      mock_push(nullptr, event, "{}");
      OmcKitFind::Poll();
      CHECK(!OmcKitFind::Searching() && !OmcKitPool::Pending(generation));
    }
    mock_ready(nullptr);
    search(create);
    ticket("create_room", R"("room_code":"KFQB")");
    search(create.substr(0, create.size()-1) + R"(,"seats":2})");
    CHECK(queue_request.empty());
    OmcKitFind::Cancel();
    OmcKit::Detach();
    return 0;
  }
#endif
  if (argc == 2 && !std::strcmp(argv[1], "--other-version"))
  {
    app_hello = R"({"app":false,"signedIn":false})";
    using OmcKitPool::OtherVersion;
    uint64_t generation = 10;
    for (const auto mode : {Mode::Ranked, Mode::Unranked, Mode::Twos})
    {
      const auto target = OmcKit::PPOM::Target(++generation, mode, "", true);
      OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                         target.target_json.c_str());
      CHECK(find_method == "queue" && !OtherVersion(generation));
      const auto poll = [&](const char* phase, const char* json, bool visible) {
        private_phase = phase;
        private_event = phase ? YG_MATCH_STATUS : -1;
        status_json = json;
        OmcKitFind::Poll();
        CHECK(OtherVersion(generation) == visible && !OtherVersion(generation - 1));
        CHECK(OmcKitFind::Searching() && OmcKitPool::Pending(generation) && OSD::last.empty());
      };
      const char* notice = R"({"queued":true,"other_version":2})";
      poll("queue", R"({"queued":true})", false);
      MockClock::time += std::chrono::seconds(20);
      poll(nullptr, notice, true);
      poll(nullptr, R"({"queued":true,"other_version":0})", false);
      poll("queue", notice, true);
      poll(nullptr, R"({"queued":true})", false);
      poll("queue", notice, true);
      poll("proposed", notice, false);
      poll("queue", notice, true);
      poll(nullptr, R"({"queued":false,"other_version":2})", false);
      poll("queue", notice, true);
      OmcKitFind::Cancel();
      CHECK(!OtherVersion(generation) && !OmcKitFind::Searching());
      CHECK(OSD::last.empty());  // cancelling the game's search must stay quiet, too
    }
    OmcKit::Detach();
    return 0;
  }
  if (argc == 2 && !std::strcmp(argv[1], "--routes"))
  {
    using OmcKit::PPOM::MenuState;
    CHECK(MenuState(0) == 0 && MenuState(1) == 1 && MenuState(2) == 2);
    struct Party
    {
      bool twos = true, pair_room = false;
      std::string code = "KFQB";
      int you = 1;
      struct Slot { std::optional<int> player; };
      std::array<Slot, 4> slots{};
    };
    using OmcKit::PPOM::SoloTwos;
    using OmcKit::PPOM::Target;
    std::optional<Party> party;
    CHECK(SoloTwos(party, "") && !SoloTwos(party, "KFQB"));
    party.emplace();
    CHECK(!SoloTwos(party, "KFQB"));
    party->slots[0].player = 1;
    CHECK(SoloTwos(party, "KFQB") && !SoloTwos(party, "KFQX") && !SoloTwos(party, ""));
    const auto solo = Target(9, Mode::Twos, "KFQB", SoloTwos(party, "KFQB"));
    CHECK(solo.generation == 9 && solo.seats == 4 && solo.target_json.find("KFQB") == std::string::npos);
    party->slots[1].player = 2;
    CHECK(!SoloTwos(party, solo.code) && !Target(9, Mode::Twos, solo.code).generation);
    party->slots[0].player.reset();
    CHECK(!SoloTwos(party, solo.code));
    party->you = 2;
    CHECK(SoloTwos(party, solo.code));
    party->pair_room = true;
    CHECK(!SoloTwos(party, solo.code));
    app_hello = R"({"app":false,"signedIn":false,"siteUrl":"https://staging.yougame.co"})";
    uint64_t generation = 0;
    const auto request = [&](std::string target) {
      queue_request.clear();
      OmcKitPool::Search(++generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                         target.c_str());
      return queue_request;
    };
#ifndef _WIN32  // Windows cannot hold an empty variable
    {
      // A group's search without the app's site: the build's own site signs it, unless the app
      // started this game. A marker that is set but empty is no app.
      const auto* saved = app_hello;
      app_hello = R"({"app":false,"signedIn":false})";
      const auto twos = std::find_if(std::begin(OmcKit::PPOM::routes), std::end(OmcKit::PPOM::routes),
                                     [](const auto& r) { return r.mode == Mode::Twos; });
      CHECK(twos != std::end(OmcKit::PPOM::routes) && !request(twos->Json()).empty());
      for (const char* marker : {"YOUGAME_STDIO", "YOUGAME_BRIDGE"})
      {
        setenv(marker, "", 1);
        CHECK(!request(twos->Json()).empty());
        setenv(marker, "legacy", 1);
        CHECK(request(twos->Json()).empty());
        unsetenv(marker);
      }
      setenv("YOUGAME_STDIO", "", 1);
      setenv("YOUGAME_BRIDGE", "", 1);
      CHECK(!request(twos->Json()).empty());
      unsetenv("YOUGAME_STDIO");
      unsetenv("YOUGAME_BRIDGE");
      app_hello = saved;
    }
#endif
    for (const auto& route : OmcKit::PPOM::routes)
    {
      if (route.mode == Mode::Party)
      {
        CHECK(request(route.Json()).empty());  // no public free-for-all
        auto json = route.Json();
        json.back() = ',';
        const auto private_ffa = request(json + R"("room_code":"KFQB"})");
        CHECK(find_method == "create_room" && private_ffa.find("omc-1:pplus-ffa") != std::string::npos);
        CHECK(private_ffa.find(R"("room_lobby":true)") != std::string::npos);
        CHECK(private_ffa.find("omc_find_pair") == std::string::npos);
        CHECK(private_ffa.find("copy_build") == std::string::npos);
        CHECK(private_ffa.find(R"("queue":"private")") != std::string::npos);
      }
      if (route.mode != Mode::Unranked && route.mode != Mode::Ranked && route.mode != Mode::Twos)
        continue;
      auto named = route.Json();
      named.back() = ',';
      CHECK(request(named + R"("channel":"other"})").empty());
      const auto sent = request(route.Json());
      CHECK(find_method == "queue");
      CHECK(sent.find(R"("channel")") == std::string::npos &&
            sent.find("omc_find_pair") == std::string::npos);
      CHECK(sent.find(route.pool) != std::string::npos && sent.find("\"ranked\"") == std::string::npos);
      CHECK((sent.find("\"account\":\"auto\"") != std::string::npos) == (route.mode != Mode::Ranked));
      if (route.mode == Mode::Ranked)
      {
        CHECK(sent.find("\"guest\":true") != std::string::npos &&
              sent.find("omc_engine_release") == std::string::npos);
        const auto* saved = app_hello;
        app_hello = R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"},"omcNativeRanked":1})";
        const auto ranked_guest = request(route.Json());
        CHECK(ranked_guest.find(R"("guest":true)") != std::string::npos &&
              ranked_guest.find(R"("account")") == std::string::npos &&
              ranked_guest.find(R"("channel")") == std::string::npos);
        app_hello = saved;
        // A computer's clock that is far off ends YouGame's search. The player reads why, once. Other ends stay quiet.
        const auto event_before = private_event;
        const auto status_before = status_json;
        for (const auto& [code, notice] : {std::pair{"clock", "Check your computer's clock, then try again."},
                                           std::pair{"signedOut", "Sign in to YouGame to play across games."},
                                           std::pair{"search_unavailable", ""}})
        {
          CHECK(!request(route.Json()).empty());
          OSD::last.clear();
          queue_request.clear();
          private_event = YG_MATCH_FAILED;
          status_json = std::string(R"({"code":")") + code + "\"}";
          OmcKitFind::Poll();
          CHECK(OSD::last == notice && !OmcKitFind::Searching() && !OmcKitPool::Pending(generation));
          OSD::last.clear();
          private_event = -1;
          MockClock::time += std::chrono::minutes(2);
          OmcKitFind::Poll();
          CHECK(OSD::last.empty() && queue_request.empty() && !OmcKitFind::Searching());
        }
        private_event = event_before;
        status_json = status_before;
      }
      CHECK(sent.find("\"own_mm\":\"brawlonline\"") != std::string::npos);
      CHECK(sent.find("\"mode\":\"" + std::string(route.name) + "\"") != std::string::npos);
      if (route.mode == Mode::Twos)
      {
        CHECK(sent.find(R"("modes":[{"id":"2v2","players":4,"seatsPerComputer":1}])") != std::string::npos);
        CHECK(sent.find(R"("queue":"casual")") != std::string::npos);
        CHECK(sent.find("omc_engine_release") == std::string::npos);
        CHECK(sent.find("room_lobby") == std::string::npos && sent.find(R"("pair")") == std::string::npos);
        for (const auto* field : {R"("room_code":"KFQB")", R"("room":"YBCF")", R"("room":"KFQB")"})
        {
          auto json = route.Json();
          json.back() = ',';
          json += field;
          const auto ticket = request(json + "}");
          CHECK(find_method == (std::strstr(field, "room_code") ? "create_room" : "room"));
          CHECK(ticket.find(field) != std::string::npos);
          CHECK(ticket.find(R"("queue":"private")") != std::string::npos);
          CHECK(ticket.find(R"("room_lobby":true)") != std::string::npos);
          CHECK(ticket.find(R"("omc_find_pair":1)") != std::string::npos);
          CHECK(ticket.find("copy_build") == std::string::npos);
          CHECK(ticket.find(R"("guest":true)") != std::string::npos);
          CHECK(ticket.find("omc_engine_release") == std::string::npos);
          CHECK(ticket.find(R"("players":4)") != std::string::npos);
          CHECK(ticket.find("casual") == std::string::npos);
        }
        auto join_by_id = route.Json();
        join_by_id.back() = ',';
        const auto by_id = request(join_by_id + R"("room":"abc123def456"})");
        CHECK(!by_id.empty() && by_id.find("omc_find_pair") == std::string::npos);
        CHECK(request(join_by_id + R"("omc_find_pair":1})").empty());
        CHECK(!request(route.Json()).empty());
        legacy_group = true;
        OmcKitFind::Poll();
        legacy_group = false;
        CHECK(legacy_releases == 1 && !OmcKit::InMatch() && !OmcKitFind::Searching());
        CHECK(!OmcKit::GameSession::Owned() && !OmcKitPool::Pending(generation));
      }
    }
    using OmcKit::PPOM::PairTarget;
    pair_available = false;
    CHECK(OmcKitFind::PairKey().empty());
    pair_available = true;
    const auto mine = OmcKitFind::PairKey();
    const std::string peer(64, 'b');
    CHECK(mine == std::string(64, 'a'));
    char from_server[33] = "old";
    const auto poll = [&] { return OmcKitFind::PollPairId(from_server); };
    CHECK(OmcKitFind::PollPairId(nullptr) == -1 && poll() == -1 && !from_server[0]);
    pair_id_supported = true;
    CHECK(!poll() && pair_id_requests == 1);
    MockClock::time += std::chrono::milliseconds(7999);
    CHECK(!poll() && pair_id_requests == 1);
    MockClock::time += std::chrono::milliseconds(1);
    next_pair_id = std::string(32, 'c');
    CHECK(poll() == -1 && !from_server[0] && !pair_id_pending);
    CHECK(!poll() && pair_id_requests == 2);
    // Training was abandoned before Find. A completed old reply must
    // not satisfy the next search, even if the friend is the same.
    next_pair_id = std::string(32, 'd');
    const int before_pair_key = cancels;
    CHECK(OmcKitFind::PairKey() == mine && cancels == before_pair_key + 1);
    CHECK(!poll() && !poll() && pair_id_requests == 3);
    const std::string id = "6b2a3c40" + std::string(24, 'e');
    next_pair_id = id;
    CHECK(poll() == 1 && from_server == id && !pair_id_pending && next_pair_id.empty());
    CHECK(!PairTarget(1, "KFQB", id, std::string(64, 'Z')).generation);
    CHECK(!PairTarget(1, "KFQB", id.substr(1), peer).generation);
    const auto linked = PairTarget(1, "KFQB", id, peer);
    CHECK(linked.seats == 4 && linked.code == "KFQB");
    const auto sent_pair = request(linked.target_json);
    CHECK(find_method == "queue" && sent_pair.find(id) != std::string::npos);
    CHECK(sent_pair.find(R"("channel")") == std::string::npos &&
          sent_pair.find("omc_find_pair") == std::string::npos);
    CHECK(sent_pair.find(peer) != std::string::npos && sent_pair.find("KFQB") == std::string::npos);
    CHECK(sent_pair.find(R"("guest":true)") != std::string::npos);
    CHECK(sent_pair.find("account") == std::string::npos && sent_pair.find("omc_engine_release") == std::string::npos);
    CHECK(sent_pair.find(R"("queue":"casual")") != std::string::npos);
    CHECK(sent_pair.find("room_lobby") == std::string::npos);
    CHECK(sent_pair.find(R"("modes":[{"id":"2v2","players":4,"seatsPerComputer":1}])") != std::string::npos);
    OSD::last.clear();
    private_event = YG_MATCH_STATUS;
    private_phase = "proposed";
    OmcKitFind::Poll();
    private_phase = "queue";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::LastResult().result == OmcKitFind::OMC_NONE);
    CHECK(!OmcKitFind::PairStatus(generation).failed && OmcKitFind::PairStatus(generation).tag.empty());
    queue_request.clear();
    private_event = YG_MATCH_FAILED;
    status_json = R"({"code":"bad_request"})";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::PairStatus(generation).failed);
    CHECK(!OmcKitPool::Pending(generation) && !OmcKit::GameSession::Owned());
    OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                       linked.target_json.c_str());
    CHECK(queue_request.empty() && OSD::last.empty());  // no retry with a consumed key
    for (const auto* reason : {"partner_missing", "no_opponents"})
    {
      const auto fresh = PairTarget(1, "KFQB", std::string(32, reason[0] == 'p' ? 'c' : 'd'), peer);
      CHECK(!request(fresh.target_json).empty());
      status_json = std::string(R"({"code":"pair_timeout","reason":")") + reason + R"("})";
      private_event = YG_MATCH_FAILED;
      OmcKitFind::Poll();
      CHECK(OmcKitFind::PairStatus(generation).failed && !OmcKitPool::Pending(generation));
      CHECK(OmcKitFind::LastResult().reason == reason && OmcKitFind::LastResult().text.empty());
      CHECK(!OmcKit::GameSession::Owned() && !OmcKitFind::Searching() && OSD::last.empty());
      queue_request.clear();
      OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                         fresh.target_json.c_str());
      CHECK(queue_request.empty());
    }
    private_phase = "waiting";
    private_event = 0;
    status_json.clear();
    CHECK(request(R"({"mode":"unranked","pair":{}})").empty());
    auto private_pair = linked.target_json;
    private_pair.back() = ',';
    CHECK(request(private_pair + R"("room":"YBCF"})").empty());
    CHECK(!request(linked.target_json).empty());
    const auto paired_cancels = cancels;
    OmcKitPool::Search(0, {}, {}, "{}");
    CHECK(cancels == paired_cancels + 1 && !OmcKitFind::Searching() && OSD::last.empty());
    CHECK(!OmcKit::PPOM::Target(1, Mode::Direct, "PLAY#314").generation);
    // The route is off: a friend's code makes no request at all. What follows
    // tests the target and its answers for the day it is switched on.
    CHECK(!OmcKit::PPOM::DirectTarget(1, "PLAY#314", "BO#23").generation);
    CHECK(OmcKit::PPOM::DirectTarget(1, "PLAY#314", "BO#23").target_json.empty());
    const auto DirectTarget = [](uint64_t g, const std::string& peer, const std::string& local) {
      return OmcKit::PPOM::DirectTarget(g, peer, local, direct_on);
    };
    CHECK(!DirectTarget(0, "PLAY#314", "BO#23").generation);
    CHECK(!DirectTarget(1, "BO#23", "BO#23").generation);
    for (const auto* bad : {"", "A#1", "ABC#0", "BO#02", "A\"#2", "ABC#1#2", "PLAY#1234"})
    {
      CHECK(!DirectTarget(1, bad, "BO#23").generation);
      CHECK(!DirectTarget(1, "BO#23", bad).generation);
    }
    const auto a = DirectTarget(1, "PLAY#314", "BO#23");
    const auto b = DirectTarget(2, "BO#23", "PLAY#314");
    const auto wrong = DirectTarget(3, "BO#24", "PLAY#314");
    CHECK(a.seats == 2 && a.mode == Mode::Direct && a.code == b.local_code && b.code == a.local_code);
    CHECK(wrong.code != a.local_code);
    OmcKit::PPOM::RoomSearch rooms;
    rooms.Mirror("KFQB", {});
    const auto host = rooms.Wait();
    CHECK(rooms.Join("YKFB"));
    for (const auto& target : {a, b, wrong, host, rooms.Wait()})
    {
      guest_direct_available = false;
      CHECK(request(target.target_json).empty());
      guest_direct_available = true;
      const auto sent = request(target.target_json);
      CHECK(find_method == (target.mode == Mode::Direct ? "direct" :
                            target.code == "KFQB" ? "create_room" : "room"));
      CHECK(sent.find("\"guest\":true") != std::string::npos);
      CHECK(sent.find("omc_engine_release") == std::string::npos);
      CHECK(sent.find(target.code) != std::string::npos);
      if (target.mode == Mode::Direct)
      {
        CHECK(sent.find("\"connect_code\":\"" + target.local_code + "\"") != std::string::npos);
        CHECK(sent.find("\"direct\":\"" + target.code + "\"") != std::string::npos);
      }
      CHECK(sent.find("code_proof") == std::string::npos);
    }
    OSD::last.clear();
    // Native exposes code, and may omit room_mode on older builds.
    // In particular, the raw site's "mode" is not a trusted mode hint.
    for (const auto& fixture : room_refusals)
    {
      for (const auto& target : {host, rooms.Wait()})
      {
        CHECK(!request(target.target_json).empty());
        queue_request.clear();
        private_event = YG_MATCH_FAILED;
        status_json = fixture.reply;
        OmcKitFind::Poll();
        const auto& result = OmcKitFind::LastResult();
        CHECK(!OmcKitPool::Pending(generation) && queue_request.empty());
        CHECK(OSD::last.empty() && result.text.empty() && result.reason == fixture.code);
        CHECK(std::string_view(OmcKit::PPOM::RoomError(result.reason)) == fixture.line);
      }
    }
    // Only Native's own create refusal can retire these letters.
    for (const auto& target : {host, rooms.Wait()})
    {
      CHECK(!request(target.target_json).empty());
      private_event = YG_MATCH_FAILED;
      status_json = R"({"code":"room_code_taken","error":"Those letters are taken."})";
      OmcKitFind::Poll();
      CHECK(OmcKitFind::CreateFailed(generation) == (target.code == "KFQB"));
      CHECK(!OmcKitFind::CreateFailed(generation + 1));
      CHECK((OmcKitFind::LastResult().reason == "room_code_taken") == (target.code == "KFQB"));
    }
    CHECK(!request(host.target_json).empty());
    status_json = R"({"code":"rate","retry_after":7})";
    OmcKitFind::Poll();
    CHECK(OmcKitFind::LastResult().retry_after_ms == 7000);
    // A future refusal can carry prose, never a service name, code or URL.
    for (const std::string message : {"This seat belongs to a different session.", "Try Orca instead.",
                                      "Cross-play is busy.", "Use YBCF.", "See example.com.", "bad_request"})
    {
      CHECK(!request(rooms.Wait().target_json).empty());
      private_event = YG_MATCH_FAILED;
      status_json = R"({"code":"future_error","error":")" + message + R"("})";
      OmcKitFind::Poll();
      const auto& result = OmcKitFind::LastResult();
      CHECK(result.text.empty() && OSD::last.empty());
      CHECK(result.room_notice == (message.starts_with("This seat") ? message : std::string{}));
    }
    // The host reads YouGame's reason too. What passes by itself stays quiet.
    for (const auto& [code, shown] : {std::pair{"guests_off", true}, {"account_required", true}, {"future_error", true},
                                      {"busy", false}, {"rate", false}, {"no_room", false}, {"search_unavailable", false}})
    {
      CHECK(!request(host.target_json).empty() && find_method == "create_room");
      queue_request.clear();
      private_event = YG_MATCH_FAILED;
      status_json = std::string(R"({"code":")") + code + R"(","error":"Sign in to play this mode."})";
      OmcKitFind::Poll();
      CHECK(OmcKitFind::LastResult().room_notice == (shown ? "Sign in to play this mode." : ""));
      CHECK(queue_request.empty() && OSD::last.empty() && !OmcKitFind::Searching());
    }
    // An old copy: the room screen shows the line. The host's own room goes on without YouGame.
    Online::Client::cleanups = 0;
    for (const auto& target : {host, rooms.Wait()})
      for (const char* code : {"update_required", "old_build", "build_replaced"})
      {
        CHECK(!request(target.target_json).empty());
        queue_request.clear();
        private_event = YG_MATCH_FAILED;
        status_json = std::string(R"({"code":")") + code + R"(","error":"Library-only notice"})";
        OmcKitFind::Poll();
        const auto& result = OmcKitFind::LastResult();
        const std::string line = "This version is out of date. Close Dolphin and update Brawl Online.";
        CHECK(result.room_notice == line && OmcKit::PPOM::PlainRoomNotice(line) == line);
        CHECK(result.reason == "update_required" && result.text.empty() && OSD::last.empty());
        CHECK(queue_request.empty() && !OmcKitFind::Searching() && !Online::Client::cleanups);
      }
    // Words the filter swallows, or none at all, still leave the host one line. It passes the same filter.
    const std::string fixed = "The room couldn't be opened. Try again.";
    CHECK(OmcKit::PPOM::PlainRoomNotice(fixed) == fixed);
    for (const char* error : {"Sign in to YouGame first.", "This code can't be used here.", ""})
    {
      CHECK(!request(host.target_json).empty());
      private_event = YG_MATCH_FAILED;
      status_json = std::string(R"({"code":"guests_off","error":")") + error + R"("})";
      OmcKitFind::Poll();
      CHECK(OmcKitFind::LastResult().room_notice == fixed && OSD::last.empty());
    }
    // An answer for another room, or from a site that doesn't repeat the code: leave, and search nothing.
    for (const auto& target : {host, rooms.Wait()})
      for (const std::string answer : {R"({"room":"abc123def456"})", R"({"room":"abc123def456","room_code":"YBCD"})"})
      {
        status_json.clear();
        CHECK(!request(target.target_json).empty());
        const auto method = find_method;
        const auto before = cancels;
        queue_request.clear();
        private_phase = "room";
        private_event = YG_MATCH_STATUS;
        status_json = answer;
        OmcKitFind::Poll();
        OmcKitFind::Poll();
        CHECK(cancels > before && !OmcKitFind::Searching() && !OmcKitPool::Pending(generation));
        CHECK(queue_request.empty() && find_method == method && OSD::last.empty());
        CHECK(OmcKitFind::LastResult().room_notice == (method == "create_room" ? fixed : ""));
        CHECK(OmcKitFind::LastResult().reason == "search_unavailable" && OmcKitFind::HostedRoom(generation).empty());
      }
    private_phase = "waiting";
    status_json.clear();
    // A wrong mode consumes no seat and retries the same room exactly once.
    for (const std::string mode : {"2v2", "ffa", "unranked", "ranked", ""})
    {
      CHECK(request(rooms.Wait().target_json).find("\"unranked\"") != std::string::npos);
      queue_request.clear();
      private_event = YG_MATCH_FAILED;
      status_json = R"({"code":"room_mode","room_mode":")" + mode + R"("})";
      OmcKitFind::Poll();
      if (mode == "2v2" || mode == "ffa")
      {
        CHECK(find_method == "room" && OmcKitPool::Pending(generation));
        CHECK(queue_request.find(R"("room":"YKFB")") != std::string::npos);
        CHECK(queue_request.find("\"mode\":\"" + mode + "\"") != std::string::npos);
        CHECK(queue_request.find("omc-1:pplus-" + mode) != std::string::npos);
        CHECK(queue_request.find("\"players\":4") != std::string::npos);
        CHECK(queue_request.find("omc_engine_release") == std::string::npos);
        CHECK(queue_request.find("\"guest\":true") != std::string::npos);
        CHECK(queue_request.find(R"("queue":"private")") != std::string::npos);
        CHECK(queue_request.find(R"("room_lobby":true)") != std::string::npos);
        CHECK((queue_request.find(R"("omc_find_pair":1)") != std::string::npos) == (mode == "2v2"));
        CHECK(queue_request.find("room_ready") == std::string::npos);
        CHECK(queue_request.find("copy_build") == std::string::npos);
        status_json = R"({"lobby":{"revision":8},"room_error":"unbalanced_teams"})";
        std::string actual_mode;
        OmcKitFind::RoomControls controls;
        CHECK(OmcKitFind::RoomLobby(generation, actual_mode, controls) == R"({"revision":8})");
        CHECK(actual_mode == mode && controls.host_start && controls.error == "unbalanced_teams");
        status_json = R"({"code":"room_mode","room_mode":")" + mode + R"("})";
        queue_request.clear();
        OmcKitFind::Poll();
      }
      CHECK(queue_request.empty() && !OmcKitPool::Pending(generation));
      CHECK(OmcKit::PPOM::RoomError(OmcKitFind::LastResult().reason) ==
            std::string_view("This room isn't available right now."));
    }
    // Native owns the long wait and direct_retry. A provisional room may
    // disappear before the peer arrives. BO must keep the same search.
    status_json.clear();
    CHECK(!request(wrong.target_json).empty());
    const auto asked = generation;
    const auto before = cancels;
    queue_request.clear();
    for (const char* phase : {"waiting", "room", "waiting"})
    {
      private_phase = phase;
      private_event = YG_MATCH_STATUS;
      OmcKitFind::Poll();
      private_event = -1;
      MockClock::time += std::chrono::seconds(65);
      OmcKitFind::Poll();
      CHECK(OmcKitPool::Pending(asked) && OmcKitFind::Searching());
      CHECK(queue_request.empty() && cancels == before && OSD::last.empty());
    }
    OmcKitPool::Search(0, {}, {}, "{}");
    MockClock::time += std::chrono::seconds(6);
    OmcKitFind::Poll();
    CHECK(queue_request.empty() && OSD::last.empty());
    CHECK(!OmcKitPool::Pending(asked) && !OmcKitFind::Searching() && cancels == before + 1);
    for (const auto* code : {"missing_fingerprint", "unsupported_version", "build_mismatch", "code_required"})
    {
      for (const auto& target : {a, host, rooms.Wait()})
      {
        if (target.mode != Mode::Direct && std::string_view(code) == "code_required")
          continue;
        CHECK(!request(target.target_json).empty());
        queue_request.clear();
        status_json = std::string(R"({"code":")") + code + R"("})";
        private_event = YG_MATCH_FAILED;
        OmcKitFind::Poll();
        CHECK(!OmcKitPool::Pending(generation) && OSD::last.empty());
        if (target.mode == Mode::Direct)
        {
          Online::Client::MatchState state;
          using State = Online::Matchmaking::State;
          auto& refusal = OmcKit::PPOM::direct_refusal;
          state.state = State::Matchmaking;
          refusal.Apply(generation, state);
          CHECK(state.error.empty());
          state.state = State::ConnectionSuccess;
          refusal.Apply(generation, state);
          CHECK(state.error.empty());
          state.state = State::ErrorEncountered;
          refusal.Apply(generation + 1, state);
          CHECK(state.error.empty());
          refusal.Apply(generation, state);
          CHECK(state.error == (std::string_view(code) == "code_required" ?
                                  "Open your connect code first." : OmcKit::PPOM::BuildRefusal(code)));
        }
        else
          CHECK(OmcKitFind::LastResult().reason == code);
        MockClock::time += std::chrono::minutes(2);
        OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                           target.target_json.c_str());
        CHECK(queue_request.empty() && !OmcKitFind::Searching());
      }
    }
    // A refusal must never redirect either code to an open queue.
    for (const auto& target : {a, host, rooms.Wait()})
    {
      CHECK(!request(target.target_json).empty());
      queue_request.clear();
      private_event = YG_MATCH_FAILED;
      status_json = R"({"code":"room_full"})";
      OmcKitFind::Poll();
      CHECK(OmcKitFind::LastResult().reason == "room_full");
      CHECK(!OmcKitPool::Pending(generation) && !OmcKitFind::Searching() && OSD::last.empty());
      OmcKitPool::Search(generation, [](uint64_t) { return true; }, [](uint64_t) { return false; },
                         target.target_json.c_str());
      CHECK(queue_request.empty());
    }
    status_json.clear();
    private_event = 0;
    const auto prefix = wait.target_json.substr(0, wait.target_json.size() - 1) + ",";
    const auto check = [&](const char* method, const std::string& fields) {
      const auto target = prefix + fields + "}";
      guest_direct_available = false;
      CHECK(request(target).empty());
      guest_direct_available = true;
      const auto sent = request(target);
      CHECK(find_method == method && sent.find(fields) != std::string::npos);
      CHECK(sent.find("omc_find_pair") == std::string::npos);
      CHECK(sent.find("\"guest\":true") != std::string::npos && sent.find("own_mm") != std::string::npos);
    };
    check("direct", R"("direct":"PLAY#314","connect_code":"BO#23")");
    check("create_room", R"("room_code":"KFQB")");
    check("room", R"("room":"YFQB")");
    CHECK(request(prefix + R"("direct":"PLAY#314"})").empty());
    CHECK(request(prefix + R"("room":"YFQB","ranked":true})").empty());
    CHECK(request(prefix + R"("create_room":false,"room_code":"KFQB"})").empty());
    OmcKit::Detach();
    return 0;
  }
  if (argc == 2 && (!std::strcmp(argv[1], "--room") || !std::strcmp(argv[1], "--singles") ||
                    !std::strcmp(argv[1], "--guest")))
    return RoomTest(!std::strcmp(argv[1], "--room"), std::strcmp(argv[1], "--guest") != 0), 0;
  // Standard, wide or late. The host plays friend rules and the guest plain 1v1: neither waits in real time.
  if (argc == 3 && (!std::strcmp(argv[1], "--camera-host") || !std::strcmp(argv[1], "--camera-guest")))
  {
    const bool host = !std::strcmp(argv[1], "--camera-host");
    return RoomTest(host, host, argv[2]), 0;
  }
  if (argc == 3 && (!std::strcmp(argv[1], "--plates-host") || !std::strcmp(argv[1], "--plates-guest")))
    return PlateTest(argv[2], !std::strcmp(argv[1], "--plates-host")), 0;
  if (argc == 3 && !std::strcmp(argv[1], "--watch"))
    return WatchMenuTest(argv[2]), 0;
  skip_agreed = argc == 2 && !std::strcmp(argv[1], "--skip");
  const bool series = skip_agreed || (argc == 2 && !std::strcmp(argv[1], "--series"));
  if (argc > 1 && !series && !std::strcmp(argv[1], "--session"))
    return SessionTest(), 0;
  CHECK(OmcKit::SelfTest("1v1").find("main loop") != std::string::npos);
  void* ctx = callbacks.ctx;
  status.host = 1;
  status.state = "meeting";
  callbacks.note(ctx, "meeting", "");
  CHECK(State().phase == Phase::Idle);
  status.state = "choosing";
  status.peer.name = "Opponent";
  callbacks.note(ctx, "connected", "Connected");
  CHECK(State().phase == Phase::Connected && State().host && State().peer == "Opponent");
  CHECK(!State().setup.has_value());
  CHECK(profile->Boundary(*profile->guest) == OmcKit::At::Outside);

  if (argc > 1 && !series)
  {
    if (std::string_view(argv[1]).starts_with("--bracket-"))
      BracketSeriesTest(argv[1]);
    else
      RankedTest(argv[1]);
    OmcKit::Detach();
    return 0;
  }
  uint8_t mine[64]{}, theirs[64]{}, setup[OMC_BPP0_MAX_SETUP]{};
  auto& lock = Gprb::Session::local;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  lock.ready = true;
  lock.char_kind = 3;
  lock.costume = 0x40;
  lock.game = 1;
  lock.stage_pick = 0x21;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  CHECK(OmcKit::GameSession::Claim(series ? Games::Open : Games::Single) &&
        OmcKit::GameSession::Active());
  lock.game = 2;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  // A room by code (Open) has 100 seconds, a public search (Single) keeps 60: the time the session
  // gets and the seconds the menu shows.
  const unsigned time = series ? 100 : 60;
  CHECK(second_pick == time * 1000000);
  const auto picked = [](std::chrono::steady_clock::time_point at) {
    std::lock_guard guard(OmcKit::detail::event_lock);
    OmcKit::detail::game.first_pick = at;
  };
  picked(std::chrono::steady_clock::now());
  const unsigned shown = OmcKit::PPOM::Lobby().ready_seconds;
  CHECK(shown <= time && shown + 5 >= time);
  picked({});
  lock.game = 1;
  lock.stage_pick = 0xfffe;
  CHECK(!callbacks.picks(ctx, mine, sizeof mine));
  lock.stage_pick = 0x21;
  lock.port_values[0] = 1;
  lock.port_values[12] = 4;
  lock.port_values[13] = 0xFF;  // invalid action falls back to the default shield
  lock.port_values[23] = 0x81;
  std::unique_ptr<LayoutLink> link;
  if (!series)
  {
    const auto check = [&](const char* build, bool offers, bool custom) {
      link = std::make_unique<LayoutLink>(build, offers, true);
      CHECK(callbacks.picks(ctx, mine, sizeof mine) == 21);
      constexpr uint8_t defaults[]{3, 3, 4, 10, 11, 12, 0, 1, 5, 2, 2, 0x80};
      if (custom)
        CHECK(mine[7] == 4 && mine[8] == 3 && mine[18] == 0x80);
      else
        CHECK(!std::memcmp(mine + 7, defaults, sizeof defaults));
      CHECK(lock.port_values[23] == 0x81);
    };
    check("orca 0.9.170", true, true);
    check("orca 0.9.169", false, false);
    check("BO 0.2.64", false, true);
    check("Dolphin", false, false);
    omc_status_v4 group{};
    group.roster.n_peers = 4;
    for (auto& peer : group.peers)
    {
      peer.connected = 1;
      peer.build = "BO 0.2.64";
    }
    profile->ConnectedGroup(group);
    CHECK(callbacks.picks(ctx, mine, sizeof mine) == 21 && mine[7] == 4);
    group.peers[2].build = "orca 0.9.169";
    profile->ConnectedGroup(group);
    CHECK(callbacks.picks(ctx, mine, sizeof mine) == 21 && mine[7] == 3);
    check("Brawlback", true, true);
  }
  const auto n = callbacks.picks(ctx, mine, sizeof mine);
  if (series)
  {
    CHECK(n == 21 && mine[19] == 0xff && mine[20] == 0xff);
    std::memcpy(theirs, mine, n);
    theirs[3] = 1;
    theirs[4] = 5;
    const auto first = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
    status.ports = 1;
    CHECK(first && !callbacks.load(ctx, setup, first));
    callbacks.note(ctx, "loading", "");
    callbacks.note(ctx, "playing", "");
    omc_result result{};
    result.n_ports = 2;
    result.ports[0].port = 0;
    result.ports[1].port = 1;
    result.ports[0].placement = 2;
    result.ports[1].placement = 1;
    CHECK(callbacks.next_game(ctx, OMC_RESULT, &result));
    callbacks.note(ctx, "between", "Match over");
    profile->Ended("Match over");
    auto css = OmcKit::PPOM::Lobby();
    CHECK(css.game == 2 && css.connected && !css.setup_ready && !css.in_match && !css.remote_ready && !css.ready_seconds &&
          !css.ready_ports);
    CHECK(css.last_winner == 1 && css.session_wins[1] == 1 && css.stage_pickers == 1);
    CHECK(State().peer == "Opponent" && State().driver == DriverState::Choosing);
    CHECK(!callbacks.picks(ctx, mine, sizeof mine));
    lock.game = 2;
    if (skip_agreed)
      lock.local_pad = 5;
    lock.stage_pick = 0xfffe;
    callbacks.note(ctx, "their-pick", "The other player picked");
    CHECK(stage_preview.empty());  // nothing in the first game: nobody picks a stage there
    CHECK(OmcKit::PPOM::Lobby().remote_ready && !callbacks.picks(ctx, mine, sizeof mine));
    CHECK(stage_preview.size() == 21 && stage_preview[4] == lock.char_kind);
    stage_preview.clear();
    // Whoever is late sees the time left: 100 seconds from the opponent's pick, which nothing extends. It runs until
    // the whole pick is sent. The player's own bit tells whether the fighter or only the stage is still open.
    const unsigned own = 1u << css.local_port, both = 3;
    const auto shows = [&](int least, int most, unsigned ports) {
      const auto now = OmcKit::PPOM::Lobby();
      return now.ready_seconds >= least && now.ready_seconds <= most && now.ready_ports == ports;
    };
    CHECK(shows(90, 100, both));
    lock.stage_pick = 0xffff;  // no stage yet, said the other way
    CHECK(shows(90, 100, both) && !callbacks.picks(ctx, mine, sizeof mine) && stage_preview.empty());
    lock.stage_pick = 0x21;
    CHECK(shows(0, 0, both));
    lock.stage_pick = 0xfffe;
    lock.ready = false;
    CHECK(shows(90, 100, both & ~own));
    const auto earlier = [](int seconds) {
      std::lock_guard guard(OmcKit::detail::event_lock);
      OmcKit::detail::game.first_pick -= std::chrono::seconds(seconds);
    };
    earlier(85);
    callbacks.note(ctx, "their-pick", "The other player picked");
    CHECK(shows(5, 15, both & ~own));
    // The last seconds, as the menu reads them (pick_clock.h): the fighter first, then the stage.
    const auto fighter_due = [] {
      const auto now = OmcKit::PPOM::Lobby();
      return PickClock::fighterDue(now.ready_seconds, now.ready_ports, now.local_port);
    };
    const auto stage_due = [] {
      const auto now = OmcKit::PPOM::Lobby();
      return PickClock::stageDue(now.ready_seconds, now.ready_ports, now.local_port);
    };
    CHECK(!fighter_due() && !stage_due());
    earlier(11);
    CHECK(fighter_due() && !stage_due());
    lock.ready = true;
    CHECK(!fighter_due() && stage_due());
    earlier(-11);
    CHECK(shows(5, 15, both) && !stage_due());
    earlier(15);
    CHECK(!OmcKit::PPOM::Lobby().ready_seconds && OmcKit::PPOM::Lobby().remote_ready);
    lock.ready = true;
    lock.stage_pick = 0x21;
    CHECK(callbacks.picks(ctx, mine, sizeof mine) == n);
    const auto second = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
    CHECK(second && !callbacks.load(ctx, setup, second));
    callbacks.note(ctx, "loading", "");
    css = OmcKit::PPOM::Lobby();
    CHECK(css.game == 2 && css.stage == 0x21 && css.setup_ready && css.session_wins[1] == 1);
    callbacks.note(ctx, "playing", "");
    CHECK(!std::strcmp(profile->PauseRule(), "0"));
    // The transport owns agreement. Exercise its two possible completions.
    if (skip_agreed)
      SkipCutoff(true);
    else
    {
      CHECK(!callbacks.next_game(ctx, OMC_SKIPPED, nullptr));
      CHECK(profile->Skipped(true));
    }
    callbacks.note(ctx, "between", "restart");
    profile->Ended("restart");
    css = OmcKit::PPOM::Lobby();
    CHECK(css.connected && css.in_match && css.game == 3 && css.session_wins[1] == 1);
    lock = {};
    uint8_t again[64]{};
    CHECK(callbacks.picks(ctx, again, sizeof again) == n && !std::memcmp(again, mine, n));
    if (skip_agreed)
    {
      // A changed opponent pick cannot replace an agreed runback.
      theirs[4] = 6;
      const auto changed = callbacks.setup(ctx, again, n, theirs, n, setup, sizeof setup);
      CHECK(changed && callbacks.load(ctx, setup, changed));
      theirs[4] = 5;
    }
    const auto third = callbacks.setup(ctx, again, n, theirs, n, setup, sizeof setup);
    CHECK(third && !callbacks.load(ctx, setup, third));
    callbacks.note(ctx, "loading", "");
    css = OmcKit::PPOM::Lobby();
    CHECK(css.setup_ready && !css.in_match && css.stage == 33 && css.game == 3);
    callbacks.note(ctx, "playing", "");
    if (skip_agreed)
      SkipCutoff(false);
    else
      CHECK(profile->Skipped(false));
    callbacks.note(ctx, "between", "quit");
    profile->Ended("quit");
    css = OmcKit::PPOM::Lobby();
    CHECK(css.game == 4 && !css.in_match && !css.setup_ready && css.connected);
    CHECK(css.last_winner == 1 && css.stage_pickers == 1 && css.session_wins[1] == 1);
    lock.ready = true;
    lock.game = 3;
    lock.char_kind = 3;
    lock.stage_pick = 0x21;
    CHECK(!callbacks.picks(ctx, again, sizeof again));
    lock.game = 4;
    CHECK(callbacks.picks(ctx, again, sizeof again) == n);
    callbacks.note(ctx, "over", "left:timeout");
    CHECK(OmcKit::PPOM::Lobby().disconnected && !OmcKit::GameSession::Active());
    OmcKit::Detach();
    return 0;
  }
  CHECK(n == 21 && mine[3] == 0 && mine[4] == 3 && mine[5] == 62 && mine[7] == 4);
  std::memcpy(theirs, mine, n);
  theirs[3] = 1;
  theirs[4] = 5;
  theirs[5] = 61;
  const auto len = callbacks.setup(ctx, mine, n, theirs, n, setup, sizeof setup);
  CHECK(len && len <= sizeof setup);
  status.ports = 1;
  CHECK(callbacks.load(ctx, setup, len - 1));
  CHECK(!callbacks.load(ctx, setup, len));
  callbacks.note(ctx, "loading", "Loading");
  const auto loaded = State();
  const auto* lobby = std::any_cast<Gprb::Session::Lobby>(&loaded.setup);
  CHECK(OmcKit::PPOM::Lobby().setup_ready && OmcKit::PPOM::Lobby().stage == 0x21);
  CHECK(loaded.driver == DriverState::Loading && lobby && lobby->connected && lobby->setup_ready);
  CHECK(lobby->stage == 0x21 && lobby->game == 1 && lobby->players[0].costume == 0x40);
  CHECK(lobby->players[1].char_kind == 5 && lobby->players[1].costume == 0x80);
  CHECK(lobby->players[0].port_values[12] == 4 && lobby->players[0].port_values[23] == 0x80);
  // PPOM's VS call consumes the accepted setup without reading a local VS pick or waiting.
  uint32_t regs[32]{};
  OmcKit::Cpu cpu{regs};
  Probe probe;
  const auto run = [&](uint32_t address) {
    for (auto hook : profile->Hooks())
      if (hook.address == address)
        profile->OnHook(hook.id, probe, cpu);
  };
  constexpr uint32_t vs = 0x806DCE94, stage_create = 0x809435F0;
  regs[4] = lobby->stage + 1;
  run(vs);
  run(stage_create);
  run(stage_create);
  CHECK(regs[4] == lobby->stage + 1 && !probe.writes);
  regs[4] = lobby->stage;
  run(vs);
  CHECK(regs[4] == lobby->stage && !probe.writes);
  run(stage_create);
  run(stage_create);
  CHECK(probe.writes >= 3);  // armed the normal match seeds only on PPOM's actual stage
  callbacks.note(ctx, "playing", "");
  CHECK(State().driver == DriverState::Playing && OmcKit::PPOM::Lobby().in_match);
  callbacks.note(ctx, "over", "left:timeout");
  CHECK(State().driver == DriverState::Over && State().outcome.reason == "timeout");
  CHECK(!State().setup.has_value());
  callbacks.note(ctx, "meeting", "");
  CHECK(State().phase == Phase::Idle && State().outcome.result == OmcKitFind::OMC_NONE);
  OmcKit::Detach();
}
