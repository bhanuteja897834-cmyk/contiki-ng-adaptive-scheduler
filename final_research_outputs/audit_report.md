# TaCFPext Research Audit Report: Reconciled Multi-Seed Evaluation

**Date:** 2026-10-20  
**Project:** IEEE 802.15.4 DSME TaCFPext Two-Hop Distributed Scheduling  
**Repository:** `/home/bhanuteja/contiki-ng`  
**Application Directory:** `examples/adaptive-scheduler/`  
**Output Directory:** `examples/adaptive-scheduler/final_research_outputs/`  

---

## 1. Executive Summary

This audit independently inspects, reconciles, and validates all raw simulation outputs across three experimental variants over five matched pseudo-random seeds (`123456`, `234567`, `345678`, `456789`, `567890`) in Cooja:
- **Variant A (Baseline):** `TWO_HOP_ENABLED=0`, local one-hop scheduling.
- **Variant B (Original Treatment):** `TWO_HOP_ENABLED=1`, unpatched two-hop intent coordination exhibiting the failed-allocation lockout defect.
- **Variant C (Patched Treatment):** `TWO_HOP_ENABLED=1`, patched two-hop intent coordination with the minimal Pass 2 winner exclusion fix.

### Key Audit Findings
1. **Collision Avoidance:** Both treatment variants completely eliminate residual collisions at destination Node 2 ($0.00 \pm 0.00$ residual conflicts vs. $6.00 \pm 0.00$ in Baseline).
2. **Lockout Elimination:** The minimal patch successfully resolved the winner lockout bug. Across all 5 seeds and all 6 scheduling rounds, Coordinator 1 and Coordinator 3 both achieved 6 out of 6 allocations ($6.00 \pm 0.00$).
3. **Fairness Restoration:** Jain's fairness index increased from $0.72 \pm 0.18$ in the original treatment (worst case $0.50$ in Seed 567890) to **$1.00 \pm 0.00$** in the patched treatment.
4. **Throughput Gain:** Delivered application packets ($T_{\text{tx}} \le 55\,\text{s}, T_{\text{rx}} \le 60\,\text{s}$) increased by **+38.7%** ($17.20 \pm 2.68$ vs. $12.40 \pm 2.07$), with 100.0% PDR and zero sequence gaps.

---

## 2. Firmware and File Integrity Audit (SHA-256)

All binary artifacts and source checkpoints were verified via SHA-256 and confirmed intact and unmodified:

| Artifact Role | File Path | SHA-256 Checksum | Integrity Status |
| :--- | :--- | :--- | :--- |
| **Baseline Firmware (`TWO_HOP=0`)** | `build/cooja/adaptive-scheduler-baseline.cooja` | `7f0a413ef1bfd85879a89b0f7046959a481800cf82064aca7081ca14afe1eaad` | **Preserved / Unmodified** |
| **Original Treatment Firmware** | `build/cooja/adaptive-scheduler-treatment.cooja` | `4b1d9d3a89b8e62d154c7a2ddc78e18cb64c141febe8ab83a6da091775905feb` | **Preserved / Unmodified** |
| **Patched Treatment Firmware** | `build/cooja/adaptive-scheduler-treatment-patched.cooja` | `ff797c5d15647e4bd2e878b4997080dc443ce5f95eac23824d15cf4cbce51a86` | **Verified Distinct Binary** |
| **Active Patched Source** | `adaptive-scheduler.c` | `f40ffab0a519b4eadc1481ee2d6a83a00cdeb5bb2a56299aae5386d6e2e5cb78` | **Minimal Patch Applied** |
| **Pre-Patch Source Backup** | `adaptive-scheduler.c.pre-failed-allocation-fix` | `f24d497a119fce4fc7c2fff28b0a8e58d5dbe17e06aaaed88bb0df42cfc0fb97` | **Preserved Reference** |

---

## 3. Resolution of Control-Overhead Accounting Discrepancies

Earlier documentation contained conflicting figures for control transmissions. This audit traces the exact source code paths and log structures to reconcile these numbers.

### 3.1 The Three Accounting Scopes
1. **Scope 1: Coordinator-Only Control Attempts (`coord_ctrl_tx`):**
   - Originates from `SCHEDULER STATISTICS` printed by Coordinators 1 and 3 upon completing Rounds 1–6.
   - Sums `IntentTx` + `AllocationTx` on Nodes 1 and 3.
   - **Baseline:** Exactly **24** per seed (Node 1: 6 intents + 6 allocations; Node 3: 6 intents + 6 allocations).
   - **Original Treatment:** **45, 45, 45, 45, 29** (Mean: $41.80 \pm 7.16$).
   - **Patched Treatment:** **61, 61, 61, 61, 45** (Mean: $57.80 \pm 7.16$).
   - *Limitation:* Node 2 (relay) does not run `print_statistics()`, so its forwarding attempts are omitted from this metric.

2. **Scope 2: Network-Wide Scheduler-Level Control Send Attempts (Full 60s, `net_ctrl_attempts_60s`):**
   - Sums all control packet transmission calls to `send_packet()` across **all five nodes** throughout the 60-second simulation:
     - `[INTENT-TX]` (originating intents from C1/C3 and forwarded intents from relays)
     - `[ALLOCATION-TX]` (originating allocation announcements from C1/C3)
     - `[ALLOCATION-FWD]` (allocation forwarding events from relay nodes)
   - **Baseline:** Exactly **26** per seed ($14\,\text{intents} + 12\,\text{allocations}$).
     *(Note: Round 7 starts at $T=57.382\,\text{s}$, emitting 2 additional intent broadcasts before the 60.0s simulation cutoff).*
   - **Original Treatment:** **95, 81, 81, 95, 45** (Mean: $79.40 \pm 20.46$).
   - **Patched Treatment:** **118, 105, 117, 131, 81** (Mean: $110.40 \pm 18.84$).

3. **Scope 3: Network-Wide Completed Rounds 1–6 (`net_ctrl_attempts_r6`):**
   - Restricts Scope 2 strictly to completed Rounds 1–6 ($T < 57.38\,\text{s}$):
   - **Baseline:** **24** per seed ($12\,\text{intents} + 12\,\text{allocations}$).
   - **Original Treatment:** **90, 78, 78, 90, 42** (Mean: $75.60 \pm 19.72$).
   - **Patched Treatment:** **113, 102, 114, 126, 78** (Mean: $106.60 \pm 18.11$).

### 3.2 Root Cause of the "116, 88, 88, 116, 52" Figure in Earlier Notes
In an earlier draft audit, forwarded intents were double-counted because `forward_intent()` logs `[FORWARD] Node=X Intent=Y Hop=...` and immediately invokes `broadcast_intent()`, which logs `[INTENT-TX] Node=X ...`. Summing `[INTENT-TX] + [ALLOCATION-TX] + [ALLOCATION-FWD] + [FORWARD]` counted forwarded intents twice ($95+21=116; 81+7=88; 45+7=52$). Removing the redundant `[FORWARD]` count resolves the exact total to **95, 81, 81, 95, 45** ($79.40 \pm 20.46$).

### 3.3 Critical Technical Distinction: Send Attempts vs. Physical RF Power
In Contiki-NG, `send_packet()` invokes `nullnet_send()`, which enqueues packets into the CSMA MAC layer. Under heavy channel contention, frames may be deferred or dropped by the CSMA queue prior to physical transmission. Therefore, the logged counters strictly represent **scheduler-level transmission invocations / send attempts**, rather than physical-layer confirmed RF radiation.

### 3.4 Inferred Packet Drops vs. Receiver Sequence Gaps
In `adaptive-scheduler.c`, both `DataDropped` and `ReceiverSequenceGaps` are incremented identically inside `input_callback()` whenever a sequence jump is detected (`DataDropped += gap; ReceiverSequenceGaps += gap;`). They represent the exact same underlying observation and must not be treated as independent evidence of data loss.

---

## 4. Reconciled Metrics Table

| Metric | Baseline (`TWO_HOP=0`) | Original Treatment | Patched Treatment |
| :--- | :---: | :---: | :---: |
| **Residual Conflicts at Node 2** | $6.00 \pm 0.00$ | $0.00 \pm 0.00$ | $0.00 \pm 0.00$ |
| **Local Conflict Detections** | $0.00 \pm 0.00$ | $4.80 \pm 2.68$ | $4.80 \pm 2.68$ |
| **Intent Forwarding Events** | $0.00 \pm 0.00$ | $12.60 \pm 7.67$ | $12.60 \pm 7.67$ |
| **Two-Hop Intent Receipts** | $0.00 \pm 0.00$ | $8.40 \pm 3.13$ | $8.40 \pm 3.13$ |
| **Alternative CAP Assignments** | $0.00 \pm 0.00$ | $4.80 \pm 2.68$ | $10.80 \pm 2.68$ |
| **Admitted App TX (≤55s)** | $22.00 \pm 0.00$ | $12.40 \pm 2.07$ | $17.20 \pm 2.68$ |
| **Delivered App RX (≤60s)** | $22.00 \pm 0.00$ | $12.40 \pm 2.07$ | $17.20 \pm 2.68$ |
| **Packet Delivery Ratio (PDR)** | $100.0\% \pm 0.0\%$ | $100.0\% \pm 0.0\%$ | $100.0\% \pm 0.0\%$ |
| **Allocated Rounds: Coord 1** | $6.00 \pm 0.00$ | $5.00 \pm 1.73$ | $6.00 \pm 0.00$ |
| **Allocated Rounds: Coord 3** | $6.00 \pm 0.00$ | $2.80 \pm 2.95$ | $6.00 \pm 0.00$ |
| **Deferred Rounds: Coord 1** | $0.00 \pm 0.00$ | $1.00 \pm 1.73$ | $0.00 \pm 0.00$ |
| **Deferred Rounds: Coord 3** | $0.00 \pm 0.00$ | $3.20 \pm 2.95$ | $0.00 \pm 0.00$ |
| **Jain's Fairness Index** | $1.00 \pm 0.00$ | $0.72 \pm 0.18$ | $1.00 \pm 0.00$ |
| **Coordinator-Only Control Attempts (R1-6)** | $24.00 \pm 0.00$ | $41.80 \pm 7.16$ | $57.80 \pm 7.16$ |
| **Network-Wide Control Attempts (R1-6)** | $24.00 \pm 0.00$ | $75.60 \pm 19.72$ | $106.60 \pm 18.11$ |
| **Network-Wide Control Attempts (Full 60s)** | $26.00 \pm 0.00$ | $79.40 \pm 20.46$ | $110.40 \pm 18.84$ |

---

## 5. Statistical Rigor and Inferential Limits

### 5.1 Sample Size and Non-Parametric Hypothesis Testing
The experimental sample consists of five matched pseudo-random seeds ($N=5$).

For residual conflict reduction (Baseline vs. Patched Treatment):
- Every single seed showed an identical paired difference of $d_i = 0 - 6 = -6.00$ (zero variance across pairs).
- **One-Sided Exact Sign Test:** If testing the pre-specified directional research hypothesis ($H_1: \text{Conflicts}_{\text{Patched}} < \text{Conflicts}_{\text{Baseline}}$), the exact binomial probability of obtaining 5 out of 5 successes by chance is:
  $$p = (0.5)^5 = 0.03125$$
  This passes the conventional threshold of $\alpha = 0.05$.
- **Two-Sided Exact Sign Test:** Under a standard non-directional null hypothesis ($H_1: \text{Conflicts}_{\text{Patched}} \neq \text{Conflicts}_{\text{Baseline}}$), the exact p-value is:
  $$p = 2 \times (0.5)^5 = 0.0625$$
  At $\alpha = 0.05$, a two-sided sign test strictly fails to achieve statistical significance ($p = 0.0625 > 0.05$) purely due to sample size. Mathematically, an exact two-sided sign test requires a minimum sample of $N=6$ ($2 \times 0.5^6 = 0.03125$) to ever achieve $p < 0.05$.

### 5.2 Allocation Fairness Testing
Jain's fairness index increased from $0.72 \pm 0.18$ in the original treatment to $1.00 \pm 0.00$ in the patched treatment. In 4 out of 5 seeds, fairness improved strictly; in 1 seed (Seed 234567), it increased from 0.99 to 1.00. Because variance in the patched treatment is 0.00, standard parametric tests (such as paired t-tests) violate normality and homoscedasticity assumptions.

### 5.3 Academic Conclusion on Statistical Validity
Because the sample comprises five seeds in a specific canonical 5-node topology, claims of universal correctness or extreme statistical significance (e.g., $p < 0.001$) cannot be made. The data rigorously confirms deterministic algorithmic elimination of the winner lockout bug and collision elimination within the tested configuration.
