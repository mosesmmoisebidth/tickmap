"""Check TickMap's order book against itch-book, an independent C++ ITCH 5.0 book.

Both books must report the same best bid and offer (price, size and order count on each
side) after every message, for every stock, in the same order.

  # every symbol, full day: compares a per-symbol fingerprint of the whole BBO stream
  python tools/verify_itchbook.py all  FILE.gz --cli build/tickmap-cli

  # chosen symbols, row by row (prints the first mismatch if there is one)
  python tools/verify_itchbook.py rows FILE.gz --cli build/tickmap-cli --symbols AAPL,MSFT,TSLA

pip install itch-book numpy
"""
import argparse
import csv
import os
import subprocess
import sys
import tempfile
import time

import numpy as np

import itch_book as ib

M1, M2, GOLD = np.uint64(0xBF58476D1CE4E5B9), np.uint64(0x94D049BB133111EB), np.uint64(0x9E3779B97F4A7C15)


def mix64(x):
    x = x ^ (x >> np.uint64(30))
    x = x * M1
    x = x ^ (x >> np.uint64(27))
    x = x * M2
    return x ^ (x >> np.uint64(31))


def row_hash(idx, ts, bid_px, bid_sz, bid_ct, ask_px, ask_sz, ask_ct):
    """Same fingerprint as bbo_row_hash() in cli/main.cpp."""
    s32 = np.uint64(32)
    v = mix64(ts ^ (idx * GOLD))
    v = mix64(v ^ bid_px ^ (bid_sz << s32))
    v = mix64(v ^ ask_px ^ (ask_sz << s32))
    return mix64(v ^ bid_ct ^ (ask_ct << s32))


def itchbook_fingerprints(path):
    feed = ib.open(path, price_type="fixed")
    midnight = np.uint64(feed._midnight)
    rows = np.zeros(65536, dtype=np.uint64)
    hashes = np.zeros(65536, dtype=np.uint64)
    total = 0
    with np.errstate(over="ignore"):
        for batch in feed.batches(tables=("bbo",), rows=4_000_000):
            b = batch.bbo
            n = len(b["locate"])
            if n == 0:
                continue
            loc = b["locate"].astype(np.int64)
            ts = b["ts_event"].view(np.uint64) - midnight
            order = np.argsort(loc, kind="stable")  # running row index per symbol
            sl = loc[order]
            starts = np.r_[0, np.flatnonzero(np.diff(sl)) + 1]
            sizes = np.diff(np.r_[starts, n])
            within = np.arange(n) - np.repeat(starts, sizes)
            idx = np.empty(n, dtype=np.uint64)
            idx[order] = rows[sl] + within.astype(np.uint64)
            u = lambda c: b[c].astype(np.uint64)  # noqa: E731
            h = row_hash(idx, ts, u("bid_px"), u("bid_sz"), u("bid_ct"), u("ask_px"), u("ask_sz"), u("ask_ct"))
            np.add.at(hashes, loc, h)
            rows += np.bincount(loc, minlength=65536).astype(np.uint64)
            total += n
            print(f"\r  itch-book: {total / 1e6:,.1f} M bbo rows", end="", file=sys.stderr, flush=True)
    print(file=sys.stderr)
    return rows, hashes, feed.stats


def cmd_all(args):
    t0 = time.time()
    print("itch-book: replaying the day...", file=sys.stderr)
    ref_rows, ref_hash, stats = itchbook_fingerprints(args.file)
    t1 = time.time()
    print(f"  {t1 - t0:.0f} s, {stats['messages']:,} messages", file=sys.stderr)
    print("tickmap: replaying the day...", file=sys.stderr)
    out = os.path.join(tempfile.mkdtemp(), "hashes.csv")
    subprocess.run([args.cli, "bbo-hash", args.file, "--out", out], check=True)
    t2 = time.time()
    mine = {}
    with open(out, newline="") as f:
        for r in csv.DictReader(f):
            mine[int(r["locate"])] = (int(r["rows"]), int(r["hash"], 16), r["symbol"])
    bad = []
    for loc in np.flatnonzero(ref_rows | np.array([1 if i in mine else 0 for i in range(65536)], dtype=np.uint64)):
        loc = int(loc)
        a = (int(ref_rows[loc]), int(ref_hash[loc]))
        b = mine.get(loc, (0, 0, "?"))[:2]
        if a != b:
            bad.append((loc, mine.get(loc, (0, 0, "?"))[2], a, b))
    symbols = len([1 for x in ref_rows if x])
    print(f"\nsymbols with a BBO stream: itch-book {symbols:,}, tickmap {len(mine):,}")
    print(f"bbo rows: itch-book {int(ref_rows.sum()):,}, tickmap {sum(v[0] for v in mine.values()):,}")
    print(f"time: itch-book {t1 - t0:.0f} s, tickmap {t2 - t1:.0f} s")
    if bad:
        print(f"MISMATCH on {len(bad)} symbols, first ones:")
        for loc, sym, a, b in bad[:10]:
            print(f"  locate {loc} {sym}: itch-book rows={a[0]} hash={a[1]:016x}  tickmap rows={b[0]} hash={b[1]:016x}")
        return 1
    print("MATCH: every best bid and offer agrees, for every symbol, after every message.")
    return 0


def cmd_rows(args):
    syms = tuple(s.strip().upper() for s in args.symbols.split(",") if s.strip())
    feed = ib.open(args.file, price_type="fixed")
    midnight = np.uint64(feed._midnight)
    cols = ("locate", "bid_px", "bid_sz", "bid_ct", "ask_px", "ask_sz", "ask_ct")
    ref = {c: [] for c in ("ts",) + cols}
    for batch in feed.batches(tables=("bbo",), rows=2_000_000, symbols=syms):
        b = batch.bbo
        ref["ts"].append(b["ts_event"].view(np.uint64) - midnight)
        for c in cols:
            ref[c].append(b[c].astype(np.uint64))
    ref = {k: np.concatenate(v) if v else np.zeros(0, np.uint64) for k, v in ref.items()}
    out = os.path.join(tempfile.mkdtemp(), "bbo.csv")
    subprocess.run([args.cli, "bbo", args.file, "--symbols", ",".join(syms), "--out", out], check=True)
    mine = np.loadtxt(out, delimiter=",", skiprows=1, usecols=(1, 2, 4, 5, 6, 7, 8, 9), dtype=np.uint64, ndmin=2)
    keys = ("ts",) + cols
    print(f"rows: itch-book {len(ref['ts']):,}, tickmap {len(mine):,}")
    n = min(len(ref["ts"]), len(mine))
    for j, k in enumerate(keys):
        diff = np.flatnonzero(ref[k][:n] != mine[:n, j])
        if len(diff):
            i = int(diff[0])
            print(f"first mismatch at row {i} in column {k}:")
            print("  itch-book:", {kk: int(ref[kk][i]) for kk in keys})
            print("  tickmap  :", {kk: int(mine[i, jj]) for jj, kk in enumerate(keys)})
            return 1
    if len(ref["ts"]) != len(mine):
        print("row counts differ")
        return 1
    print(f"MATCH: {n:,} best bid/offer rows identical for {', '.join(syms)}.")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("mode", choices=("all", "rows"))
    p.add_argument("file")
    p.add_argument("--cli", default=os.path.join("build", "tickmap-cli"))
    p.add_argument("--symbols", default="AAPL,MSFT,AMZN,TSLA,QQQ,SPY,NVDA,AMD,FB,GOOGL")
    args = p.parse_args()
    args.cli = os.path.abspath(args.cli)
    sys.exit(cmd_all(args) if args.mode == "all" else cmd_rows(args))


if __name__ == "__main__":
    main()
