#pragma once
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
struct MockClock
{
  using time_point = std::chrono::steady_clock::time_point;
  static inline time_point time{};
  static time_point now() { return time; }
};
inline int cancels;
inline bool pair_id_pending;
inline std::string next_pair_id;
inline std::string status_json;
enum
{
  YG_MATCH_STATUS = 1, YG_MATCH_FAILED, YG_MATCH_READY
};
enum
{
  YG_PAD_A, YG_PAD_B, YG_PAD_DOWN, YG_PAD_LB, YG_PAD_LEFT, YG_PAD_RB, YG_PAD_RIGHT,
  YG_PAD_START, YG_PAD_UP, YG_PAD_X, YG_PAD_Y, YG_PAD_SEATS = 4
};
struct yg_pad
{
  int buttons, lx, ly, rx, ry, rt, lt;
};
inline int mock_native_calls, mock_starts, mock_updates;
inline int yg_pads_latest(int, yg_pad*, void*) { ++mock_native_calls; return 0; }
inline int yg_adapter_latest(unsigned char*, uint64_t*) { return -1; }
inline int yg_adapter_rumble(const unsigned char*) { return 0; }
struct yg_match_event
{
  char phase[64], text[64], ticket[8192];
  size_t ticket_len;
};
inline int mock_receipts, mock_reports;
inline std::vector<int> mock_report;
inline std::string mock_receipt;
struct yg_match_api
{
  int (*next)(yg_match_event*, omc_link*);
  void (*find)(const char*, const char*);
  int (*enable_omc1)(const char*, const unsigned char*, unsigned char) = nullptr;
  int (*take_omc1)(void*, void*, unsigned char*) = nullptr;
  void cancel() const
  {
    ++cancels;
    pair_id_pending = false;
    next_pair_id.clear();
  }
  int (*status)(char*, size_t) = [](char* out, size_t cap) {
    return std::snprintf(out, cap, "%s", status_json.c_str());
  };
#if !OMC_TEST_OLD_LIBRARY
#define YG_MATCH_SETS 1
#define YG_MATCH_CUP 1
  int (*set_report)(const char*, const int*, size_t) = [](const char*, const int* games, size_t n) {
    ++mock_reports;
    mock_report.assign(games, games + n);
    return 1;
  };
  int (*set_abort)(const char*) = [](const char*) { return 1; };
#endif
  void receipt(const uint8_t* bytes, size_t n) const
  {
    ++mock_receipts;
    mock_receipt.assign(reinterpret_cast<const char*>(bytes), n);
  }
};
const yg_match_api* yg_online_match();
inline void yg_online_replay_root(const char*) {}
// The library's public replay uploader. Tests choose whether this library has it.
inline bool archive_uploader = true;
inline std::string archive_vote, archive_file;
inline void* yg_online_symbol(const char* name)
{
  static int symbol;
  return archive_uploader && !std::strcmp(name, "yougame_online_archive_vote") ? &symbol : nullptr;
}
inline int yg_online_archive_vote(const void* vote, size_t vote_len, const void* file, size_t len)
{
  if (!archive_uploader)
    return 0;
  archive_vote.assign(static_cast<const char*>(vote), vote_len);
  archive_file.assign(static_cast<const char*>(file), len);
  return 1;
}
inline const char* mock_player_name = "";
inline const char* yg_player_name() { return mock_player_name; }
inline const char* app_hello = nullptr;
inline const char* yg_hello_json() { return app_hello; }
inline int yg_connected() { return app_hello != nullptr; }

// These tests have no app. The optional stdio tests use the real yougame.h.
struct yg_result
{
  int ok;
  const char* result_json;
  const char* code = "";
  struct { const char* player_message; } feedback{};
  long long id = 1;
};
enum { YG_TRANSPORT_NONE, YG_TRANSPORT_STDIO, YG_TRANSPORT_LOCAL };
#define OMC_KIT_TEST_ONLINE 1
// test_find_old builds against a library from before guests could join a private room.
#if !OMC_TEST_OLD_LIBRARY
#define YG_MATCH_GUEST_ROOM 1
#define YG_MATCH_ACCOUNT_AUTO 1
#define YG_MATCH_GUEST_DIRECT 1
#define YG_MATCH_PAIR 1
#define YG_MATCH_PAIR_ID 1
inline bool pair_id_supported;
inline int pair_id_requests;
inline MockClock::time_point pair_id_until;
inline int yg_online_pair_id(char out[33])
{
  if (!out)
    return -1;
  out[0] = 0;
  if (!pair_id_supported)
    return -1;
  if (!pair_id_pending)
  {
    ++pair_id_requests;
    pair_id_pending = true;
    pair_id_until = MockClock::now() + std::chrono::seconds(8);
    return 0;
  }
  if (next_pair_id.empty() && MockClock::now() < pair_id_until)
    return 0;
  pair_id_pending = false;
  std::string id;
  id.swap(next_pair_id);
  if (MockClock::now() >= pair_id_until || id.size() != 32 ||
      id.find_first_not_of("0123456789abcdef") != id.npos)
    return -1;
  std::memcpy(out, id.c_str(), 33);
  return 1;
}
inline bool pair_available = true;
inline int yg_online_pair_key(char* key)
{
  if (!pair_available) return 0;
  std::memset(key, 'a', 64);
  key[64] = 0;
  return 1;
}
// Offline BO fixture only. The real .38 header has no signed group capability.
#if defined(OMC_KIT_TEST_CLOCK) && defined(BO_YOUGAME_CARD)
#define OMC_TEST_SIGNED_TEAM_TRANSPORT 1
inline bool mock_signed_team_transport = false;
#endif
#define YG_MATCH_ROOM_LOBBY 1
#define YG_MATCH_ROOM_START 1
inline int yg_online_room_command(const char*, int64_t, int, const char*) { return 1; }
inline bool guest_direct_available = true;
inline int yg_online_guest_direct() { ++mock_native_calls; return guest_direct_available; }
#endif
inline bool library_current = true;
inline int yg_ready() { return yg_connected(); }
inline int yg_valid_slug(const char* slug) { return slug && *slug; }
inline int mock_site = -1;  // 1 staging, 0 production, -1 as asked
inline int yg_online_staging_resolve(int staging) { return mock_site < 0 ? staging : mock_site; }
inline bool yg_online_pool() { ++mock_native_calls; return library_current; }
struct MockHost { bool relay = true, heard = true; };
inline MockHost* yg_online_host() { ++mock_native_calls; static MockHost host; return &host; }
#if OMC_KIT_YG_CLIENT
// Exercise the kit's real initialization path without a socket, account or SDK.
#define YG_SIGNED_IN_AUTO_HELLO 1
struct yg_config
{
  const char *game_slug, *game_version, *engine, *caps;
  int staging;
  MockHost* host;
  void (*on_quit)(void*);
  void (*on_ready)(void*);
  void (*on_player)(void*);
  void (*on_replay_request)(void*, const char*);
  void (*on_push)(void*, const char*, const char*);
  void (*on_line)(void*, const char*, size_t);
};
inline std::string mock_client_slug, mock_client_version;
inline int mock_client_staging;
inline std::string mock_client_caps, mock_code_body;
inline void (*mock_ready)(void*) = nullptr;
inline void (*mock_push)(void*, const char*, const char*) = nullptr;
inline int yg_init(const yg_config* config)
{
  ++mock_starts;
  mock_client_slug = config->game_slug ? config->game_slug : "";
  mock_client_version = config->game_version ? config->game_version : "";
  mock_client_staging = config->staging;
  mock_client_caps = config->caps ? config->caps : "";
  mock_ready = config->on_ready;
  mock_push = config->on_push;
  return config->host && config->on_ready ? 0 : -1;
}
inline void yg_update() { ++mock_updates; }
inline void yg_shutdown() { ++mock_native_calls; }
inline long long yg_next_id() { return 1; }
enum { YG_FEEDBACK_ASK, YG_FEEDBACK_BUG, YG_FEEDBACK_IDEA };
#define OMC_KIT_FEEDBACK_MATCH 1
struct yg_feedback_match
{
  const char *client, *client_version, *opponent_client, *opponent_version, *room, *match_at;
};
inline std::string feedback_match;  // "client|version|client|version|room|time", "-" for one left out
inline int yg_set_feedback_match(const yg_feedback_match* match)
{
  feedback_match.clear();
  if (!match)
    return 0;
  for (const char* value : {match->client, match->client_version, match->opponent_client,
                            match->opponent_version, match->room, match->match_at})
    feedback_match += (feedback_match.empty() ? "" : "|") + std::string(value ? value : "-");
  return 6;
}
inline std::string feedback_draft;
inline int feedback_opened;
inline long long yg_open_feedback(int kind, const char* draft, void (*)(void*, const yg_result*), void*)
{
  feedback_draft = draft ? draft : "";
  feedback_opened += kind == YG_FEEDBACK_BUG;
  return 1;
}
inline int sign_ins;
inline void (*sign_in_answer)(void*, const yg_result*) = nullptr;
inline long long yg_call(const char* type, const char* body, double, void (*answer)(void*, const yg_result*), void*)
{
  if (!std::strcmp(type, "mpCode"))
    mock_code_body = body;
  sign_ins += !std::strcmp(type, "signIn");
  sign_in_answer = answer;
  return 1;
}
inline int yg_write_line(const char*, size_t) { ++mock_native_calls; return 0; }
#endif
inline int mock_transport = YG_TRANSPORT_LOCAL;
inline int yg_transport_kind() { return mock_transport; }
// Compact, flat fixture objects only. The SDK tests use its real parser.
// One value inside a "set" or "cup" object: a field, or one entry of its array.
inline std::string MockInside(std::string input, std::string path)
{
  while (!path.empty())
  {
    const auto dot = path.find('.');
    const auto key = path.substr(0, dot);
    path = dot == path.npos ? "" : path.substr(dot + 1);
    size_t at = 0;
    if (input.starts_with('['))
    {
      at = 1;
      for (int skip = std::stoi(key); skip > 0; --skip)
      {
        at = input.find(',', at);
        if (at++ == input.npos)
          return {};
      }
    }
    else
    {
      at = input.find("\"" + key + "\":");
      if (at == input.npos)
        return {};
      at += key.size() + 3;
    }
    size_t end = at;
    int depth = 0;
    for (; end < input.size(); ++end)
    {
      const char c = input[end];
      if (!depth && (c == ',' || c == '}' || c == ']'))
        break;
      depth += (c == '{' || c == '[') - (c == '}' || c == ']');
    }
    input = input.substr(at, end - at);
  }
  return input;
}
inline std::string MockValue(const char* json, const char* path)
{
  std::string input = json ? json : "";
  if (!std::strncmp(path, "cup.", 4) || !std::strncmp(path, "set.", 4) || !std::strncmp(path, "set_result.", 11))
    return MockInside(input, path);
  if (!std::strcmp(path, "netBroker.version"))
    path = "version";
  if (!std::strcmp(path, "netBroker.mode"))
    path = "mode";
  if (!std::strncmp(path, "pair.", 5) || !std::strncmp(path, "code.", 5))
    path += 5;
  if (!std::strcmp(path, "omcMenuModes") || !std::strncmp(path, "omcMenuModes.", 13))
    return MockInside(input, path);
  std::string key = std::string("\"") + path + "\":";
  auto begin = input.find(key);
  if (begin == input.npos)
    return {};
  begin += key.size();
  return input.substr(begin, input.find_first_of(",}", begin) - begin);
}
inline long yg_json_string(const char* json, const char* path, char* out, size_t cap)
{
  auto s = MockValue(json, path);
  return s.size() >= 2 && s[0] == '"' ? std::snprintf(out, cap, "%s", s.substr(1, s.size()-2).c_str()) : -1;
}
inline int yg_json_bool(const char* json, const char* path, int* out)
{
  auto s = MockValue(json, path);
  if (out) *out = s == "true";
  return s == "true" || s == "false";
}
inline long yg_json_count(const char* json, const char* path)
{
  if (!json) return -1;
  if (!std::strcmp(path, "cup.games") || !std::strcmp(path, "omcMenuModes"))
  {
    const auto list = MockInside(json, path);
    if (!list.starts_with('[')) return -1;
    long entries = list.size() > 2;
    for (const char c : list) entries += c == ',';
    return entries;
  }
  if (!std::strcmp(path, "pair"))
  {
    json = std::strstr(json, "\"pair\":{");
    if (!json) return -1;
    json += 7;
  }
  else if (*path || *json != '{') return -1;
  long n = 0, depth = 0;
  for (; *json; ++json)
  {
    if (*json == '{') ++depth;
    if (*json == '}' && !--depth) break;
    n += depth == 1 && *json == '"' && json[1] == ':';
  }
  return n;
}
inline long yg_json_raw(const char* json, const char* path, char* out, size_t cap)
{
  auto s = MockValue(json, path);
  // The room fixture embeds one flat object. Match the SDK's raw copy,
  // including the closing brace (MockValue stops just before it).
  if (!std::strcmp(path, "lobby") && s.starts_with('{'))
    s += '}';
  if (out && cap)
  {
    out[0] = 0;
    if (s.size() < cap)
      std::memcpy(out, s.c_str(), s.size() + 1);
  }
  return s.empty() ? -1 : long(s.size());
}
inline int yg_json_number(const char* json, const char* path, double* out)
{
  auto s = MockValue(json, path);
  if (s.empty() || s.find_first_not_of("0123456789") != s.npos) return 0;
  *out = std::stod(s);
  return 1;
}
inline long long yg_replay_claim(const char*) { return 0; }
inline long long yg_replay_read(const char*, void (*)(void*, const yg_result*), void*) { return 0; }
