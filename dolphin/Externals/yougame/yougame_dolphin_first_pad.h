// Runtime bindings for a fresh Dolphin profile. No controller here belongs to InputConfig.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <istream>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace YouGameAdapter
{
// Even an explicitly selected default adapter counts as a user setting.
template <typename HasSetting>
bool FreshProfile(bool custom_file, HasSetting configured)
{
  if (custom_file)
    return false;
  for (int port = 0; port < 4; ++port)
    if (configured(port))
      return false;
  return true;
}

using PadDefaults = std::map<std::string, std::map<std::string, std::string>>;

// The current default has already been verified as a keyboard. Keep backend and ID.
// DInput also exposes gamepads, whereas XInput2 exposes only keyboard/mouse pairs.
inline bool SameKeyboard(const std::string& saved, const std::string& current)
{
  if (saved == current)
    return true;
  const auto slash = current.find('/', current.find('/') + 1);
  if (slash == std::string::npos || saved.size() <= slash + 1 ||
      saved.compare(0, slash + 1, current, 0, slash + 1) != 0)
    return false;
  const auto name = saved.substr(slash + 1);
  return current.starts_with("XInput2/") || name == "Keyboard Mouse" || name == "Keyboard & Mouse";
}

// Consume each expected section and value once. IniFile::Load would silently merge
// duplicate keys or sections, losing evidence that this was not the startup file.
template <typename ParseLine>
bool MatchesPadDefaults(std::istream& file, PadDefaults expected, ParseLine parse)
{
  auto section = expected.end();
  std::string keyboard, line;
  while (std::getline(file, line))
  {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    if (line.empty())
      continue;
    if (line.front() == '[')
    {
      if (section != expected.end())
      {
        if (!section->second.empty())
          return false;
        expected.erase(section);
      }
      section = expected.find(line);
      if (section == expected.end())
        return false;
      continue;
    }
    if (section == expected.end())
      return false;
    std::string key, value;
    parse(line, &key, &value);
    auto& entries = section->second;
    const auto entry = entries.find(key);
    if (entry == entries.end())
      return false;
    if (key == "Device")
    {
      if (!SameKeyboard(value, entry->second) || (!keyboard.empty() && keyboard != value))
        return false;
      keyboard = value;
    }
    else if (value != entry->second)
      return false;
    entries.erase(entry);
  }
  return file.eof() && !file.bad() && expected.size() == 1 && section != expected.end() &&
         section->second.empty();
}

enum class Layout
{
  None,
  Keyboard,
  Raw,
  SwitchPro,
  PlayStation,
  Evdev,
  Xbox,
  SDL,
};

template <typename Device>
Layout Identify(const Device& d)
{
  const auto source = d.GetSource();
  const auto name = d.GetName();
  if (d.IsKeyboardAndMouse())
    return Layout::Keyboard;
  if (d.FindInput("Left X+") && d.FindInput("Left Y+"))
  {
    if (d.FindInput("Button S") && d.FindInput("Button E"))
      return Layout::SDL;
    if (d.FindInput("Button A") && d.FindInput("Button B"))
      return Layout::Xbox;
    if (d.FindInput("Cross") && d.FindInput("Circle"))
      return Layout::PlayStation;
  }
  if (source == "evdev" && d.FindInput("SOUTH") && d.FindInput("EAST") && d.FindInput("Axis 0+"))
    return Layout::Evdev;
  if (!d.FindInput("Button 0") || !d.FindInput("Button 1") || !d.FindInput("Button 3"))
    return Layout::None;
  if (source == "DInput" && d.FindInput("Axis X+") && d.FindInput("Axis Y+"))
  {
    if (name.find("Pro Controller") != std::string::npos)
      return Layout::SwitchPro;
    if (name.find("Wireless Controller") != std::string::npos ||
        name.find("DualSense") != std::string::npos || name.find("DualShock") != std::string::npos)
      return Layout::PlayStation;
    return Layout::Raw;
  }
  if ((source == "SDL" || source == "evdev" || source == "WGInput") &&
      d.FindInput("Axis 0+") && d.FindInput("Axis 1+"))
    return Layout::Raw;
  return Layout::None;
}

// Only mapped buttons and stick directions count. Triggers on a pad can rest
// above zero, so only count the keyboard keys bound to them. The digital click
// is synthesized separately, after selection.
template <typename Status>
unsigned HeldInputs(const Status& input, Layout layout)
{
  unsigned held = input.button;
  if (layout == Layout::Keyboard)
  {
    held |= unsigned(input.triggerLeft != 0) << 16;
    held |= unsigned(input.triggerRight != 0) << 17;
  }
  // The first whole step past 0.3 of either half of a GameCube axis is 39.
  for (const int axis : {input.stickX, input.stickY, input.substickX, input.substickY})
    held = (held << 2) | unsigned(axis > 128 + 38) | (unsigned(axis < 128 - 38) << 1);
  return held;
}

struct PadSample
{
  std::string id;
  Layout layout;
  std::optional<unsigned> held;  // no sample when Dolphin blocks input
  std::optional<unsigned> previous = std::nullopt;
};

// Like Orca AppPadOrder: an idle keyboard comes last, a held key leads,
// and the latest newly pressed gamepad remains first after release.
class PadOrder
{
public:
  // Only hotplug/configuration builds the list. Keep the leader across
  // reordering, and reserve enough space for a change on the input thread.
  template <typename Samples>
  void Prepare(const Samples& samples)
  {
    Suspend();
    bool found = false;
    for (const auto& sample : samples)
    {
      m_lead.reserve(sample.id.size());
      found |= sample.id == m_lead;
    }
    if (!found)
      m_lead.clear();
  }

  void Suspend()
  {
    m_baseline = true;
    m_keyboard.reset();
  }

  // The same slots are reused until the next device change.
  template <typename Samples>
  std::size_t Choose(Samples& samples)
  {
    std::size_t best = 0;
    std::optional<std::size_t> pressed, keyboard, lead;
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
      auto& sample = samples[i];
      if (sample.layout > samples[best].layout)
        best = i;
      if (sample.id == m_lead)
        lead = i;
      const bool edge = !m_baseline && sample.held && sample.previous &&
                        (*sample.held & ~*sample.previous);
      sample.previous = sample.held;
      if (sample.layout == Layout::Keyboard)
      {
        if (edge || (sample.held.value_or(0) && m_keyboard == i))
          keyboard = i;
      }
      else if (edge && (!pressed || sample.layout > samples[*pressed].layout))
        pressed = i;
    }
    m_baseline = false;
    m_keyboard = keyboard;
    if (pressed && pressed != lead)
    {
      lead = pressed;
      m_lead = samples[*pressed].id;
    }
    if (!lead)
      m_lead.clear();
    return keyboard.value_or(lead.value_or(best));
  }

private:
  bool m_baseline = true;
  std::optional<std::size_t> m_keyboard;
  std::string m_lead;
};

// Orca MapStandardPad keeps analog travel past the click and does not rescale
// C-stick flicks outside the dead zone. Dolphin's stock trigger and stick
// thresholds would instead force full travel and rescale the remaining range.
inline bool TriggerClick(unsigned int travel)
{
  return travel >= 128;  // round(0.5 * 255)
}

inline bool CStickAtRest(double x, double y)
{
  return x * x + y * y < 0.2 * 0.2;
}

// The keyboard backend names are different on Windows, macOS and X11.
template <typename Section>
void BindKeyboard(const std::string& source, Section& section)
{
  const bool win = source == "DInput", mac = source == "Quartz";
  const auto set = [&](const std::string& path, const std::string& value) {
    section.Set(path, value);
  };
  // Esc stops emulation and T opens chat. Keep Alt+Enter for fullscreen.
  set("Buttons/A", win ? "`SPACE` | `Z`" : mac ? "`Space` | `Z`" : "`space` | `Z`");
  set("Buttons/B", "`C`");
  set("Buttons/X", "`X`");
  set("Buttons/Y", "`V`");
  set("Buttons/Z", "`Q` | `E`");
  set("Buttons/Start", win ? "(`RETURN` | `NUMPADENTER`) & !`Alt`" :
                       mac ? "(`Return` | `Keypad Enter`) & !`Alt`" :
                             "(`Return` | `KP_Enter`) & !`Alt`");
  set("Triggers/L-Analog", "`Shift` | `B`");
  set("Triggers/R-Analog", "`F`");
  set("Main Stick/Up", win ? "`UP` | `W`" : mac ? "`Up Arrow` | `W`" : "`Up` | `W`");
  set("Main Stick/Down", win ? "`DOWN` | `S`" : mac ? "`Down Arrow` | `S`" : "`Down` | `S`");
  std::string left = win ? "`LEFT`" : mac ? "`Left Arrow`" : "`Left`";
#ifdef USE_RETRO_ACHIEVEMENTS
  left += " | (`A` & !`Alt`)";  // Alt+A opens achievements.
#else
  left += " | `A`";
#endif
  set("Main Stick/Left", left);
  set("Main Stick/Right", win ? "`RIGHT` | `D`" : mac ? "`Right Arrow` | `D`" : "`Right` | `D`");
  set("Main Stick/Modifier", "`Alt`");  // Dolphin's modifier defaults to half tilt.
  set("C-Stick/Up", "`I` & !`Ctrl`");  // Ctrl+I opens the Infinity base.
  set("C-Stick/Down", "`K`");
  set("C-Stick/Left", "`J`");
  set("C-Stick/Right", "`L`");
  set("D-Pad/Up", "`U`");
  set("D-Pad/Down", "`G`");
  set("D-Pad/Left", "`R`");
  set("D-Pad/Right", "`Y`");
}

// South attacks, west uses specials, east/north jump, either bumper grabs.
template <typename Device, typename Section>
void Bind(Layout layout, const Device& d, Section& section)
{
  if (layout == Layout::Keyboard)
    return BindKeyboard(d.GetSource(), section);

  const auto key = [](const std::string& name) { return "`" + name + "`"; };
  const auto bind = [&](const std::string& path, const std::string& input) {
    section.Set(path, key(input));
  };
  using Four = std::array<std::string, 4>;
  Four face{"Button 0", "Button 2", "Button 1", "Button 3"};
  Four axes{"Axis 0", "Axis 1", "Axis 2", "Axis 3"};
  Four hat{"Hat 0 N", "Hat 0 S", "Hat 0 W", "Hat 0 E"};
  std::string grab = "`Button 4` | `Button 5`";
  std::string start = "Button 9", left = "Button 6", right = "Button 7";
  bool up_positive = false;
  if (layout == Layout::SDL || layout == Layout::Xbox ||
      (layout == Layout::PlayStation && d.FindInput("Cross")))
  {
    face = layout == Layout::SDL ? Four{"Button S", "Button W", "Button E", "Button N"} :
                                   Four{"Button A", "Button X", "Button B", "Button Y"};
    if (layout == Layout::PlayStation)
      face = {"Cross", "Square", "Circle", "Triangle"};
    axes = {"Left X", "Left Y", "Right X", "Right Y"};
    hat = {"Pad N", "Pad S", "Pad W", "Pad E"};
    up_positive = true;
    grab = d.FindInput("Shoulder R") ? "`Shoulder L` | `Shoulder R`" : "`Bumper L` | `Bumper R`";
    start = d.FindInput("Start") ? "Start" : "Menu";
    if (layout == Layout::PlayStation)
    {
      grab = "`Left 1` | `Right 1`";
      start = "Options";
    }
    left = "Trigger L";
    right = "Trigger R";
  }
  else if (layout == Layout::Evdev)
  {
    // Linux BTN_NORTH is Xbox X (west) and BTN_WEST is Xbox Y (north).
    face = {"SOUTH", "NORTH", "EAST", "WEST"};
    grab = "`TL` | `TR`";
    start = "START";
    const bool analog = d.FindInput("Axis 7+") || (d.FindInput("Axis 5+") && !d.FindInput("TL2"));
    const int h = analog ? 6 : 4;
    if (analog)
      axes = {"Axis 0", "Axis 1", "Axis 3", "Axis 4"};
    left = analog ? "Full Axis 2+" : "TL2";
    right = analog ? "Full Axis 5+" : "TR2";
    const auto x = "Axis " + std::to_string(h), y = "Axis " + std::to_string(h + 1);
    hat = d.FindInput("DPAD_UP") ? Four{"DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT"} :
                                   Four{y + "-", y + "+", x + "-", x + "+"};
  }
  else if (d.GetSource() == "DInput")
  {
    const bool rotate = d.FindInput("Axis Xr+") && layout != Layout::PlayStation;
    axes = {"Axis X", "Axis Y", rotate ? "Axis Xr" : "Axis Z", rotate ? "Axis Yr" : "Axis Zr"};
    if (layout == Layout::PlayStation)
    {
      face = {"Button 1", "Button 0", "Button 2", "Button 3"};
      // DirectInput DualShock 4 and DualSense expose L2/R2 as Rx/Ry as well
      // as buttons. Use the full travel when available for the half-way click.
      if (d.FindInput("Full Axis Xr+") && d.FindInput("Full Axis Yr+"))
      {
        left = "Full Axis Xr+";
        right = "Full Axis Yr+";
      }
    }
  }
  if (d.GetSource() == "WGInput" && !d.FindInput("Pad N"))
    hat = {"Switch 0 N", "Switch 0 S", "Switch 0 W", "Switch 0 E"};
  if (layout == Layout::Raw && !d.FindInput("Button 9") && d.FindInput("Button 7"))
  {
    start = "Button 7";
    left = "Button 4";
    right = "Button 5";
    grab = "`Button 6`";  // Eight-button pads have just one spare button.
  }
  bind("Buttons/A", face[0]);
  bind("Buttons/B", face[1]);
  bind("Buttons/X", face[2]);
  bind("Buttons/Y", face[3]);
  section.Set("Buttons/Z", grab);
  bind("Buttons/Start", start);
  bind("Triggers/L-Analog", left);
  bind("Triggers/R-Analog", right);
  const Four directions{"Up", "Down", "Left", "Right"};
  for (int i = 0; i < 4; ++i)
  {
    bind("D-Pad/" + directions[i], hat[i]);
    const char sign = (i < 2 ? (i == 0) == up_positive : i == 3) ? '+' : '-';
    for (int stick : {0, 1})
    {
      const std::string group = stick ? "C-Stick/" : "Main Stick/";
      const auto axis = axes[2 * stick + (i < 2)] + sign;
      section.Set(group + directions[i], key(axis) + (layout == Layout::SwitchPro ? " * 2" : ""));
    }
  }
}
}  // namespace YouGameAdapter
