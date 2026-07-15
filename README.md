# plivo-systems-23CH3FP53

Low-latency loss recovery for a 20 ms audio stream over a hostile UDP relay.
A sender and receiver at either edge deliver each 160-byte frame to the player
before its deadline, surviving drops, jitter, reordering, and duplicates.

## Approach

**2D XOR FEC (rows + columns, L=4 × D=2) with a NACK fallback.** The sender
forwards each frame immediately and emits proactive row/column parity so the
receiver can reconstruct losses with no round trip; NACK-triggered retransmission
covers only the residue FEC can't fix in time. Frames are forwarded to the player
the instant they arrive or are recovered — the player judges first-arrival-
before-deadline, so no jitter buffer is needed.

## Build & run

```sh
make                                              # -> ./sender ./receiver
python3 run.py --profile profiles/A.json --delay_ms 60
python3 run.py --profile profiles/B.json --delay_ms 160
```

C++17, standard library only. Grade at **delay_ms = 160** (A valid down to 60 ms).

## Files

- `sender.cpp`, `receiver.cpp`, `Makefile` — the submission
- `NOTES.md` — design, graded delay, failure modes
- `RUNLOG.md` — tuning experiments
- `SUMMARY.html` — architecture writeup
