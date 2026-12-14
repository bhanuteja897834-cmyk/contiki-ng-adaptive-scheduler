# Adaptive Two-Hop DSME Scheduling

Research project implementing adaptive two-hop distributed scheduling using
IEEE 802.15.4 DSME in Contiki-NG.

## Platform
- Contiki-NG v5.2
- Cooja Network Simulator
- C / C++

## Project Structure
- adaptive-scheduler.c — Main scheduler implementation
- dsme/ — DSME MAC and openDSME source
- configs/ — Simulation configurations
- configs_3node/ — Three-node experiments
- configs_patched/ — Patched experiment configurations
- results_3node/ — Three-node results
- results_multiseed/ — Multi-seed results
- results_patched_validation/ — Validation results
- final_research_outputs/ — Research reports, metrics and figures

## Build

Baseline:
make TARGET=cooja DEFINES=TWO_HOP_ENABLED=0

Treatment:
make TARGET=cooja DEFINES=TWO_HOP_ENABLED=1

## Experiments

Evaluation seeds:
123456, 234567, 345678, 456789, 567890

See final_research_outputs/ for the research report, audit report,
statistical summaries and experimental figures.

## Third-Party Software

The vendored openDSME source retains its original license.
See dsme/openDSME/license.txt.
