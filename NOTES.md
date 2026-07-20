# NOTES.md — Design Notes

## Architecture Overview

```text
Harness Source → [sender: 47010] → relay (47001) → [receiver: 47002] → relay (47003) → [sender: 47004]
                                                                      → player (47020)
```

## Wire Protocol (3 packet types)

| Type | Size | Direction | Description |
|------|------|-----------|-------------|
| `PKT_DATA` (0x01) | 167 B | S→R | `[type][seq 4B BE][grp_id 1B][idx 1B][payload 160B]` |
| `PKT_FEC`  (0x02) | 166 B | S→R | `[type][base_seq 4B BE][gsz 1B][xor_payload 160B]` |
| `PKT_NACK` (0x03) |   5 B | R→S | `[type][missing_seq 4B BE]` |

## FEC Strategy — XOR Group-of-2

Every 2 DATA frames, the sender sends one FEC parity packet whose 160-byte
payload is the bitwise XOR of the 2 preceding payloads.

**Recovery math:**

```
FEC.xor      = p[i] ⊕ p[i+1]                 (sent by sender)
data_xor     = XOR of received DATA payloads (tracked by receiver)
missing      = FEC.xor ⊕ data_xor            (works when exactly 1 is missing)
```

**FEC coverage window:** The FEC packet for group `[i, i+1]` is sent immediately
after frame `i+1`. This halves recovery latency compared to a group-of-4. Parity
is available ~20ms after generation (plus transit time), easily beating tight
playout deadlines even under profile B's severe jitter.

## NACK Strategy (Gap-Based)

A NACK is sent ONLY when a "gap" is mathematically proven:
`highest_data_seq >= next_seq + 2`.

Because packets take at most one relay delay, receiving sequence N+2 guarantees
that sequence N was genuinely dropped in transit, not just delayed. This results
in zero false positives.

Retransmissions are rate-limited on the sender side to a strict 30ms cooldown
per frame to prevent duplicate NACKs from exploding the bandwidth budget.

## Bandwidth Budget

At 50 fps, 5% loss (worst of profile B), 3 max retransmissions per dropped frame:

| Traffic | B/s |
|---------|-----|
| DATA up | 167 × 50 = 8 350 |
| FEC  up | 166 × 25 = 4 150 |
| Rexmit up | 167 × 0.05 × 3 × 50 = 1 253 |
| NACK down | 5 × 0.05 × 3 × 50 = 38 |
| **Total** | **13 791** |
| Raw payload | 160 × 50 = 8 000 |
| **Overhead** | **1.72×** ✓ |

## Jitter Buffer & Delivery

**Jitter Buffer:** 4096 slots. At 50 fps for 30s = 1500 frames → no slot
wraparound. Statically allocated.

**Immediate delivery:** Frames are delivered to the player on port 47020
immediately upon arrival (via original DATA, FEC recovery, or NACK). We do not
artificially hold packets until their deadline. The player only cares about
first arrival time before `t0 + DELAY_MS + i×20ms`.

## Key Design Decisions

- **FEC group size = 2:** Costs more bandwidth (~25 parity packets/sec) but
  provides lightning-fast recovery for tight DELAY_MS constraints. Total overhead
  stays at 1.72x, safely below the 2.0x cap.
- **Gap-based NACK:** Avoids the fatal flaw of time-based NACKs, which fire
  needlessly when network jitter spikes, immediately causing bandwidth cap
  violations.
- **Non-blocking receiver socket:** Uses `select()` with a 1ms timeout so the
  NACK scan and delivery loop run continuously without stalling.
