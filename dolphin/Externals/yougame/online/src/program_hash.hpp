// SHA-256 in pieces, and the threads that read a whole program with it.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ygonline {
class Sha256 { // FIPS 180-4
public:
  void add(const void* data, size_t n) {
    auto p = static_cast<const uint8_t*>(data);
    size_ += n;
    while (n) {
      if (!held_ && n >= 64) {
        block(p);
        p += 64;
        n -= 64;
        continue;
      }
      const size_t some = n < 64 - held_ ? n : 64 - held_;
      std::memcpy(tail_ + held_, p, some);
      held_ += some;
      p += some;
      n -= some;
      if (held_ == 64) {
        block(tail_);
        held_ = 0;
      }
    }
  }
  std::string finish() { // 32 raw bytes
    const uint64_t bits = size_ * 8;
    const uint8_t mark = 0x80, zero = 0;
    add(&mark, 1);
    while (held_ != 56) add(&zero, 1);
    uint8_t length[8];
    for (int i = 0; i < 8; ++i) length[i] = uint8_t(bits >> (56 - 8 * i));
    add(length, 8);
    std::string out;
    for (const uint32_t x : h_)
      for (int i = 3; i >= 0; --i) out += char(x >> (i * 8));
    return out;
  }
  ~Sha256() {
    volatile uint8_t* p = tail_; // may have held a join code's secret
    for (size_t i = 0; i < sizeof tail_; ++i) p[i] = 0;
  }

private:
  void block(const uint8_t* b) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    const auto r = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; ++i)
      w[i] = uint32_t(b[i * 4]) << 24 | uint32_t(b[i * 4 + 1]) << 16 | uint32_t(b[i * 4 + 2]) << 8 | b[i * 4 + 3];
    for (int i = 16; i < 64; ++i)
      w[i] = w[i - 16] + (r(w[i - 15], 7) ^ r(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] + (r(w[i - 2], 17) ^ r(w[i - 2], 19) ^ (w[i - 2] >> 10));
    std::memcpy(v, h_, sizeof v);
    for (int i = 0; i < 64; ++i) {
      const uint32_t t1 = v[7] + (r(v[4], 6) ^ r(v[4], 11) ^ r(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
      const uint32_t t2 = (r(v[0], 2) ^ r(v[0], 13) ^ r(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
      v[7] = v[6]; v[6] = v[5]; v[5] = v[4]; v[4] = v[3] + t1;
      v[3] = v[2]; v[2] = v[1]; v[1] = v[0]; v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; ++i) h_[i] += v[i];
  }
  uint32_t h_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t tail_[64] = {};
  size_t held_ = 0;
  uint64_t size_ = 0;
};

using Stopped = std::atomic<bool>;
// The lower-case hex SHA-256 of a file, UTF-8 path; empty when it can't be read or `stopped` turns true. win.cpp, posix.cpp.
std::string hashFile(const std::string& path, const Stopped& stopped);

// Threads that end before their owner does. The work looks at `stopped` often.
class OwnThreads {
public:
  ~OwnThreads() { stop(); }
  void run(std::function<void(const Stopped&)> work) {
    std::lock_guard lock(m_);
    if (stopped_) return;
    try {
      threads_.emplace_back([this, work = std::move(work)] {
        try { work(stopped_); } catch (...) {}
      });
    } catch (...) {} // no thread to be had: the question stays open
  }
  void stop() {
    std::vector<std::thread> all;
    {
      std::lock_guard lock(m_);
      stopped_ = true;
      all.swap(threads_);
    }
    for (auto& one : all) one.join();
  }

private:
  std::mutex m_;
  Stopped stopped_{false};
  std::vector<std::thread> threads_; // one per question; a game asks once or twice in a run
};
}  // namespace ygonline
