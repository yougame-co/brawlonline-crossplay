// BO keypad routing and cancellation. No server, emulator or player accounts.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "profiles/BrawlOnlineCodes.h"
#include "check.h"

int main()
{
  using namespace OmcKit::PPOM;
  CHECK(SharedRoomCode(u"ｙＫｆＢ") == "YKFB");
  CHECK(SharedRoomCode(u"ykfb") == "YKFB");
  for (auto code : {u"KFQB", u"YKYB", u"YKFBZ", u"YKF", u"YKF0", u"YKAQ", u"YKF\u0142"})
    CHECK(SharedRoomCode(code).empty());

  RoomSearch room;
  CHECK(!room.Matches(0));
  CHECK(!room.Join("KFQB"));  // same alias on both servers still goes to BO
  CHECK(!room.Join("Y\"FB"));
  CHECK(room.Join("YKFB"));
  const auto first = room.Wait();
  CHECK(first.seats == 2 && first.mode == Online::Matchmaking::Mode::Teams);
  CHECK(first.generation & RoomGeneration);
  CHECK(first.target_json == R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false,"room":"YKFB"})");
  room.Close();
  CHECK(!room.Matches(first.generation));
  CHECK(room.Join("YKFB"));
  CHECK(!room.Matches(first.generation));
  CHECK(room.Matches(room.Wait().generation));
  room.Close();

  using namespace std::chrono_literals;
  const auto now = RoomSearch::Clock::time_point{};
  room.Mirror("YKFB", now);
  CHECK(!room.Hosting());
  room.Mirror("KFQB", now);
  const auto host = room.Wait();
  CHECK(room.Hosting() && host.code == "KFQB" && host.seats == 2);
  CHECK(host.target_json == R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false,"room_code":"KFQB"})");
  room.Mirror("KFQB", now + 29min);
  CHECK(room.Matches(host.generation));
  room.Mirror("KFQB", now + 30min);
  CHECK(room.Matches(host.generation) && room.Wait().code == host.code);
  room.Retry(now + 31min);  // only YouGame dropped
  room.Mirror("KFQB", now + 31min + 1s);
  CHECK(!room.Wait().generation);
  room.Mirror("KFQB", now + 31min + 2s);
  const auto retry = room.Wait().generation;
  CHECK(retry && room.Wait().code == host.code);
  room.Mirror({}, now + 32min);  // BO seat taken before shared claim
  CHECK(!room.Matches(retry) && !room.Hosting());
  room.Mirror("KFQB", now + 33min);
  CHECK(room.Wait().generation && !room.Matches(retry));
  room.Close();  // host left
  CHECK(!room.Hosting() && !room.Wait().generation);
  // A confirmed room survives failures, even across the 30-minute
  // boundary. Only no_room on the long id releases it for a new create.
  room.Mirror("KFQB", now);
  for (auto bad : {"YBCF", "ABC123", "abc123def4567", "abcdef\""})
    room.Confirm(bad);
  room.Confirm("abc123def456");
  room.Confirm("def456abc123");
  const auto first_host = room.Wait().generation;
  room.Mirror("KFQB", now + 30min);
  CHECK(room.Matches(first_host));
  room.Mirror("KFQB", now + 30min + 1s);
  CHECK(room.Matches(first_host));
  room.Retry(now + 30min + 1s, "unreachable");
  room.Mirror("KFQB", now + 30min + 3s);
  CHECK(!room.Matches(first_host));
  const auto returning = R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false,"room":"abc123def456"})";
  CHECK(room.Wait().target_json == returning && room.Wait().code == host.code);
  auto later = now + 30min + 3s;
  for (auto reason : {"busy", "rate", "unreachable", "room_full", "room_closed", "failed"})
  {
    room.Confirm("abc123def456");
    room.Retry(later, reason);
    later += 2s;
    room.Mirror("KFQB", later);
    CHECK(room.Wait().target_json == returning);
  }
  room.Retry(later, "no_room");
  room.Mirror("KFQB", later + 2s);
  CHECK(room.Wait().target_json == host.target_json);
  room.Confirm("abc123abc123");
  room.Close();
  room.Mirror("KFQB", later + 4s);
  CHECK(room.Wait().target_json == host.target_json);
  CHECK(std::string_view(RoomError("room_full")) == "This room is full.");
  for (const auto* mode : {"2v2", "ffa"})
  {
    room.Mirror("KFQB", now, mode);
    const auto generation = room.Wait().generation;
    room.Confirm("abc123def456");
    room.Mirror("KFQB", now + 31min, mode);
    CHECK(room.Matches(generation));
    room.Retry(now + 31min, "busy");
    room.Mirror("KFQB", now + 31min + 2s, mode);
    CHECK(room.Wait().seats == 4 && room.Wait().target_json.find(mode) != std::string::npos);
    CHECK(room.Wait().target_json.find(R"("room":"abc123def456")") != std::string::npos);
    room.Close();
  }
  CHECK(std::string_view(RoomError("no_room")) == "Room not found.");
  CHECK(std::string_view(RoomError("missing_fingerprint")) == "Couldn't check your game files. Try again.");
  CHECK(std::string_view(RoomError("unsupported_version")) == "Update your game to play this mode.");
  CHECK(std::string_view(RoomError("build_mismatch")) == "Your game version differs from the host's.");
}
