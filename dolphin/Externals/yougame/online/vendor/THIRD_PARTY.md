# Third-party code in this bundle

- `vendor/libjuice/`: libjuice 1.7.4 (MPL-2.0, its `LICENSE` beside it), from
  https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz
  (SHA-256 95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798). Modified by
  `vendor/patch-libjuice.cmake`, already applied to the files here (MPL-2.0 section 3.2). Changed files:
  `include/juice/juice.h` and, in `src/`, `agent.c`, `agent.h`, `conn.c`, `conn_mux.c`, `conn_poll.c`,
  `conn_thread.c`, `udp.c` and `udp.h`. The changes:
  - a relay-only mode and a fixed ICE role;
  - callbacks that allow or refuse each remote address and each destination, and a limit on remote
    candidates;
  - callbacks for every datagram, new sockets, relay allocations and changes of the selected pair, and
    sending only while a given pair is still the selected one;
  - a direct path gets up to three seconds before a relayed one is chosen;
  - relay allocations are given back when the connection closes;
  - an oversized datagram is dropped instead of ending the connection;
  - on Windows, the polling thread waits for events instead of using a local socket, and notices when a
    socket was closed or replaced meanwhile.
- `vendor/libjuice/src/picohash.h`: picohash (public domain, by Kazuho Oku and the authors named in the
  file), part of libjuice, unmodified.
- `third_party/monocypher/`: Monocypher 4.0.3, unmodified (BSD-2-Clause, or CC0 at your choice;
  `LICENSE.md` beside it).
- `third_party/omc/`: libomc's room relay (`room_relay.c` and the headers it needs), with a restart fix
  (MIT OR Apache-2.0, both licences beside it; the commit is in its `README.md`).
- `vendor/link/`: YouGame's direct-link code, MIT like the rest of this library.
