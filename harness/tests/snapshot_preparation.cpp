// Standalone C++20. Uses the real rollback job pool without starting Dolphin.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "Core/Rollback/SnapshotPreparation.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <thread>
#include <vector>

int main()
{
  job::JobSysCtx pool;
  pool.activate();
  auto* dispatch = pool.initialize_worker(0, nullptr);
  auto* helper = pool.initialize_worker(1, nullptr);
  std::thread worker([helper] { helper->wait_for_termination(); });

  using Prep = Rollback::SnapshotPreparation;
  Prep prep;
  Prep::Buffer base1, base2, shadow1, shadow2;
  constexpr size_t size1 = 8193, size2 = 16384;
  auto start = [&](bool whole, size_t mem2 = 16384) {
    prep.Start(dispatch, {{{base1, size1}, {base2, mem2}, {shadow1, whole ? size1 : 0},
                           {shadow2, whole ? mem2 : 0}}});
  };
  assert(prep.Finish(dispatch) == 0);
  start(false);
  start(false);  // repeated loading notifications
  assert(!base1 && !base2 && !shadow1 && !shadow2);
  prep.Finish(dispatch);
  assert(base1 && base2 && !shadow1 && !shadow2);
  assert(base1[0] == 0 && base1[4096] == 0 && base1[size1 - 1] == 0);
  assert(base2[12288] == 0 && base2[size2 - 1] == 0);

  // A later whole-machine game needs only shadows. Existing saved bytes stay intact.
  std::fill_n(base1.get(), size1, 0x98);
  std::fill_n(base2.get(), size2, 0x57);
  auto* original = base1.get();
  start(true);
  assert(!shadow1 && !shadow2);
  prep.Finish(dispatch);
  assert(shadow1 && shadow2 && base1.get() == original);
  assert(std::all_of(base1.get(), base1.get() + size1, [](auto b) { return b == 0x98; }));
  assert(std::all_of(base2.get(), base2.get() + size2, [](auto b) { return b == 0x57; }));

  // Capture uses the bytes at the save boundary, including any late changes.
  std::vector<uint8_t> guest(size1, 0x25);
  guest[4096] = 0x61;
  std::memcpy(base1.get(), guest.data(), size1);
  std::memcpy(shadow1.get(), guest.data(), size1);
  start(true);
  assert(prep.Finish(dispatch) == 0);
  assert(std::memcmp(base1.get(), guest.data(), size1) == 0);
  assert(std::memcmp(shadow1.get(), guest.data(), size1) == 0);

  // Cancel before the first save, including a machine without MEM2.
  base1.reset();
  base2.reset();
  shadow1.reset();
  shadow2.reset();
  start(true, 0);
  prep.Finish(dispatch);
  assert(base1 && shadow1 && !base2 && !shadow2);
  pool.deactivate();
  worker.join();
  pool.release_workers();
}
