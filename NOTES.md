# NOTES

### Design

1. The sender wraps each 160-byte frame in a DATA packet and forwards it
   immediately, then emits proactive **2D XOR FEC** — row parity over 4
   consecutive frames and column parity over frames spaced 4 apart, in 8-frame
   (L=4×D=2) blocks — so the receiver reconstructs losses with no round trip.
2. The receiver forwards every frame to the player the instant it arrives or is
   recovered; the player judges only first-arrival-before-deadline, so early
   delivery is never penalized and no jitter buffer is needed.
3. It runs an iterative row/column XOR decode and uses **NACK-triggered
   retransmission only as a fallback** for the residue FEC cannot fix in time.
4. NACKs are suppressed whenever a covering parity packet could still recover the
   frame on its own and only fire inside a 70 ms pre-deadline window, so
   retransmissions stay a small fraction of bandwidth.
5. Both profiles are valid — A at 60 ms and B (the binding profile) at 160 ms —
   with the recovery split at B/160 ms about 68% clean, 10% row-FEC, 22% col-FEC,
   and NACK/miss near zero, and overhead at 1.82× (cap 2.0×).

### Grade at

6. **delay_ms = 160** — the lowest delay at which B is valid with clear margin on
   both miss rate and overhead, which carries over to unseen profiles with wider
   jitter or longer bursts.

### What breaks it

7. Loss bursts longer than the row width that also knock out 2+ members of the
   same column defeat XOR recovery, since column parity fixes exactly one hole
   per column regardless of depth.
8. That leaves only NACK, which on a high-RTT profile cannot complete inside a
   tight delay budget.
9. Correlated loss of a frame together with its own row-parity packet also breaks
   recovery, because the two are sent back-to-back and one burst can catch both.
