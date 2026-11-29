# interface/grid

The only bridge between the grid EMT engine (`compute/grid`, header-only C++20) and the UI. UI code imports `grid.ts`;
it never touches `compute/`.

| File                 | Role                                                                                                                                           |
| -------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| `src/grid_wasm.cpp`  | C ABI: builds the demo network, describes it as JSON, steps it, reads and writes component properties, adds components, saves and loads states |
| `build.sh`           | Compiles `grid_wasm.cpp` + KLU with Emscripten into `public/wasm/grid/` (gitignored)                                                           |
| `shim/bits/stdc++.h` | Stand-in for GCC's `<bits/stdc++.h>` (not in libc++); lets `emt.h` compile unchanged                                                           |
| `grid.ts`            | Typed binding: `loadGrid()` returns a `Grid` with `network`, `reset`, `step`, `read`, `set`, `edit`, `save`, `load`, `time`, `dt`              |

## The contract

There is no data file. `gr_create()` builds a fixed demo network (dt = 50 µs): a 300 MVA coal plant set to 20 kV
behind a delta-wye step-up transformer (20/115 kV), a 150 km line to a junction bus and breaker 1 to the city, a
150 MVA gas plant set to 115 kV on an 80 km line, the city's constant-power and resistive loads, and the earthing of
the common neutral.

`gr_describe()` returns:

```
{ dt, buses: [{ name, x, y, width, hidden }],
  elements: [{ kind, name, description, buses: [i] | [from, to] | [], dx, dy,
               props: [{ group, key, label, unit, decimals, editable, min, max, step, options: [] }] }] }
```

- `kind` is `bus`, `generator`, `inverter` (solar farm or battery), `transformer`, `line`, `breaker`, `series`
  (resistor, reactor or capacitor between two buses), `load`, `shunt` (capacitor bank or reactor) or `earth` (no bus;
  `dx`, `dy` is its diagram position). Diagram coordinates are in a 1000 × 600 box.
- Every engine parameter a component has is a property, grouped (`group`) into settings sections and `Readouts`:
  generators (power setpoint and policy, voltage setting in kV, AVR, machine constants, steam governor), inverters
  (state, setpoint and policy, rating, storage, solar panels, ride-through, PLL), lines (length, sequence L and C per
  km; a change rebuilds the line empty), transformers (wiring, rated voltages, rating, magnetising and leakage
  reactance), breakers, loads (demand, rated voltage, connection, frequency/voltage relay and its PLL), shunt and
  series elements, the earthing conductance.
- **Voltages**: buses have no fixed voltage. `rebase()` gives each bus the voltage 1 pu stands for there: from the
  generators' voltage settings, carried along branches and scaled by transformers (by their actual winding ratio as
  wired); buses no generator reaches take an inverter's rating, then any other rated element's; a bus nothing reaches
  reads NaN. The first generator reached wins. New components are rated at their bus's base (115 kV if unknown).
- `gr_read(out)` writes every property value in description order (element by element, property by property).
  `grid.ts` adds each element's `offset` into that array.
- `gr_set(element, prop, value)` sets an editable property: 0, or 1 when the description changed too (a range that
  depends on the setting, e.g. an inverter's power range follows its rating; re-read it), or -1 with the reason in
  `gr_error()`. A property with `options` is a choice whose value is the option index.
- `gr_edit(json)` adds a component and returns the new element's index: `{"op": "bus", "x", "y"}`; `{"op":
"generator" | "solar" | "battery" | "cp_load" | "res_load" | "capacitor" | "reactor", "bus"}`; `{"op": "line" |
"breaker" | "transformer" | "series_r" | "series_l" | "series_c", "from", "to"}` (bus indices). Every earlier element
  keeps its index and property offset. It refuses (changing nothing) unknown buses and a branch from a bus to itself.
  `{"op": "remove", "element"}` deletes a component (its engine components leave the simulation, nodes it claimed are
  freed): the element stays in the list as `kind: "removed"` with no name, buses or properties, so every other index
  (readouts, history keys, saved edits) is unchanged; a deleted bus is kept as `removed: true` and takes everything
  connected to it along; the earthing cannot be deleted. Deletions are logged with the additions.
  New generators (100 MVA, H = 4 s) and inverters start in step with their bus (EMF or PLL locked to the last solve);
  generators at zero power, inverters following (no power). Lines get their length from the diagram distance (0.5 km
  per unit, 10–300 km); a new transformer is delta-wye from its first bus's voltage to the second's (wye-wye when
  they are equal).
- `{"op": "rename", "element", "name"}` renames an element (unique among elements, at most 48 characters; logged and
  replayed like the other edits). Labels that name another element (a line's power readouts, a transformer's rated
  voltages) follow renames. Elements carry a `variant` (`solar`/`battery`, `capacitor`/`reactor`, `r`/`l`/`c`,
  `cp`/`res`) so the drawing does not depend on names.
- **Generators** connect to their bus through their own breaker (no overcurrent elements) with a damping resistor of
  2 L'd / dt across L'd (it stops the trapezoidal chatter when the breaker interrupts the machine current). A
  `GeneratorProtection` opens it when the speed stays outside 58.5–61.5 Hz for 1 s. Setting the connection to Connected
  first matches the machine's angle and speed to a live bus (an automatic synchroniser); onto a dead bus it energises
  it.
- **Sunlight** is one element (`kind: "sun"`, no bus): constant, a day (sunrise 6:00, sunset 18:00) or a day with
  passing clouds (a fixed pattern in time), with the day's length and the time of day as settings. Every solar farm's
  `Source` is set from it before each step (area × sunlight × efficiency). Solar farms have a small buffer bank
  (0.25 MWh) and the hold-charge policy, so they deliver what their panels collect.
- **Inverters** shut down when the voltage or the PLL frequency stays outside its band (default 59.3–60.5 Hz, the
  classic legacy setting) for longer than the fault tolerance (0.16 s). Leaving the isolated state re-locks the PLL to
  the bus first.
- **Policies**: manual (`NoPolicy`), constant power, fill/refill, hold charge (`HoldChargePolicy`: output in
  proportion to the bank's charge above half; a solar farm's never charges from the grid).
- **Tour scenarios**: `src/scenarios.h` builds them from the settled demo through `gr_edit`/`gr_set` (native only);
  `make_scenarios.sh` rebuilds `public/data/grid/settled.json` and `public/data/grid/scenarios/{large, blackout,
solar, solar_blackout, storage}.json` (all committed). Run it after changing the demo, the properties or the engine's
  fields.
- `gr_save()` returns the whole state: `{ "network": <gr_describe()>, "edits": [...], "params": [per element],
"time": <s>, "engine": <Manager::save document, see compute/grid/serialization.h> }`. `params` are the settings this
  file keeps outside the engine (a solar farm's area, a load's rated voltage, a line's per-km values, ...).
  `gr_load(text)` replays the edits on a fresh demo (same component ids and nodes), checks that the buses, element
  names and property keys match, restores `params` and the engine, and continues exactly (checked bit for bit). On any
  mismatch it refuses and leaves the running state unchanged. This file registers its own `Earth` on top of
  `do_register`.
- `gr_step(n)` returns 0, 1 (a voltage is not finite), 2 (a bus with a constant-power load oscillates from step to
  step, see below) or -1 (exception).
- `public/data/grid/settled.json` (committed) is the demo after 15 s from rest, which the page starts from. Rebuild it
  whenever the demo network, the properties or the engine's fields change (an old file is refused, or loads with
  stale behaviour): build `grid_wasm.cpp` natively (below) and run
  `./grid_native --snapshot 15 ../../public/data/grid/settled.json`.

## Things to know

- **Rebuild** with `interface/grid/build.sh` whenever `compute/grid/` changes (needs `em++`). KLU objects are cached in
  `interface/grid/.build/` (gitignored).
- **mp-units is pinned to v2.5.0**: newer development commits do not compile with Emscripten's clang (see
  `IMPROVEMENTS.md`, grid).
- **Check natively** before building WASM: `grid_wasm.cpp` compiles with GCC when `GRID_NATIVE` is defined (its `main`
  runs the demo and prints frequencies and voltages), e.g. from `compute/grid/`:
  `c++ -O2 -std=c++20 -DGRID_NATIVE -DNCHOLMOD -I. -Imp-units/src/core/include -Imp-units/src/systems/include
-ISuiteSparse/KLU/Include -ISuiteSparse/AMD/Include -ISuiteSparse/COLAMD/Include -ISuiteSparse/BTF/Include
-ISuiteSparse/SuiteSparse_config ../../interface/grid/src/grid_wasm.cpp build/*.o -o grid_native`.
- **`gnd` is earthed** by a local `Earth` component (1 kS to the solver's reference). Without it the AVRs misread the
  terminal voltage and the run collapses (`IMPROVEMENTS.md`, grid).
- **Generators use `D = 10`**: with the default `D = 1` the two plants swing against each other with growing amplitude.
- **Constant-power loads** (up to 300 MW now) oscillate from step to step above a loop gain of about 0.5 against
  their bus, and a constant-power load with little resistive load nearby undamps the lossless network. `gr_step`
  watches buses with such a load (while at least one of them is connected) and returns 2 when most recent steps jump by more than 5% of the load's rating. Other
  buses are not watched: interrupting an inductive current (opening breaker 1) leaves trapezoidal chatter at the north
  bus, which does not grow; a large interruption near a watched bus (e.g. a breaker closed across a large angle that
  trips at once) can still trigger the check.
- **Load relays**: every load has a `LoadProtection` (on by default: below 59.6 Hz or above 60.4 Hz, below 0.5 pu or
  above 1.3 pu, for 0.2 s). Opening breaker 1 sheds the city's loads (the gas plant alone falls to about 58.5 Hz) and
  the frequency recovers.
- Starts from rest (no load flow): the first ~5 s are a start-up transient. Steady state is 60.006 Hz, city 0.990 pu.
- Speed: about 0.5 µs per step in Node (about 37× real time).
