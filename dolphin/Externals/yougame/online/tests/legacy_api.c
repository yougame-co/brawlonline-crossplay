/* Loader fixtures advertise an old version with sentinel values beyond its table prefix. */
#include "yougame_online.h"
static void cancel(void) {}
static void hold(int paused) { (void)paused; }
static int next(yg_match_event *ev, void *out) { (void)ev; (void)out; return 17; }
#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
static void close_host(void *ctx) { (void)ctx; }
#if LEGACY_VERSION == 3
static void close_pool(yg_pool *pool) { (void)pool; }
static yg_pool *past_end(const yg_pool_seat_config *config, yg_pool_seat_identity *id, char error[256]) {
  (void)config; (void)id; (void)error; return NULL;
}
EXPORT const yg_pool_api *yougame_online_pool(int version) {
  static const yg_pool_api api = {NULL, NULL, NULL, close_pool, NULL, past_end};
  return version == 1 ? &api : NULL;
}
#endif
static int connects(void *ctx, const char *line, size_t len) { (void)ctx; (void)line; (void)len; return 1; }
EXPORT const yg_host *yougame_online_host(int version) {
  static const yg_host host = {NULL, NULL, NULL, close_host, NULL, connects, NULL};
  return version == (LEGACY_VERSION == 1 ? 1 : 2) ? &host : NULL;
}
static int take(void *config, void *callbacks, unsigned char *minor) {
  (void)config; (void)callbacks; (void)minor; return 4;
}
static int report(const char *id, const int *games, size_t count) {
  (void)id; (void)games; (void)count; return 1;
}
static int stop(const char *id) { (void)id; return 1; }
EXPORT const yg_match_api *yougame_online_match(int version) {
  static const yg_match_api api = {NULL, cancel, NULL, NULL, NULL, NULL, NULL, next, hold, NULL, take, report, stop};
  return version == LEGACY_VERSION ? &api : NULL;
}
