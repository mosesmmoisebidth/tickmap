# TickMap

Google Maps for one day of the stock market: drop a raw NASDAQ TotalView-ITCH 5.0 day file
into a web page and zoom from the whole day down to a single nanosecond, with the full order
book of any stock at any moment. C++ core compiled to WebAssembly; nothing leaves your laptop.

**Status: the C++ core is done and verified; the browser app is in progress.**

## Verified on a full trading day

`12302019.NASDAQ_ITCH50.gz` (3.5 GB gzip, 8.25 GB, 268,744,780 messages), laptop i7-1165G7:

- Order book matches [itch-book](https://pypi.org/project/itch-book/), an independent C++ ITCH
  5.0 book: **all 124,767,189 best bid/offer changes identical, for all 8,892 symbols, after
  every message** (`tools/verify_itchbook.py all`). itch-book 258 s, TickMap 154 s on this machine.
- Book invariants over the day: 0 unknown order references, 0 duplicate adds, 0 clamped
  executes, 0 crossed books at the close; peak 1.92 M resting orders.
- Storage round trip (raw ITCH -> per-stock compact pages -> replay) reproduces every BBO row
  and random seeks exactly, with 1 or 3 parallel shards; pages are 3.3x smaller than raw ITCH.

## Layout

| path | what |
|---|---|
| `core/itch.hpp` | ITCH 5.0 wire format, big-endian loads |
| `core/framer.hpp` | streaming framer, messages split across any chunk boundary |
| `core/book.hpp` | order books: contiguous level keys, FIFO queues, ring-buffer order index |
| `core/log_codec.hpp` | per-stock compact record encoding in 4 KB self-describing pages |
| `core/engine.hpp` | sharded one-pass ingest: books, pages, time pyramids, per-stock stats |
| `core/replay.hpp` | single-stock replay with keyframes: book at any record in milliseconds |
| `core/gen.hpp` | synthetic ITCH day generator (tests, demo) |
| `cli/` | `tickmap-cli stats / bbo / bbo-hash / bench` |
| `tests/roundtrip.cpp` | framer, codec, replay and sharding checks |
| `tools/verify_itchbook.py` | differential check against itch-book |

## Build

```
cmake -S . -B build -G Ninja -DTICKMAP_NATIVE=ON && cmake --build build
build/tickmap-cli stats 12302019.NASDAQ_ITCH50.gz
build/tickmap-test --synthetic
python tools/verify_itchbook.py all 12302019.NASDAQ_ITCH50.gz --cli build/tickmap-cli
```

## Roadmap

1. WebAssembly build (SIMD) and the browser ingest pipeline (DecompressionStream, Web Workers, SharedArrayBuffer).
2. Order book panel with time travel and message stepping.
3. Zoomable WebGPU map from precomputed time pyramids.
4. OPFS index so reopening a day is instant.
5. pcap mode: MoldUDP64 sequence gaps and microbursts.
