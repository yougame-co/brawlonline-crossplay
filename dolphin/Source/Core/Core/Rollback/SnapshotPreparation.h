// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

#include "Core/Rollback/job.h"

namespace Rollback
{
// CPU thread owns the destinations. The worker only sees sizes and its
// private buffers. It cannot observe guest memory or publish a snapshot.
class SnapshotPreparation
{
public:
  using Buffer = std::unique_ptr<uint8_t[]>;
  struct Target
  {
    Buffer& buffer;
    size_t size;
  };

  void Start(job::JobTaskThread* dispatch, const std::array<Target, 4>& targets)
  {
    if (m_job)
      return;
    std::array<size_t, 4> sizes{};
    bool needed = false;
    for (size_t i = 0; i < sizes.size(); ++i)
    {
      if (targets[i].size && !targets[i].buffer)
      {
        needed = true;
        sizes[i] = targets[i].size;
        m_destinations[i] = &targets[i].buffer;
      }
    }
    if (!needed)
      return;

    m_job = job::KickRootJob(dispatch, [this, sizes](job::JobTaskThread&, job::Job&) {
      const auto start = std::chrono::steady_clock::now();
      for (size_t i = 0; i < sizes.size(); ++i)
      {
        if (!sizes[i])
          continue;
        // The real capture overwrites every byte. Fault in the destination
        // pages without a redundant full memset. Failure leaves the normal
        // lazy allocation in SaveFrame in charge.
        m_buffers[i].reset(new (std::nothrow) uint8_t[sizes[i]]);
        if (volatile uint8_t* bytes = m_buffers[i].get())
        {
          for (size_t offset = 0; offset < sizes[i]; offset += 4096)
            bytes[offset] = 0;
          bytes[sizes[i] - 1] = 0;
        }
      }
      m_elapsed = std::chrono::steady_clock::now() - start;
    });
  }

  // Drain before the first save or teardown, even after a cancelled match.
  double Finish(job::JobTaskThread* dispatch)
  {
    if (!m_job)
      return 0;
    job::DrainJobsUntilComplete(dispatch, m_job);
    m_job = nullptr;
    for (size_t i = 0; i < m_buffers.size(); ++i)
    {
      auto* dest = std::exchange(m_destinations[i], nullptr);
      if (dest && !*dest)
        *dest = std::move(m_buffers[i]);
      else
        m_buffers[i].reset();
    }
    return std::chrono::duration<double, std::milli>(m_elapsed).count();
  }

private:
  job::Job* m_job = nullptr;
  std::array<Buffer*, 4> m_destinations{};
  std::array<Buffer, 4> m_buffers;
  std::chrono::steady_clock::duration m_elapsed{};
};
}  // namespace Rollback
