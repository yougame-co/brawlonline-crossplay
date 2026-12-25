// Pin the 64-bit ABI from libomc 211fae14. Compile against either include tree.
#include "omc/omc1.h"
#include <cstddef>

static_assert(offsetof(omc_stats, struct_size) == 0);
#if UINTPTR_MAX == UINT64_MAX
static_assert(sizeof(omc_stats) == 136);
static_assert(sizeof(omc_status_v4) == 568);
static_assert(offsetof(omc_status_v4, peers[0]) == 280);
static_assert(offsetof(omc_status_v4, peers[1]) == 352);
static_assert(offsetof(omc_status_v4, peers[2]) == 424);
static_assert(offsetof(omc_status_v4, peers[3]) == 496);
#endif
