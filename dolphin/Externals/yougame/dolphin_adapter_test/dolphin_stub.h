// The little of Dolphin and libusb that InputCommon/GCAdapter.cpp uses, for run.sh.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using Clock = std::chrono::steady_clock;
using DT_s = std::chrono::duration<double>;

namespace fmt
{
template <typename... A>
std::string format(const char* text, A&&...)
{
  return text;
}
}  // namespace fmt
template <typename... A>
void StubLog(A&&...)
{
}
#define INFO_LOG_FMT(type, ...) StubLog(__VA_ARGS__)
#define NOTICE_LOG_FMT INFO_LOG_FMT
#define WARN_LOG_FMT INFO_LOG_FMT
#define ERROR_LOG_FMT INFO_LOG_FMT

namespace Common
{
class Flag
{
public:
  void Set(bool v = true) { m_v = v; }
  void Clear() { m_v = false; }
  bool IsSet() const { return m_v; }
  bool TestAndClear() { return m_v.exchange(false); }

private:
  std::atomic<bool> m_v{false};
};
class Event
{
public:
  void Set()
  {
    std::lock_guard lk(m_m);
    m_set = true;
    m_c.notify_all();
  }
  void Wait()
  {
    std::unique_lock lk(m_m);
    m_c.wait(lk, [&] { return m_set; });
    m_set = false;
  }
  template <typename D>
  bool WaitFor(D d)
  {
    std::unique_lock lk(m_m);
    const bool got = m_c.wait_for(lk, d, [&] { return m_set; });
    m_set = false;
    return got;
  }

private:
  std::mutex m_m;
  std::condition_variable m_c;
  bool m_set = false;
};
template <typename F>
class ScopeGuard
{
public:
  ScopeGuard(F f) : m_f(std::move(f)) {}
  ~ScopeGuard()
  {
    if (m_f)
      (*m_f)();
  }
  void Dismiss() { m_f.reset(); }

private:
  std::optional<F> m_f;
};
template <typename T, std::size_t N>
class TimedHistory
{
public:
  void Push(Clock::time_point, const T& v) { m_last = v; }
  void Clear() { m_last.reset(); }
  const T* At(Clock::time_point) const { return m_last ? &*m_last : nullptr; }

private:
  std::optional<T> m_last;
};
template <std::size_t bit, typename T>
constexpr bool ExtractBit(T v)
{
  return (v >> bit) & 1;
}
inline void SetCurrentThreadName(const char*) {}
inline void SleepCurrentThread(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
inline void YieldCPU() { std::this_thread::yield(); }
}  // namespace Common

#include "GCPadStatus.h"

namespace SerialInterface
{
constexpr int MAX_SI_CHANNELS = 4;
enum SIDevices : int
{
  SIDEVICE_NONE = 0,
  SIDEVICE_GC_CONTROLLER = 6,
  SIDEVICE_WIIU_ADAPTER = 12,
};
}  // namespace SerialInterface

namespace Config
{
// One layer: Get and GetBase read the same. Values are ints behind an index.
template <typename T>
struct Info
{
  int key;
};
inline std::mutex s_lock;
inline std::map<int, int> s_values;
inline std::atomic<bool> s_slow{false};  // what a change sets off takes its time
inline std::map<std::size_t, std::function<void()>> s_callbacks;
using ConfigChangedCallbackID = std::size_t;
inline ConfigChangedCallbackID AddConfigChangedCallback(std::function<void()> f)
{
  std::lock_guard lk(s_lock);
  s_callbacks[1] = std::move(f);
  return 1;
}
inline void RemoveConfigChangedCallback(ConfigChangedCallbackID id)
{
  std::lock_guard lk(s_lock);
  s_callbacks.erase(id);
}
template <typename T>
T GetBase(const Info<T>& info)
{
  std::lock_guard lk(s_lock);
  return static_cast<T>(s_values[info.key]);
}
template <typename T>
T Get(const Info<T>& info)
{
  return GetBase(info);
}
template <typename T>
void SetBase(const Info<T>& info, T value)
{
  std::map<std::size_t, std::function<void()>> all;
  {
    std::lock_guard lk(s_lock);
    s_values[info.key] = static_cast<int>(value);
    all = s_callbacks;
  }
  if (s_slow)
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  for (auto& [id, f] : all)
    f();
}
inline Info<SerialInterface::SIDevices> GetInfoForSIDevice(int port)
{
  return {port};
}
inline Info<bool> GetInfoForAdapterRumble(int port)
{
  return {10 + port};
}
}  // namespace Config

namespace Core
{
enum class State
{
  Uninitialized,
  Starting,
  Running,
};
struct CoreTiming
{
  u64 GetTicks() { return 0; }
};
struct SystemTimers
{
  u64 GetTicksPerSecond() { return 1; }
};
class System
{
public:
  static System& GetInstance()
  {
    static System s;
    return s;
  }
  CoreTiming& GetCoreTiming() { return m_timing; }
  SystemTimers& GetSystemTimers() { return m_timers; }

private:
  CoreTiming m_timing;
  SystemTimers m_timers;
};
inline State GetState(System&)
{
  return State::Uninitialized;
}
inline std::atomic<bool> s_match{false};
inline bool WantsDeterminism()
{
  return s_match;
}
}  // namespace Core

namespace InputCommon
{
inline bool LocalInputDisabled()
{
  return false;
}
}  // namespace InputCommon

// libusb: one adapter, plugged in or not, that counts who opens it.
#define LIBUSB_API_VERSION 0x01000100 /* no hotplug, as on Windows */
constexpr int LIBUSB_DT_HID = 0x21, LIBUSB_ENDPOINT_IN = 0x80;
enum libusb_error
{
  LIBUSB_SUCCESS = 0,
  LIBUSB_ERROR_ACCESS = -3,
  LIBUSB_ERROR_NOT_FOUND = -5,
  LIBUSB_ERROR_BUSY = -6,
  LIBUSB_ERROR_TIMEOUT = -7,
  LIBUSB_ERROR_NOT_SUPPORTED = -12,
};
struct libusb_context
{
};
struct libusb_device
{
};
struct libusb_device_handle
{
};
struct libusb_device_descriptor
{
  u16 idVendor, idProduct;
};
struct libusb_endpoint_descriptor
{
  u8 bEndpointAddress;
};
struct libusb_interface_descriptor
{
  u8 bNumEndpoints;
  const libusb_endpoint_descriptor* endpoint;
};
struct libusb_interface
{
  const libusb_interface_descriptor* altsetting;
  int num_altsetting;
};
struct libusb_config_descriptor
{
  u8 bNumInterfaces;
  const libusb_interface* interface;
};
namespace FakeUsb
{
inline std::atomic<bool> plugged{false}, works{true};
inline std::atomic<int> opens{0}, open_now{0}, transfers{0};
inline std::array<u8, 37> report{};
inline libusb_device device;
inline libusb_device_handle handle;
}  // namespace FakeUsb
inline const char* libusb_strerror(libusb_error)
{
  return "";
}
inline int libusb_get_device_descriptor(libusb_device*, libusb_device_descriptor* d)
{
  *d = {0x057e, 0x0337};
  return 0;
}
inline u8 libusb_get_bus_number(libusb_device*)
{
  return 1;
}
inline u8 libusb_get_device_address(libusb_device*)
{
  return 1;
}
inline int libusb_open(libusb_device*, libusb_device_handle** h)
{
  ++FakeUsb::opens;
  ++FakeUsb::open_now;
  *h = &FakeUsb::handle;
  return 0;
}
inline void libusb_close(libusb_device_handle*)
{
  --FakeUsb::open_now;
}
inline int libusb_kernel_driver_active(libusb_device_handle*, int)
{
  return 0;
}
inline int libusb_detach_kernel_driver(libusb_device_handle*, int)
{
  return 0;
}
inline int libusb_control_transfer(libusb_device_handle*, u8, u8, u16, u16, u8*, u16, unsigned)
{
  return 0;
}
inline int libusb_claim_interface(libusb_device_handle*, int)
{
  return 0;
}
inline int libusb_release_interface(libusb_device_handle*, int)
{
  return 0;
}
inline int libusb_interrupt_transfer(libusb_device_handle* h, u8 endpoint, u8* data, int size,
                                     int* done, unsigned)
{
  if (!h)
    std::abort();  // a USB transfer without an open adapter
  ++FakeUsb::transfers;
  *done = size;
  if (!(endpoint & LIBUSB_ENDPOINT_IN))
    return 0;
  std::this_thread::sleep_for(std::chrono::milliseconds(8));
  if (!FakeUsb::plugged)
    return LIBUSB_ERROR_TIMEOUT;
  std::memcpy(data, FakeUsb::report.data(), 37);
  return 0;
}
namespace LibusbUtils
{
struct ErrorWrap
{
  explicit ErrorWrap(int) {}
};
class Context
{
public:
  operator libusb_context*() const { return nullptr; }
  bool IsValid() const { return FakeUsb::works; }
  int GetDeviceList(const std::function<bool(libusb_device*)>& f) const
  {
    if (!FakeUsb::works)
      std::abort();  // Dolphin only lists devices with a context that started
    if (FakeUsb::plugged)
      f(&FakeUsb::device);
    return 0;
  }
};
inline std::pair<int, std::unique_ptr<libusb_config_descriptor>> MakeConfigDescriptor(libusb_device*)
{
  static const libusb_endpoint_descriptor ends[2] = {{0x81}, {0x02}};
  static const libusb_interface_descriptor alt{2, ends};
  static const libusb_interface one{&alt, 1};
  return {0, std::make_unique<libusb_config_descriptor>(libusb_config_descriptor{1, &one})};
}
}  // namespace LibusbUtils
