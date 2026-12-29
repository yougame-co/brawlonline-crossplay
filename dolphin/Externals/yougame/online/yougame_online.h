/* YouGame's online library for a game started on its own: sign-in in the player's browser and online
 * play, without the YouGame app. With the app open, it makes the game's connections and the app answers
 * the rest. Put yougame_online.dll (Mac: libyougame_online.dylib, or in the .app's Frameworks; Linux:
 * libyougame_online.so) next to the game's program and set
 *
 *   config.host = yg_online_host();   // before yg_init
 *
 * NULL (no library there) leaves everything as it was: online play then needs the app. */
#ifndef YOUGAME_ONLINE_H
#define YOUGAME_ONLINE_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "yougame.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <stdint.h>
#endif
#endif

/* C-only. All calls are safe from the frame/driver thread. Requests are asynchronous.
 * take_match: call link first; bytes copied once; 0 pending, -1 failed, -2 buffer too small (ticket kept).
 * status: JSON bytes excluding NUL; negative = required capacity including NUL (no partial JSON).
 * link: 1 fills an omc_link, once; 0 not ready/already handed. Driver must call done exactly once.
 * receipt: copies raw bytes before returning. match_over and cancel leave the room.
 * A link's done() after its ticket was taken counts as match_over (version 2 libraries). */

/* Version 2: next() is the only call a game makes while it waits; find and cancel start and stop.
 * Call it every frame (or from a timer) with the same event. Returns ev->kind:
 *   YG_MATCH_NOTHING  nothing new since the last call;
 *   YG_MATCH_STATUS   phase or text changed: show ev->text as is ("" = nothing to show);
 *   YG_MATCH_READY    a match: *link_out (an omc_link) and ev->ticket are handed over together, once.
 *                     Pass them to omc_drv_link and omc_drv_ticket. The driver calls link done
 *                     exactly once; that ends the match here too, so no match_over is needed;
 *   YG_MATCH_FAILED   the search ended without a match. Show ev->text. If status().code
 *                     is "store_unread", offer Retry and start a new Find only on a press.
 * ev->phase and ev->text always hold the current state. The next call wipes the previous ticket.
 * Receipts: a driver without host.receipt writes .receipt files in <data dir>/Receipts; the library uploads
 * and deletes them (data dir: "omc_data_dir" in yougame-native.json, else $OMC_DATA_DIR). */
/* find()'s modes. Anything else fails at once (FAILED, and the log names the mode), with no sign-in.
 *   QUEUE  "{}" (or {"mode":"ranked"|"unranked","ranked":true|false}): matchmaking;
 *          While waiting, status().other_version counts players on other versions when reported.
 *          The field is absent for zero or when the search ends.
 *          status().newer_version is true once a newer version of this copy is out. Show it once, play on.
 *          {"ask_sign_in":false} returns signed-out failures without opening a browser.
 *          {"guest":true} (or "guest": true in yougame-native.json): a guest search of the shared pool, no YouGame
 *          account and no sign-in: POST /api/omc/queue signed by the search's session key, then the same queue,
 *          proposal, accept and go. Needs omc_fingerprint; takes "channel" and "own_mm". A refusal is FAILED at once.
 *          "own_mm_key" beside "own_mm": copies with the same key may meet each other in unranked searches.
 *   FRIEND {"name":"Ada"}: both players name each other;  ROOM {"room":"abcdef"}: join that room;
 *   INVITE "{}": the app's friend picker (needs the YouGame app).
 *   Guest codes (check yg_online_guest_direct() before showing the button):
 *     find("direct", {"guest":true,"direct":"NAME#123","connect_code":"ME#1"})
 *     find("create_room", {"guest":true,"room_code":"KFQB"}) (the host's own code)
 *     find("room", {"guest":true,"room":"YKFB"}) (or the long code to rejoin).
 *   A two-player room by code also works with a YouGame sign-in: leave out "guest", or pass "account":"auto"
 *   (guest fallback only with explicit guest opt-in). status() gives "identity": "library", "app" or "guest".
 *   A signed-in host can leave "room_code" out ({"guest":false}): the site makes it. Wait for room_welcomed.
 *   Whoever typed a code gets "room_host":{"name","game"} in status(): show whose room it is.
 *   "direct" takes a sign-in the same way. The site then uses the account's own code, so "connect_code" only
 *   matters for a guest. Where an account can't search by code yet, it fails with code "unsupported".
 *   "direct" is the friend's typed code and "connect_code" is the player's own.
 *   For an account use {"account":"auto","direct":"NAME#123"}. If asked to choose
 *   a game, repeat with the same code and the selected "opponent_game" id.
 *   Show room codes to the player. Never write them to a log.
 *   Never pass these options to the open queue. A waiting search retries until
 *   cancelled, failed or timed out. Use "room" to rejoin. Hosts show "room_code" only when
 *   "room_welcomed" is true in that same status snapshot. Read it each frame,
 *   including after a drop. A joining player still sees the code they entered.
 *   "code_shared":true means another host has the same code. A "room_mode" error
 *   can include "room_mode":"2v2" or "ffa". Retry once with that mode and pool. */
#define YG_MATCH_GUEST_DIRECT 1
#define YG_MATCH_SIGNED_TEAMS 1
/* Target "room_ready":true, then room command "room-ready" with team 1 or 0, sets or clears
 * this seat's START. The lobby then lists "roomReady" ids and "allRoomReady". Without them
 * the room starts on the host's START alone. */
#define YG_MATCH_ROOM_READY 1
#define YG_MATCH_COMPARED 1
#define YG_MATCH_MODE_DIRECT "direct"
#define YG_MATCH_MODE_CREATE_ROOM "create_room"
#define YG_MATCH_MODE_QUEUE "queue"
#define YG_MATCH_MODE_FRIEND "friend"
#define YG_MATCH_MODE_ROOM "room"
#define YG_MATCH_MODE_INVITE "invite"
/* What a guest queue search of this version adds, for glue that also builds with older ones: the target's
 * "player_name" goes to the site as the request's `name`, and status() has "retry_after" when the site named a wait. */
#define YG_MATCH_GUEST_NAME 1
#define YG_MATCH_RETRY_AFTER 1
/* ROOM {"room":"abc123","guest":true} joins an existing private 1v1 by code without sign-in. */
#define YG_MATCH_GUEST_ROOM 1
/* Find understands "account":"auto" and status() reports the selected "identity". */
#define YG_MATCH_ACCOUNT_AUTO 1
/* status() and an mpTicket answer have "account", the account the site gave the seat to: this game's name for it, as in
 * the app's hello, or "guest". Missing from an older site or app: unknown, never a different account. */
#define YG_MATCH_TICKET_ACCOUNT 1
enum { YG_MATCH_NOTHING = 0, YG_MATCH_STATUS = 1, YG_MATCH_READY = 2, YG_MATCH_FAILED = 3 };
typedef struct yg_match_event {
  int kind;
  char phase[16];   /* idle, signing_in, queue, proposed, waiting, room, matched */
  char text[512];   /* UTF-8, NUL-terminated */
  size_t ticket_len;
  char ticket[8192]; /* YG_MATCH_READY: NAME=value lines, not NUL-terminated */
} yg_match_event;

#define YG_MATCH_SETS 1
/* Cup uses the version 5 set calls. Pass the player's own 6-to-12-letter code
 * to find("queue", ...) with mode "cup", pool "omc-0:pplus-cup", field "cup".
 * Never log the code. While waiting, status().cup has match, bestOf (3 or 5),
 * opponent and until (Unix ms). After go, read status().set as usual and
 * status().cup for match, names, games (winning slots so far, in order)
 * and, when known, live (the feed URL) and now (YouGame's Unix ms at pairing).
 * Slot 0 hosts. On a drop search again with the same code. Include the
 * resumed games in set_report. Only call set_abort for a deliberate leave.
 * set_result.status is pending, confirmed or organizer. */
#define YG_MATCH_CUP 1
typedef struct yg_match_api {
  void (*find)(const char *mode, const char *target_json);
  void (*cancel)(void);
  int (*take_match)(void *buf, size_t cap);
  int (*link)(void *out_link_struct_of_4_members);
  int (*status)(char *buf, size_t cap);
  void (*receipt)(const void *bytes, size_t len);
  void (*match_over)(void);
  /* Version 2; NULL from an older library. link_out: an omc_link (or any {ctx, send, read, done}). */
  int (*next)(yg_match_event *ev, void *link_out);
  /* Version 3; NULL from an older library. A game whose own matchmaker searches beside this queue (the
   * dual queue: the first proposal pauses the other queue) holds it: 1 pauses the queue ticket (it keeps its
   * place and gets no proposal), 0 resumes it. While this queue's own proposal is pending, status/next report
   * phase "proposed"; one that falls through goes back to "queue". */
  void (*hold)(int paused);
  /* Version 4. See README "OMC1". The engine opts in before Find with its
   * maximum minor and trusted issuer (32 raw public bytes). NULL disables.
   * take_omc1 takes initialized omc_config_v4 and omc_callbacks_v4 pointers.
   * 1 = owned until callbacks.done, 0 = pending or OMC0, -1 = size/error.
   * minor is the group preflight minimum. libomc negotiates in HELLO. */
  int (*enable_omc1)(const char *issuer, const unsigned char *public_key, unsigned char max_minor);
  int (*take_omc1)(void *config, void *callbacks, unsigned char *minor);
  /* Version 5. Both NULL with older libraries. status() adds "set" from go
   * and "set_result" from Rooms. For a complete set, pass each game's
   * winning slot (0 or 1) in order, before releasing the link. The report
   * is copied and may be repeated unchanged. Abort only for a real leave.
   * 1 = taken, sent now or when the room connection is back.
   * 0 = invalid, wrong set, or the match room is gone for good. */
  int (*set_report)(const char *id, const int *games, size_t count);
  int (*set_abort)(const char *id);
} yg_match_api;

/* Joint pool v1. One handle per physical seat/search. Calls on the poll thread,
 * no network waits. Strings are copied. sign/key run only inside submit/read.
 * The registered service signs member proofs. Never ship its secret in a game.
 * session_seed is the driver's fresh 32 bytes, also used on restart for this claim.
 * The player key stays with playerSeat. See README "Joint pool". */
typedef struct yg_pool yg_pool;
typedef struct yg_pool_config {
  const char *game, *service, *declaration, *pool, *mode, *channel;
  const char *profile, *fingerprint, *seat; /* fingerprint and anonymous alias in lower-case hex */
  const unsigned char *session_seed;
  int guest; /* standalone open queue */
  void *ctx;
  int (*sign)(void *, const char *bytes, size_t len, unsigned char signature[64]);
  int (*key)(void *, const char *member, unsigned char public_key[32]);
  /* Owner provisioning only. Queue a same-origin JSON POST, copying both
   * arguments before returning. Never use a player's sign-in for this. */
  int (*owner_post)(void *, const char *url, const char *body);
} yg_pool_config;
/* v2. After a staging queue Find with joint_pool: true. Only public peer
 * keys are needed (registered server or peer's authenticated Find session). */
typedef struct yg_pool_seat_config {
  const char *game, *declaration, *seat; /* declaration: ignored, see identity.declaration */
  void *ctx;
  int (*key)(void *, const char *owner, unsigned char public_key[32]);
} yg_pool_seat_config;
typedef struct yg_pool_seat_identity {
  unsigned char public_session[32];
  char build_id[80]; /* Entry.BuildID, immediately after Withdraw */
  char declaration[65]; /* Entry.Declaration: Rooms derives it from the Find ticket */
} yg_pool_seat_identity;
enum {
  YG_POOL_REGISTER = 1, YG_POOL_ENTRY, YG_POOL_LIST, YG_POOL_OFFER, YG_POOL_CHOOSE,
  YG_POOL_CLAIM, YG_POOL_VOTE, YG_POOL_REPLY, YG_POOL_CANCEL, YG_POOL_RECOVER,
  YG_POOL_STARTED, YG_POOL_EXIT, YG_POOL_DIDNT_START
};
typedef struct yg_pool_request {
  int kind;
  const char *body; /* compact wire JSON. LIST: After or NULL. RECOVER: bare claim id */
  int64_t until; /* LIST and RECOVER only */
  const char *extra; /* CLAIM: alias -> base64 choice JSON. REPLY: private reason */
  const unsigned char *signature; /* optional 64 bytes from the kit, else sign() */
} yg_pool_request;
typedef struct yg_pool_event {
  int kind, status; /* request kind and HTTP status (0 for local operations) */
  char error[256]; /* empty on success */
  char next[33]; /* LIST: Pool-Next, even for an empty page */
  char signature[89]; /* CHOOSE: send privately to the proposer */
  char reason[128]; /* REPLY: private reason. Decision: failed_start if cancelled at launch. */
  /* v1 ENTRY only. Keep locally for the driver. Prefix with the hex session_seed
   * for OMC_IDENTITY. Never include either field in the private exchange. */
  char identity_suffix[209]; /* player, big-endian expiry, delegation (hex) */
  char voucher[2049]; /* optional OMC_VOUCHER (hex) */
  char body[65537]; /* wire reply, private offer, or signed registration body */
} yg_pool_event;
typedef struct yg_pool_api {
  yg_pool *(*open)(const yg_pool_config *, char error[256]);
  int (*submit)(yg_pool *, const yg_pool_request *); /* one event per accepted call */
  int (*read)(yg_pool *, yg_pool_event *); /* 1 event, 0 pending */
  void (*close)(yg_pool *);
  /* Registration alone requires the listing owner's same-origin POST. Submit
   * REGISTER with owner_post installed, then supply the response here. */
  int (*registered)(yg_pool *, int status, const char *response, char error[256]);
  /* NULL on v1. Returns NULL until Find is admitted. Send the public key
   * privately to peers. Leave request.signature NULL in this mode. */
  yg_pool *(*open_seat)(const yg_pool_seat_config *, yg_pool_seat_identity *, char error[256]);
} yg_pool_api;

/* All entry points resolve the identical library, from the game's folder only. Never unload:
 * a driver's link may outlive a header/host session. */
static inline void *yg_online_symbol(const char *name) {
#ifdef _WIN32
  wchar_t path[1024], *end;
  HMODULE library;
  FARPROC entry;
  DWORD n = GetModuleFileNameW(NULL, path, 1024);
  if (!n || n >= 1000) return NULL;
  end = path + n;
  while (end > path && end[-1] != L'\\' && end[-1] != L'/') end--;
  lstrcpyW(end, L"yougame_online.dll"); /* from the game's own folder only */
  library = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!library) return NULL;
  entry = GetProcAddress(library, name);
#else
  void *library = NULL, *entry;
#ifdef __APPLE__
  char path[1200], *end;
  uint32_t size = 1100;
  if (_NSGetExecutablePath(path, &size) != 0) return NULL;
  end = strrchr(path, '/');
  if (!end) return NULL;
  strcpy(end + 1, "libyougame_online.dylib"); /* from the game's own folder or .app only */
  library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    strcpy(end + 1, "../Frameworks/libyougame_online.dylib");
    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  }
#else
  library = dlopen("$ORIGIN/libyougame_online.so", RTLD_NOW | RTLD_LOCAL); /* the game's own folder only */
#endif
  if (!library) return NULL;
  entry = dlsym(library, name);
#endif
  { void *symbol = NULL; memcpy(&symbol, &entry, sizeof symbol); return symbol; }
}
/* The code of the match whose page the player pressed Play on, to fill in the game's code box.
 * 1 = copied to out, once. 0 = none, or not yet. Call it after yg_init, while the box is open and
 * empty, before any Find. It never searches by itself. Starts nothing in a game the YouGame app didn't start.
 * Show the code to the player only. Never log it. */
#define YG_MATCH_CUP_CODE 1
static inline int yg_online_cup_code(char out[13]) {
  typedef int (*cup_code_fn)(char *);
  cup_code_fn get_code;
  void *entry;
  if (!out) return 0;
  out[0] = 0;
  entry = yg_online_symbol("yougame_online_cup_code");
  if (!entry) return 0;
  memcpy(&get_code, &entry, sizeof get_code);
  return get_code(out);
}
/* Guest group rooms: opt in with "room_lobby":true on Find. Before take_omc1,
 * status().lobby has revision, host, self and participants (id, port, team,
 * name, ready, away, own_mm). Free-for-all shows teams 0..3 here only. Its signed
 * roster uses 255 on every port. The host starts each game, including a
 * rematch on the next revision, with yg_online_room_command("start", revision, 0, NULL).
 * All four players must be present and compatible, with two per team in 2v2.
 * Start refusals include host_only, stale_revision, room_not_full,
 * unbalanced_teams, update_required and starting. The room stays open.
 * The host can "kick" by id in either mode. In 2v2 use "team" (0 or 1, id
 * optional) or "find-pair" (host only). Use the current revision, 0 for an unused team,
 * NULL for an unused id. 1 = queued locally, 0 = invalid or unavailable.
 * See status().room_error for refusals, status().pair for {id,partner}.
 * A refused short join with code "room_mode" includes status().room_mode
 * ("2v2" or "ffa"). Retry once with the matching four-player pool. */
#define YG_MATCH_ROOM_LOBBY 1
static inline int yg_online_room_command(const char *command, int64_t revision, int team, const char *id) {
  typedef int (*room_fn)(const char *, int64_t, int, const char *);
  room_fn call;
  void *entry = yg_online_symbol("yougame_online_room_command");
  if (!entry) return 0;
  memcpy(&call, &entry, sizeof call);
  return call(command, revision, team, id);
}
/* For two friends outside a room, only the host calls this on pressing Find.
 * Poll until 1 (share the 32 lowercase hex digits with the other player)
 * or -1 (unavailable, including an older library). 0 means pending.
 * The ID is consumed on success. Each new search needs a fresh one. */
#define YG_MATCH_PAIR_ID 1
static inline int yg_online_pair_id(char out_hex[33]) {
  typedef int (*pair_id_fn)(char *);
  pair_id_fn get_id;
  void *entry;
  if (!out_hex) return -1;
  out_hex[0] = 0;
  entry = yg_online_symbol("yougame_online_pair_id");
  if (!entry) return -1;
  memcpy(&get_id, &entry, sizeof get_id);
  return get_id(out_hex);
}
/* Reserve the session public key for the next guest or signed-in 2v2 queue search.
 * Share only these 64 lowercase hex digits and use {"pair":{"id":...,"partner":...}}
 * in that Find. Cancel or another Find invalidates the reservation. If the
 * library is old, missing or unable to reserve a key, return 0 and do not search. */
#define YG_MATCH_PAIR 1
static inline int yg_online_pair_key(char out_hex[65]) {
  typedef int (*pair_fn)(char *);
  pair_fn key;
  void *entry;
  if (!out_hex) return 0;
  out_hex[0] = 0;
  entry = yg_online_symbol("yougame_online_pair_key");
  if (!entry) return 0;
  memcpy(&key, &entry, sizeof key);
  return key(out_hex);
}
/* With compare_before_play, answer the matched status comparison_id once,
 * before link.done. Pass 1 when compatible, 0 only for a version mismatch. */
static inline int yg_online_compared(int64_t id, int compatible) {
  typedef int (*compared_fn)(int64_t, int);
  compared_fn submit;
  void *entry = yg_online_symbol("yougame_online_compared");
  if (!entry) return 0;
  memcpy(&submit, &entry, sizeof submit);
  return submit(id, compatible);
}
/* Local capability only. The site must also acknowledge the requested mode. */
static inline int yg_online_guest_direct(void) {
  typedef int (*direct_fn)(void);
  direct_fn direct;
  void *entry = yg_online_symbol("yougame_online_guest_direct");
  if (!entry) return 0;
  memcpy(&direct, &entry, sizeof direct);
  return direct();
}
/* Signed private 2v2 by code. Also require a signed app hello with omcNativeRooms:1
 * and room-2v2 in omcMenuModes. Use one seat per computer, mode "2v2", guest:false,
 * room_lobby:true and no automatic fallback. Supply room_code on create_room or room
 * on join. Show a host code only while the same snapshot has room_welcomed:true. */
static inline int yg_online_signed_teams(void) {
  typedef int (*teams_fn)(void);
  teams_fn teams;
  void *entry = yg_online_symbol("yougame_online_signed_teams");
  if (!entry) return 0;
  memcpy(&teams, &entry, sizeof teams);
  return teams();
}
/* Optional C export for games linking the library directly. Returns 0 or 1 without
 * starting a session. A negative request inherits the native configuration. */
#ifdef __cplusplus
extern "C"
#endif
#if defined(_WIN32) && defined(YOUGAME_ONLINE_IMPLEMENTATION)
__declspec(dllexport)
#endif
int yougame_online_staging(int requested);

/* Before yg_init: cfg.staging = yg_online_staging_resolve(-1);
 * With an older or absent library only the app and explicit request are available. */
static inline int yg_online_staging_resolve(int requested) {
  typedef int (*resolve_fn)(int);
  resolve_fn resolve;
  void *entry = yg_online_symbol("yougame_online_staging");
  if (entry) {
    memcpy(&resolve, &entry, sizeof resolve);
    return resolve(requested);
  }
  {
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
    const char *app = getenv("YOUGAME_STAGING");
    return (app && !strcmp(app, "1")) || requested > 0;
  }
}
/* Optional absolute UTF-8 replay data root, before yg_init. A replays_dir in the
 * native config still wins. Older libraries use their normal default. */
static inline void yg_online_replay_root(const char *path) {
  typedef void (*set_root)(const char *);
  set_root call;
  void *entry = yg_online_symbol("yougame_online_replay_root");
  if (!entry) return;
  memcpy(&call, &entry, sizeof call);
  call(path);
}
/* Submit the kit's signed public OMR packet. 1 = queued for asynchronous
 * receipt confirmation and publication. Never pass a personal recording. */
static inline int yg_online_archive(const void *packet, size_t len) {
  typedef int (*publish)(const void *, size_t);
  publish call;
  void *entry = yg_online_symbol("yougame_online_archive");
  if (!entry) return 0;
  memcpy(&call, &entry, sizeof call);
  return call(packet, len);
}
/* With one signature, hand off the kit's length-prefixed vote and the
 * corresponding public OMR separately. Only the vote leaves until the other
 * session signature verifies. The library copies both before returning. */
static inline int yg_online_archive_vote(const void *vote, size_t vote_len, const void *file, size_t len) {
  typedef int (*publish)(const void *, size_t, const void *, size_t);
  publish call;
  void *entry = yg_online_symbol("yougame_online_archive_vote");
  if (!entry) return 0;
  memcpy(&call, &entry, sizeof call);
  return call(vote, vote_len, file, len);
}
/* Legacy exports have shorter tables. Static storage zeroes the missing tail.
 * Only the first caller copies the prefix, so readers can keep the table forever.
 * Keep symbol lookup and library calls outside the lock. */
static inline void yg_online_publish_prefix(void *table, int *ready, const void *prefix, size_t len) {
#ifdef _WIN32
  static SRWLOCK lock = SRWLOCK_INIT;
  AcquireSRWLockExclusive(&lock);
#else
  static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&lock);
#endif
  if (!*ready) {
    memcpy(table, prefix, len);
    *ready = 1;
  }
#ifdef _WIN32
  ReleaseSRWLockExclusive(&lock);
#else
  pthread_mutex_unlock(&lock);
#endif
}
static inline const yg_host *yg_online_host(void) {
  typedef const yg_host *(*yg_online_entry)(int version);
  yg_online_entry call;
  void *entry = yg_online_symbol("yougame_online_host");
  static yg_host older;
  static int ready;
  const yg_host *host;
  if (!entry) return NULL;
  memcpy(&call, &entry, sizeof call);
  host = call(3);
  if (host) return host;
  host = call(2); /* an older library: its yg_host ends at connects (no stdio relay) */
  if (host) {
    yg_online_publish_prefix(&older, &ready, host, offsetof(yg_host, relay));
    return &older;
  }
  host = call(1); /* older still: its yg_host ends at close */
  if (!host) return NULL;
  yg_online_publish_prefix(&older, &ready, host, offsetof(yg_host, heard));
  return &older;
}
static inline const yg_pool_api *yg_online_pool(void) {
  typedef const yg_pool_api *(*yg_pool_entry)(int version);
  yg_pool_entry call;
  void *entry = yg_online_symbol("yougame_online_pool");
  if (!entry) return NULL;
  static yg_pool_api older;
  static int ready;
  const yg_pool_api *api;
  memcpy(&call, &entry, sizeof call);
  api = call(2);
  if (api) return api;
  api = call(1);
  if (!api) return NULL;
  yg_online_publish_prefix(&older, &ready, api, offsetof(yg_pool_api, open_seat));
  return &older;
}
static inline const yg_match_api *yg_online_match(void) {
  typedef const yg_match_api *(*yg_match_entry)(int version);
  yg_match_entry call;
  void *entry = yg_online_symbol("yougame_online_match");
  if (!entry) return NULL;
  static yg_match_api older;
  static int ready;
  const yg_match_api *api;
  memcpy(&call, &entry, sizeof call);
  api = call(5);
  if (api) return api;
  api = call(4);
  if (api) {
    yg_online_publish_prefix(&older, &ready, api, offsetof(yg_match_api, set_report));
    return &older;
  }
  api = call(3);
  if (api) {
    yg_online_publish_prefix(&older, &ready, api, offsetof(yg_match_api, enable_omc1));
    return &older;
  }
  api = call(2); /* an older library: its table ends at next */
  if (api) {
    yg_online_publish_prefix(&older, &ready, api, offsetof(yg_match_api, hold));
    return &older;
  }
  api = call(1); /* older still: its table ends at match_over */
  if (!api) return NULL;
  yg_online_publish_prefix(&older, &ready, api, offsetof(yg_match_api, next));
  return &older;
}
#endif
