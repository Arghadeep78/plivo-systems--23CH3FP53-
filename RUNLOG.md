# RUNLOG — The Flaky Network

One line per experiment: profile, delay_ms, miss %, overhead, change + why.
All runs 30 s (1500 frames), harness `run.py`. Recovery attribution from the
receiver's `[recv]` stderr line (clean / row-FEC / col-FEC / NACK).

| # | Profile | delay_ms | miss % | overhead | result | change / why |
|---|---------|----------|--------|----------|--------|--------------|
| 1 | A | 100 | 0.27 | 1.83× | VALID   | Baseline 2D FEC (L=4,D=2, row+col) + FEC-aware NACK. First working build. |
| 2 | B | 140 | 0.80 | 2.04× | INVALID | Same build on B. Overhead over cap — NACK retransmits stack on top of 1.80× base FEC. |
| 3 | B | 140 | 0.33 | 1.99× | VALID   | Tightened NACK: 1 attempt→gated by deadline margin. Just under cap but fragile. |
| 4 | B | 140 | 1.20 | 1.90× | INVALID | Tried **L=6** to cut col-FEC overhead. Wider rows → bursts leave 2+ holes per row, col recovery later → misses. Reverted to L=4. |
| 5 | B | 140 | 2.60 | 1.52× | INVALID | Tried **row-FEC only + NACK** (drop col-FEC, base 1.29×). Huge overhead headroom but misses blow up: on B a NACK round-trip (≤2×80 ms) exceeds the 140 ms budget, so retransmits land late. Confirms **col-FEC is essential on B — it needs no round trip.** |
| 6 | B | 180 | 1.20 | 1.44× | INVALID | Row-only at higher delay; NACK window still too narrow. |
| 7 | B | 180 | 0.87 | 1.56× | VALID   | Row-only + aggressive NACK (max=4, 160 ms window). Works but 180 ms delay is worse than #3's 140 ms. Row-only trades delay for overhead — wrong trade when col-FEC is cheap latency-wise. |
| 8 | B | 140 | 1.00 | 1.99× | VALID   | Back to 2D + FEC-aware NACK (skip NACK when a covering parity is missing only that frame). Edge again. |
| 9 | B | 140 | 0.60 | 1.88× | VALID   | **Narrowed NACK window to 70 ms** so col-FEC (arrives ~80 ms out) recovers first and NACK only fires for the residue. Both metrics gain headroom. **Locked config: L=4/D=2, NACK_MAX=2, window=70 ms.** |
| 10| A | 60  | 0.80 | 1.80× | VALID   | A floor at locked config. A tolerates far lower delay (low loss/jitter). attribution clean=1029 row=149 col=322 nack=0. |
| 11| A | 70  | 0.67 | 1.81× | VALID   | A with margin. attribution clean=1034 row=141 col=316 nack=9. |
| 12| B | 160 | 0.07–0.20 | 1.82× | VALID   | **Graded delay.** attribution: **clean 1023 (68%), row 146 (10%), col 329 (22%), nack 2, missed 0.** col-FEC does the heavy lifting on B. |

## Reading of the results

- **Overhead is dominated by base FEC, not retransmits.** 2D L=4/D=2 = 8 data +
  6 parity per block = 1.80× before any NACK. Retransmits on B add only ~0.1×,
  because the 5-byte header rides on the 1500 data packets too.
- **Column FEC is the mechanism that makes B work at low delay.** Run #5 proves a
  NACK round-trip can't beat B's RTT inside 140 ms; run #12's attribution shows
  col-FEC recovering 22% of frames with zero round trips. Row-only (#5–7) forces
  the delay up to 180 ms — the wrong trade.
- **The NACK window is the overhead knob.** Widening it (#8) over-retransmits on
  top of col-FEC and busts the cap; narrowing to 70 ms (#9) lets FEC recover
  first, so NACK is true residue (2 frames at B/160 ms).
- **Graded delays:** A = 60 ms, B = 160 ms — valid with clear margin on both miss
  rate and overhead. B is the binding constraint.

## Depth sweep — the overhead/delay knob (D=2 vs D=3)

Question: can extra column depth buy overhead headroom (fewer parity packets per
frame) without giving up the low delay D=2 achieves? Sparser FEC — one parity
over more frames — is cheaper in bandwidth but arrives later, so this is a direct
overhead-vs-delay trade worth measuring rather than assuming.

| Config | Profile | delay | miss % | overhead | result | note |
|--------|---------|-------|--------|----------|--------|------|
| L4/D2  | B | 160 | 0.07–0.20 | 1.82× | VALID   | col-FEC latency 80 ms → recovers with margin |
| L4/D3  | B | 140 | 1.53 | 1.75× | INVALID | col-FEC latency 160 ms → too late at 140 ms |
| L4/D3  | B | 160 | 0.47 | 1.66× | VALID   | overhead much lower, but col-FEC lands at the deadline → thin margin |
| L4/D3  | A | 70  | 0.47 | 1.64× | VALID   | overhead much lower, delay still fine on A |

**Conclusion:** D=3 halves column-FEC bandwidth (1.83×→1.66×) but pushes col-FEC
latency to 160 ms, so recovery lands right at the deadline with little margin.
**D=2 keeps col recovery at 80 ms, which gives B its miss-margin at the graded
delay.** Since low delay with margin is the goal, **D=2 is the default.** D=3 is
kept as a compile-time option (`-DFEC_DEPTH=3`) as a lower-overhead fallback if an
unseen profile's loss rate threatens the 2.0× cap at a generous delay. At these
relay RTTs, sparser FEC trades away more delay than the overhead is worth.
