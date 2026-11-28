# Diff-Speed v9 — native N-API port of the anchor-split Myers solver

[![make.fun](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![rank](https://make.fun/badge/diff-speed-01-run-20261126/albertod12-ops/diff-speed-01-v9/rank.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![reward](https://make.fun/badge/diff-speed-01-run-20261126/albertod12-ops/diff-speed-01-v9/reward.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)

A faster drop-in for makefun-diff 1.0.0: the same patch, byte for byte, in
less CPU time. v9 ports the v6/v7 solver (anchor split GAP 750 + V-array
Myers + reference patch builder) to a native Node-API addon (`solve.node`),
so the hot work runs compiled with no WASM tier-up, no per-case string
crossing the boundary, and the whole input file memory-mapped once.

## How it works

- **Anchor split (GAP 750).** Cut points are lines occurring exactly once
  in each middle text, inside a run of three consecutive matching lines,
  in the same order in both texts: the earliest longest increasing
  subsequence of their new positions. Points are spread ~750 old lines
  apart, none within 375 lines of either end of the middle, and at least
  two must qualify or there is no cut at all.
- **Patience-LIS anchors.** The chain is found by two patience passes
  instead of a sort, a rank map and a Fenwick tree: a forward pass keeps,
  for each length, the smallest possible last new position, and a backward
  pass the largest possible first one; a point lies on an earliest longest
  chain exactly when the two lengths add up to the chain length.
- **Each piece** runs the reference's own search rule (furthest into the
  old text wins, deletion wins ties, no edge pruning) over the whole
  piece, untrimmed, with V rows kept in one flat store shared by every
  piece.
- **Native core (`solve.node`, 51,432 bytes, N-API 8).** Tokenize (SWAR
  newline scan), intern (open-addressing table, identities always decided
  by byte equality), anchors, flat-V Myers and the patch builder all run
  in C++ over a fixed 128 MB bump arena — no per-call allocation on the
  hot path, no exceptions, no RTTI, plain x86-64 baseline (no AVX, no
  `-march=native`). `runAllFile` memory-maps `cases.json`, solves, and
  writes `answers.json` directly, so no input or output string ever
  crosses into JS. The addon needs only libc.so.6 with GLIBC <= 2.33,
  which the grader's Debian bookworm (glibc 2.36) satisfies.
- **Driver (`main.ts`).** Reads the case file and writes the answers
  through the addon. It never removes the output directory itself
  (write-only). If the addon cannot load, `solve.js` answers in plain JS
  instead (same answers, slower), so no input is ever refused for its
  shape. `solve.cc` ships alongside so the binary is reproducible from
  authored source (`native/build.sh`).

## What it is not

- No chunk-based anchors: the v8 chunk rebuild diverged 1/1,226 in
  equivalence testing (moved-block traps are inherent to chunk ranges),
  so v9 keeps the line anchors that v6/v7 proved correct.
- No run collapsing: runs of identical lines are only ~1.2–1.7% of a
  case, so collapsing them saves almost nothing and risks the tie-break.
- No smaller anchor gap: GAP 500 diverged 1/1,012 and GAP 350 1/1,278 in
  equivalence testing — a flip in any scored case fails the whole entry.
- No `-march=x86-64-v3`: measured A/B interleaved, AVX2 was within 2%
  of the plain baseline, so the entry keeps the widest CPU baseline.

## Validation

- Official kit scorer: passed 1, 4/4 cases.
- Equivalence vs the oracle: 300 sets / 1,226 cases / 0 divergences.
- Practice 4/4 MATCH byte-for-byte; answers byte-identical to v5/v6/v7
  (sha `2009ac33…`); main.ts twice byte-identical.
- Bind-mount grader simulation: rc 0, clean unmount (the driver never
  removes the output directory itself).
- Fresh-process end-to-end (local): v9 net 74.9 ms vs v7 net 207.8 ms
  (clean run; a second, contended run gave 92.3 ms vs 212.5 ms), server
  estimate ~178,000–219,000 µs vs v5's live 1,070,000 µs and v7's
  ~448,000–504,000 µs. The estimate is not a server score — the server's
  own number only comes from the dev grade after a submit. The <5,000 µs
  target was not reached: the measured honest floor on this VM is ~75 ms
  of local net CPU (read + solve + write), and no honest implementation
  of this input can get near 2.1 ms. v9 is still the fastest correct
  entry built in this lane.
