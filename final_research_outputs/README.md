# TaCFPext Research Artifact & Reproducibility Package

**Project:** IEEE 802.15.4 DSME TaCFPext Two-Hop Distributed Scheduling  
**Platform:** Contiki-NG v5.2 / Cooja Network Simulator  
**Root Repository:** `/home/bhanuteja/contiki-ng`  
**Application Directory:** `/home/bhanuteja/contiki-ng/examples/adaptive-scheduler`  

---

## 1. Directory Structure

This directory (`final_research_outputs/`) contains the complete set of audited research deliverables:

- **Documentation & Reports:**
  - `README.md`: This file; reproducibility instructions and artifact catalog.
  - `research_report.md`: Comprehensive academic research report with full methodology, results, and limitations.
  - `audit_report.md`: Formal verification audit reconciling all data sources, counting scopes, and checksums.
- **Tabular Data & Machine-Readable Summaries:**
  - `per_seed_comparison.csv`: Run-by-run verified metrics across all 15 simulation runs (5 seeds × 3 variants).
  - `summary_metrics.csv`: Aggregate means and sample standard deviations ($N=5$) for every metric.
  - `experiment_summary.json`: JSON summary linking metadata, seed hashes, evaluation parameters, and results.
- **Publication-Quality Figures (Vector SVG):**
  - `plot_residual_conflicts.svg`: Residual conflicts at destination Node 2 across seeds.
  - `plot_jains_fairness.svg`: Jain's allocation fairness index between Coordinators 1 and 3 across seeds.
  - `plot_delivered_packets.svg`: Delivered application packets within standard evaluation window.
  - `plot_allocations_deferrals_c3.svg`: Coordinator 3 allocation and deferral recovery.
  - `plot_control_transmissions.svg`: Network-wide total control send attempts across all 5 nodes.
  - `plot_aggregate_comparison.svg`: Multi-metric aggregate comparison across Baseline, Original Treatment, and Patched Treatment.

---

## 2. Firmware Checksums (SHA-256)

All binary artifacts and source checkpoints are preserved under `build/cooja/` and application root:

| Firmware Role | Binary Path | SHA-256 Checksum |
| :--- | :--- | :--- |
| **Baseline (`TWO_HOP=0`)** | `build/cooja/adaptive-scheduler-baseline.cooja` | `7f0a413ef1bfd85879a89b0f7046959a481800cf82064aca7081ca14afe1eaad` |
| **Original Treatment (`TWO_HOP=1`)** | `build/cooja/adaptive-scheduler-treatment.cooja` | `4b1d9d3a89b8e62d154c7a2ddc78e18cb64c141febe8ab83a6da091775905feb` |
| **Patched Treatment (`TWO_HOP=1`)** | `build/cooja/adaptive-scheduler-treatment-patched.cooja` | `ff797c5d15647e4bd2e878b4997080dc443ce5f95eac23824d15cf4cbce51a86` |
| **Active Source** | `adaptive-scheduler.c` | `f40ffab0a519b4eadc1481ee2d6a83a00cdeb5bb2a56299aae5386d6e2e5cb78` |
| **Pre-Patch Backup** | `adaptive-scheduler.c.pre-failed-allocation-fix` | `f24d497a119fce4fc7c2fff28b0a8e58d5dbe17e06aaaed88bb0df42cfc0fb97` |

---

## 3. How to Reproduce Compilation

To build each variant from clean source within `/home/bhanuteja/contiki-ng/examples/adaptive-scheduler`:

### A. Baseline (`TWO_HOP_ENABLED=0`)
```bash
make TARGET=cooja DEFINES=TWO_HOP_ENABLED=0
# Preserved output: build/cooja/adaptive-scheduler-baseline.cooja
```

### B. Patched Treatment (`TWO_HOP_ENABLED=1`)
```bash
make TARGET=cooja DEFINES=TWO_HOP_ENABLED=1
# Preserved output: build/cooja/adaptive-scheduler-treatment-patched.cooja
```

---

## 4. How to Reproduce Simulations

The five evaluation seeds are: `123456`, `234567`, `345678`, `456789`, `567890`.

Simulations run headlessly via Cooja Gradle runner with a strict 60-second simulated cutoff:
```bash
cd /home/bhanuteja/contiki-ng/tools/cooja
./gradlew --console=plain --no-watch-fs run --args="--no-gui --contiki=/home/bhanuteja/contiki-ng --logdir=/home/bhanuteja/contiki-ng/examples/adaptive-scheduler <config_path>"
```

Firmware selection in `.csc` files is executed dynamically via copy helper scripts:
- Baseline: `bash copy_baseline.sh`
- Original Treatment: `bash copy_treatment.sh`
- Patched Treatment: `bash copy_treatment_patched.sh`

Each helper script verifies the loaded binary via `sha256sum` prior to simulation execution.

---

## 5. Control Overhead Accounting Definitions

To avoid ambiguity, three distinct control transmission scopes are tracked:

1. **Coordinator-Only Control Attempts (`coord_ctrl_tx`):**
   Sum of `IntentTx` and `AllocationTx` printed in `SCHEDULER STATISTICS` by Coordinators 1 and 3 over completed Rounds 1–6. Excludes intermediate relay Node 2.
2. **Network-Wide Total Control Send Attempts over 60s (`net_ctrl_attempts_60s`):**
   Sum of all `[INTENT-TX]`, `[ALLOCATION-TX]`, and `[ALLOCATION-FWD]` events across all five nodes over the entire 60-second simulation run.
3. **Network-Wide Control Send Attempts in Rounds 1–6 (`net_ctrl_attempts_r6`):**
   Same as above, restricted to completed Rounds 1–6 ($T < 57.38\,\text{s}$).

*Note on Physical RF Power:* All control transmission counters track application/scheduler-level calls to `nullnet_send()`. In Contiki-NG, packets may be dropped at the CSMA MAC queue under heavy channel contention prior to RF radiation. Raw simulation logs cannot establish physical-layer confirmed RF radiation.
