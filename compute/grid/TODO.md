# grid TODO (temporary)

Compiled from our conversation. Delete when done.

## 1. Finish the port to the `Component` / `Group` structure

- [ ] Port `Simulation::initialize()` (load flow, phasor solve). It needs a per-group hook (e.g. `stamp_phasor`), or replace it (see section 6).
- [x] Rewire `python_bindings.cpp`, `performance_test.cpp` (`compare_perf.cpp` deleted, it compared the old and new solver).
- [x] Delete the stale `emt.cpp`, `components.cpp`, `compute_old.cpp`, `perf.data*`.
- [x] Fix `build_script.sh` / `build_python_binding.sh` / `build_sparse_suite.sh` for the new file layout.
- [ ] `compute_old.cpp` is gone: the old solver (with `initialize()`, `DenseLU`, phasor stamping) is in git history (`git show 587e051:compute/grid/compute.cpp`) when porting `initialize()`.
- [ ] Python bindings do not cover `FollowingInverter`, `Breaker`, `BreakerThreePhase` or `Simulation::initialize` yet.

## 2. Bugs and cleanup in the new code

- [ ] `emt.h`: `remove_id` validation (id out of range, already removed).
- [ ] `emt.h`: sign-compare warnings (lines in `build_matrix`, `step`, `Group::step`/`remove_id`).
- [ ] `emt.h`: check `Symbolic` before calling `klu_factor`.
- [ ] `emt.h`: delete copy and move of `Simulation` (raw KLU pointers).
- [ ] `emt.h`: KLU gets row-compressed arrays, so it solves the transpose. Fine while every stamp is symmetric; keep new stamps symmetric (document it).
- [ ] Add `#pragma once` / guards to `utils.h` and `exceptions.h`.
- [ ] `components_grid.h`: `-Wreorder` in `Bank`'s constructor.
- [ ] Decide on virtual functions on `Component` (now non-virtual) and keep it that way.
- [ ] `.gitignore`: `perf.data`, `perf.data.old`, `build/performance_test`, `build/compare_perf`.
- [ ] Update `LOGS.md` / `IMPROVEMENTS.md` (grid section) when items are finished.

## 3. Generators and governors

- [ ] Make the governor a constructor argument of `IdealGenerator` (currently always `SteamTurbine`).
- [ ] Replace the `dynamic_cast<SteamTurbine>` in `get/set_P_ref` with virtual `get_target` / `set_target`.
- [ ] `ConstantPower` governor (stator / synchronous condenser, with `P_set = 0` and large `H`).
- [ ] `Hydro` governor (water hammer, transient droop, step-size check through `min_time_constant()`); pumped hydro = negative `min_P`.

## 4. New components

- [ ] Constant-power load (lagged current injection, current limit, constant-impedance fallback at low voltage).
- [ ] Grid-following inverter: PLL (SRF-PLL with PI), P/Q to i_d/i_q, current limit, reactive-current priority in dips, held references (outer loop about 1-20 ms, PLL and current every step).
- [ ] Grid-forming inverter (generator without governor, small H).
- [ ] Battery storage: signed P, state-of-charge `Bank`, P-f droop term; finish the `FollowingInverter` draft (state init, `Vp` init, PI output, wrapper).
- [ ] Protection: voltage and frequency trip timers, reconnection delay.
- [ ] Breakers and faults (fixed sparsity pattern + `klu_refactor`, snubber, high-resistance ground for islands).
- [ ] Shunt capacitors and reactors.
- [ ] `ThreePhaseLine` (modal Bergeron: zero and positive sequence), optional lumped series R.
- [ ] Three-phase transformer: bank of three `Coupled` wired wye/delta first; T-model (ideal transformer + leakage + magnetising) once branch rows exist.
- [ ] Tidy the supervisory layer: plant controller, Policy/Supplier/Bank (slow periods, ramp limits, hysteresis).

## 5. Solver

- [ ] MNA branch rows (exact voltage sources, ideal switches, ideal transformers; see `IMPROVEMENTS.md`).
- [ ] Performance: ring buffers for lines in one contiguous pool (interleaved slots, compacted on matrix rebuild).
- [ ] Performance: `klu_refactor` when only values change; slot map from stamp to `Ax`.
- [ ] Benchmark again with `perf` after each change.

## 6. Initial state

- [ ] Pick one: precomputed snapshots (shipped demo scenarios), pre-roll with ramped sources, external load flow (e.g. pandapower), or a sparse/analytic `initialize()` (`klu_z_*`, Schur complement on the generator buses).

## 7. Decisions still open

- [ ] `f0`: now throws for anything but 60 Hz. Remove it from the params and bindings, or support a per-simulation nominal frequency.
- [ ] `Pu<Tag>` wrapper for per-unit values (generator, governors, inverter)? Convention: pu stays inside the machine, convert at the network boundary.
- [ ] Throttle periods per control layer (AVR/governor, dispatch, protection scan) as parameters.
