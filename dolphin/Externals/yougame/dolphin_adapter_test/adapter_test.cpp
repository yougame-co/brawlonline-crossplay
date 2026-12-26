// A game's real InputCommon/GCAdapter.cpp reading the adapter the YouGame app shares, end to end from
// the app's line on stdin: recorded reports in, controllers out. No USB device and no Dolphin.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "dolphin_stub.h"
#include "../yougame_dolphin_first_pad.h"
#include <algorithm>
#include <sstream>
#include <vector>

#include GCADAPTER_CPP

#define YOUGAME_IMPLEMENTATION
#include "../yougame.h"

using namespace std::chrono_literals;

static int s_failed = 0;
#define CHECK(x) \
  ((x) ? (void)0 : (void)(++s_failed, std::printf("  FAILED line %d: %s\n", __LINE__, #x)))

template <typename F>
static bool Soon(F f, std::chrono::milliseconds limit = 2500ms)
{
  const auto until = Clock::now() + limit;
  while (!f())
  {
    if (Clock::now() > until)
      return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

// The app's controller helper: writes a report every 8 ms, changed or not (125 Hz), while plugged in.
struct Helper
{
  struct Section  // desktop/native/src/pad_mirror.hpp
  {
    char magic[4];
    uint32_t version, seq, reports;
    double at;
    float rate;
    uint8_t connected, report[37], reserved[2];
    uint32_t rumble_seq;
    uint8_t rumble[4];
  };
  static_assert(sizeof(Section) == 80 && offsetof(Section, report) == 29);
  Section* map = nullptr;
  int write_fd = -1, read_fd = -1;
  std::atomic<bool> run{true}, plugged{false}, stopped{false};
  std::mutex lock;
  std::array<uint8_t, 37> report{};
  std::thread thread;

  Helper()
  {
    char name[] = "/tmp/yg-adapter-XXXXXX";
    write_fd = mkstemp(name);
    read_fd = open(name, O_RDONLY);
    unlink(name);
    if (write_fd < 0 || read_fd < 0 || ftruncate(write_fd, 80))
      std::abort();
    map = static_cast<Section*>(
        mmap(nullptr, 80, PROT_READ | PROT_WRITE, MAP_SHARED, write_fd, 0));
    std::memcpy(map->magic, "YGPM", 4);
    map->version = 1;
    report[0] = 0x21;
    thread = std::thread([this] {
      while (run)
      {
        if (!stopped)
        {
          std::lock_guard lk(lock);
          __atomic_add_fetch(&map->seq, 1, __ATOMIC_SEQ_CST);
          map->connected = plugged;
          if (plugged)
          {
            std::memcpy(map->report, report.data(), 37);
            ++map->reports;
          }
          __atomic_add_fetch(&map->seq, 1, __ATOMIC_SEQ_CST);
        }
        std::this_thread::sleep_for(8ms);
      }
    });
  }
  ~Helper()
  {
    run = false;
    thread.join();
    munmap(map, 80);
    close(write_fd);
    close(read_fd);
  }
  // A wired controller at rest, 0x10 as recorded from a WUP-028; `buttons` is the adapter's first
  // button byte (A 1, B 2, X 4, Y 8).
  void Pad(int port, bool in, uint8_t buttons = 0, uint8_t x = 128)
  {
    std::lock_guard lk(lock);
    const uint8_t at[9] = {0x10, buttons, 0, x, 127, 129, 128, 30, 31};
    if (in)
      std::memcpy(&report[1 + port * 9], at, 9);
    else
      std::memset(&report[1 + port * 9], 0, 9);
  }
  void Tell()
  {
    char line[128];
    std::snprintf(line, sizeof line,
                  "yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":1,\"fd\":%d,\"size\":80}}}",
                  read_fd);
    yg__post_line(nullptr, line, std::strlen(line));
  }
};

static std::mutex s_rumble_lock;
static std::array<int, 4> s_rumble{};
static int TakeRumble(const unsigned char* on)
{
  std::lock_guard lk(s_rumble_lock);
  for (int i = 0; i < 4; ++i)
    s_rumble[i] = on[i];
  return 1;
}
static bool Rumbling(int a, int b, int c, int d)
{
  std::lock_guard lk(s_rumble_lock);
  return s_rumble == std::array<int, 4>{a, b, c, d};
}
static int Port(int port)
{
  return Config::GetBase(Config::GetInfoForSIDevice(port));
}
static void Ports(int a, int b, int c, int d)
{
  const int to[4] = {a, b, c, d};
  for (int i = 0; i < 4; ++i)
  {
    Config::s_values[i] = to[i];
    Config::s_values[10 + i] = 1;
  }
}
static bool Pressed(int port, u16 button)
{
  return GCAdapter::Input(port).button & button;
}

// The app shares its adapter. `adapter_ports`: it saw the adapter before the start.
static void FromApp(bool adapter_ports, bool usb_works)
{
  FakeUsb::plugged = true;  // on the computer, but the app's
  FakeUsb::works = usb_works;
  if (adapter_ports)
    Ports(12, 12, 12, 12);
  else
    Ports(6, 0, 0, 0);
  yg__g.transport = YG_TRANSPORT_STDIO;
  yg__g.inited = 1;
  YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
  GCAdapter::Init();
  std::this_thread::sleep_for(200ms);
  CHECK(FakeUsb::opens == 0);  // the app's word is still coming
  Helper helper;
  helper.Tell();
  std::this_thread::sleep_for(150ms);
  CHECK(!GCAdapter::IsDetected(nullptr));  // shared, but nothing plugged in
  CHECK(Port(0) == (adapter_ports ? 12 : 6));

  // Plugged in after the start, two controllers, ports 1 and 3.
  helper.Pad(0, true);
  helper.Pad(2, true);
  helper.plugged = true;
  CHECK(Soon([] { return GCAdapter::IsDetected(nullptr) && GCAdapter::DeviceConnected(0) &&
                         GCAdapter::DeviceConnected(2); }));
  CHECK(!GCAdapter::DeviceConnected(1) && !GCAdapter::DeviceConnected(3));
  CHECK(Soon([] { return Port(0) == 12 && Port(1) == 12 && Port(2) == 12 && Port(3) == 12; }));
  for (int i = 0; i < 4; ++i)
    GCAdapter::Input(i);  // the origin, once
  helper.Pad(0, true, 1, 200);
  helper.Pad(2, true, 2);
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_A) && Pressed(2, PAD_BUTTON_B); }));
  CHECK(!Pressed(0, PAD_BUTTON_B) && !Pressed(2, PAD_BUTTON_A));
  CHECK(GCAdapter::Input(0).stickX == 200 && GCAdapter::Input(2).stickX == 128);

  // All four ports.
  for (int i = 0; i < 4; ++i)
    helper.Pad(i, true, uint8_t(1 << i));
  CHECK(Soon([] { return GCAdapter::DeviceConnected(1) && GCAdapter::DeviceConnected(3); }));
  for (int i = 0; i < 4; ++i)
    GCAdapter::Input(i);
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_A) && Pressed(1, PAD_BUTTON_B) &&
                         Pressed(2, PAD_BUTTON_X) && Pressed(3, PAD_BUTTON_Y); }));

  // Each its own player: a controller plugged in later presses nothing on another port.
  for (int i = 0; i < 4; ++i)
    CHECK((GCAdapter::Input(i).button & 0x0F00) == (0x0100 << i));

  // Rumble reaches its own port and stops.
  GCAdapter::Output(2, 1);
  CHECK(Soon([] { return Rumbling(0, 0, 1, 0); }));
  GCAdapter::Output(2, 0);
  CHECK(Soon([] { return Rumbling(0, 0, 0, 0); }));

  // One controller out and in again: only its port notices.
  helper.Pad(1, false);
  CHECK(Soon([] { return !GCAdapter::DeviceConnected(1); }));
  CHECK(GCAdapter::DeviceConnected(0) && Port(1) == 12);
  helper.Pad(1, true, 2);
  CHECK(Soon([] { return GCAdapter::DeviceConnected(1); }));

  // The adapter unplugged during a match, and back: the ports stay as they are.
  Core::s_match = true;
  helper.plugged = false;
  CHECK(Soon([] { return !GCAdapter::IsDetected(nullptr) && !GCAdapter::DeviceConnected(0); }));
  std::this_thread::sleep_for(3300ms);
  CHECK(Port(0) == 12 && Port(3) == 12);
  helper.plugged = true;
  CHECK(Soon([] { return GCAdapter::IsDetected(nullptr) && Pressed(0, PAD_BUTTON_A); }));
  Core::s_match = false;

  // The app's helper hangs (it says plugged in but writes nothing), then a new one takes over.
  helper.stopped = true;
  CHECK(Soon([] { return !GCAdapter::IsDetected(nullptr); }));
  Helper next;
  next.Pad(3, true, 8);
  next.plugged = true;
  next.Tell();
  CHECK(Soon([] { return GCAdapter::DeviceConnected(3) && Pressed(3, PAD_BUTTON_Y); }));
  CHECK(!GCAdapter::DeviceConnected(0));

  // Unplugged outside a match for good: the player's own ports come back after a while, not at once.
  next.plugged = false;
  CHECK(Soon([] { return !GCAdapter::DeviceConnected(3); }));
  CHECK(Port(0) == 12);
  if (!adapter_ports)
    CHECK(Soon([] { return Port(0) == 6 && Port(1) == 0 && Port(2) == 0 && Port(3) == 0; }, 5000ms));

  // And in again; closing the game gives them back too, even while the other ports are still changing.
  Config::s_slow = true;
  next.plugged = true;
  CHECK(Soon([] { return Port(0) == 12 && GCAdapter::DeviceConnected(3); }));
  GCAdapter::Shutdown();
  CHECK(Port(0) == (adapter_ports ? 12 : 6) && Port(1) == (adapter_ports ? 12 : 0));

  CHECK(FakeUsb::opens == 0 && FakeUsb::transfers == 0);  // the app alone reads the USB adapter
}

// A match only the game knows of (a cross-play one is no Dolphin netplay).
static std::atomic<bool> s_playing{false};
static bool Playing()
{
  return s_playing;
}
static std::atomic<bool> s_picking{false};
static YouGameAdapter::Match PickOrPlay()
{
  return s_picking ? YouGameAdapter::Match::Picking :
         s_playing ? YouGameAdapter::Match::Running :
                     YouGameAdapter::Match::None;
}
// What the game sees in a port (SI_DeviceGCAdapter.cpp), and one at rest because its controller is out.
static bool Seen(int port)
{
  return YouGameAdapter::PortConnected(port, GCAdapter::DeviceConnected(port));
}
static bool AtRest(int port)
{
  const GCPadStatus pad = GCAdapter::Input(port);
  return pad.button == 0 && pad.stickX == 128 && pad.stickY == 128 && pad.substickX == 128 &&
         pad.substickY == 128 && pad.triggerLeft == 0 && pad.triggerRight == 0 && pad.isConnected;
}
// Helper::Pad's controller, there with nothing pressed: its own resting values, which the emulated
// controller takes as its origin.
static bool Released(int port)
{
  const GCPadStatus pad = GCAdapter::Input(port);
  return pad.button == 0 && pad.stickX == 128 && pad.stickY == 127 && pad.substickX == 129 &&
         pad.substickY == 128 && pad.triggerLeft == 30 && pad.triggerRight == 31 && pad.isConnected;
}
static void StartForMatch(Helper* helper, bool picks = false)
{
  FakeUsb::plugged = true;
  Ports(6, 0, 0, 0);
  yg__g.transport = YG_TRANSPORT_STDIO;
  yg__g.inited = 1;
  if (std::getenv("NO_MATCH_WORD"))  // what a game that doesn't say so does
    YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
  else if (std::getenv("OWN_MATCH"))
  {
    YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
    YouGameAdapter::SetOwnMatch(Playing);
  }
  else if (picks)
    YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble, PickOrPlay>();
  else
    YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble, Playing>();
  GCAdapter::Init();
  helper->Tell();
}
// For five seconds nothing about the emulated ports changes, whatever is plugged in.
template <typename F>
static void FiveSeconds(F f)
{
  bool held = true;
  for (int i = 0; i < 500; ++i)
  {
    held = held && f();
    std::this_thread::sleep_for(10ms);
  }
  CHECK(held);
}

// A controller, then the whole adapter, pulled for five seconds in a match.
static void PulledInMatch()
{
  Helper helper;
  StartForMatch(&helper);
  helper.Pad(0, true);
  helper.plugged = true;
  CHECK(Soon([] { return Port(0) == 12 && Port(3) == 12 && Seen(0); }));
  CHECK(!Seen(1));
  GCAdapter::Input(0);  // the origin, once
  s_playing = true;
  std::this_thread::sleep_for(150ms);

  helper.Pad(0, false);
  CHECK(Soon([] { return !GCAdapter::DeviceConnected(0); }));
  FiveSeconds([] { return Port(0) == 12 && Port(1) == 12 && Seen(0) && !Seen(1) && AtRest(0); });
  helper.Pad(0, true, 1);
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_A); }));

  helper.plugged = false;
  CHECK(Soon([] { return !GCAdapter::IsDetected(nullptr); }));
  FiveSeconds([] { return Port(0) == 12 && Port(1) == 12 && Seen(0) && !Seen(1) && AtRest(0); });
  helper.Pad(0, true, 2);
  helper.plugged = true;
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_B); }));

  // Another controller for the first time: not in this match, but as soon as it is over.
  helper.Pad(1, true);
  CHECK(Soon([] { return GCAdapter::DeviceConnected(1); }));
  std::this_thread::sleep_for(300ms);
  CHECK(!Seen(1) && Seen(0));
  s_playing = false;
  CHECK(Soon([] { return Seen(1) && Seen(0); }));

  // Pulled in a match and still out at its end: only then are the ports the player's own again.
  s_playing = true;
  std::this_thread::sleep_for(150ms);
  helper.plugged = false;
  std::this_thread::sleep_for(3500ms);
  CHECK(Port(0) == 12 && Seen(0));
  s_playing = false;
  CHECK(Soon([] { return Port(0) == 6 && Port(1) == 0 && !Seen(0); }));
  GCAdapter::Shutdown();
  CHECK(FakeUsb::opens == 0);
}

// The adapter plugged in for the first time during a match: the ports follow when it is over.
static void FirstInMatch()
{
  Helper helper;
  StartForMatch(&helper);
  std::this_thread::sleep_for(300ms);
  s_playing = true;
  std::this_thread::sleep_for(150ms);
  helper.Pad(0, true, 1);
  helper.plugged = true;
  CHECK(Soon([] { return GCAdapter::DeviceConnected(0); }));
  FiveSeconds([] { return Port(0) == 6 && Port(1) == 0 && Port(2) == 0 && !Seen(0); });
  s_playing = false;
  CHECK(Soon([] { return Port(0) == 12 && Port(1) == 12 && Seen(0); }));
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_A); }));
  GCAdapter::Shutdown();
  CHECK(Port(0) == 6 && FakeUsb::opens == 0);
}

// Plugged in while the players pick: it plays at once. Pulled there: the port stays, and it plays on
// when it is back, then or in the match. Pulled during the match: at rest, and back.
static void WhilePicking()
{
  Helper helper;
  StartForMatch(&helper, true);
  std::this_thread::sleep_for(300ms);
  CHECK(!Seen(0) && Port(0) == 6);
  s_picking = true;
  std::this_thread::sleep_for(150ms);

  // The adapter for the first time, then a second controller.
  helper.Pad(0, true, 1);
  helper.plugged = true;
  CHECK(Soon([] { return Port(0) == 12 && Seen(0) && Pressed(0, PAD_BUTTON_A); }));
  helper.Pad(1, true);
  CHECK(Soon([] { return Seen(1); }));
  GCAdapter::Input(0);

  // Pulled for longer than the ports wait outside a match, and put back.
  helper.Pad(0, true);
  CHECK(Soon([] { return Released(0); }));
  helper.plugged = false;
  CHECK(Soon([] { return !GCAdapter::DeviceConnected(0); }));
  FiveSeconds([] { return Port(0) == 12 && Port(1) == 12 && Seen(0) && Seen(1) && !Seen(2) && AtRest(0); });
  helper.Pad(0, true, 2);
  helper.plugged = true;
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_B); }));

  // Out as the match begins: still this player's port, and it plays on when it is back.
  helper.Pad(0, false);
  CHECK(Soon([] { return !GCAdapter::DeviceConnected(0); }));
  s_playing = true;
  s_picking = false;
  std::this_thread::sleep_for(150ms);
  helper.Pad(2, true);  // a new one now is too late
  FiveSeconds([] { return Port(0) == 12 && Seen(0) && Seen(1) && !Seen(2) && AtRest(0); });
  helper.Pad(0, true, 1);
  CHECK(Soon([] { return Pressed(0, PAD_BUTTON_A); }));

  // Picking again after it (a rematch): now the new one may.
  s_picking = true;
  CHECK(Soon([] { return Seen(2) && Seen(0) && Seen(1); }));
  s_playing = false;
  s_picking = false;
  helper.Pad(2, false);
  CHECK(Soon([] { return !Seen(2) && Seen(0); }));
  GCAdapter::Shutdown();
  CHECK(FakeUsb::opens == 0);
}

// The game asking about a port, with an answer from just before, while a match begins with a controller
// there: the port has it for the whole match.
static void AsMatchBegins()
{
  YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble, Playing>();
  std::atomic<bool> run{true};
  std::thread game([&] {
    while (run)
      YouGameAdapter::PortConnected(0, false);
  });
  int lost = 0;
  for (int i = 0; i < 200000; ++i)
  {
    s_playing = false;
    YouGameAdapter::LookForMatch([](int) { return false; });
    s_playing = true;
    YouGameAdapter::LookForMatch([](int port) { return port == 0; });
    for (int k = 0; k < 20; ++k)
      lost += !YouGameAdapter::PortHeld(0);
  }
  run = false;
  game.join();
  std::printf("  %d times without the controller\n", lost);
  CHECK(lost == 0);
}

// Nothing shared: this game opens the adapter itself, as before, and leaves the ports alone.
static void OwnUsb(bool app, bool calls, std::chrono::milliseconds by)
{
  FakeUsb::plugged = true;
  FakeUsb::report[0] = 0x21;
  FakeUsb::report[1] = 0x10;
  FakeUsb::report[2] = 1;
  FakeUsb::report[4] = FakeUsb::report[5] = FakeUsb::report[6] = FakeUsb::report[7] = 128;
  Ports(12, 6, 0, 0);
  if (app)
  {
    yg__g.transport = YG_TRANSPORT_STDIO;
    yg__g.inited = 1;
  }
  if (calls)
    YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
  GCAdapter::Init();
  CHECK(Soon([] { return FakeUsb::open_now == 1 && Pressed(0, PAD_BUTTON_A); }, by));
  CHECK(Port(0) == 12 && Port(1) == 6 && Port(2) == 0);
  GCAdapter::Shutdown();
  CHECK(FakeUsb::open_now == 0);
}

// An older game or app, ports not on the adapter: nothing opens it.
static void NotWanted()
{
  FakeUsb::plugged = true;
  Ports(6, 0, 0, 0);
  yg__g.transport = YG_TRANSPORT_STDIO;
  YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
  GCAdapter::Init();
  std::this_thread::sleep_for(3800ms);
  CHECK(FakeUsb::opens == 0 && Port(0) == 6);
  GCAdapter::Shutdown();
}

// The app's word later than the game waits: the game lets go and reads the app's.
static void LateWord()
{
  FakeUsb::plugged = true;
  FakeUsb::report[0] = 0x21;
  Ports(12, 12, 12, 12);
  yg__g.transport = YG_TRANSPORT_STDIO;
  yg__g.inited = 1;
  YouGameAdapter::UseApp<yg_adapter_latest, TakeRumble>();
  GCAdapter::Init();
  CHECK(Soon([] { return FakeUsb::open_now == 1; }, 5000ms));
  Helper helper;
  helper.Pad(1, true, 1);
  helper.plugged = true;
  helper.Tell();
  CHECK(Soon([] { return FakeUsb::open_now == 0 && GCAdapter::DeviceConnected(1); }));
  const int transfers = FakeUsb::transfers;
  std::this_thread::sleep_for(300ms);
  CHECK(FakeUsb::transfers == transfers && FakeUsb::opens == 1);
  GCAdapter::Shutdown();
}

// Lines and sections that are not the app's adapter leave everything as it was.
static void BadLines()
{
  const auto tell = [](const char* line) {
    std::string copy(line);
    yg__post_line(nullptr, copy.data(), copy.size());
  };
  Helper good;
  good.Pad(0, true);
  good.plugged = true;
  yg__g.inited = 1;
  CHECK(yg_adapter_latest(nullptr, nullptr) == -1);
  good.Tell();  // not started by the app
  CHECK(yg_adapter_latest(nullptr, nullptr) == -1);
  yg__g.transport = YG_TRANSPORT_STDIO;
  tell("yg {\"push\":{\"type\":\"pads\"}}");
  tell("yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":2,\"fd\":6,\"size\":80}}}");
  tell("yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":1,\"fd\":0,\"size\":80}}}");
  tell("yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":1,\"fd\":9999,\"size\":80}}}");
  tell("yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":1,\"fd\":3.5,\"size\":80}}}");
  tell("yg {\"push\":{\"type\":\"pads\",\"posix\":{\"version\":1,\"fd\":");
  CHECK(yg_adapter_latest(nullptr, nullptr) == -1);
  std::swap(good.read_fd, good.write_fd);
  good.Tell();  // a descriptor we could write to is not the app's read-only share
  CHECK(yg_adapter_latest(nullptr, nullptr) == -1);
  std::swap(good.read_fd, good.write_fd);
  good.map->magic[0] = 'X';
  good.Tell();
  CHECK(yg_adapter_latest(nullptr, nullptr) == -1);
  good.map->magic[0] = 'Y';
  good.Tell();
  CHECK(Soon([] { return yg_adapter_latest(nullptr, nullptr) == 1; }));

  // Never half of one report and half of the next. The helper's own thread stops first.
  good.stopped = true;
  std::this_thread::sleep_for(50ms);
  {
    std::lock_guard lk(good.lock);
    std::memset(good.map->report + 1, 0, 36);
  }
  std::atomic<bool> run{true};
  std::thread writer([&] {
    for (uint8_t v = 0; run; ++v)
    {
      std::lock_guard lk(good.lock);
      __atomic_add_fetch(&good.map->seq, 1, __ATOMIC_SEQ_CST);
      std::memset(good.map->report + 1, v, 36);
      ++good.map->reports;
      __atomic_add_fetch(&good.map->seq, 1, __ATOMIC_SEQ_CST);
    }
  });
  int torn = 0, read = 0;
  for (int i = 0; i < 200000; ++i)
  {
    unsigned char r[37];
    if (yg_adapter_latest(r, nullptr) != 1)
      continue;
    ++read;
    for (int k = 2; k < 37; ++k)
      torn += r[k] != r[1];
  }
  run = false;
  writer.join();
  std::printf("  %d reports read while being written, %d torn bytes\n", read, torn);
  CHECK(read > 0 && torn == 0);
}

// Same name and control lookups as a Dolphin device, without reading any host inputs.
struct FakeDevice
{
  std::string source, name;
  std::vector<std::string> inputs;
  bool IsKeyboardAndMouse() const { return name == "Keyboard Mouse"; }
  std::string GetSource() const { return source; }
  std::string GetName() const { return name; }
  bool FindInput(const std::string& key) const
  {
    return std::find(inputs.begin(), inputs.end(), key) != inputs.end();
  }
};
struct Bindings
{
  std::map<std::string, std::string> values;
  void Set(const std::string& key, const std::string& value) { values[key] = value; }
  void Set(const std::string& key, int value) { values[key] = std::to_string(value); }
};

static void FirstPadProfile()
{
  using namespace YouGameAdapter;
  const std::string keyboard = "DInput/0/Keyboard Mouse";
  PadDefaults defaults;
  for (int i = 1; i <= 4; ++i)
    defaults["[GCPad" + std::to_string(i) + "]"]["Device"] = keyboard;
  defaults["[GCPad1]"]["Buttons/A"] = "`X`";
  const auto saved = [](const std::string& device) {
    std::string text = "[GCPad1]\r\nDevice = " + device + "\r\nButtons/A = `X`\r\n";
    for (int i = 2; i <= 4; ++i)
      text += "[GCPad" + std::to_string(i) + "]\nDevice = " + device + "\n";
    return text;
  };
  const auto automatic = [&](const std::string& text, int port_line = -1) {
    std::istringstream file(text);
    const auto parse = [](const std::string& line, std::string* key, std::string* value) {
      const auto split = line.find(" = ");
      if (split != std::string::npos)
      {
        *key = line.substr(0, split);
        *value = line.substr(split + 3);
      }
    };
    return FreshProfile(!MatchesPadDefaults(file, defaults, parse),
                        [=](int port) { return port == port_line; });
  };
  const auto original = saved(keyboard);
  CHECK(automatic(original));
  CHECK(automatic(saved("DInput/0/Keyboard & Mouse")));
  CHECK(!automatic(original, 0));  // even an explicit default adapter
  CHECK(!automatic(original, 3));
  auto changed = original;
  changed.replace(changed.find("`X`"), 3, "`Z`");
  CHECK(!automatic(changed));
  CHECK(!automatic(saved("DInput/0/Wireless Controller")));
  CHECK(!automatic(saved("DInput/1/Keyboard Mouse")));
  CHECK(!automatic(original + "Buttons/A = `X`\n"));  // port 4
  CHECK(!automatic(original + "Device = " + keyboard + "\n"));
  CHECK(!automatic(original.substr(0, original.find("[GCPad4]"))));
  CHECK(!automatic(""));
}

static void FirstPadPresses()
{
  using namespace YouGameAdapter;
  PadOrder order;
  GCPadStatus keys{}, other{};
  const auto keys_held = [&] { return HeldInputs(keys, Layout::Keyboard); };
  const auto other_held = [&] { return HeldInputs(other, Layout::Xbox); };
  std::vector<PadSample> devices{{"keys", Layout::Keyboard, keys_held()},
                                 {"idle", Layout::SDL, 0},
                                 {"second", Layout::Xbox, other_held()}};
  order.Prepare(devices);
  const auto choose = [&] {
    devices[0].held = keys_held();
    devices[2].held = other_held();
    return order.Choose(devices);
  };
  CHECK(choose() == 1);
  keys.button = PAD_BUTTON_A;
  CHECK(choose() == 0 && choose() == 0);  // held keyboard beats an idle gamepad
  keys.button = 0;
  CHECK(choose() == 1);
  other.triggerLeft = 255;
  other.stickX = 166;
  CHECK(choose() == 1);  // a trigger and a stick still inside 0.3
  other.stickX = 167;
  CHECK(choose() == 2);
  other = {};
  CHECK(choose() == 2);  // the last real gamepad keeps its place
  devices[1].held = 1;
  CHECK(choose() == 1);
  other.button = PAD_BUTTON_B;
  CHECK(choose() == 2 && choose() == 2);
  devices.pop_back();
  order.Prepare(devices);
  CHECK(order.Choose(devices) == 1);  // selected pad unplugged

  other.button = PAD_BUTTON_X;
  other.substickY = 55;
  devices.push_back({"new", Layout::Xbox, other_held()});
  order.Prepare(devices);
  CHECK(choose() == 1 && choose() == 1);  // arrived held, off centre
  other.button = 0;
  CHECK(choose() == 1);
  other.button = PAD_BUTTON_A;
  CHECK(choose() == 2);  // a real edge despite the resting axis
  devices[0].held.reset();  // keyboard blocked by chat or loss of focus
  CHECK(order.Choose(devices) == 2);
  keys.triggerLeft = 255;
  CHECK(choose() == 2);  // held when focus returned
  keys.triggerLeft = 0;
  CHECK(choose() == 2);
  keys.triggerLeft = 255;
  CHECK(choose() == 0);  // keyboard shield key
  order.Suspend();
  CHECK(choose() == 2);  // no new edge on resuming
}

static void FirstController()
{
  FirstPadProfile();
  FirstPadPresses();
  using namespace YouGameAdapter;
  CHECK(FreshProfile(false, [](int) { return false; }));
  CHECK(!FreshProfile(true, [](int) { return false; }));
  for (int i = 0; i < 4; ++i)
    CHECK(!FreshProfile(false, [i](int port) { return port == i; }));

  const FakeDevice keyboard{"DInput", "Keyboard Mouse", {}};
  for (const auto& source : {"DInput", "Quartz", "XInput2"})
  {
    const FakeDevice keys{source, "Keyboard Mouse", {}};
    Bindings b;
    Bind(Identify(keys), keys, b);
    const auto& v = b.values;
    const bool win = keys.source == "DInput", mac = keys.source == "Quartz";
    CHECK(v.at("Buttons/A") == (win ? "`SPACE` | `Z`" : mac ? "`Space` | `Z`" : "`space` | `Z`"));
    CHECK(v.at("Buttons/B") == "`C`" && v.at("Buttons/X") == "`X`" && v.at("Buttons/Y") == "`V`");
    CHECK(v.at("Buttons/Z") == "`Q` | `E`");
    CHECK(v.at("Buttons/Start").ends_with(" & !`Alt`"));
    CHECK(v.at("Buttons/Start").find(win ? "NUMPADENTER" : mac ? "Keypad Enter" : "KP_Enter") !=
          std::string::npos);
    CHECK(v.at("Triggers/L-Analog") == "`Shift` | `B`" && v.at("Triggers/R-Analog") == "`F`");
    CHECK(v.at("Main Stick/Up") == (win ? "`UP` | `W`" : mac ? "`Up Arrow` | `W`" : "`Up` | `W`"));
    CHECK(v.at("Main Stick/Modifier") == "`Alt`");
    CHECK(v.at("C-Stick/Up") == "`I` & !`Ctrl`" && v.at("C-Stick/Left") == "`J`");
    CHECK(v.at("D-Pad/Up") == "`U`" && v.at("D-Pad/Down") == "`G`" &&
          v.at("D-Pad/Left") == "`R`" && v.at("D-Pad/Right") == "`Y`");
  }
  CHECK(!TriggerClick(0) && !TriggerClick(127) && TriggerClick(128) && TriggerClick(255));
  CHECK(CStickAtRest(0.19, 0) && CStickAtRest(-0.1, 0.1));
  CHECK(!CStickAtRest(0, -0.2) && !CStickAtRest(0.15, 0.15));

  const FakeDevice xbox{"XInput", "Xbox", {"Left X+", "Left Y+", "Button A", "Button B", "Start", "Shoulder R"}};
  const FakeDevice menu{"WGInput", "Xbox", {"Left X+", "Left Y+", "Button A", "Button B", "Menu", "Bumper R"}};
  const FakeDevice sdl{"SDL", "Switch Pro", {"Left X+", "Left Y+", "Button S", "Button E", "Start", "Shoulder R"}};
  const FakeDevice pro{"DInput", "Pro Controller", {"Button 0", "Button 1", "Button 3", "Axis X+", "Axis Y+", "Axis Xr+"}};
  const FakeDevice sony{"DInput", "Wireless Controller",
                        {"Button 0", "Button 1", "Button 3", "Axis X+", "Axis Y+",
                         "Full Axis Xr+", "Full Axis Yr+"}};
  const FakeDevice wgi{"WGInput", "DualSense", {"Left X+", "Left Y+", "Cross", "Circle"}};
  const FakeDevice raw{"DInput", "Generic USB Gamepad", pro.inputs};
  const FakeDevice linux_pad{"evdev", "Pad", {"SOUTH", "EAST", "Axis 0+", "Axis 5+"}};
  CHECK(Identify(keyboard) == Layout::Keyboard);
  for (const auto* pad : {&xbox, &menu, &sdl, &pro, &sony, &wgi, &raw, &linux_pad})
  {
    CHECK(Identify(*pad) > Layout::Keyboard);
    Bindings b;
    Bind(Identify(*pad), *pad, b);
    const auto& v = b.values;
    const auto face = [&](const char* a, const char* special, const char* x, const char* y) {
      CHECK(v.at("Buttons/A") == a && v.at("Buttons/B") == special);
      CHECK(v.at("Buttons/X") == x && v.at("Buttons/Y") == y);
    };
    CHECK(!v.contains("Triggers/L") && !v.contains("Triggers/R"));
    CHECK(!v.contains("C-Stick/Dead Zone") && !v.contains("Main Stick/Dead Zone"));
    if (pad == &xbox || pad == &menu || pad == &sdl)
    {
      if (pad == &sdl)
        face("`Button S`", "`Button W`", "`Button E`", "`Button N`");
      else
        face("`Button A`", "`Button X`", "`Button B`", "`Button Y`");
      CHECK(v.at("Buttons/Z") == (pad == &menu ? "`Bumper L` | `Bumper R`" :
                                                "`Shoulder L` | `Shoulder R`"));
      CHECK(v.at("Buttons/Start") == (pad == &menu ? "`Menu`" : "`Start`"));
      CHECK(v.at("Main Stick/Up") == "`Left Y+`" && v.at("C-Stick/Left") == "`Right X-`");
      CHECK(v.at("Triggers/L-Analog") == "`Trigger L`" && v.at("Triggers/R-Analog") == "`Trigger R`");
    }
    else if (pad == &wgi)
    {
      face("`Cross`", "`Square`", "`Circle`", "`Triangle`");
      CHECK(v.at("Buttons/Z") == "`Left 1` | `Right 1`" && v.at("Buttons/Start") == "`Options`");
    }
    else if (pad == &linux_pad)
    {
      face("`SOUTH`", "`NORTH`", "`EAST`", "`WEST`");
      CHECK(v.at("Buttons/Z") == "`TL` | `TR`" && v.at("Triggers/R-Analog") == "`Full Axis 5+`");
    }
    else
    {
      if (pad == &sony)
        face("`Button 1`", "`Button 0`", "`Button 2`", "`Button 3`");
      else
        face("`Button 0`", "`Button 2`", "`Button 1`", "`Button 3`");
      CHECK(v.at("Buttons/Z") == "`Button 4` | `Button 5`" && v.at("Buttons/Start") == "`Button 9`");
      if (pad == &sony)
        CHECK(v.at("Triggers/L-Analog") == "`Full Axis Xr+`" &&
              v.at("Triggers/R-Analog") == "`Full Axis Yr+`");
      else
        CHECK(v.at("Triggers/L-Analog") == "`Button 6`" && v.at("Triggers/R-Analog") == "`Button 7`");
      CHECK(v.at("D-Pad/Up") == "`Hat 0 N`");
      if (pad == &pro)
        CHECK(v.at("C-Stick/Up") == "`Axis Yr-` * 2");
      else if (pad == &sony)
        CHECK(v.at("C-Stick/Up") == "`Axis Zr-`");
      else
        CHECK(v.at("Main Stick/Up") == "`Axis Y-`");
    }
  }
  // One scanner pass, multiple SI reads. Only the second pad sees a one-read tap.
  static PadOrder order;
  static std::vector<PadSample> samples{{"idle", Layout::SDL, 0}, {"second", Layout::Xbox, 0}};
  order.Prepare(samples);
  static std::size_t active = 0;
  static bool enabled = false, deterministic = false, own_match = false;
  static constexpr FirstPad pad{
      [] { enabled = true; return true; },
      [] {
        if (enabled && !FirstPadLocked(deterministic))
          active = order.Choose(samples);
        else
          order.Suspend();
        GCPadStatus result{};
        result.button = static_cast<u16>(samples[active].held.value_or(0));
        return result;
      },
      [] { enabled = false; order.Suspend(); }};
  s_first_pad = &pad;
  SetOwnMatch([] { return own_match; });
  UseApp<yg_adapter_latest, TakeRumble, PickOrPlay, &s_playing>();
  const auto scan = [](bool physical, bool automatic = true) {
    LookForMatch([=](int i) { return !i && physical; }, automatic);
  };
  scan(false);
  CHECK(MappedPad(0) && !MappedPad(1) && Seen(0));
  CHECK(GCAdapter::Input(0).button == PAD_GET_ORIGIN);
  CHECK(GCAdapter::Input(0).button == 0 && active == 0);
  samples[1].held = PAD_BUTTON_A;
  CHECK(Pressed(0, PAD_BUTTON_A) && active == 1);
  samples[1].held = 0;
  CHECK(GCAdapter::Input(0).button == 0 && active == 1);

  // Each source can lock the choice before LookForMatch runs again.
  for (bool* lock : {&own_match, &deterministic})
  {
    *lock = true;
    samples[0].held = PAD_BUTTON_B;
    CHECK(!Pressed(0, PAD_BUTTON_B) && active == 1);
    *lock = false;
    CHECK(!Pressed(0, PAD_BUTTON_B) && active == 1);  // still held at unlock
    samples[0].held = 0;
    CHECK(GCAdapter::Input(0).button == 0);
  }
  s_playing = true;
  samples[0].held = PAD_BUTTON_X;
  CHECK(enabled && !Pressed(0, PAD_BUTTON_X) && active == 1);  // before scan
  scan(false);
  CHECK(!enabled);
  scan(true);  // even a real adapter arriving mid-match must wait
  CHECK(Seen(0) && !Pressed(0, PAD_BUTTON_X) && active == 1);
  s_playing = false;
  LookForMatch([](int) { return false; }, true, true);
  CHECK(!enabled && !Pressed(0, PAD_BUTTON_X));
  scan(true);
  CHECK(!MappedPad(0));  // adapter wins over a gamepad
  s_playing = true;
  scan(false);
  CHECK(!MappedPad(0) && PortHeld(0));
  s_playing = false;
  s_picking = true;
  scan(false);
  CHECK(Seen(0) && GCAdapter::Input(0).button == PAD_GET_ORIGIN);
  CHECK(!Pressed(0, PAD_BUTTON_X));  // held since the match
  samples[0].held = 0;
  CHECK(GCAdapter::Input(0).button == 0);
  samples[0].held = PAD_BUTTON_X;
  CHECK(Pressed(0, PAD_BUTTON_X) && active == 0);  // picking permits a fresh press
  s_picking = false;
  scan(false, false);  // mirror owns its adapter path
  CHECK(!MappedPad(0));
  s_first_pad = nullptr;
  SetOwnMatch(nullptr);
}

int main(int argc, char** argv)
{
  const std::string which = argc > 1 ? argv[1] : "";
  if (which == "first-pad")
    FirstController();
  else if (which == "app")
    FromApp(true, true);
  else if (which == "app-ports")
    FromApp(false, true);
  else if (which == "app-no-usb")
    FromApp(false, false);
  else if (which == "alone")
    OwnUsb(false, true, 1500ms);
  else if (which == "old-app")
    OwnUsb(true, true, 5000ms);
  else if (which == "orca")
    OwnUsb(true, true, 1500ms);  // ORCA_SESSION: its own way in, never this one
  else if (which == "not-wanted")
    NotWanted();
  else if (which == "match-pull")
    PulledInMatch();
  else if (which == "match-first")
    FirstInMatch();
  else if (which == "picking")
    WhilePicking();
  else if (which == "match-begins")
    AsMatchBegins();
  else if (which == "late")
    LateWord();
  else if (which == "lines")
    BadLines();
  else
    return 2;
  std::printf("%s %s\n", s_failed ? "FAIL" : "ok  ", which.c_str());
  return s_failed != 0;
}
