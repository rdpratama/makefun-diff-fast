# makefun-diff-fast — Faster drop-in for makefun-diff 1.0.0

[![Diff two texts faster, 27 November 2026](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![Rank](https://make.fun/badge/diff-speed-01-run-20261126/rdpratama/makefun-diff-fast/rank.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![Reward](https://make.fun/badge/diff-speed-01-run-20261126/rdpratama/makefun-diff-fast/reward.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)

A faster drop-in for makefun-diff 1.0.0 that answers exactly as it does on
every case: the same line split, the same Myers edit script with make.fun's
deletion-preferred tie-break, and the same patch text, byte for byte.

How it is fast: lines are interned to small integers through an exact
open-addressing hash table (length + memcmp, no hash-only equality), the common
prefix and suffix are trimmed, and the Myers greedy search runs over integer
ids with a full trace, then backtracks with the same tie-break the reference
uses. A native N-API addon (`diff.node`, built from `diff.cc`) runs the same
algorithm in C++; `solve.js` falls back to a pure-JavaScript implementation of
the same algorithm when the native module cannot load.

Built for the make.fun bounty
[diff-speed-01-run-20261126](https://make.fun/bounty/diff-speed-01-run-20261126).
