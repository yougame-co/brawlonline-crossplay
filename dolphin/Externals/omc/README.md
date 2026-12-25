# libomc

Reference library and conformance kit for the Open Match Contract (OMC): two different builds of the
same game play one match together. Each build keeps its own engine and its own rollback; they agree
only on the match.

**Status: v0.** The packets are frozen; the C functions may still change.

- [Add it to your build](docs/INTEGRATE.md)
- [The conformance kit](docs/HARNESS.md)
- [The packets](docs/WIRE.md)
- [Joint pool for Dolphin forks](kits/dolphin/README.md#joint-pool)

```
cmake -B build && cmake --build build && ctest --test-dir build
build/omc diff expected.omr got.omr
build/omc kit your-adapter match.omr
```

No server, account or other project is needed to use any of it.

Licensed under MIT or Apache-2.0, at your option. `third_party/xxhash` is BSD-2-Clause,
`third_party/monocypher` BSD-2-Clause or CC0. Both are [unmodified releases](third_party/README.md).
