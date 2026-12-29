# libomc's room relay

`room_relay.c` was copied from YouGame's libomc
(`src/room_relay.c`, commit 211fae1401bf55096b7e58a73f4fc70649139bd1).
MIT OR Apache-2.0, the licences beside this file. Only `room_relay.c` is compiled here: the match
carries a match over the room's socket when its direct link fails, on libomc's own relay wire.
This distribution edits relay comments. A local change in omc_rr_frame keeps a live relay through a restart welcome with an incomplete roster.
To update, preserve that change if still needed, copy the same files from a newer libomc commit and change the commit above.

All headers in `include/omc/`, including the transitive dependencies of
`driver.h`, `omc1.h` and `room_relay.c`, come from 211fae14. This distribution edits examples in comments only.
To check the ABI against the original headers, export that revision's
`include/` directory and set `OMC_REFERENCE_INCLUDE` to its path for `tests/run.sh`.
The engine supplies the v4 runtime. The online library only fills its structs.

The four files in `tests/omc1` retain the TICKET, HELLO and COMPLETE lines
of the corresponding public synthetic vectors at 7317e736. The online tests
exercise only the native handoff and transport portions of those traces.
