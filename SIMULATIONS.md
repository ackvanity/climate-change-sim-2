# Simulations

Each simulation is a "project". Its **code** is the short lowercase name used for every project folder (`compute/<code>/`, `interface/<code>/`, `app/simulations/<code>/`, `public/wasm/<code>/`, `workpad/<code>/`). See `CLAUDE.md` for the separation rules and `LOGS.md` for progress.

## Overview

| Simulation                         | Code         | Stage                                                       |
| ---------------------------------- | ------------ | ----------------------------------------------------------- |
| Greenhouse Effect / Global Warming | `greenhouse` | Working end to end (precompute → WASM → UI)                 |
| Urban Heat (cell-grid heat model)  | `urban`      | Solver → WASM → UI wired; the run diverges (being debugged) |
| Electric Grid                      | `grid`       | Engine → WASM → UI wired (initial page, demo network)       |

## Code locations

| Code         | `compute/`                          | `interface/`                                | `app/simulations/`            | `workpad/`            |
| ------------ | ----------------------------------- | ------------------------------------------- | ----------------------------- | --------------------- |
| `greenhouse` | `compute/greenhouse/` (C++, Python) | `interface/greenhouse/` (WASM + TS binding) | `app/simulations/greenhouse/` | `workpad/greenhouse/` |
| `urban`      | `compute/urban/` (C++)              | `interface/urban/` (WASM + TS binding)      | `app/simulations/urban/`      | `workpad/urban/`      |
| `grid`       | `compute/grid/` (C++, header-only)  | `interface/grid/` (WASM + TS binding)       | `app/simulations/grid/`       | —                     |

## Key files

| Code         | File                                           | Role                                                                                                 |
| ------------ | ---------------------------------------------- | ---------------------------------------------------------------------------------------------------- |
| `greenhouse` | `compute/greenhouse/greenhouse.cpp`            | `Greenhouse` namespace: relaxes the radiative model on the CO₂ × CH₄ grid, writes `final_result.bin` |
| `greenhouse` | `compute/greenhouse/ckd.{h,cpp}`               | Correlated-k tables from HITRAN lines (`CKD` namespace)                                              |
| `greenhouse` | `compute/greenhouse/greenhouse.h`              | Interface of the model, for other simulations to include                                             |
| `greenhouse` | `compute/greenhouse/precompute.cpp`            | Original single-file version with `main` (to be replaced by a driver)                                |
| `greenhouse` | `compute/greenhouse/INTERFACE.md`              | Contract for `final_result.bin`                                                                      |
| `greenhouse` | `interface/greenhouse/src/greenhouse_wasm.cpp` | Decodes and bilinearly interpolates the table                                                        |
| `greenhouse` | `interface/greenhouse/greenhouse.ts`           | Typed binding, `GRID` = range of the table                                                           |
| `greenhouse` | `app/simulations/greenhouse/page.tsx`          | The simulation page                                                                                  |
| `urban`      | `compute/urban/compute.cpp`, `urban.h`         | `Urban::Simulation`: cell grid, per-material albedo/conduction/heat capacity, explicit time stepping |
| `urban`      | `compute/urban/precompute.cpp`                 | Builds `heat_transfer_rate.bin` (ground infrared gain vs T, CO₂, CH₄; atmosphere fixed)              |
| `urban`      | `interface/urban/`                             | `urban_wasm.cpp` (C ABI), `build.sh`, `urban.ts` binding, `README.md` (data contract)                |
| `urban`      | `app/simulations/urban/page.tsx`               | The page: sidebar utilities, grid editor, temperature map, history                                   |
| `grid`       | `compute/grid/emt.h`, `components_*.h`         | EMT engine (`Simulation`, KLU solve) and components (lines, generators, transformer, breaker, loads) |
| `grid`       | `interface/grid/`                              | `grid_wasm.cpp` (C ABI + demo network), `build.sh`, `grid.ts` binding, `README.md` (contract)        |
| `grid`       | `app/simulations/grid/page.tsx`                | The page: run controls, clickable one-line diagram, selected component's properties, history         |
