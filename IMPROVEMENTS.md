# List of improvements to existing projects

Ideas and known issues, sorted per simulation. Each entry says what is wrong or missing, why it matters, and a possible
approach.

## greenhouse

## urban

### Model atmospheric warming (the city cannot warm its own air)

The air above every cell is a fixed `T_ATMOSPHERE` = 281.7 K (`compute/urban/urban.h`), the same everywhere, by day and by
night. The sensible-heat term `k_surface * (T_ATMOSPHERE - T)` always pulls the ground towards that constant.

Consequences:

- Only a **surface** heat island is simulated. The canopy-layer (air) heat island, where the city heats the air above it and
  that warm air keeps the surroundings warm, is missing; this is the effect usually meant by "urban heat island".
- The **night-time** heat island is far too weak (asphalt about 2 K warmer than grass at dawn; real cities 5–10 K), because
  nothing traps the heat the city stored by day. Street-canyon geometry (lower sky-view factor, trapped infrared, extra
  absorption of sunlight) and anthropogenic heat are also absent.
- The air has no daily cycle, so the sensible flux is too strong at noon and has the wrong size at night.
- **Greenhouse gases barely matter**: CO₂ 420 → 800 ppm warms the ground only about 0.17 K (the greenhouse page shows about
  2 K), since only the direct change in downwelling infrared (+3.5 W/m²) reaches the surface; the air itself never warms.

Possible approach:

1. Give each cell (or a coarser grid) an air temperature `T_air` with its own heat capacity (a mixed layer of a few hundred
   metres, `rho c_p h`).
2. Couple it to the ground through the existing `k_surface` term (equal and opposite flux), to its neighbours by lateral
   mixing / advection (a wind vector would make the heat plume drift downwind), and to a background temperature by
   relaxation (exchange with the free atmosphere).
3. Let the background temperature follow the greenhouse table (`public/data/greenhouse/final_result.bin`, first slab) for
   the current CO₂ and CH₄, so the gas sliders warm the air as well as the ground, and give it a daily cycle.
4. Optional, for the night-time heat island: a sky-view factor per material (buildings) that reduces the infrared loss.

Keep the explicit stability limit in mind: the air layer adds a fast mode if its heat capacity is small.

### Semi-implicit heat losses (larger, more accurate time steps)

`update()` in `compute/urban/compute.cpp` is fully explicit: the heat lost to the air (`k_surface`), the infrared emission
(table slope) and the lateral conduction are all evaluated at the temperature at the start of the step. This sets both
the stability limit and most of the time-step error.

- **Stability**: mixed maps oscillate at dt = 3600 s and blow up at 4320–5400 s (a thin grass cell next to water or
  forest is the weakest case). The page used 100 s and now uses 1200 s (`TIME_STEP_S`), which is safe (`workpad/urban/dt-sweep/`).
- **Accuracy**: the surface responds a step late and overshoots, so daily swings come out too large (about 0.35 K per
  extra 1000 s of dt for pavement; 0.45 K at 1200 s).
- **Sunlight averaging alone does not fix it**: using the exact mean sunlight over [t, t + dt] instead of the value at t
  cut the error about 3× for forest and water but made grass and mixed maps worse (rms 0.12 → 0.20 K at 1200 s), because
  the early sunlight was partly cancelling the late response (`workpad/urban/dt-light/`).

Possible approach:

1. Linearize the losses around the current temperature: per cell, `G = k_surface + dIR/dT + sum of the four k_lateral`
   (the infrared slope comes from the heat-transfer table; for evapotranspiring cells include the Priestley–Taylor factor).
2. Solve for the new temperature with the cell's own losses taken at the end of the step:
   `T_new = T + (F(T) * dt) / (C + G * dt)`, i.e. divide by `C/dt + G` instead of `C/dt` (neighbors still enter at their
   old temperatures, which keeps it a single pass).
3. Then switch the sunlight to the step average, which should now reduce the error instead of increasing it.
4. Re-run both workpad sweeps to find the new stable and accurate dt, then raise `TIME_STEP_S` in
   `interface/urban/urban.ts` (fewer steps per simulated hour, so higher speeds on large grids and phones).

## grid

### Serialization: raw pointers and unregistered types (deferred)

`compute/grid/serialization.h` saves a whole `Simulation` (and subclasses) to JSON and restores it exactly (tested
2026-11-29: bit-identical voltages for 20 000 steps after a reload, see `LOGS.md`). Raw pointers are not serialized;
the codec rejects a raw-pointer field at compile time. Where they occur today:

- `GroupBase::simulation`: not stored; `Simulation::serial_after_decode` sets it again. Handled.
- `Handle<C>::simulation` (`emt.h`, used as the Python objects): not serializable by design (decided 2026-11-29); the
  Python bindings do not offer save/load.
- KLU `Common`, `Symbolic`, `Numeric`: C structures, not stored; the first `step()` after loading rebuilds and
  refactors the matrix (same matrix, same result). Handled.
- `Simulation` can still be copied and moved (not deleted). A moved `Simulation` leaves every `GroupBase::simulation`
  pointing at the old object; `Manager::load` returns a `unique_ptr`, so loading itself does not move it.
- Call parameters only, not stored: `Supplier *` in `Policy::get_power_setpoint`, `IdealGenerator *` in
  `Governor::get_power`. No issue.

Types defined outside the engine must be registered by their owner before saving, or `save` throws ("not registered
with root …"): `HoldPolicy` in `performance_test.cpp` and `python_bindings.cpp`, `Earth` in `interface/grid/src/grid_wasm.cpp`
(its own `HoldPolicy` was replaced by the engine's identical `NoPolicy` on 2026-11-29). A shared object that (indirectly) points back to itself would recurse forever on
load (none exist yet). `Group<C>::name` is built at start-up, so registering from another global's constructor could
see it empty.

### Constant-power load is unstable on weak buses

Update 2026-11-29 (user-built networks): it is not only the step-to-step loop. The network is lossless, so its line and
machine resonances are undamped, and a constant-power load adds negative damping to them: a 10 MW constant-power load
alone on a new bus fed by one 105 km line grew to 3–4.5 pu (loop gain only about 0.25), while the same bus with a
30 MW resistive load settles. Users can now build such buses, and the page then stops with advice to add a resistive
load. The filtered-conductance load below (it behaves like a resistance above about 1/T, i.e. at the resonances) or
line resistance in `LineThreePhase` would remove the need for that advice.

`ConstantPowerLoad` injects `P·v/ΣV²` computed from the previous step's voltages. That is a delayed negative
conductance (`dI/dV = −P/V²`), so step-to-step errors grow once the load is large compared with the bus's own
conductance (the lines' surge conductances and other loads at that bus). In the web demo (`interface/grid`, two
115 kV lines into the city bus) it breaks at a loop gain of about 0.5, roughly 80 MW with the resistive load at 70 MW;
it does not produce NaN but a period-2 oscillation of the bus voltage, which reads as a steady wrong voltage. The demo
caps the load at 30 MW and stops the run (`gr_step` returns 2) when a bus with such a load oscillates from step to step.

Possible approach (tested in a scratch program, stable up to 1 GW on a 10 km line): treat the load as a slowly
varying conductance. Low-pass filter `r = P / max(ΣV², 1.5·V_min²)` with a time constant of about 2 ms (real loads
respond over milliseconds anyway), stamp a fixed `G_s = 0.5·P / (1.5·V_min²)` on the three phases and inject only
`(r_f − G_s)·v`. The loop gain is then below 1 for any `G_s ≥ r/2`. Stamping `G_s` next to the unfiltered `P/V`
current does **not** help (the gain becomes `(G_neg + G_s)/(G_tot + G_s)`).

### Trapezoidal chatter after interrupting an inductive current

Opening a breaker that carries current into an inductive circuit (in the demo: breaker 1, which leaves line 1 open
at the city end with the step-up transformer at the other) leaves an undamped step-to-step voltage alternation at the
inductive side, the trapezoidal rule's known "chatter". It does not grow or spread, but it is not physical and it shows
in instantaneous readings. Possible approaches: a small damping resistance in parallel with inductors (the usual
EMTP fix), or one or two backward-Euler steps after every topology change (critical damping adjustment).

Update 2026-11-29: users can now add breakers anywhere. A breaker closed across a large angle (found in a native test:
a new breaker closing a loop between the north substation and a bus fed from the city through a 20 Ω series reactor)
draws more than its 4 kA instantaneous level and trips at once; breaker 1 tripped in the same surge. The chatter this
leaves was large (several pu at the north bus) and set off `gr_step`'s step-to-step check on a nearby
constant-power-load bus, which stops the page. The fix above would make this case usable.

### Bus voltage bases come from the first generator reached

`interface/grid` gives each bus its per-unit base by spreading the generators' voltage settings along branches and
through transformers (`rebase()`), first generator first. Two generators with different settings feeding the same
area (or a transformer whose ratio disagrees with them) give the second one's bus a base it was not set to, so its pu
reading looks off although the physics is right. Possible approaches: show the base on each bus, or warn when the
spread meets a conflicting setting.

### Re-rating a generator steps its EMF

Changing a generator's voltage setting (`kV` in the page) keeps its per-unit state, so its EMF jumps to the new
voltage in one step (a large transient on a live grid); R_a and L'd keep their per-unit values. A gentler version
would scale the EMF state to stay continuous and let the voltage regulator ramp to the new setting (but the AVR then
overshoots to its EMF limit, 2 pu, for big changes), or ramp the setting over a second.

### Constant-power load on a dead bus oscillates before its relay acts

Fixed 2026-11-29: below 0.9 × its `V_min` (back above 1.1 ×) `ConstantPowerLoad` now stamps its fixed conductance
into the matrix instead of injecting it from the last step; blacked-out grids stay quiet. The original note:

With no source left (e.g. after deleting both demo plants), a constant-power load below its `V_min` acts as a fixed
conductance applied explicitly (from the previous step's voltage). Against a weak bus that conductance makes the
step-to-step oscillation within about 20 ms, before the undervoltage relay (0.2 s) disconnects the load, so the page
stops. Possible approaches: stamp the below-`V_min` conductance into the matrix (implicit), or trip the relay at once
below a very low voltage.

### Constant-power policy delivers energy the bank does not have

`Supplier::step`: when the bank cannot cover the last step's output, it sets the target to 0 and then asks the policy
again. `ConstantPowerPolicy` answers with its target, so a `FollowingInverter` with an empty bank keeps injecting its
full setpoint (energy from nowhere); `NoPolicy` stays at 0 for good, even after a `Source` refills the bank. Found
2026-11-29 while building the solar farm; worked around with the new `HoldChargePolicy` for solar farms. Possible
approach: limit the output to what the bank holds plus what flows in during the step.

### New engine parts are not in the Python bindings

`Source`, `ResistiveLoad`, `LoadProtection`/`PhaseLockedLoop`, `GeneratorProtection`, `HoldChargePolicy` (2026-11-29)
and `FollowingInverter` are not exposed in
`python_bindings.cpp`. The module still builds.

### No earth component; components disagree on the reference

`Line`, `LineThreePhase` and `ConstantPowerLoad` (voltages as given) are referenced to the solver's implicit reference
(the node behind every diagonal entry), while generators, transformer neutrals and resistive loads connect to a
`gnd` node. Nothing ties `gnd` to the reference except `EPS` and whatever the network happens to provide, and
`IdealGenerator`'s AVR reads absolute terminal voltages. In the demo a floating `gnd` let the zero-sequence voltage
drift, the AVR misread the terminal voltage and drove the EMF to `V_min`. `interface/grid/src/grid_wasm.cpp` works
around it with its own `Earth` component (a 1 kS conductance from `gnd` to the reference). Possible approach: add a
one-node `Earth`/shunt component to `components_base.h` and decide one convention (everything relative to the
reference, or everything relative to `GND` including the AVR reading).

### Two machines swing against each other with the default damping

With `GeneratorParams::D = 1`, two generators joined by lossless lines oscillate against each other at about 0.5 Hz
with growing amplitude (the demo grew from ±30 MW to ±60 MW in 20 s). The demo uses `D = 10`, which settles within
about 5 s. A real grid gets this damping from damper windings, line losses and power system stabilisers; the lumped
`D` is the only damping in the classical model. Possible approach: a larger default `D`, line resistance in
`LineThreePhase`, or a simple power system stabiliser on the AVR.

### mp-units is pinned to v2.5.0

`dependencies/mp-units` was on a development commit (`f9016a280`, after v2.5.0) that GCC accepts but Emscripten's
clang (24.0.0git, Emscripten 6.0.13) rejects in mp-units' own `RepresentationOf` concept; the upstream head of
2026-11-28 fails earlier still. It is pinned to the v2.5.0 tag so the engine compiles for the browser, and four places
in `components_grid.h` were changed to the v2.5.0 API (`0 * unit::W` comparisons, `std::max`, explicit
`isq::phase_angle(...)` and `isq::conductance(...)`). Revisit when a newer mp-units release builds with clang.

### Add modified nodal analysis (MNA) branch rows

The solver is plain nodal analysis (`G·V = I`), so every element must be written as `current = conductance × voltage`.
Elements that cannot are approximated: `Battery` is an ideal source faked with a huge conductance (`INF` = 1e6, default
`G`), next to the `EPS` = 1e-6 leak to ground, so the matrix spans about 12 orders of magnitude and only about 4
digits are left in the worst case. There is also no way to write an ideal transformer, an ideal switch (open or closed
exactly) or an exact voltage source. `Coupled` works around the transformer case with `k < 1` (`MAX_COUPLING` = 0.9999
in `compute/grid/emt.h`); real large power transformers have `k` closer to 1 than that (a magnetising impedance of
1000 pu already needs about 0.99995), and the stamp scales like `1 / (1 - k²)`.

Not needed yet: the current components (resistors, batteries, capacitors, inductors, lines, coupled inductors) work
without it, and the tests against exact solutions pass. It becomes necessary once ideal transformers, ideal switches
(breakers), or a conditioning-clean voltage source are wanted, for example for a realistic grid of generators, inverters
and transformers.

Possible approach:

1. Give each such element one extra unknown `j` (its branch current) and one extra equation, so the system becomes
   `[G B; C D] [V; j] = [I; E]`. Take the unknown's index from the same pool as nodes and keep it in `V`.
2. Ideal voltage source `p`-`n` with EMF `E`: `G[p][m] += 1`, `G[n][m] -= 1`, constraint row
   `G[m][p] += 1`, `G[m][n] -= 1`, `RHS[m] = E`. This replaces the `INF` hack in `Battery`.
3. Ideal transformer `v1 = n·v2`: primary current `j`, `i2 = -n·j`, constraint `(V_A - V_B) - n·(V_C - V_D) = 0`. With
   series leakage and a magnetising inductance this gives the T-model, which removes the `k` limit.
4. Ideal switch: closed is `V_p - V_n = 0`, open is `j = 0`; toggling is a refactor like any topology change.
5. In `build_matrix()` skip the `max(0, ·)` diagonal clamp and the `EPS` diagonal term for branch rows (they have zero
   diagonals by design), and rely on KLU's pivoting.
