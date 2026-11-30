# TickMap

**Live: [tickmap.mmose.me](https://tickmap.mmose.me)** · press *Generate a synthetic day*, or drop a real NASDAQ file.

**Google Maps for one day of the stock market.** Drop a raw NASDAQ TotalView-ITCH 5.0 day file
(every order of the day, 268.7 million messages, 3.5 GB compressed) into a web page. With no
upload and no install you zoom from the whole session down to a single nanosecond, open the
full order book of any stock at any instant, and step through its messages one by one.

A C++ engine compiled to WebAssembly (SIMD) does the work inside the tab, in parallel Web
Workers sharing memory, with the day indexed on the browser's private disk (OPFS). The file
never leaves your computer.

![The whole of 2019-12-30: message rate, the 28 busiest stocks, AAPL's best bid and offer](docs/img/day.png)

| The 09:30 open, one minute | One millisecond of the closing cross |
|---|---|
| ![The open](docs/img/open.png) | ![One millisecond](docs/img/one-ms.png) |

*Real data (NASDAQ, 2019-12-30), rendered by TickMap's own map code. Top lane: messages per
second split into adds, cancels, replaces and trades. Middle: the busiest stocks. Bottom: the
selected stock's best bid (teal) and offer (red), trades in amber.*

## What it does

- **The whole day as a map.** Message rate over the session, with the open, the close and
  news spikes standing out, and a heatmap of the busiest stocks. Scroll to zoom from 18 hours
  to 50 nanoseconds; the time axis relabels itself from hours to nanoseconds.
- **Any order book at any instant.** Click a stock and a moment: every resting buy and sell
  order, level by level, with queue position, age and market participant. Rebuilt from
  keyframes in milliseconds.
- **Step through the feed.** Arrow keys move one message at a time, forwards or backwards;
  each message is decoded field by field with the order it acted on.
- **Network-capture mode.** Drop a pcap/pcapng recording of the live feed (MoldUDP64 over
  UDP): TickMap reports sequence gaps (lost packets and how many messages they carried),
  duplicates and microbursts, then builds the books from what actually arrived.

## Correct, and checked against an independent implementation

The order book is verified against [itch-book](https://pypi.org/project/itch-book/), an
independent C++ ITCH 5.0 feed handler, on the full NASDAQ day `12302019.NASDAQ_ITCH50.gz`:

```
$ python tools/verify_itchbook.py all 12302019.NASDAQ_ITCH50.gz --cli build/tickmap-cli
symbols with a BBO stream: itch-book 8,892, tickmap 8,892
bbo rows: itch-book 124,767,189, tickmap 124,767,189
MATCH: every best bid and offer agrees, for every symbol, after every message.
```

Every one of the 124,767,189 best bid/offer changes of the day (price, size and order count on
both sides) is identical, in the same order, for all 8,892 symbols. Over the day the book sees
0 unknown order references, 0 duplicate adds, 0 over-sized executions and 0 crossed books at
the close (peak: 1.92 million resting orders).

The test suite (`tickmap-test`, `tests/*.mjs`) also checks:

- **Storage round trip.** Raw ITCH → per-stock compact pages → replay reproduces every BBO
  row of every stock and lands every random seek on the right book, with 1 or 3 parallel
  shards. Verified on 315 MB of the real day (8,907 stocks, 9.2 M messages, 35,628 seeks) and
  on synthetic days.
- **Framing** under arbitrary chunking, down to 1-byte chunks.
- **The SharedArrayBuffer ring** between the workers: 96 MB through real threads with a
  deliberately slow consumer, byte-identical at every consumer.
- **Capture mode**: a capture with known drops and duplicates; the analyzer must find exactly
  those gaps and forward every surviving message once.
- **SIMD kernels**: the hand-written WebAssembly and x86-64 assembly against the C++ reference.
- **Prefetched batches**: the batched, prefetching book path gives exactly the per-message
  result (every BBO row), on synthetic days and on the real feed.

## Numbers

Laptop: Intel i7-1165G7 (4 cores, 12 MB L3), Windows 11, the full NASDAQ day of 2019-12-30.

| | |
|---|---|
| Day file | 3.5 GB gzip, 8.25 GB, 268,744,780 messages, 8,906 stocks |
| Native core (inflate on one thread; parse + full book on another) | 153 s (1.8 M msg/s) |
| itch-book on the same laptop, same job | 258 s |
| WebAssembly engine, one thread, Node 20 (inflate + parse + book + encode + pyramids) | 239 s (1.1 M msg/s); the browser runs 3 to 4 of them in parallel |
| Index on disk (all stocks' pages) | 2.30 GB, 3.6x smaller than the raw feed |
| Open AAPL (1.52 M messages from 2,833 pages, keyframes built) | 1.4 to 1.8 s |
| Jump to any moment of AAPL (restore keyframe + replay) | 3.6 ms average |
| Exact tile for a 1 ms window at the close (8,876 pages decoded) | about 0.2 s |
| Hand-written AVX2 pyramid kernel, cache-resident | 48 to 75 GB/s across runs (SSE2 intrinsics 35 to 38, GCC auto-vectorized loop 53 to 55) |

WebAssembly figures were measured with the same `tickmap.wasm` under Node; browser timings
depend on the browser. This laptop was short on free memory during the runs, so timings vary
by 10 to 30% between runs. A fair comparison with the published itch-book numbers needs the same
machine: it reports 17.3 M msg/s on a Ryzen 9 9950X3D with a 128 MB L3, against a 12 MB L3 here.

## How it works

```mermaid
flowchart LR
  F[day file .gz<br/>or pcap] -->|file.stream| R[reader worker<br/>DecompressionStream<br/>or MoldUDP64 decoder]
  R -->|SharedArrayBuffer ring<br/>Atomics| S0[shard 0<br/>C++/wasm engine]
  R --> S1[shard 1]
  R --> S2[shard N]
  S0 & S1 & S2 -->|sync access handles| O[(OPFS<br/>per-stock pages)]
  S0 & S1 & S2 -->|pyramids, stats, page index| M[main thread<br/>SIMD merge, zoom levels]
  M --> V[map: Canvas + WebGPU]
  O --> Q[query worker<br/>replay, keyframes,<br/>window tiles]
  Q --> V
```

The hard parts, in order:

1. **A file bigger than the tab.** The day is never loaded. `file.stream()` reads it in
   slices, the browser's native `DecompressionStream` inflates it, and everything happens in one
   pass. Chunk boundaries can fall anywhere, even inside a 2-byte length prefix; the framer
   reassembles split messages.
2. **The memory wall.** A tab cannot hold 8 GB, so the day is re-encoded into compact pages
   on the browser's private disk (OPFS), written straight from the workers through
   synchronous access handles. Only what the screen needs is ever read back.
3. **Jump to any nanosecond.** Like video keyframes: every 4,096 messages of a stock the
   replay engine snapshots its book. A jump restores the nearest snapshot and replays at most
   4,095 messages.
4. **Smooth zooming.** Like map tiles: message counts are precomputed per 1 s, 100 ms
   (per category) and 10 ms, then summed in pairs, level by level, by SIMD kernels. Each zoom
   level draws from the coarsest level that is still at least one bin per pixel. Below 10 ms
   per pixel the query worker decodes exactly the pages that overlap the view.
5. **Raw speed.** C++20 compiled to WebAssembly with SIMD128; one engine per core, all reading
   the same decompressed bytes from a SharedArrayBuffer ring and each owning the stocks with
   `locate % shards == shard`. Orders never cross stocks, so the shards share nothing and never
   lock. Shared memory needs cross-origin isolation: the dev server sends COOP/COEP, and on
   static hosts `coi-serviceworker.js` adds them. Without it, the same pipeline falls back to
   message ports with credit-based flow control.
6. **Millions of points.** The selected stock's full day (every BBO step, every order event)
   is uploaded to the GPU once; panning and zooming only rewrite a 64-byte uniform.
   Nanosecond timestamps do not fit a 32-bit float, so each is split into a high and a low
   float and subtracted from the view origin separately in the shader ("double-single").
   Canvas fallback when WebGPU is unavailable.
7. **Network capture.** pcap and pcapng (Ethernet with VLANs, Linux SLL, raw IP) → IPv4 →
   UDP → MoldUDP64. Sequence numbers are tracked per (destination, session) stream.

## Low-level details

- **Order book** (`core/book.hpp`). Per stock, two sorted vectors of `{key, level handle}`
  with the best price at the back; ask keys are bit-inverted so both sides share one
  comparator. Activity clusters at the touch, so a short scan from the back usually finds the
  level, with binary search for deep prices. Levels hold FIFO queues (intrusive linked lists),
  so queue position is exact. Pools with free lists: no allocation per message once warm.
- **Order index** (`OrderIndex`). ITCH order references grow almost monotonically and most
  orders die within milliseconds. Recent references live in a direct-mapped ring
  (`ref & mask`), so consecutive orders sit in consecutive slots and stay in cache. Orders
  that outlive the window move to a small hash map. Replacing a general hash table with this
  cut the time per message by about 40%.
- **Software prefetching** (`apply_batch`). Messages are framed in batches of 16; the batch
  first prefetches every order-index slot and stock book it will touch, then every order record
  and price level, then applies the messages strictly in order, so their cache misses overlap.
  About 10% on this laptop. Batches of 32 were slower: more outstanding misses than the core
  has line-fill buffers.
- **Compact log** (`core/log_codec.hpp`). Each stock's messages become records of 4 to 9
  bytes: varint time deltas, zigzag price and match-number deltas, and order references
  replaced by the order's ordinal within the stock ("the k-th add"). The pages are 4 KB with a
  64-byte header carrying the delta bases, so any page decodes on its own.
- **SIMD kernels.** The pyramid step `dst[i] = src[2i] + src[2i+1]` exists three ways:
  WebAssembly SIMD128 intrinsics in C++ (`core/simd.hpp`), hand-written WebAssembly text with
  `i8x16.shuffle` lane separation (`core/asm/kernels.wat`, assembled with binaryen and sharing
  the core module's memory), and hand-written x86-64 AVX2 assembly with `vphaddd` + `vpermq`
  and runtime CPU dispatch (`core/asm/halve_x86_64.S`, both calling conventions).
- **Synthetic day** (`core/gen.hpp`). A valid ITCH 5.0 day with a U-shaped intraday profile,
  opening and closing crosses with imbalance messages, news bursts and microbursts, for tests
  and the in-browser demo. It is generated, not market data.

## Run it

Online: <https://tickmap.mmose.me> (served with the COOP/COEP headers that enable shared memory). Mirror on
GitHub Pages: <https://mosesmmoisebidth.github.io/tickmap/> (there the first visit reloads once to turn on
cross-origin isolation through `coi-serviceworker.js`). Locally:

```
node web/dev-server.mjs        # http://localhost:8600 (sends the cross-origin isolation headers)
```

Open the page in Chrome, Edge, Brave or Firefox, then either drop a day file or press
*Generate a synthetic day* (no download needed). Real days are published by NASDAQ at
[emi.nasdaq.com/ITCH](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/), for example
`12302019.NASDAQ_ITCH50.gz`. Days you open are kept in the browser's private storage and
reopen instantly from the landing page.

Keys: scroll to zoom, drag to pan, click to move the cursor, ← → step messages (Shift: 100),
Enter zooms to 1 ms around the cursor, `/` searches stocks.

## Build and test

```
# native core, CLI and tests (CMake + a C++20 compiler; zlib is fetched if missing)
cmake -S . -B build -G Ninja -DTICKMAP_NATIVE=ON && cmake --build build
build/tickmap-test --synthetic                     # round trips, sharding, capture, kernels
build/tickmap-test 12302019.NASDAQ_ITCH50.gz 300   # the same on the first 300 MB of a real day
build/tickmap-cli stats 12302019.NASDAQ_ITCH50.gz  # counts, invariants, throughput
build/tickmap-cli make-capture demo.pcap && build/tickmap-cli capture demo.pcap

# WebAssembly (Emscripten), then the JS tests
bash scripts/build-wasm.sh
node tests/wasm_smoke.mjs && node tests/ring_test.mjs

# differential check against itch-book (pip install itch-book numpy)
python tools/verify_itchbook.py all 12302019.NASDAQ_ITCH50.gz --cli build/tickmap-cli
```

The prebuilt `web/build/*.wasm` is committed, so the web app runs without Emscripten.

## Repository

| path | |
|---|---|
| `core/itch.hpp`, `framer.hpp` | ITCH 5.0 wire format, streaming framer |
| `core/book.hpp`, `apply.hpp` | order books, order index, message application |
| `core/log_codec.hpp`, `engine.hpp` | compact per-stock pages, sharded one-pass ingest |
| `core/replay.hpp` | single-stock replay with keyframes |
| `core/pcap.hpp` | capture analyzer (pcap, pcapng, MoldUDP64) and capture generator |
| `core/simd.hpp`, `core/asm/` | SIMD kernels: C++ intrinsics, WebAssembly text, x86-64 AVX2 |
| `core/gen.hpp` | synthetic day generator |
| `core/wasm_api.cpp` | C ABI for WebAssembly |
| `web/` | the app: workers, ring, OPFS store, map, WebGPU lane, panels |
| `cli/`, `tests/`, `tools/` | native CLI, test suites, itch-book differential check |

## Limitations

- Replay of recorded data, not a live feed handler: no retransmission requests and no A/B
  feed arbitration in capture mode.
- The first open of a full day is bounded by gzip inflation, which is inherently sequential;
  reopening is instant.
- Administrative messages (MWCB, IPO quoting, participant positions and similar) are stored and
  shown raw rather than decoded field by field.

## License

MIT
