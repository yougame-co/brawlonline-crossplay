/* The Windows half of the shared adapter in yougame.h: a section handle, reports in, rumble back.
 *   cl /nologo /W3 adapter_windows_test.c   or   x86_64-w64-mingw32-gcc adapter_windows_test.c -o t.exe
 * SPDX-License-Identifier: GPL-2.0-or-later */
#define YOUGAME_IMPLEMENTATION
#include "../yougame.h"

#ifdef _MSC_VER
#pragma comment(lib, "advapi32")
#pragma comment(lib, "ole32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "user32")
#endif

static int failed;
#define CHECK(x) ((x) ? (void)0 : (void)(++failed, printf("FAILED line %d: %s\n", __LINE__, #x)))

static void tell(HANDLE section) {
  char line[96];
  snprintf(line, sizeof line, "yg {\"push\":{\"type\":\"pads\",\"handle\":%lu}}", (unsigned long)(uintptr_t)section);
  yg__post_line(NULL, line, strlen(line));
}

static void report(unsigned char *map, unsigned char button, int connected) {
  InterlockedIncrement((volatile LONG *)(map + 8));
  memset(map + 29, 0, 37);
  map[29] = 0x21;
  map[30 + 9] = 0x10; /* port 2 */
  map[30 + 9 + 1] = button;
  map[28] = (unsigned char)connected;
  if (connected) ++*(uint32_t *)(map + 12);
  InterlockedIncrement((volatile LONG *)(map + 8));
}

static unsigned char *section(HANDLE *h) {
  unsigned char *map;
  *h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 80, NULL);
  map = (unsigned char *)MapViewOfFile(*h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 80);
  memcpy(map, "YGPM", 4);
  *(uint32_t *)(map + 4) = 1;
  return map;
}

int main(void) {
  HANDLE a, b;
  unsigned char *one = section(&a), *two = section(&b), r[YG_ADAPTER_REPORT];
  const unsigned char on[4] = {0, 1, 0, 0}, off[4] = {0, 0, 0, 0};
  uint64_t before, after;
  yg__g.inited = 1;
  tell(a);
  CHECK(yg_adapter_latest(r, NULL) == -1); /* not started by the app */
  CHECK(!yg_adapter_rumble(on));
  yg__g.transport = YG_TRANSPORT_STDIO;
  tell((HANDLE)(uintptr_t)0xFFF0); /* no such handle */
  CHECK(yg_adapter_latest(r, NULL) == -1);
  tell(a);
  CHECK(yg_adapter_latest(r, NULL) == 0); /* shared, nothing plugged in */
  report(one, 1, 1);
  CHECK(yg_adapter_latest(r, &before) == 1 && r[0] == 0x21 && r[10] == 0x10 && r[11] == 1);
  report(one, 2, 1);
  CHECK(yg_adapter_latest(r, &after) == 1 && r[11] == 2 && after == before + 1);
  CHECK(yg_adapter_rumble(on) && one[73] == 1 && one[72] == 0 && *(uint32_t *)(one + 68) == 1);
  CHECK(yg_adapter_rumble(off) && one[73] == 0);
  report(one, 0, 0);
  CHECK(yg_adapter_latest(r, NULL) == 0); /* unplugged */
  report(one, 4, 1);
  CHECK(yg_adapter_latest(r, NULL) == 1 && r[11] == 4); /* and back */
  Sleep(700);
  CHECK(yg_adapter_latest(r, NULL) == 0); /* the helper went quiet */
  report(two, 8, 1);
  tell(b); /* a restarted helper's new section */
  CHECK(yg_adapter_latest(r, NULL) == 1 && r[11] == 8);
  printf("%s windows\n", failed ? "FAIL" : "ok  ");
  return failed != 0;
}
