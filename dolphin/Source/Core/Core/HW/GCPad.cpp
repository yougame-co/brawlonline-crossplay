// Copyright 2010 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/GCPad.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "Common/Common.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/Harness/Harness.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/ControlGroup/AnalogStick.h"
#include "InputCommon/ControllerEmu/ControlGroup/ControlGroup.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/GCPadStatus.h"
#include "InputCommon/InputConfig.h"

#ifndef ANDROID
#include "../../../../Externals/yougame/yougame_dolphin_adapter.h"
#include "../../../../Externals/yougame/yougame_dolphin_first_pad.h"
#endif

namespace Pad
{
#ifndef ANDROID
namespace
{
struct Candidate : YouGameAdapter::PadSample
{
  std::shared_ptr<GCPad> pad;
  GCPadStatus input{};
};
using Candidates = std::vector<Candidate>;

Common::EventHook s_hotplug;
std::mutex s_pad_mutex;
std::shared_ptr<GCPad> s_playing;
std::shared_ptr<Candidates> s_candidates;
YouGameAdapter::PadOrder s_order;
bool s_can_choose = false;
bool s_comparing = false;  // one writer to the reusable samples, even on overlapping reads
u64 s_scan_id = 0;
bool s_fresh = false;
u64 s_refresh_generation = 0;
std::optional<Config::ConfigChangedCallbackID> s_settings_hook;
std::atomic<bool> s_configured{false};

// Run with Dolphin's config callbacks, never read mutable config maps on the USB thread.
// Ignore temporary leases for other seats. Adapter settings count even without an SI line.
void CheckPortSettings()
{
  const auto base = Config::GetLayer(Config::LayerType::Base);
  s_configured = !base || !YouGameAdapter::FreshProfile(false, [&](int port) {
    return base->Exists(Config::GetInfoForSIDevice(port).GetLocation()) ||
           base->Exists(Config::GetInfoForAdapterRumble(port).GetLocation()) ||
           base->Exists(Config::GetInfoForSimulateKonga(port).GetLocation());
  });
}

// Older Qt builds saved InputConfig on every launch. Reproduce its first-run
// defaults in memory, including the device on the three otherwise cleared pads.
bool HasCustomPadFile()
{
  const auto path = File::GetUserPath(D_CONFIG_IDX) + "GCPadNew.ini";
  std::ifstream file;
  errno = 0;
  File::OpenFStream(file, path, std::ios::in);
  if (!file)
    return errno != ENOENT;

  YouGameAdapter::PadDefaults expected;
  std::string keyboard;
  for (unsigned int port = 0; port < 4; ++port)
  {
    GCPad pad(port);
    if (port == 0)
    {
      pad.LoadDefaults(g_controller_interface);
      const auto device = g_controller_interface.FindDevice(pad.GetDefaultDevice());
      if (!device || !device->IsKeyboardAndMouse())
        return true;
      keyboard = device->GetQualifiedName();
    }
    else
      pad.EmulatedController::LoadDefaults(g_controller_interface);
    if (keyboard.empty() || pad.GetDefaultDevice().ToString() != keyboard)
      return true;

    pad.UpdateReferences(g_controller_interface);
    Common::IniFile::Section section;
    pad.SaveConfig(&section);
    const auto& values = section.GetValues();
    expected["[" + pad.GetName() + "]"].insert(values.begin(), values.end());
  }
  return !YouGameAdapter::MatchesPadDefaults(file, std::move(expected), Common::IniFile::ParseLine);
}

std::shared_ptr<Candidates> MakeCandidates()
{
  auto candidates = std::make_shared<Candidates>();
  for (const auto& device : g_controller_interface.GetAllDevices())
  {
    const auto layout = YouGameAdapter::Identify(*device);
    if (layout == YouGameAdapter::Layout::None)
      continue;
    auto pad = std::make_shared<GCPad>(0);
    Common::IniFile::Section bindings;
    YouGameAdapter::Bind(layout, *device, bindings);
    pad->LoadConfig(&bindings);
    pad->SetDefaultDevice(device->GetQualifiedName());
    pad->UpdateReferences(g_controller_interface);
    candidates->push_back({{device->GetQualifiedName(), layout, {}}, std::move(pad)});
  }
  return candidates;
}

// Caller holds s_pad_mutex. A press during a match must not take over on exit.
void CancelScan()
{
  ++s_scan_id;
  s_can_choose = false;
  s_order.Suspend();
}

// Hotplug holds the interface population lock. Never take Dolphin's device or
// controller state locks while holding s_pad_mutex, even on the config thread.
void RefreshFirstPad(std::optional<bool> fresh = std::nullopt)
{
  u64 generation;
  bool automatic;
  std::shared_ptr<GCPad> playing;
  std::shared_ptr<Candidates> previous;
  {
    std::lock_guard guard(s_pad_mutex);
    if (fresh.has_value())
      s_fresh = *fresh;
    automatic = s_fresh;
    generation = ++s_refresh_generation;
    playing = s_playing;
    previous.swap(s_candidates);
    // Invalidate a read in progress. Keep the last scan's permission on
    // hotplug so the new list can be sampled before the next USB scan.
    ++s_scan_id;
    s_order.Suspend();
    if (!automatic)
      s_can_choose = false;
  }

  previous.reset();
  if (playing)
    playing->UpdateReferences(g_controller_interface);
  if (!automatic)
    return;

  auto candidates = MakeCandidates();
  std::lock_guard guard(s_pad_mutex);
  if (generation == s_refresh_generation)
  {
    s_order.Prepare(*candidates);
    s_candidates.swap(candidates);
  }
}

void SuspendFirstPad()
{
  std::lock_guard guard(s_pad_mutex);
  CancelScan();
}

bool ChooseFirstPad()
{
  std::lock_guard guard(s_pad_mutex);
  if (!s_fresh || s_configured.load())
  {
    CancelScan();
    return false;
  }
  if (!s_candidates)  // hotplug is rebuilding the list
    return s_playing && YouGameAdapter::MappedPad(0);
  if (s_candidates->empty())
  {
    CancelScan();
    s_order = {};
    return false;
  }
  if (!s_playing)
  {
    const auto best = std::ranges::max_element(*s_candidates, {}, &Candidate::layout);
    s_playing = best->pad;
  }
  s_can_choose = true;
  return true;
}

GCPadStatus ReadFirstPad()
{
  std::shared_ptr<GCPad> playing, previous;
  std::shared_ptr<Candidates> candidates;
  u64 scan = 0;
  // Peeks from other threads do not have the SI poll's focus gate.
  const bool game_read =
      ControllerInterface::GetCurrentInputChannel() == ciface::InputChannel::SerialInterface;
  const auto locked = [] { return YouGameAdapter::FirstPadLocked(Core::WantsDeterminism()); };
  const bool allowed = game_read && ControlReference::GetInputGate() && !locked();
  {
    std::lock_guard guard(s_pad_mutex);
    playing = s_playing;
    if (game_read && !allowed)
      s_order.Suspend();
    if (allowed && s_can_choose && s_candidates && !s_comparing && !s_configured.load())
    {
      if (s_candidates->size() == 1 && s_playing != s_candidates->front().pad)
      {
        previous.swap(s_playing);
        playing = s_playing = s_candidates->front().pad;
      }
      else if (s_candidates->size() > 1)
      {
        s_comparing = true;
        candidates = s_candidates;
        scan = s_scan_id;
      }
    }
  }
  std::optional<GCPadStatus> sampled;
  if (candidates)
  {
    // The SI poll already updated the devices. Read mapped controls only,
    // outside the pad mutex, and reuse the winner's value for this very poll.
    const bool typing = ciface::Core::IsKeyboardMouseBlocked();
    for (auto& item : *candidates)
    {
      item.held.reset();
      item.input = {};
      if (typing && item.layout == YouGameAdapter::Layout::Keyboard)
        continue;
      item.input = item.pad->GetInput();
      item.held = YouGameAdapter::HeldInputs(item.input, item.layout);
    }
    std::lock_guard guard(s_pad_mutex);
    s_comparing = false;
    if (scan == s_scan_id && !s_configured.load())
    {
      if (locked())
        s_order.Suspend();
      else
      {
        const auto& winner = (*candidates)[s_order.Choose(*candidates)];
        if (s_playing != winner.pad)
        {
          previous.swap(s_playing);
          playing = s_playing = winner.pad;
        }
        sampled = winner.input;
      }
    }
  }
  if (playing)
  {
    const auto lock = playing->GetStateLock();
    auto input = sampled ? *sampled : playing->GetInput();
    if (input.isConnected)
    {
      if (YouGameAdapter::TriggerClick(input.triggerLeft))
        input.button |= PAD_TRIGGER_L;
      if (YouGameAdapter::TriggerClick(input.triggerRight))
        input.button |= PAD_TRIGGER_R;
      const auto* stick =
          static_cast<ControllerEmu::AnalogStick*>(playing->GetGroup(PadGroup::CStick));
      const auto raw = stick->GetReshapableState(false);
      if (YouGameAdapter::CStickAtRest(raw.x, raw.y))
      {
        input.substickX = GCPadStatus::C_STICK_CENTER_X;
        input.substickY = GCPadStatus::C_STICK_CENTER_Y;
      }
      return input;
    }
  }
  return {};  // unplugged while locked: still present, at rest
}

constexpr YouGameAdapter::FirstPad first_pad{ChooseFirstPad, ReadFirstPad, SuspendFirstPad};
}  // namespace
#endif

static InputConfig s_config("GCPadNew", _trans("Pad"), "GCPad", "Pad");
InputConfig* GetConfig()
{
  return &s_config;
}

void Shutdown()
{
#ifndef ANDROID
  YouGameAdapter::s_first_pad = nullptr;
  s_hotplug.reset();
  if (s_settings_hook)
  {
    Config::RemoveConfigChangedCallback(*s_settings_hook);
    s_settings_hook.reset();
  }
  std::shared_ptr<GCPad> playing;
  std::shared_ptr<Candidates> candidates;
  {
    std::lock_guard guard(s_pad_mutex);
    ++s_refresh_generation;
    s_fresh = false;
    CancelScan();
    s_order = {};
    candidates.swap(s_candidates);
    playing.swap(s_playing);
  }
#endif
  s_config.UnregisterHotplugCallback();

  s_config.ClearControllers();
}

void Initialize()
{
  if (s_config.ControllersNeedToBeCreated())
  {
    for (unsigned int i = 0; i < 4; ++i)
      s_config.CreateController<GCPad>(i);
  }

  s_config.RegisterHotplugCallback();

#ifndef ANDROID
  if (!s_settings_hook)
    s_settings_hook = Config::AddConfigChangedCallback(CheckPortSettings);
  CheckPortSettings();
  s_hotplug = g_controller_interface.RegisterDevicesChangedCallback([] { RefreshFirstPad(); });
  YouGameAdapter::s_first_pad = &first_pad;
#endif
  LoadConfig();
}

void LoadConfig()
{
  s_config.LoadConfig();
#ifndef ANDROID
  const bool fresh = YouGameAdapter::FreshProfile(HasCustomPadFile(), [](int port) {
    return Config::GetAsString(Config::GetInfoForSIDevice(port).GetLocation()).has_value() ||
           Config::GetAsString(Config::GetInfoForAdapterRumble(port).GetLocation()).has_value() ||
           Config::GetAsString(Config::GetInfoForSimulateKonga(port).GetLocation()).has_value();
  });
  RefreshFirstPad(fresh);
#endif
}

void GenerateDynamicInputTextures()
{
  s_config.GenerateControllerTextures();
}

bool IsInitialized()
{
  return !s_config.ControllersNeedToBeCreated();
}

GCPadStatus GetStatus(int pad_num)
{
  GCPadStatus status = static_cast<GCPad*>(s_config.GetController(pad_num))->GetInput();
  Harness::ApplyPadOverride(pad_num, &status);
  return status;
}

ControllerEmu::ControlGroup* GetGroup(int pad_num, PadGroup group)
{
  return static_cast<GCPad*>(s_config.GetController(pad_num))->GetGroup(group);
}

void Rumble(const int pad_num, const ControlState strength)
{
  static_cast<GCPad*>(s_config.GetController(pad_num))->SetOutput(strength);
}

void ResetRumble(const int pad_num)
{
  static_cast<GCPad*>(s_config.GetController(pad_num))->SetOutput(0.0);
}

bool GetMicButton(const int pad_num)
{
  return static_cast<GCPad*>(s_config.GetController(pad_num))->GetMicButton();
}
}  // namespace Pad
