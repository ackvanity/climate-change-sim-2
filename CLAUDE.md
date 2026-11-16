@AGENTS.md

# Project overview

Educational climate-change simulation site. Computation and UI are deliberately separate:

- `compute/<project>/` — offline C++/Python physics. Never imported by the UI.
- `interface/<project>/` — the only bridge: C++ solver compiled to WASM, plus a typed TS binding. UI code calls this, never `compute/` directly.
- `app/simulations/<project>/`, `components/` — Next.js 16 / React 19 / Tailwind 4 UI.

## Project separation (mandatory)

Each simulation is a "project" with a short name (currently `greenhouse`; `urban` is just started; `grid` is a prototype). Every project-specific file lives in a subfolder with that name under `compute/`, `interface/` and `app/simulations/`, so projects never share or collide:

```
compute/greenhouse/     interface/greenhouse/     app/simulations/greenhouse/
compute/urban/          interface/urban/          app/simulations/urban/
compute/grid/           interface/grid/           app/simulations/grid/
```

- Never put project code directly in `compute/`, `interface/` or `app/simulations/`.
- Build output is namespaced the same way (e.g. `public/wasm/greenhouse/`).
- Only genuinely shared UI goes in `components/`.

## Dependencies

All third-party code is a git submodule under `dependencies/` (Eigen, LBFGSpp, cpp-terminal, AFGL-1986 data). Projects reference them through symlinks inside the project folder, never by copying and never by reaching into `dependencies/` from build scripts or source. Example: `compute/greenhouse/{Eigen,LBFGSpp,cpp-terminal,afgl-1986}` are symlinks into `dependencies/`. When a project needs a new dependency, add the submodule to `dependencies/` and symlink it into the project.

## Layout

- `compute/greenhouse/` — HITRAN line data → correlated-k tables (`CKD::compute_ckd()`, ~4 h run) → `Greenhouse::init()`, which relaxes the radiative model on a CO₂ × CH₄ grid (baseline anchored to AFGL through `inject_flux`) and writes `precompute_bin/final_result.bin`. `INTERFACE.md` is the contract for that file. `export_data.py` fetches HITRAN. Code is split: `ckd.{h,cpp}` (CKD tables), `greenhouse.{h,cpp}` (model; `init()` loads data, `compute()` runs the sweep), `precompute.cpp` is still the monolith (own copy of everything, has `main`; `urban` includes it) until the Dev writes a driver for the split files — never link it with `ckd.cpp`/`greenhouse.cpp`.
- `compute/urban/` — urban heat model: `compute.cpp` + `urban.h` (`Urban::Simulation`, explicit stepping over a cell grid with per-material properties, runs as WASM) and `precompute.cpp` (laptop-only; builds `precompute_bin_urban/heat_transfer_rate.bin` from the greenhouse model). The two `.cpp` files are never linked together.
- `interface/urban/` — `src/urban_wasm.cpp` (C ABI), `build.sh` (needs Emscripten; passes a `<bits/stdc++.h>` shim and `-Duint=unsigned`), `urban.ts` (binding), `README.md` (data contract). The table is copied to `public/data/urban/heat_transfer_rate.bin` (committed). `app/simulations/urban/page.tsx` is the page (sidebar utilities; tabs: grid editor, temperature map, history).
- `compute/grid/` — circuit-simulation prototype (Python), unrelated to greenhouse.
- `interface/greenhouse/` — `src/greenhouse_wasm.cpp` (C ABI: decodes and bilinearly interpolates `final_result.bin`; no solver in the browser), `build.sh` (needs Emscripten), `greenhouse.ts` (binding, `GRID` = range of the table), `mock.ts` (stand-in). Output lands in the gitignored `public/wasm/greenhouse/`; the table is copied to `public/data/greenhouse/final_result.bin` (committed).
- `app/page.tsx` landing page; `app/simulations/greenhouse/page.tsx` the whole simulation page (a client component) with `use-greenhouse.ts` loading the data. `components/`: `simulation.tsx` compound layout (`Simulation.Heading/Main/Sidebar/Footer`), `chart.tsx` (uPlot), `variable-plot.tsx` (pick-the-variables scatter plot), `slider.tsx`, `tabs.tsx`, `use-tour.tsx` (`useTour` hook + `<TourView tour={tour} />`: guided walkthrough, slides give markdown title/content, a `region()` returning viewport `{x:[min,max], y:[min,max]}` and an optional `effect()`; the window has a slide dropdown and places itself on every scroll/slide change: off the highlight, into the nearest empty part of the viewport, pinned by a user drag/resize until the next slide, user size kept; size and placement limits are constants at the top of the file), `markdown.tsx` (small Markdown renderer with KaTeX math, used by the tour), `use-export.ts` (`useExport(rows, columns, {filename, sheetName})` returns a `(format: 'csv' | 'xlsx') => void` download callback; `rows` may be a getter such as `() => history.current`; dependency-free, writes the `.xlsx` as a stored zip), `data-export.tsx` (`<DataExport rows columns filename />`: "Download data" CSV/Excel block, placed last in every simulation sidebar; exports every recorded property, not just what a chart shows).
- `workpad/` — gitignored scratch for throwaway experiments, per project (`workpad/greenhouse/`). Local only: the precompute audit (`AUDIT.md`) and the from-scratch pipeline (`HOWTO.md`) live there.

## Conventions

- Design tokens live in `DESIGN.md` and `app/globals.css`. Default Tailwind hue palettes are removed; use `primary` (green), `red`, `blue`, `brown`, `yellow` (100–900) and `slate` for neutrals. Prefer green over red for UI emphasis.
- Prettier config is in `.prettierrc.json` (with the Tailwind plugin). Package manager is pnpm.
- C++ is C++20; build with `g++ --std=c++20 -I compute/greenhouse ... compute/greenhouse/Faddeeva.cc` (see `.vscode/tasks.json`). Run `precompute` from `compute/greenhouse/`, since it uses relative paths.
- Never commit HITRAN credentials (`config.json` is gitignored, though older copies are in history).
- A page's code lives in its `page.tsx`. Do not hoist it into sibling files (no barrel pages) unless there is real reuse or need; genuinely general-purpose pieces go in `components/` and the page references them.
- `SIMULATIONS.md` lists each simulation with its code (folder name) and file locations; add a row when a project is created.
- `IMPROVEMENTS.md` holds improvement ideas and known issues, sorted per simulation (`## greenhouse`, `## urban`, `## grid`). When the Dev asks to log a potential issue or improvement, write it there (what is wrong or missing, why it matters, a possible approach), not in `LOGS.md`.
- `LOGS.md` holds the progress logs (newest first, per simulation, plus General). At the end of every iteration add one short, concise log line there, tagged `[Experiment|Production]` (workpad/theory vs. code that reached production code, even if later removed) and `[Dev|Claude]` (who did it). Omit a tag when unknown; never guess.
- Split hybrid work into its smallest steps in `LOGS.md`: when Dev and Claude (or Experiment and Production) both contributed, write one log line per step, each with its own tags, in the order they happened. Record the middle of the iteration, not just the end goal. Example: `[Production] [Dev]` Dev wrote the solver, then `[Experiment] [Claude]` Claude validated it in the workpad, then `[Production] [Claude]` Claude fixed a bug found by that validation. Never merge such steps into one line with a combined or guessed tag.
- Every turn, in this order: (1) before doing the requested task, detect what the Dev changed since the last log (`git status`/`git diff`, `git log` for new commits, file modification times against the latest `LOGS.md` entries, new files in `workpad/`) and write those changes to `LOGS.md` tagged `[Dev]`, with `[Experiment]` or `[Production]` only when it is evident; (2) do the task; (3) log what the turn did, tagged `[Claude]`, split into steps per the hybrid rule above. Log only when code was written, run and/or tested (failed experiments included); never log questions, explanations or diagnoses that changed or ran nothing. Skip a step when nothing like that happened.
- Every single time you write a log line, put it under the right heading in `LOGS.md`: the simulation's own section (`## greenhouse`, `## urban`, `## grid`) whenever the work touches that simulation's files or behaviour (its `page.tsx`, text, data, compute, interface, or a shared component edited for it); `## General` only for shared components and tooling, docs and process that serve no single simulation. Check the heading before writing; a line in the wrong section is a mistake to correct.
- `LOGS.md` is an append-only ledger of all operations. Add new lines (newest first, at the top of their section) and never edit, reorder or delete existing lines, except to correct an earlier error; make such a correction as a new line that says what it corrects, or fix the line in place only if it is plainly a typo or false, and say so in a new line.
- Keep the Status section below current: update it at the end of every iteration of work.

## Status (greenhouse)

Precomputation, interface and UI are wired end to end and working: the table has been generated (`public/data/greenhouse/final_result.bin`), the WASM module is built, and the page runs on the real data.

- **Precompute (`compute/greenhouse/greenhouse.cpp`)**: run by the user (7 threads, one per CH₄ value; CO₂ 420–800 ppm in 19 ppm steps × CH₄ 1.0–4.0 ppm in 0.5 ppm steps, stopped at |E|² < 1e-7). Output verified 2026-10-28: 95,256 bytes, all finite, 177.5–291.3 K, no unwritten points, surface temperature strictly increasing in both gases (+1.95 K for CO₂ 420→800 ppm, +0.75 K for CH₄ 1→4 ppm). Weak spot: the top slab (k=79) is noisy (second differences up to 0.6 K along CO₂ and 1.4 K along CH₄); all other layers are smooth (≤0.03 K).
- **Stop tolerance** (`mag` = |E|²): ground and troposphere error ≈ 1.4·√mag K (1e-4 → 0.01 K); the upper atmosphere converges slower (1e-4 → up to ~1.3 K, 1e-6 → ~0.3 K, 1e-7 → ~0.09 K). Current stop is 1e-7.
- **Interface**: the WASM module decodes and validates the table and interpolates bilinearly. Built with Emscripten 6.0.13 (`em++`, installed in `~/emsdk`, sourced from `~/.bashrc`); verified in Node against the real file (exact at nodes, correct mid-cell and clamping) and in the browser (no stand-in banner, no console errors). `loadGreenhouse()` fetches `/data/greenhouse/final_result.bin`.
- **Page macro properties**: CO₂, CH₄, mean atmospheric temperature, average surface temperature, and the troposphere/stratosphere/mesosphere lapse rates (line fit through the 3-point-smoothed profile of each section; section bounds are the tour's 12 and 50 km).
- **To finish**: commit `public/data/greenhouse/final_result.bin`; consider converging the top slab better or hiding/smoothing it in the UI.
- **Known model limits** (see the local audit): clear sky; no water-vapour continuum or far-infrared; the CKD g-quadrature under-absorbs in optically thin layers (CO₂ above ~50 km, stratospheric H₂O); slab heights are anchored at the upper edge (`LAYER_ANCHOR = 1`); warming with the anchored baseline is about 2 K per CO₂ doubling, about 0.4 K per CH₄ doubling.

## Status (urban)

Solver, WASM interface and page are wired end to end; the page steps with dt = 1200 s (`TIME_STEP_S`, was 100 s; stable limit about 3600 s, see `IMPROVEMENTS.md`), switching to 60 s (`SMOOTH_TIME_STEP_S`) below 1 h/s and back only at 4 h/s (the page tour has 17 slides; the physics slides load demo scenes at 100 × 100 and run them): the page loads `public/wasm/urban/` (run `interface/urban/build.sh`) and the table, runs 500 × 500 live (WASM about 2.6 ms/step in Node, about 3 ms/step in the browser), and offers a brush editor, a configurable temperature map and a history plot with free axes. The earlier divergence (explosion within ~2 simulated hours) is gone after the Dev's `3fc0578` (lateral conduction `NU` 15000 → 500, concrete heat capacity 1e6): 7 simulated days in WASM stay finite at 287–292 K and the page ran 4+ days with no stop. The page still stops playback and shows a banner if temperatures ever leave the physical range. Since 2026-11-14 (WASM rebuilt against the current solver, smoke-tested in Node: 5 days finite, 0.19 ms/step on 200 × 200; not yet checked in the browser): S0 = 1361 W/m² with a non-absorbing atmosphere of reflectance 0.255, realistic albedos, 0.1 m damping depth for asphalt/concrete/grass, `k_surface_factor` by roughness (paved 0.75, grass 1, forest 2.5, water 0.35), Priestley–Taylor applied after all other fluxes. At 38° the daily swing is asphalt 32 K, concrete 30, grass 21, forest 5, water 1.3; means 288.9 / 286.6 / 282.8 / 281.8 / 281.9 K; stable to dt 2400 s. Known and accepted: the air is fixed at 281.7 K, so the city cannot warm its air (no canopy-layer heat island, tiny gas response; see `IMPROVEMENTS.md`); forest/water heat capacity and lateral conductance are not depth-scaled. Older notes: with the earlier parameters forest and asphalt settle warmer than concrete (steady state about 291.7 / 290.2 / 287.3 K at 38° latitude, mean sunlight 340 W/m²) because `K_SENSIBLE` lumps evaporation into the sensible term and vegetation has factors below 1; the diurnal swing is under 1 K (5 m thermal depth); Forest and Water share a colour (the page darkens duplicates).
