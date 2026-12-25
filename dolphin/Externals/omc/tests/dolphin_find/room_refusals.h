// Guest-hosted room examples. Only the
// machine code crosses the kit boundary. Ignore all free-form text.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

struct RoomRefusalFixture
{
  const char* reply;
  const char* code;
  const char* line;
};
inline constexpr RoomRefusalFixture room_refusals[] = {
    {R"({"error":"Room not found. Check the code with your friend.","code":"no_room"})",
     "no_room", "Room not found."},
    {R"({"error":"Too many rooms use this code. Try another code.","code":"no_room"})",
     "no_room", "Room not found."},
    {R"({"error":"The host removed you from this room.","code":"removed"})",
     "removed", "Removed from the room."},
    {R"({"error":"This is a 1v1 room. Switch to 1v1 to join.","code":"room_mode","mode":"unranked"})",
     "room_mode", "This room isn't available right now."},
    {R"({"error":"This is a 2v2 room. Switch to 2v2 to join.","code":"room_mode","mode":"2v2"})",
     "room_mode", "This room isn't available right now."},
    {R"({"error":"This is a free-for-all room. Switch to free-for-all to join.","code":"room_mode","mode":"ffa"})",
     "room_mode", "This room isn't available right now."},
    {R"({"error":"Your game version differs from the host's.","code":"build_mismatch"})",
     "build_mismatch", "Your game version differs from the host's."},
    {R"({"error":"Room is full.","code":"room_full"})", "room_full", "This room is full."},
    {R"({"error":"Couldn't check your game files. Try again.","code":"missing_fingerprint"})",
     "missing_fingerprint", "Couldn't check your game files. Try again."},
    {R"({"error":"Update your game to play this mode.","code":"unsupported_version"})",
     "unsupported_version", "Update your game to play this mode."},
    {R"({"error":"Room codes are unavailable. Try again later.","code":"search_unavailable"})",
     "search_unavailable", "This room isn't available right now."},
    {R"({"error":"Too many tries. Try again in a minute.","code":"rate"})",
     "rate", "Too many tries. Wait a moment."},
    {R"({"error":"Busy. Try again.","code":"busy"})", "busy", "Busy. Try again."},
    {R"({"code":"room_closed","error":"Robin left."})", "room_closed", "The host left the room."},
    {R"({"code":"account_required","error":"Sign in to YouGame."})",
     "account_required", "This room isn't available right now."},
    {R"({"code":"unknown","error":"Cross-play: YBCF"})", "failed", "This room isn't available right now."},
};
