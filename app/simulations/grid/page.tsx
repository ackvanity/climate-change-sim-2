'use client';

import {
  useCallback,
  useEffect,
  useId,
  useMemo,
  useRef,
  useState,
  type ReactNode,
  type Ref,
} from 'react';
import { DataExport } from '@/components/data-export';
import type { ExportColumn } from '@/components/use-export';
import { Simulation } from '@/components/simulation';
import { Slider } from '@/components/slider';
import { Tabs } from '@/components/tabs';
import {
  VariablePlot,
  type PlotAxes,
  type PlotVariable,
} from '@/components/variable-plot';
import {
  TourView,
  regionOf,
  useTour,
  type TourRegion,
} from '@/components/use-tour';
import {
  fetchSnapshot,
  loadGrid,
  SETTLED_SNAPSHOT_URL,
  type Grid,
  type BranchOp,
  type GridBus,
  type GridEdit,
  type GridElement,
  type GridProp,
  type OneBusOp,
  type StepStatus,
} from '@/interface/grid/grid';

/** Simulated seconds between two recorded history samples. */
const SAMPLE_S = 0.01;
/** Simulated seconds of history kept. */
const HISTORY_S = 60;
/** Playback speed, in simulated seconds per real second. */
const SPEED = { min: 0.05, max: 4, step: 0.05, initial: 1 };
/** At most this many milliseconds of solver work per animation frame; playback slows down instead of stuttering. */
const FRAME_BUDGET_MS = 10;
/** The history chart and readouts are refreshed this often (ms), not every frame. */
const PLOT_REFRESH_MS = 250;

/** A recorded sample: simulated time plus every property value, keyed like the plot variables. */
type Sample = Record<string, number>;

const propKey = (e: GridElement, j: number) => `e${e.index}p${j}`;

/** What the user can add to the network, and where it goes. */
type Tool = GridEdit['op'];
const TOOLS: {
  tool: Tool;
  label: string;
  place: 'space' | 'bus' | 'two buses';
}[] = [
  { tool: 'bus', label: 'Bus', place: 'space' },
  { tool: 'generator', label: 'Power plant (100 MVA)', place: 'bus' },
  { tool: 'solar', label: 'Solar farm (50 MW)', place: 'bus' },
  { tool: 'battery', label: 'Battery (50 MW, 100 MWh)', place: 'bus' },
  { tool: 'cp_load', label: 'Load, constant power (10 MW)', place: 'bus' },
  { tool: 'res_load', label: 'Load, resistive (30 MW)', place: 'bus' },
  { tool: 'capacitor', label: 'Capacitor bank (20 Mvar)', place: 'bus' },
  { tool: 'reactor', label: 'Shunt reactor (20 Mvar)', place: 'bus' },
  { tool: 'line', label: 'Transmission line', place: 'two buses' },
  { tool: 'transformer', label: 'Transformer', place: 'two buses' },
  { tool: 'breaker', label: 'Breaker', place: 'two buses' },
  { tool: 'series_r', label: 'Series resistor', place: 'two buses' },
  { tool: 'series_l', label: 'Series reactor', place: 'two buses' },
  { tool: 'series_c', label: 'Series capacitor', place: 'two buses' },
];
/** Setting groups shown folded until opened */
const ADVANCED_GROUP =
  /regulator|Machine|Governor|Phase-locked|measurement|ride-through/;
/** dataTransfer type of a palette item being dragged */
const DRAG_TYPE = 'application/x-grid-tool';
/** How close (diagram units) a click or drop must be to a bus bar to count as on the bus */
const BUS_HIT = 18;

const STOP_REASON: Record<Exclude<StepStatus, 'ok'>, string> = {
  diverged: 'a voltage is no longer a finite number (the run blew up).',
  unstable:
    'the voltage at a constant-power load swings back and forth from one time step to the next. A constant-power load draws more current when the voltage falls, which pushes the voltage further; the lines here have no losses, so at a bus without enough resistive load (or with too large a constant-power load) nothing damps this. Restore a saved state and add a resistive load or a series resistor near that bus, or make the constant-power load smaller. (A breaker that interrupts a large current nearby, for example after closing it across a large angle, can cause the same pattern.)',
  error: 'the solver reported an error.',
};

export default function ElectricGrid() {
  const [grid, setGrid] = useState<Grid | null>(null);
  const [error, setError] = useState<string | null>(null);

  useEffect(() => {
    let cancelled = false;
    loadGrid()
      .then((g) => !cancelled && setGrid(g))
      .catch(
        (e: unknown) =>
          !cancelled && setError(e instanceof Error ? e.message : String(e))
      );
    return () => {
      cancelled = true;
    };
  }, []);

  return grid ? (
    <GridApp grid={grid} />
  ) : (
    <Simulation>
      <Simulation.Heading title="Electric Grid" />
      <Simulation.Main>
        <div className="min-w-0 flex-1 p-8">
          {error ? (
            <p role="alert" className="max-w-prose">
              The grid solver could not be loaded: {error}. It needs{' '}
              <code>public/wasm/grid/</code> (run{' '}
              <code>interface/grid/build.sh</code>).
            </p>
          ) : (
            <p>Loading the solver…</p>
          )}
        </div>
      </Simulation.Main>
      <Simulation.Footer></Simulation.Footer>
    </Simulation>
  );
}

function GridApp({ grid }: { grid: Grid }) {
  // The description changes on Restart and load (`version`, which also resets the plot) and when the user adds a
  // component (`additions`; existing elements keep their indices, so the history carries on)
  const [version, setVersion] = useState(0);
  const [additions, setAdditions] = useState(0);
  // eslint-disable-next-line react-hooks/exhaustive-deps
  const network = useMemo(() => grid.network, [grid, version, additions]);

  // Adding components: the armed palette item, and the first bus of a line or breaker being drawn
  const [tool, setTool] = useState<Tool | null>(null);
  const [pendingFrom, setPendingFrom] = useState<number | null>(null);
  const [addMessage, setAddMessage] = useState<string | null>(null);

  const [playing, setPlaying] = useState(false);
  const [speed, setSpeed] = useState(SPEED.initial);
  const [selected, setSelected] = useState<number | null>(null);
  const [values, setValues] = useState<Float64Array>(() => grid.read());
  const [time, setTime] = useState(0);
  const [stopped, setStopped] = useState<string | null>(null);
  const [editError, setEditError] = useState<string | null>(null);
  const [rate, setRate] = useState(0); // achieved simulated seconds per real second
  const [tab, setTab] = useState('network');

  const history = useRef<Sample[]>([]);
  const [samples, setSamples] = useState<Sample[]>([]);
  // The history plot's variables (null: the default, the first two plants' frequencies)
  const [axes, setAxes] = useState<PlotAxes<string> | null>(null);
  // A setting group the tour unfolds in the component panel
  const [openGroup, setOpenGroup] = useState<string | null>(null);
  // The tour's scenarios: their snapshot texts (fetched once), which one was loaded last ('settled', a scenario name,
  // or 'other' after a restart from rest or a loaded file), and a counter that cancels an older slide's load
  const scenarios = useRef<Record<string, string>>({});
  const scene = useRef('settled');
  const tourToken = useRef(0);

  // Saved states: the settled start (fetched once), and one snapshot kept in the page
  const settled = useRef<string | null>(null);
  const [snapshot, setSnapshot] = useState<{
    text: string;
    time: number;
  } | null>(null);
  const [stateMessage, setStateMessage] = useState<string | null>(null);
  const fileInput = useRef<HTMLInputElement>(null);

  // Elements the tour highlights
  const simRef = useRef<HTMLElement>(null);
  const paletteRef = useRef<HTMLElement>(null);
  const componentRef = useRef<HTMLElement>(null);
  const statesRef = useRef<HTMLElement>(null);
  const exportRef = useRef<HTMLDivElement>(null);
  const viewRef = useRef<HTMLDivElement>(null);

  const sample = useCallback(
    (v: Float64Array, t: number): Sample => {
      const s: Sample = { time: t };
      for (const e of network.elements)
        e.props.forEach((_, j) => (s[propKey(e, j)] = v[e.offset + j]));
      return s;
    },
    [network]
  );

  /** Reads the solver into the readouts (and the chart when `plot`). */
  const refresh = useCallback(
    (plot: boolean) => {
      setValues(grid.read());
      setTime(grid.time);
      if (plot) setSamples(history.current.slice());
    },
    [grid]
  );

  /** After the state was replaced (restart or load): stop, forget the history (time may jump), show the new state. */
  const afterReplace = useCallback(() => {
    setPlaying(false);
    history.current = [];
    setStopped(null);
    setEditError(null);
    setVersion((v) => v + 1);
    refresh(true);
  }, [refresh]);

  /** Loads a snapshot's text; returns false (with a message) when it is not one of this network. */
  const loadState = useCallback(
    (text: string, what: string) => {
      try {
        grid.load(text);
        scene.current = 'other';
        afterReplace();
        setStateMessage(`Loaded ${what} (t = ${grid.time.toFixed(2)} s).`);
        return true;
      } catch (e) {
        setStateMessage(e instanceof Error ? e.message : String(e));
        return false;
      }
    },
    [grid, afterReplace]
  );

  /** From rest: the generators start at full voltage, the lines empty; the first ~5 s are a start-up transient. */
  const restartFromRest = useCallback(() => {
    grid.reset();
    scene.current = 'other';
    afterReplace();
    setStateMessage(null);
  }, [grid, afterReplace]);

  /** From the shipped snapshot of the settled network; from rest if it cannot be loaded. */
  const restartSettled = useCallback(async () => {
    try {
      settled.current ??= await fetchSnapshot(SETTLED_SNAPSHOT_URL);
      grid.reset();
      if (!loadState(settled.current, 'the settled network')) afterReplace();
      else scene.current = 'settled';
    } catch (e) {
      restartFromRest();
      setStateMessage(
        `Started from rest: ${e instanceof Error ? e.message : String(e)}`
      );
    }
  }, [grid, loadState, afterReplace, restartFromRest]);

  // Start from the settled network
  useEffect(() => {
    void restartSettled();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  const cancelTool = useCallback(() => {
    setTool(null);
    setPendingFrom(null);
  }, []);

  // Esc cancels a placement in progress
  useEffect(() => {
    if (!tool) return;
    const onKey = (e: KeyboardEvent) => e.key === 'Escape' && cancelTool();
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [tool, cancelTool]);

  /** Renames a component; the panel shows the reason when the name is refused */
  const renameElement = (index: number, name: string) => {
    try {
      grid.edit({ op: 'rename', element: index, name });
      setAdditions((n) => n + 1);
      setEditError(null);
    } catch (err) {
      setEditError(err instanceof Error ? err.message : String(err));
    }
  };

  /** Deletes a component (a bus with everything on it). The plot is re-keyed: its variables may have gone. */
  const removeElement = useCallback(
    (index: number) => {
      const e = grid.network.elements[index];
      try {
        grid.edit({ op: 'remove', element: index });
        setSelected(null);
        setAdditions((n) => n + 1);
        setVersion((v) => v + 1);
        setEditError(null);
        setAddMessage(
          `Deleted ${e.name}${e.kind === 'bus' ? ' and everything connected to it' : ''}.`
        );
        refresh(false);
      } catch (err) {
        setEditError(err instanceof Error ? err.message : String(err));
      }
    },
    [grid, refresh]
  );

  // Delete (or Backspace) deletes the selected component, unless typing in a field
  useEffect(() => {
    if (selected === null) return;
    const onKey = (ev: KeyboardEvent) => {
      const t = ev.target as HTMLElement | null;
      if (t && /^(INPUT|SELECT|TEXTAREA)$/.test(t.tagName)) return;
      if (ev.key !== 'Delete' && ev.key !== 'Backspace') return;
      if (grid.network.elements[selected]?.kind === 'earth') return;
      ev.preventDefault();
      removeElement(selected);
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [selected, grid, removeElement]);

  const add = (change: GridEdit) => {
    try {
      const index = grid.edit(change);
      setAdditions((n) => n + 1);
      setSelected(index);
      setAddMessage(
        `Added ${grid.network.elements[index].name}.` +
          (change.op === 'cp_load'
            ? ' A constant-power load needs damping: put a resistive load on the same bus, or the run may stop.'
            : change.op === 'solar' || change.op === 'battery'
              ? ' It is following the grid without power: set its State to inject (or pull) power.'
              : change.op === 'transformer'
                ? ' It is rated at the voltages of its two buses; set its rated voltages for a step up or down.'
                : '')
      );
      cancelTool();
      refresh(false);
    } catch (e) {
      // drop the armed tool so the reason shows instead of the placement hint
      cancelTool();
      setAddMessage(`Not added: ${e instanceof Error ? e.message : String(e)}`);
    }
  };

  /** A click or drop on the diagram with `t` armed, at diagram point `p`, on bus `bus` (or empty space) */
  const place = (t: Tool, p: { x: number; y: number }, bus: number | null) => {
    const what = TOOLS.find((x) => x.tool === t)!;
    if (what.place === 'space') {
      if (bus !== null) setAddMessage('Place a new bus on empty space.');
      else add({ op: 'bus', x: Math.round(p.x), y: Math.round(p.y) });
    } else if (bus === null) {
      setTool(t);
      setAddMessage(
        what.place === 'bus'
          ? `Drop the ${what.label.toLowerCase()} on a bus.`
          : 'Start the connection on a bus.'
      );
    } else if (what.place === 'bus') {
      add({ op: t as OneBusOp, bus });
    } else if (pendingFrom === null) {
      setTool(t);
      setPendingFrom(bus);
      setAddMessage(
        `From ${network.buses[bus].name}: now click the bus at the other end.`
      );
    } else if (bus === pendingFrom) {
      setAddMessage('Pick a different bus for the other end.');
    } else {
      add({ op: t as BranchOp, from: pendingFrom, to: bus });
    }
  };

  const saveSnapshot = () => {
    try {
      setSnapshot({ text: grid.save(), time: grid.time });
      setStateMessage(null);
    } catch (e) {
      setStateMessage(e instanceof Error ? e.message : String(e));
    }
  };

  const downloadState = () => {
    try {
      const blob = new Blob([grid.save()], { type: 'application/json' });
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = `grid-state-t${grid.time.toFixed(2)}s.json`;
      a.click();
      URL.revokeObjectURL(url);
    } catch (e) {
      setStateMessage(e instanceof Error ? e.message : String(e));
    }
  };

  const loadFile = async (file: File | undefined) => {
    if (!file) return;
    loadState(await file.text(), file.name);
    if (fileInput.current) fileInput.current.value = '';
  };

  // Playback: each frame advances by speed × elapsed real time, in chunks of one sample interval, within a budget.
  useEffect(() => {
    if (!playing) return;
    const stepsPerSample = Math.max(1, Math.round(SAMPLE_S / grid.dt));
    let frame = 0;
    let last = performance.now();
    let owed = 0; // simulated seconds still to run
    let lastPlot = 0;
    let rateWindow = { real: 0, sim: 0 };

    const tick = (now: number) => {
      const elapsed = Math.min(0.1, (now - last) / 1000);
      last = now;
      owed += elapsed * speed;
      const start = performance.now();
      let ran = 0;
      while (owed >= SAMPLE_S && performance.now() - start < FRAME_BUDGET_MS) {
        const status = grid.step(stepsPerSample);
        owed -= SAMPLE_S;
        ran += SAMPLE_S;
        const h = history.current;
        h.push(sample(grid.read(), grid.time));
        const drop = h.length - Math.round(HISTORY_S / SAMPLE_S);
        if (drop > 0) h.splice(0, drop);
        if (status !== 'ok') {
          setStopped(STOP_REASON[status]);
          setPlaying(false);
          refresh(true);
          return;
        }
      }
      // Behind schedule: drop the backlog instead of catching up later.
      owed = Math.min(owed, SAMPLE_S);
      rateWindow = {
        real: rateWindow.real + elapsed,
        sim: rateWindow.sim + ran,
      };
      const plot = now - lastPlot > PLOT_REFRESH_MS;
      if (plot) {
        lastPlot = now;
        setRate(rateWindow.real > 0 ? rateWindow.sim / rateWindow.real : 0);
        rateWindow = { real: 0, sim: 0 };
      }
      refresh(plot);
      frame = requestAnimationFrame(tick);
    };
    frame = requestAnimationFrame(tick);
    return () => cancelAnimationFrame(frame);
  }, [playing, speed, grid, sample, refresh]);

  const edit = (element: number, prop: number, value: number) => {
    try {
      // a setting another range depends on re-describes the network
      if (grid.set(element, prop, value)) setAdditions((n) => n + 1);
      setEditError(null);
    } catch (e) {
      setEditError(e instanceof Error ? e.message : String(e));
    }
    refresh(false);
  };

  // Every property is a plot variable (and an export column), grouped by element.
  const variables = useMemo(() => {
    const v: Record<string, PlotVariable> = {
      time: { label: 'Time', unit: 's', decimals: 2 },
    };
    for (const e of network.elements)
      e.props.forEach((p, j) => {
        v[propKey(e, j)] = {
          label: `${e.name}: ${p.label}`,
          unit: p.unit,
          decimals: p.decimals,
          group: e.name,
        };
      });
    return v;
  }, [network]);

  const exportColumns = useMemo<ExportColumn<Sample>[]>(
    () =>
      Object.keys(variables).map((k) => ({
        label: variables[k].label,
        unit: variables[k].unit,
        value: (s: Sample) => s[k],
      })),
    [variables]
  );

  const keyOf = (name: string, prop: string) => {
    const e = network.elements.find((x) => x.name === name);
    const j = e?.props.findIndex((p) => p.key === prop) ?? -1;
    return e && j >= 0 ? propKey(e, j) : 'time';
  };
  const generators = network.elements.filter((e) => e.kind === 'generator');
  const defaultAxes: PlotAxes<string> = {
    x: 'time',
    y: generators[0]
      ? keyOf(generators[0].name, 'f')
      : (Object.keys(variables)[1] ?? 'time'),
    y2: generators[1] ? keyOf(generators[1].name, 'f') : '',
  };
  // the chosen axes while all their variables still exist (an element may have been deleted)
  const plotAxes =
    axes &&
    axes.x in variables &&
    axes.y in variables &&
    (axes.y2 === '' || axes.y2 in variables)
      ? axes
      : defaultAxes;

  const element =
    selected === null || network.elements[selected]?.kind === 'removed'
      ? null
      : network.elements[selected];

  // ---- tour ---------------------------------------------------------------------------------------------------------
  // Each slide's effect puts the grid in the state its text talks about: it loads a scenario (a snapshot made by
  // interface/grid/make_scenarios.sh) and then selects, changes or starts things. Effects set absolute states, so a
  // slide shows the same thing whenever it is reached. A newer slide's load cancels an older one still in flight.

  /** An element of the current network by name */
  const find = (name: string) =>
    grid.network.elements.find((e) => e.name === name) ?? null;
  /** The plot key of an element's property */
  const keyIn = (name: string, prop: string) => {
    const e = find(name);
    const j = e?.props.findIndex((p) => p.key === prop) ?? -1;
    return e && j >= 0 ? propKey(e, j) : null;
  };
  /** Sets a property by element name and key, as the panel would */
  const setByName = (name: string, key: string, value: number) => {
    const e = find(name);
    const j = e?.props.findIndex((p) => p.key === key) ?? -1;
    if (!e || j < 0) return;
    scene.current = 'modified'; // a slide that keeps the scenario must reload it
    try {
      if (grid.set(e.index, j, value)) setAdditions((n) => n + 1);
    } catch (err) {
      setEditError(err instanceof Error ? err.message : String(err));
    }
    refresh(false);
  };
  /** Shows the diagram with an element selected and, optionally, one of its setting groups unfolded */
  const focus = (name: string, group: string | null = null) => {
    setTab('network');
    setSelected(find(name)?.index ?? null);
    setOpenGroup(group);
  };
  /** Shows the history of up to two properties ([element name, key]) */
  const plot = (y: [string, string], y2?: [string, string]) => {
    setTab('history');
    setAxes({
      x: 'time',
      y: keyIn(...y) ?? 'time',
      y2: (y2 && keyIn(...y2)) ?? '',
    });
  };
  /**
   * Loads a scenario and then runs `then` to set it up. With `keep`, a scenario that is already loaded is left as it
   * is (for slides that only explain what is on screen).
   */
  const stage = (name: string, then?: () => void, keep = false) => {
    const token = ++tourToken.current;
    setOpenGroup(null);
    setAxes(null);
    if (keep && scene.current === name) {
      then?.();
      return;
    }
    const url =
      name === 'settled'
        ? SETTLED_SNAPSHOT_URL
        : `/data/grid/scenarios/${name}.json`;
    void (async () => {
      try {
        scenarios.current[name] ??= await fetchSnapshot(url);
        if (token !== tourToken.current) return;
        grid.load(scenarios.current[name]);
        scene.current = name;
        afterReplace();
        setStateMessage(null);
        then?.();
      } catch (e) {
        if (token === tourToken.current)
          setStateMessage(
            `The tour could not load its scenario: ${e instanceof Error ? e.message : String(e)}`
          );
      }
    })();
  };
  const play = () => setPlaying(true);
  /** The diagram drawing of an element, by name */
  const partRegion = (name: string) =>
    regionOf(
      document.querySelector(
        `svg[aria-label="Network diagram"] [aria-label="${CSS.escape(name)}"]`
      )
    );
  /** A setting group of the selected element's panel */
  const groupRegion = (group: string) =>
    regionOf(
      document.querySelector(`details[data-group="${CSS.escape(group)}"]`)
    );
  /** The bounding box of several regions */
  const union = (...regions: (TourRegion | null)[]): TourRegion | null => {
    const r = regions.filter((x): x is TourRegion => !!x);
    if (r.length === 0) return null;
    return {
      x: [Math.min(...r.map((q) => q.x[0])), Math.max(...r.map((q) => q.x[1]))],
      y: [Math.min(...r.map((q) => q.y[0])), Math.max(...r.map((q) => q.y[1]))],
    };
  };
  const diagram = () => regionOf(viewRef.current);
  const panel = () => regionOf(componentRef.current);

  const tour = useTour([
    {
      title: `Introduction`,
      content: `The electrical grid is one of the largest machines ever created, connecting vast
regions and distributing electricity across them. It consists of various equipment, some modelled
here, which control the flow of energy. However, the grid in many places is built under the
assumption of being powered by traditional energy sources. Switching to renewables changes the
characteristics of the grid, possibly making it less stable and blackouts more frequent.

Each slide of this tour sets up the grid it talks about. Outside the tour you can build your own:
drag parts from **Add components** onto the diagram, click any part to see and change everything
about it (its name too), and press Delete to remove it.`,
      effect: () => stage('settled', () => setTab('network'), true),
    },
    {
      title: `Per-unit measurement`,
      content: `When working with the electrical grid, we often use a relative unit of
measurement. This is because, due to the inherent scale of the system, we usually deal with values
which vary by multiple orders of magnitude. For example, a single household might take in 1000 W of
power at 100–200 V, but high voltage lines frequently operate at over 100 kV for efficiency and
generators routinely generate megawatts of electricity. To make it easier to compare how
significant deviations are, we like to measure things in "p.u." – per unit. Simply put, it's the
ratio of the quantity we measure to the nominal value (i.e. the "typical" or "normal" value that
will come up in our analysis).`,
      effect: () => stage('settled', () => focus('City substation'), true),
      region: () => partRegion('City substation'),
    },
    {
      title: `Per-unit measurement (2)`,
      content: `For example, consider a generator rated for 10 kV, and a household power system
rated for 110 V. If, for some reason, the generator is working at 11 kV, we can say its voltage is
at 11/10 = 1.1 pu. An equivalent pu for the household power would be 1.1 × 110 = 121 V. Therefore,
we can say that 121 V for the household system is as unusual as 11 kV for the generator.

The pu lets us measure how much things sway from their baseline values, without needing to worry
about orders of magnitude, which is why many values are reported in pu here, like the voltage of
the city substation highlighted here.`,
      effect: () => stage('settled', () => focus('City substation'), true),
      region: () => partRegion('City substation'),
    },
    {
      title: `Power plants`,
      content: `The typical power plant involves using some sort of power to rotate a turbine.
This turbine then rotates a generator which generates electricity. Because of the mechanical parts,
some components work together to control the turbine:

1. **AVR** (voltage regulator): the generator's internal inductance and resistance cause the output
   voltage to differ from the generated EMF. An AVR measures the actual output voltage of the
   generator and adjusts the EMF generated by the generator such that the output voltage meets the
   regulator's target.
2. **Governor**: in this model, we use a steam turbine. Because we need to control valves which
   then rotate the turbine and then the generator, changing the target power output will not
   immediately change the power output. Instead, the generator has some inertia to help fight
   against instability.`,
      effect: () => stage('settled', () => focus('Coal plant'), true),
      region: () => union(partRegion('Coal plant'), panel()),
    },
    {
      title: `AVR`,
      content: `The AVR follows the peak voltage of the generator, and applies control logic to
ensure the voltage stays in a controlled fashion. Adjustable settings include:

1. **Proportional gain**: determines how fast the AVR responds to disturbances. For nerds, it's
   the P-term in a PI controller.
2. **Integral weight**: determines how fast the AVR adjusts itself to avoid getting slightly stuck.
   The logic is, the longer the voltage is under or above the target, the worse the disturbance and
   the more correction is needed. It's the I-term in the PI controller.
3. **Integral time**: how sensitive the integral term is.
4. **Exciter time constant**: how quickly the field (and so the EMF) follows what the PI
   controller asks for.
5. **Measurement filter**: the time period over which to average out the readings to reduce
   noise. Higher values reduce noise but also reduce responsiveness.
6. **Lowest and highest EMF**: the absolute limits of how far the AVR can push voltages down or up.`,
      effect: () =>
        stage(
          'settled',
          () => focus('Coal plant', 'Voltage regulator (AVR)'),
          true
        ),
      region: () => groupRegion('Voltage regulator (AVR)'),
    },
    {
      title: `Governor`,
      content: `The governor of the machine controls how much power is provided to the turbine.
Parameters include:

1. **Droop**: how much the power changes when the turbine turns slower or faster than its typical
   speed (5% droop: a 5% drop in speed asks for full power).
2. **Valve servo time constant**: the responsiveness of the valve servo when opening or closing the
   valve to regulate steam pressure.
3. **Steam chest time constant**: how fast the turbine responds to changes in pressure caused by
   the valve servo.
4. **Fastest valve opening**: maximum speed for the valve opening.
5. **Fastest valve closing**: maximum speed for the valve closing.
6. **Lowest and highest output**: self-explanatory – limits to the power supplied by the system.`,
      effect: () =>
        stage(
          'settled',
          () => focus('Coal plant', 'Governor (steam turbine)'),
          true
        ),
      region: () => groupRegion('Governor (steam turbine)'),
    },
    {
      title: `Power line`,
      content: `Transmission lines carry power over long distances. Each phase is a long
conductor with inductance (from the magnetic field around it) and capacitance (to the ground and
the other phases). A change at one end does not arrive at the other end at once: it travels along
the line as a wave at nearly the speed of light, so a 150 km line delays everything by about half a
millisecond, which the simulation models exactly. Settings include:

1. **Length**: longer lines delay more and drop more voltage.
2. **Inductance and capacitance per km (positive sequence)**: what normal, balanced power flow
   sees. Their ratio sets the line's *surge impedance*.
3. **Zero sequence inductance and capacitance**: what unbalanced currents (shared by all three
   phases, returning through the ground) see.

The readouts show the power sent in at one end and arriving at the other, and the *surge impedance
loading*: the power at which the line's own magnetic and electric fields balance, so the voltage
stays flat along it.`,
      effect: () => stage('settled', () => focus('Line 1 (north)'), true),
      region: () => union(partRegion('Line 1 (north)'), panel()),
    },
    {
      title: `Transformer`,
      content: `Power lost in a line heats its wires: $P_\\text{loss} = I^2 R$. For the same
power $P = VI$, doubling the voltage halves the current and quarters the loss. That is why power
travels at hundreds of kilovolts, although it is generated at around 20 kV and used at a few
hundred volts.

Transformers convert between voltages: two coils share one magnetic core, the voltage changes with
the ratio of their turns, and the power stays (almost) the same, so the current changes the other
way. The coal plant's step-up transformer raises its 20 kV to 115 kV. Settings include:

1. **Wiring**: each side wye (star) or delta; this changes the voltage ratio by √3 and shifts the
   phase by 30°.
2. **Rated voltages** of the two sides, which set the turns ratio, and the **rated power**.
3. **Magnetising reactance**: how little current it takes to magnetise the core (higher is better).
4. **Leakage reactance**: the part of the magnetic field the coils do not share; it limits the
   current in a fault.`,
      effect: () => stage('settled', () => focus('Step-up transformer'), true),
      region: () => union(partRegion('Step-up transformer'), panel()),
    },
    {
      title: `Frequency response`,
      content: `Every generator in the grid spins in step, 60 times a second. We have just
switched on 60 MW more heating in the city. The extra power first comes out of the kinetic energy
of the spinning machines: they slow down, and the frequency falls. How fast depends on their
*inertia*: heavier machines slow down less.

Within a second the governors notice the drop and open their steam valves (that is the droop), so
the fall stops, but at a slightly lower frequency than before, since a governor only responds to
the difference from 60 Hz. The voltages dip too, until the AVRs raise the field. Watch the
frequencies under the plants.`,
      effect: () =>
        stage('settled', () => {
          focus('City: heating and lighting');
          setByName('City: heating and lighting', 'P_nominal', 140);
          play();
        }),
      region: diagram,
    },
    {
      title: `Frequency response (2)`,
      content: `The history shows the same shock: the frequency falls quickly, reaches its lowest
point (the *nadir*), and settles at a new value below 60 Hz, while the voltage dips and recovers.

In a real grid a slower control (automatic generation control) then raises the plants' setpoints
to bring the frequency back to 60 Hz. Here you can do that by hand: select a plant and raise its
power setpoint.`,
      effect: () =>
        stage('settled', () => {
          setByName('City: heating and lighting', 'P_nominal', 140);
          plot(['Gas plant', 'f'], ['City substation', 'Vpu']);
          play();
        }),
      region: diagram,
    },
    {
      title: `Loads`,
      content: `Not all loads respond the same way when the voltage changes.

- **Constant-power loads** (electronics and motors behind regulators) draw the same power whatever
  the voltage: when the voltage falls they draw more current, which pulls the voltage down further.
  Too much of it on a weak bus makes the grid unstable (the simulation stops when that happens).
- **Resistive loads** (heaters, lamps) are fixed resistances, so their power falls with the square
  of the voltage, $P = V^2 / R$. They ease demand when the voltage dips, and damp the grid's
  oscillations.

This is the city's constant-power load: its settings are the power it asks for and the voltage
down to which it keeps it constant.`,
      effect: () =>
        stage('settled', () => focus('City: electronics and motors'), true),
      region: () => union(partRegion('City: electronics and motors'), panel()),
    },
    {
      title: `Loads (2)`,
      content: `And this is the city's resistive load: its setting is the power it draws at its
rated voltage. Both loads also have a **connection** (switch them off and on by hand) and a
**protection** relay, which is the subject of the next slide.`,
      effect: () =>
        stage('settled', () => focus('City: heating and lighting'), true),
      region: () => union(partRegion('City: heating and lighting'), panel()),
    },
    {
      title: `Load disconnecting`,
      content: `Equipment is built for a narrow range of frequency and voltage, so each load here
has a relay that measures both. When either stays outside its range for longer than a set time,
the relay disconnects the load. Grid operators use the same idea on purpose: *under-frequency load
shedding* drops some customers so that the rest of the grid survives.

We have just opened breaker 1, cutting off the coal plant. The gas plant alone cannot carry the
city: the frequency falls, the city's loads disconnect, and the frequency recovers (it even
overshoots, as the gas plant is now nearly unloaded).`,
      effect: () =>
        stage('settled', () => {
          focus('Breaker 1');
          setByName('Breaker 1', 'closed', 0);
          play();
        }),
      region: diagram,
    },
    {
      title: `Load disconnecting (2)`,
      content: `The relay's settings: the frequency band (59.6–60.4 Hz here), the voltage band,
and how long the frequency or voltage may stay outside before it acts. The frequency is measured by
a *phase-locked loop*, the same circuit inverters use to follow the grid. A disconnected load stays
off until you set its connection back to Connected.`,
      effect: () =>
        stage(
          'settled',
          () => {
            setByName('Breaker 1', 'closed', 0);
            focus('City: heating and lighting', 'Protection');
            play();
          },
          false
        ),
      region: () => groupRegion('Protection'),
    },
    {
      title: `Complete blackout`,
      content: `In a large grid, one failure can lead to the next. This grid has three plants
sharing 235 MW, and to see the effect clearly its loads have no shedding relays.

We have just disconnected the coal plant. The gas and oil plants must take over its 110 MW: the
frequency falls below what the oil plant's protection accepts (59 Hz), so after a second the oil
plant disconnects too, to protect its turbine. The gas plant alone is then hopelessly overloaded:
it trips as well, and the whole grid goes dark.`,
      effect: () =>
        stage('large', () => {
          focus('Coal plant');
          setByName('Coal plant', 'connected', 0);
          play();
        }),
      region: diagram,
    },
    {
      title: `Complete blackout (2)`,
      content: `In the history, each fall in frequency follows a plant dropping out. Large real
blackouts have followed the same pattern: a first failure, then protections acting one after
another, each correctly protecting its own equipment. Load shedding exists to break this chain.`,
      effect: () =>
        stage('large', () => {
          setByName('Coal plant', 'connected', 0);
          plot(['Gas plant', 'f'], ['Oil plant', 'f']);
          play();
        }),
      region: diagram,
    },
    {
      title: `Cold starting the grid`,
      content: `Restarting a blacked-out grid (a *black start*) is delicate. Here every plant is
disconnected and every load is still switched on. We have just connected the gas plant: it
immediately faces the whole demand of the grid, far more than it can produce, slows down, and its
protection disconnects it again within seconds.`,
      effect: () =>
        stage('blackout', () => {
          focus('Gas plant');
          setByName('Gas plant', 'connected', 1);
          play();
        }),
      region: diagram,
    },
    {
      title: `Cold starting the grid (2)`,
      content: `Try it yourself; the grid is blacked out again. Press **Play**, then:

1. Switch off the loads: select each one and set its connection to Disconnected.
2. Connect one plant: it energises the dead network.
3. Connect the other plants: they are synchronised to the running grid before their breakers close.
4. Bring the loads back one at a time, the resistive ones before the constant-power one, watching
   the frequency.

Keep supply and demand balanced, and raise the plants' setpoints if the frequency stays low.`,
      effect: () => stage('blackout', () => setTab('network')),
      region: diagram,
    },
    {
      title: `Inverters`,
      content: `Solar farms, wind farms and batteries connect to the grid through *inverters*:
power electronics that turn direct current into alternating current. We have added a solar farm at
the city substation. It has no spinning parts: it measures the grid's voltage with a phase-locked
loop and injects current in step with it. Its settings:

1. **State**: following (synchronised but idle), injecting, pulling (charging) or isolated (shut
   down).
2. **Power setpoint and policy**: how much it delivers; the policies are explained at the end.
3. **Rating**: its voltage and power.
4. **Storage**: its energy bank, a small buffer for a solar farm and a large store for a battery.
5. **Solar panels**: area and efficiency. The sunlight is one setting for the whole grid: the sun
   in the corner of the diagram (constant, or a day with or without clouds).`,
      effect: () =>
        stage('settled', () => {
          const city = grid.network.buses.findIndex(
            (b) => b.name === 'City substation'
          );
          try {
            const i = grid.edit({ op: 'solar', bus: city });
            scene.current = 'modified';
            setAdditions((n) => n + 1);
            focus(grid.network.elements[i].name);
          } catch (err) {
            setAddMessage(err instanceof Error ? err.message : String(err));
          }
          setByName('Solar farm 1', 'state', 1);
          play();
        }),
      region: panel,
    },
    {
      title: `Inverters (2)`,
      content: `The **phase-locked loop** (PLL) is how an inverter follows the grid: it keeps an
estimate of the grid's angle and frequency and corrects it from the measured voltage, a little like
a PI controller (its gains set how fast it locks on).

The **voltage support and fault ride-through** settings protect the inverter's semiconductors,
which cannot take overloads the way a heavy machine can: it shuts down when the voltage or
frequency stays outside its band for longer than a set time (0.16 s here). During voltage dips it
can also supply reactive current to hold the voltage up.`,
      effect: () =>
        stage('settled', () => {
          const city = grid.network.buses.findIndex(
            (b) => b.name === 'City substation'
          );
          try {
            const i = grid.edit({ op: 'solar', bus: city });
            scene.current = 'modified';
            setAdditions((n) => n + 1);
            focus(
              grid.network.elements[i].name,
              'Voltage support and fault ride-through'
            );
            setOpenGroup('Voltage support and fault ride-through');
          } catch {
            // already reported on the previous slide
          }
          setByName('Solar farm 1', 'state', 1);
          play();
        }),
      region: () =>
        union(
          groupRegion('Voltage support and fault ride-through'),
          groupRegion('Phase-locked loop')
        ),
    },
    {
      title: `Inverters = instability`,
      content: `Inverters have little protection against drastic swings, so they tend to
disconnect during hard disturbances to protect their semiconductor equipment.

Here two solar farms provide 80 of the city's 150 MW, and the loads have no shedding relays. We
have just disconnected the coal plant. With fewer spinning machines there is less inertia, so the
frequency falls faster than in the large grid before. The solar farms are set like many older
inverters: shut down below 59.3 Hz after 0.16 s. They drop out almost at once, the deficit
doubles, and the gas plant follows.`,
      effect: () =>
        stage('solar', () => {
          focus('Coal plant');
          setByName('Coal plant', 'connected', 0);
          play();
        }),
      region: diagram,
    },
    {
      title: `Inverters = instability (2)`,
      content: `The history shows how quickly it happens: the solar farms' output drops to zero
a fraction of a second after the frequency passes 59.3 Hz. Newer grid codes ask inverters to *ride
through* such events (stay connected through wider bands for longer) and even to help the
frequency, for exactly this reason. Try it: restart the slide's scenario, lower the solar farms'
"Shut down below frequency", and disconnect the coal plant again.`,
      effect: () =>
        stage('solar', () => {
          setByName('Coal plant', 'connected', 0);
          plot(['Gas plant', 'f'], ['City solar farm', 'P_out']);
          play();
        }),
      region: diagram,
    },
    {
      title: `Cold starting with inverters`,
      content: `A grid-following inverter needs a grid to follow: it must synchronise to the
grid's voltage before it can connect, and on a dead network there is nothing to lock onto. We have
just told the city solar farm to inject: it measures no voltage and stays shut down. Inverters like
these cannot start a grid; a synchronous plant has to energise it first.`,
      effect: () =>
        stage('solar_blackout', () => {
          focus('City solar farm');
          setByName('City solar farm', 'state', 1);
          play();
        }),
      region: diagram,
    },
    {
      title: `Cold starting with inverters (2)`,
      content: `Try it yourself; the grid is blacked out. Press **Play**, then:

1. Switch off the loads, and connect the coal plant.
2. Bring back the city's heating, connect the gas plant, then the constant-power load.
3. Set the solar farms to Following: they lock onto the grid. Then set them to Injecting.

Bring the solar farms back after the load: a grid with little load runs fast, above their 60.5 Hz
limit, and they would shut down again.`,
      effect: () => stage('solar_blackout', () => setTab('network')),
      region: diagram,
    },
    {
      title: `Handling renewables: batteries and storage`,
      content: `Solar power comes when the sun shines, not when people need it. In this grid the
sun follows a day that lasts two minutes (the sun in the corner shows the time). This morning the
solar park makes more than the city uses, and the city battery stores the surplus by pulling
50 MW: watch its charge rise as the day goes on. (Energies are scaled down with the day: the
battery holds 2 MWh.)`,
      effect: () =>
        stage('storage', () => {
          focus('City battery');
          play();
        }),
      region: diagram,
    },
    {
      title: `Handling renewables (2)`,
      content: `In the evening the sun sets just as demand rises: we have moved the clock to 17:30
and raised the city's heating to 140 MW. The battery now injects 60 MW from what it stored, and the
frequency holds. Without it the plants would have to cover the whole evening peak (try setting the
battery to Following).

More storage means more flexibility in moving solar energy to when it is needed.`,
      effect: () =>
        stage('storage', () => {
          focus('City battery');
          setByName('Sunlight', 'hour', 17.5);
          setByName('City: heating and lighting', 'P_nominal', 140);
          setByName('City battery', 'state', 1);
          setByName('City battery', 'P_set', 60);
          play();
        }),
      region: diagram,
    },
    {
      title: `Handling renewables (3)`,
      content: `Instead of setting the power by hand, a plant, solar farm or battery can follow a
**policy** for its power setpoint:

1. **Manual**: holds the setpoint you choose.
2. **Constant power**: also holds it, and tries again after its energy bank ran out.
3. **Fill / refill**: runs at full power when its bank is nearly full (above 90%) and charges at
   full power when it is nearly empty (below 10%).
4. **Hold charge**: delivers whatever keeps its bank half full. A solar farm uses it to deliver
   what its panels collect; a battery with it soaks up surpluses and fills gaps.

Try them on the city battery, and change the sunlight in the corner to "Day and night with
passing clouds".`,
      effect: () =>
        stage(
          'storage',
          () => {
            focus('City battery', 'Operation');
            play();
          },
          true
        ),
      region: () => groupRegion('Operation'),
    },
  ]);

  useEffect(() => {
    tour.start();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  return (
    <Simulation>
      <Simulation.Heading title="Electric Grid" tour={tour} />
      <Simulation.Main>
        <Simulation.Sidebar>
          <SideSection ref={simRef} title="Simulation">
            <div className="mb-4 flex flex-wrap gap-4">
              <ToolButton
                onClick={() => setPlaying((p) => !p)}
                disabled={!!stopped}
              >
                {playing ? 'Pause' : 'Play'}
              </ToolButton>
              <ToolButton onClick={() => void restartSettled()}>
                Restart (settled)
              </ToolButton>
              <ToolButton onClick={restartFromRest}>
                Restart from rest
              </ToolButton>
            </div>
            <Slider
              label="Speed"
              value={speed}
              min={SPEED.min}
              max={SPEED.max}
              step={SPEED.step}
              unit="× real time"
              decimals={2}
              onChange={setSpeed}
            />
            <p className="tabular-nums opacity-50">
              t = {time.toFixed(2)} s ·{' '}
              {playing ? `running at ${rate.toFixed(2)}× real time` : 'Paused'}
            </p>
          </SideSection>

          <SideSection ref={paletteRef} title="Add components">
            <Palette
              tool={tool}
              onArm={(t) => {
                setPendingFrom(null);
                setTool(t);
                setAddMessage(null);
              }}
              onCancel={cancelTool}
            />
            <p className="text-sm" role="status">
              {tool
                ? pendingFrom !== null
                  ? `From ${network.buses[pendingFrom].name}: click the bus at the other end (Esc cancels).`
                  : TOOLS.find((x) => x.tool === tool)!.place === 'space'
                    ? 'Click empty space in the diagram to place the bus (Esc cancels).'
                    : TOOLS.find((x) => x.tool === tool)!.place === 'bus'
                      ? 'Click a bus in the diagram to connect it (Esc cancels).'
                      : 'Click the bus where it starts (Esc cancels).'
                : (addMessage ??
                  'Drag a part onto the diagram, or click it and then click the diagram.')}
            </p>
          </SideSection>

          <SideSection
            ref={componentRef}
            title={element ? element.name : 'Component'}
          >
            {element ? (
              <>
                <NameField
                  key={element.index}
                  name={element.name}
                  onRename={(name) => renameElement(element.index, name)}
                />
                <ElementPanel
                  element={element}
                  values={values}
                  onEdit={(j, v) => edit(element.index, j, v)}
                  error={editError}
                  openGroup={openGroup}
                />
                {element.kind !== 'earth' && element.kind !== 'sun' && (
                  <div className="mt-4">
                    <ToolButton onClick={() => removeElement(element.index)}>
                      {element.kind === 'bus'
                        ? 'Delete this bus and everything on it'
                        : 'Delete this component'}
                    </ToolButton>
                    <p className="mt-2 text-sm opacity-70">
                      Or press Delete. A saved state brings it back.
                    </p>
                  </div>
                )}
              </>
            ) : (
              <p className="text-sm">
                Click a component in the network diagram (a bus, power plant,
                solar farm, battery, line, transformer, breaker, series element,
                load, capacitor bank, reactor or the earthing in the corner) to
                see all its properties here and change its settings.
              </p>
            )}
          </SideSection>

          <SideSection ref={statesRef} title="Saved states">
            <div className="mb-4 flex flex-wrap gap-4">
              <ToolButton onClick={saveSnapshot}>Save snapshot</ToolButton>
              <ToolButton
                onClick={() =>
                  snapshot &&
                  loadState(
                    snapshot.text,
                    `the snapshot from t = ${snapshot.time.toFixed(2)} s`
                  )
                }
                disabled={!snapshot}
              >
                Restore snapshot
              </ToolButton>
            </div>
            <div className="mb-4 flex flex-wrap gap-4">
              <ToolButton onClick={downloadState}>Download state</ToolButton>
              <ToolButton onClick={() => fileInput.current?.click()}>
                Load state from file
              </ToolButton>
              <input
                ref={fileInput}
                type="file"
                accept="application/json,.json"
                className="hidden"
                aria-label="State file"
                onChange={(e) => void loadFile(e.target.files?.[0])}
              />
            </div>
            <p className="text-sm opacity-70">
              {snapshot
                ? `Snapshot kept from t = ${snapshot.time.toFixed(2)} s.`
                : 'No snapshot saved yet.'}{' '}
              A state continues exactly where it was saved; the history plot
              starts again.
            </p>
            {stateMessage && (
              <p role="status" className="mt-2 text-sm">
                {stateMessage}
              </p>
            )}
          </SideSection>

          <div ref={exportRef}>
            <DataExport
              filename="grid-history"
              sheetName="History"
              description={`The recorded history (every ${SAMPLE_S * 1000} ms of simulated time, the last ${HISTORY_S} s): every property of every component.`}
              columns={exportColumns}
              rows={() => history.current}
            />
          </div>
        </Simulation.Sidebar>

        <div ref={viewRef} className="min-w-0 flex-1 p-8">
          {stopped && (
            <p role="alert" className="mb-4 bg-red-100 p-4 text-red-900">
              The simulation was stopped: {stopped} Restart, or load a saved
              state, to continue.
            </p>
          )}
          <Tabs
            value={tab}
            onChange={setTab}
            tabs={[
              {
                id: 'network',
                label: 'Network',
                content: (
                  <NetworkDiagram
                    buses={network.buses}
                    elements={network.elements}
                    values={values}
                    selected={selected}
                    onSelect={setSelected}
                    tool={tool}
                    pendingFrom={pendingFrom}
                    onPlace={place}
                  />
                ),
              },
              {
                id: 'history',
                label: 'History',
                content: (
                  <VariablePlot
                    // the variable keys change on Restart
                    key={version}
                    mode="line"
                    variables={variables}
                    points={samples}
                    defaultX="time"
                    defaultY={defaultAxes.y}
                    defaultY2={defaultAxes.y2 || undefined}
                    axes={plotAxes}
                    onAxesChange={setAxes}
                    onClear={() => {
                      history.current = [];
                      refresh(true);
                    }}
                    clearLabel="Clear history"
                    caption={(n) =>
                      `${n} recorded sample${n === 1 ? '' : 's'}, one every ${SAMPLE_S * 1000} ms of simulated time. Only the last ${HISTORY_S} s are kept.`
                    }
                  />
                ),
              },
            ]}
          />
        </div>
      </Simulation.Main>
      <Simulation.Footer></Simulation.Footer>
      <TourView tour={tour} />
    </Simulation>
  );
}

// ---- sidebar: the selected element ---------------------------------------------------------------------------------

function ElementPanel({
  element,
  values,
  onEdit,
  error,
  openGroup = null,
}: {
  element: GridElement;
  values: Float64Array;
  onEdit: (prop: number, value: number) => void;
  error: string | null;
  /** A folded group to show unfolded (the tour points at it) */
  openGroup?: string | null;
}) {
  const value = (j: number) => values[element.offset + j];
  const items = element.props.map((p, j) => ({ p, j }));
  const groupsOf = (list: typeof items) => {
    const groups: { name: string; items: typeof items }[] = [];
    for (const item of list) {
      const g = groups.find((x) => x.name === item.p.group);
      if (g) g.items.push(item);
      else groups.push({ name: item.p.group, items: [item] });
    }
    return groups;
  };
  const settings = groupsOf(items.filter(({ p }) => p.editable));
  const readouts = groupsOf(items.filter(({ p }) => !p.editable));

  return (
    <>
      <p className="mb-6 text-sm">{element.description}</p>
      {error && (
        <p role="alert" className="mb-4 bg-red-100 p-2 text-sm text-red-900">
          {error}
        </p>
      )}
      {settings.map((g) => (
        <details
          key={g.name}
          open={g.name === openGroup || !ADVANCED_GROUP.test(g.name)}
          data-group={g.name}
          className="border-primary-200 mb-4 border-b pb-2"
        >
          <summary className="mb-4 cursor-pointer font-semibold">
            {g.name}
          </summary>
          {g.items.map(({ p, j }) =>
            p.options.length > 0 ? (
              <ChoiceSetting
                key={p.key}
                prop={p}
                value={value(j)}
                onChange={(v) => onEdit(j, v)}
              />
            ) : (
              <NumberSetting
                key={p.key}
                prop={p}
                value={value(j)}
                onChange={(v) => onEdit(j, v)}
              />
            )
          )}
        </details>
      ))}
      {readouts.map((g) => (
        <table key={g.name} className="mb-4 w-full text-sm">
          {readouts.length > 1 && (
            <caption className="mb-1 text-left font-semibold">{g.name}</caption>
          )}
          <tbody>
            {g.items.map(({ p, j }) => (
              <tr key={p.key} className="border-primary-200 border-b">
                <td className="py-1 pr-2">{p.label}</td>
                <td className="py-1 text-right tabular-nums">
                  {formatValue(value(j), p)}
                </td>
              </tr>
            ))}
          </tbody>
        </table>
      ))}
    </>
  );
}

/** The selected component's name, editable (applied on Enter or leaving the field) */
function NameField({
  name,
  onRename,
}: {
  name: string;
  onRename: (name: string) => void;
}) {
  const id = useId();
  const [text, setText] = useState(name);
  const commit = () => {
    if (text.trim() !== name) onRename(text.trim());
  };
  return (
    <div className="mb-4">
      <label htmlFor={id} className="mb-1 block text-sm font-medium">
        Name
      </label>
      <input
        id={id}
        value={text}
        maxLength={48}
        onChange={(e) => setText(e.target.value)}
        onBlur={commit}
        onKeyDown={(e) => {
          if (e.key === 'Enter') commit();
          if (e.key === 'Escape') setText(name);
        }}
        className="w-full bg-white p-2"
      />
    </div>
  );
}

/** A choice: buttons for up to four options, a dropdown for more */
function ChoiceSetting({
  prop: p,
  value,
  onChange,
}: {
  prop: GridProp;
  value: number;
  onChange: (value: number) => void;
}) {
  const current = Math.round(value);
  if (p.options.length > 4)
    return (
      <label className="mb-6 block">
        <span className="mb-1 block font-medium">{p.label}</span>
        <select
          value={current}
          onChange={(e) => onChange(Number(e.target.value))}
          className="w-full bg-white p-2"
        >
          {p.options.map((option, i) => (
            <option key={option} value={i}>
              {option}
            </option>
          ))}
        </select>
      </label>
    );
  return (
    <div className="mb-6">
      <div className="mb-1 font-medium">{p.label}</div>
      <div role="radiogroup" aria-label={p.label} className="grid gap-2">
        {p.options.map((option, i) => (
          <button
            key={option}
            type="button"
            role="radio"
            aria-checked={current === i}
            onClick={() => onChange(i)}
            className={`cursor-pointer p-2 px-3 text-left text-sm ${
              current === i
                ? 'bg-primary-600 text-white'
                : 'bg-primary-200 hover:bg-primary-300'
            }`}
          >
            {option}
          </button>
        ))}
      </div>
    </div>
  );
}

/** A number: a slider over the allowed range plus a box to type an exact value (applied on Enter or leaving it) */
function NumberSetting({
  prop: p,
  value,
  onChange,
}: {
  prop: GridProp;
  value: number;
  onChange: (value: number) => void;
}) {
  const id = useId();
  // the text being typed; null shows the live value
  const [text, setText] = useState<string | null>(null);
  const shown = Number.isFinite(value) ? value : p.min;
  const commit = () => {
    if (text === null) return;
    const v = Number(text);
    setText(null);
    if (text.trim() !== '' && Number.isFinite(v)) onChange(v);
  };
  return (
    <div className="mb-6">
      <div className="mb-1 flex items-baseline justify-between gap-2">
        <label htmlFor={id} className="font-medium">
          {p.label}
        </label>
        <span className="flex shrink-0 items-baseline gap-1 text-sm">
          <input
            type="number"
            aria-label={`${p.label} (${p.unit || 'value'})`}
            min={p.min}
            max={p.max}
            step={p.step}
            value={text ?? shown.toFixed(p.decimals)}
            onChange={(e) => setText(e.target.value)}
            onBlur={commit}
            onKeyDown={(e) => {
              if (e.key === 'Enter') commit();
              if (e.key === 'Escape') setText(null);
            }}
            className="w-24 bg-white px-1 text-right tabular-nums"
          />
          {p.unit}
        </span>
      </div>
      <input
        id={id}
        type="range"
        min={p.min}
        max={p.max}
        step={p.step}
        value={Math.min(p.max, Math.max(p.min, shown))}
        onChange={(e) => onChange(Number(e.target.value))}
        className="accent-primary-600 w-full"
      />
    </div>
  );
}

function formatValue(
  v: number,
  p: { options: string[]; decimals: number; unit: string }
) {
  if (!Number.isFinite(v)) return '–';
  if (p.options.length > 0) return p.options[Math.round(v)] ?? '–';
  return `${v.toFixed(p.decimals)}${p.unit ? ` ${p.unit}` : ''}`;
}

// ---- the one-line diagram ------------------------------------------------------------------------------------------

/** Where a branch to `toward` meets the bar of `bus`: the closest point on the bar. */
function attach(bus: GridBus, toward: { x: number; y: number }) {
  if (bus.hidden) return { x: bus.x, y: bus.y };
  const half = bus.width / 2;
  return {
    x: Math.min(bus.x + half, Math.max(bus.x - half, toward.x)),
    y: bus.y,
  };
}

function NetworkDiagram({
  buses,
  elements,
  values,
  selected,
  onSelect,
  tool,
  pendingFrom,
  onPlace,
}: {
  buses: GridBus[];
  elements: GridElement[];
  values: Float64Array;
  selected: number | null;
  onSelect: (index: number | null) => void;
  /** Armed palette item: clicks place it instead of selecting */
  tool: Tool | null;
  /** First bus of a line or breaker being drawn */
  pendingFrom: number | null;
  onPlace: (
    tool: Tool,
    point: { x: number; y: number },
    bus: number | null
  ) => void;
}) {
  const svg = useRef<SVGSVGElement>(null);
  const [pointer, setPointer] = useState<{ x: number; y: number } | null>(null);
  /** Screen position to diagram coordinates */
  const toDiagram = (clientX: number, clientY: number) => {
    const ctm = svg.current?.getScreenCTM();
    if (!ctm) return { x: 0, y: 0 };
    const p = new DOMPoint(clientX, clientY).matrixTransform(ctm.inverse());
    return { x: p.x, y: p.y };
  };
  /** The visible bus whose bar is under a diagram point, if any */
  const busAt = (p: { x: number; y: number }) => {
    const i = buses.findIndex(
      (b) =>
        !b.hidden &&
        !b.removed &&
        Math.abs(p.y - b.y) <= BUS_HIT &&
        Math.abs(p.x - b.x) <= b.width / 2 + BUS_HIT / 2
    );
    return i >= 0 ? i : null;
  };
  const armed = tool !== null;
  const valueOf = (e: GridElement, key: string) => {
    const j = e.props.findIndex((p) => p.key === key);
    return j >= 0 ? values[e.offset + j] : NaN;
  };
  const busElement = (b: number) =>
    elements.find((e) => e.kind === 'bus' && e.buses[0] === b);
  // branches between the same two buses are bowed apart: 0, +36, -36, +72, ... (diagram units at the middle)
  const bends = useMemo(() => {
    const seen = new Map<string, number>();
    const out = new Map<number, number>();
    for (const e of elements) {
      if (e.buses.length !== 2) continue;
      const key = [...e.buses].sort((a, b) => a - b).join('-');
      const k = seen.get(key) ?? 0;
      seen.set(key, k + 1);
      out.set(e.index, k === 0 ? 0 : (k % 2 ? 1 : -1) * Math.ceil(k / 2) * 36);
    }
    return out;
  }, [elements]);

  return (
    <figure>
      <svg
        ref={svg}
        viewBox="0 0 1000 600"
        className={`w-full max-w-5xl bg-white select-none ${armed ? 'cursor-crosshair' : ''}`}
        role="group"
        aria-label="Network diagram"
        onClick={(ev) => {
          if (!tool) return onSelect(null);
          const p = toDiagram(ev.clientX, ev.clientY);
          onPlace(tool, p, busAt(p));
        }}
        onMouseMove={(ev) =>
          pendingFrom !== null && setPointer(toDiagram(ev.clientX, ev.clientY))
        }
        onDragOver={(ev) => {
          if (!ev.dataTransfer.types.includes(DRAG_TYPE)) return;
          ev.preventDefault();
          ev.dataTransfer.dropEffect = 'copy';
        }}
        onDrop={(ev) => {
          const t = ev.dataTransfer.getData(DRAG_TYPE) as Tool;
          if (!TOOLS.some((x) => x.tool === t)) return;
          ev.preventDefault();
          const p = toDiagram(ev.clientX, ev.clientY);
          setPointer(p);
          onPlace(t, p, busAt(p));
        }}
      >
        {pendingFrom !== null && pointer && (
          <line
            x1={buses[pendingFrom].x}
            y1={buses[pendingFrom].y}
            x2={pointer.x}
            y2={pointer.y}
            strokeWidth={3}
            strokeDasharray="8 6"
            className="stroke-primary-600 pointer-events-none"
          />
        )}
        {elements
          .filter((e) => e.kind !== 'bus' && e.kind !== 'removed')
          .map((e) => (
            <Part
              key={e.index}
              element={e}
              selected={selected === e.index}
              onSelect={onSelect}
              armed={armed}
            >
              <ElementShape
                element={e}
                buses={buses}
                valueOf={valueOf}
                bend={bends.get(e.index) ?? 0}
              />
            </Part>
          ))}
        {buses.map((b, i) => {
          if (b.hidden || b.removed) return null;
          const e = busElement(i);
          const pu = e ? valueOf(e, 'Vpu') : NaN;
          const content = (
            <>
              <line
                x1={b.x - b.width / 2}
                x2={b.x + b.width / 2}
                y1={b.y}
                y2={b.y}
                strokeWidth={8}
                className="stroke-slate-800"
                strokeLinecap="square"
              />
              <text
                x={b.x}
                y={b.y - 14}
                textAnchor="middle"
                className="fill-slate-800 stroke-white [stroke-width:4px] text-[13px] [paint-order:stroke]"
              >
                {b.name}
              </text>
              <text
                x={b.x}
                y={b.y + 24}
                textAnchor="middle"
                className={`text-[13px] tabular-nums ${voltageClass(pu)}`}
              >
                {Number.isFinite(pu) ? `${pu.toFixed(3)} pu` : '–'}
              </text>
            </>
          );
          return e ? (
            <Part
              key={`bus${i}`}
              element={e}
              selected={selected === e.index || pendingFrom === i}
              onSelect={onSelect}
              armed={armed}
              onPlaceHere={
                tool ? () => onPlace(tool, { x: b.x, y: b.y }, i) : undefined
              }
            >
              {content}
            </Part>
          ) : (
            <g key={`bus${i}`}>{content}</g>
          );
        })}
      </svg>
      <figcaption className="mt-2 text-sm opacity-70">
        One-line diagram: each line stands for all three phases. Bus voltages
        are shown in per unit (1 pu = the voltage the generators feeding the bus
        are set to); green is within 5% of it, – means nothing sets it yet.
        Click a component to select it; drag parts from Add components onto it
        to extend the grid.
      </figcaption>
    </figure>
  );
}

const voltageClass = (pu: number) =>
  !Number.isFinite(pu)
    ? 'fill-slate-500'
    : Math.abs(pu - 1) <= 0.05
      ? 'fill-primary-700'
      : 'fill-red-700';

/** A clickable element: a wide invisible hit area around its drawing, plus the selection highlight. */
function Part({
  element,
  selected,
  onSelect,
  armed = false,
  onPlaceHere,
  children,
}: {
  element: GridElement;
  selected: boolean;
  onSelect: (index: number) => void;
  /** A palette item is armed: let clicks through to the diagram, which places it */
  armed?: boolean;
  /** Keyboard placement on this element (buses), while a palette item is armed */
  onPlaceHere?: () => void;
  children: ReactNode;
}) {
  return (
    <g
      role="button"
      tabIndex={0}
      aria-label={element.name}
      aria-pressed={selected}
      onClick={(ev) => {
        if (armed) return;
        ev.stopPropagation();
        onSelect(element.index);
      }}
      onKeyDown={(ev) => {
        if (ev.key === 'Enter' || ev.key === ' ') {
          ev.preventDefault();
          if (onPlaceHere) onPlaceHere();
          else if (!armed) onSelect(element.index);
        }
      }}
      className={`group cursor-pointer outline-none ${selected ? 'selected' : ''}`}
    >
      {children}
    </g>
  );
}

function ElementShape({
  element: e,
  buses,
  valueOf,
  bend = 0,
}: {
  element: GridElement;
  buses: GridBus[];
  valueOf: (e: GridElement, key: string) => number;
  /** Sideways offset of a branch's middle, to keep parallel branches apart */
  bend?: number;
}) {
  // green when the element is selected (`selected` class on its group, see Part), darker on hover
  const stroke =
    'stroke-slate-600 group-hover:stroke-slate-900 group-focus-visible:stroke-primary-600 group-[.selected]:stroke-primary-600';
  // white halo so labels stay readable where they cross a line
  const label =
    'fill-slate-700 stroke-white text-[12px] [paint-order:stroke] [stroke-width:4px]';
  const reading =
    'fill-slate-700 stroke-white text-[12px] tabular-nums [paint-order:stroke] [stroke-width:4px]';

  if (e.kind === 'earth') {
    const at = { x: e.dx, y: e.dy };
    return (
      <>
        <rect
          x={at.x - 26}
          y={at.y - 26}
          width={52}
          height={52}
          fill="transparent"
        />
        <line
          x1={at.x}
          y1={at.y - 20}
          x2={at.x}
          y2={at.y}
          strokeWidth={3}
          className={stroke}
        />
        {[18, 12, 6].map((w, i) => (
          <line
            key={w}
            x1={at.x - w}
            x2={at.x + w}
            y1={at.y + i * 6}
            y2={at.y + i * 6}
            strokeWidth={3}
            className={stroke}
          />
        ))}
        <text x={at.x + 24} y={at.y + 6} className={label}>
          {e.name}
        </text>
      </>
    );
  }

  if (e.kind === 'sun') {
    // the sun with its rays, the sunlight now and the time of day
    const at = { x: e.dx, y: e.dy };
    const light = valueOf(e, 'light');
    const hour = valueOf(e, 'hour');
    const clock = Number.isFinite(hour)
      ? `${String(Math.floor(hour)).padStart(2, '0')}:${String(Math.floor((hour % 1) * 60)).padStart(2, '0')}`
      : '';
    return (
      <>
        <rect
          x={at.x - 30}
          y={at.y - 30}
          width={60}
          height={60}
          fill="transparent"
        />
        {Array.from({ length: 8 }, (_, k) => {
          const a = (k * Math.PI) / 4;
          return (
            <line
              key={k}
              x1={at.x + Math.cos(a) * 17}
              y1={at.y + Math.sin(a) * 17}
              x2={at.x + Math.cos(a) * 24}
              y2={at.y + Math.sin(a) * 24}
              strokeWidth={2.5}
              className={stroke}
            />
          );
        })}
        <circle
          cx={at.x}
          cy={at.y}
          r={12}
          strokeWidth={2.5}
          className={`${light > 0 ? 'fill-yellow-300' : 'fill-slate-300'} ${stroke}`}
        />
        <text x={at.x} y={at.y + 42} textAnchor="middle" className={reading}>
          {Number.isFinite(light) ? `${light.toFixed(0)} W/m²` : '–'}
        </text>
        <text x={at.x} y={at.y + 58} textAnchor="middle" className={reading}>
          {clock}
        </text>
      </>
    );
  }

  if (e.buses.length === 2) {
    const a = buses[e.buses[0]];
    const b = buses[e.buses[1]];
    const p = attach(a, b);
    const q = attach(b, a);
    // a quadratic curve through `mid` (a straight line when bend = 0); its tangent there is parallel to q - p
    const len = Math.hypot(q.x - p.x, q.y - p.y) || 1;
    const normal = { x: -(q.y - p.y) / len, y: (q.x - p.x) / len };
    const mid = {
      x: (p.x + q.x) / 2 + normal.x * bend,
      y: (p.y + q.y) / 2 + normal.y * bend,
    };
    const control = {
      x: (p.x + q.x) / 2 + normal.x * 2 * bend,
      y: (p.y + q.y) / 2 + normal.y * 2 * bend,
    };
    const d = `M ${p.x} ${p.y} Q ${control.x} ${control.y} ${q.x} ${q.y}`;
    const angle = (Math.atan2(q.y - p.y, q.x - p.x) * 180) / Math.PI;
    // the invisible wide stroke makes thin lines easy to click
    const hit = (
      <path d={d} fill="none" stroke="transparent" strokeWidth={22} />
    );
    const wire = <path d={d} fill="none" strokeWidth={3} className={stroke} />;
    if (e.kind === 'line')
      return (
        <>
          {hit}
          {wire}
          <text x={mid.x} y={mid.y - 10} textAnchor="middle" className={label}>
            {e.name}
          </text>
        </>
      );
    if (e.kind === 'transformer')
      return (
        <>
          {hit}
          {wire}
          {[-9, 9].map((d) => (
            <circle
              key={d}
              cx={mid.x + d}
              cy={mid.y}
              r={14}
              strokeWidth={3}
              className={`fill-white ${stroke}`}
            />
          ))}
          <text x={mid.x} y={mid.y + 34} textAnchor="middle" className={label}>
            {e.name}
          </text>
        </>
      );
    if (e.kind === 'series') {
      // the symbol drawn along the branch: resistor zig-zag, reactor coil or capacitor plates
      const what = e.variant;
      return (
        <>
          {hit}
          {wire}
          <g transform={`rotate(${angle} ${mid.x} ${mid.y})`}>
            <rect
              x={mid.x - 20}
              y={mid.y - 10}
              width={40}
              height={20}
              className="fill-white"
            />
            {what === 'r' && (
              <path
                d={`M ${mid.x - 20} ${mid.y} l 4 -8 l 6 16 l 6 -16 l 6 16 l 6 -16 l 6 16 l 4 -8`}
                fill="none"
                strokeWidth={2.5}
                className={stroke}
              />
            )}
            {what === 'l' && (
              <path
                d={`M ${mid.x - 20} ${mid.y} a 5 6 0 0 1 10 0 a 5 6 0 0 1 10 0 a 5 6 0 0 1 10 0 a 5 6 0 0 1 10 0`}
                fill="none"
                strokeWidth={2.5}
                className={stroke}
              />
            )}
            {what === 'c' && (
              <>
                <line
                  x1={mid.x - 20}
                  y1={mid.y}
                  x2={mid.x - 4}
                  y2={mid.y}
                  strokeWidth={3}
                  className={stroke}
                />
                <line
                  x1={mid.x + 4}
                  y1={mid.y}
                  x2={mid.x + 20}
                  y2={mid.y}
                  strokeWidth={3}
                  className={stroke}
                />
                {[-4, 4].map((d) => (
                  <line
                    key={d}
                    x1={mid.x + d}
                    y1={mid.y - 10}
                    x2={mid.x + d}
                    y2={mid.y + 10}
                    strokeWidth={3}
                    className={stroke}
                  />
                ))}
              </>
            )}
          </g>
          <text x={mid.x} y={mid.y - 16} textAnchor="middle" className={label}>
            {e.name}
          </text>
        </>
      );
    }
    // breaker: filled square when closed, hollow when open, red when tripped
    const closed = valueOf(e, 'closed') > 0.5;
    const tripped = valueOf(e, 'tripped') > 0.5;
    return (
      <>
        {hit}
        {wire}
        <rect
          x={mid.x - 11}
          y={mid.y - 11}
          width={22}
          height={22}
          strokeWidth={3}
          transform={`rotate(${angle} ${mid.x} ${mid.y})`}
          className={`${stroke} ${
            tripped ? 'fill-red-500' : closed ? 'fill-slate-700' : 'fill-white'
          }`}
        />
        <text x={mid.x + 18} y={mid.y - 14} className={label}>
          {e.name} ({tripped ? 'tripped' : closed ? 'closed' : 'open'})
        </text>
      </>
    );
  }

  const bus = buses[e.buses[0]];
  const at = { x: bus.x + e.dx, y: bus.y + e.dy };
  const from = attach(bus, at);
  const lead = (toY = at.y) => (
    <line
      x1={from.x}
      y1={from.y}
      x2={at.x}
      y2={toY}
      strokeWidth={3}
      className={stroke}
    />
  );

  if (e.kind === 'generator') {
    const f = valueOf(e, 'f');
    const off = valueOf(e, 'connected') < 0.5;
    return (
      <>
        {lead()}
        {off && (
          // the open breaker between the plant and its bus
          <rect
            x={(from.x + at.x) / 2 - 7}
            y={(from.y + at.y) / 2 - 7}
            width={14}
            height={14}
            strokeWidth={2.5}
            className={`fill-white ${stroke}`}
          />
        )}
        <circle
          cx={at.x}
          cy={at.y}
          r={24}
          strokeWidth={3}
          className={`${off ? 'fill-red-100' : 'fill-white'} ${stroke}`}
        />
        <path
          d={`M ${at.x - 12} ${at.y} q 6 -10 12 0 t 12 0`}
          fill="none"
          strokeWidth={2.5}
          className={stroke}
        />
        <text x={at.x} y={at.y + 44} textAnchor="middle" className={label}>
          {e.name}
        </text>
        <text x={at.x} y={at.y + 60} textAnchor="middle" className={reading}>
          {Number.isFinite(f) ? `${f.toFixed(2)} Hz` : '–'}
        </text>
        {off && (
          <text
            x={at.x}
            y={at.y + 76}
            textAnchor="middle"
            className="fill-red-700 text-[12px]"
          >
            disconnected
          </text>
        )}
      </>
    );
  }

  if (e.kind === 'inverter') {
    // a box with a DC bar and an AC wave, split by a diagonal; red when shut down
    const P = valueOf(e, 'P_out');
    const isolated = Math.round(valueOf(e, 'state')) === 3;
    return (
      <>
        {lead()}
        <rect
          x={at.x - 22}
          y={at.y - 22}
          width={44}
          height={44}
          strokeWidth={3}
          className={`${isolated ? 'fill-red-100' : 'fill-white'} ${stroke}`}
        />
        <line
          x1={at.x - 22}
          y1={at.y + 22}
          x2={at.x + 22}
          y2={at.y - 22}
          strokeWidth={2}
          className={stroke}
        />
        <line
          x1={at.x - 16}
          y1={at.y - 10}
          x2={at.x - 4}
          y2={at.y - 10}
          strokeWidth={2.5}
          className={stroke}
        />
        <path
          d={`M ${at.x + 2} ${at.y + 10} q 4 -7 8 0 t 8 0`}
          fill="none"
          strokeWidth={2.5}
          className={stroke}
        />
        <text x={at.x} y={at.y + 42} textAnchor="middle" className={label}>
          {e.name}
        </text>
        <text x={at.x} y={at.y + 58} textAnchor="middle" className={reading}>
          {isolated
            ? 'shut down'
            : Math.round(valueOf(e, 'state')) === 0
              ? 'following'
              : Number.isFinite(P)
                ? `${P.toFixed(1)} MW`
                : '–'}
        </text>
      </>
    );
  }

  if (e.kind === 'shunt') {
    const capacitor = e.variant === 'capacitor';
    return (
      <>
        {lead(at.y - 16)}
        <rect
          x={at.x - 16}
          y={at.y - 18}
          width={32}
          height={36}
          fill="transparent"
        />
        {capacitor ? (
          [-16, -8].map((d) => (
            <line
              key={d}
              x1={at.x - 14}
              y1={at.y + d}
              x2={at.x + 14}
              y2={at.y + d}
              strokeWidth={3}
              className={stroke}
            />
          ))
        ) : (
          <path
            d={`M ${at.x} ${at.y - 16} a 6 5 0 0 1 0 10 a 6 5 0 0 1 0 10 a 6 5 0 0 1 0 10`}
            fill="none"
            strokeWidth={2.5}
            className={stroke}
          />
        )}
        <text x={at.x} y={at.y + 30} textAnchor="middle" className={label}>
          {e.name}
        </text>
      </>
    );
  }

  // load: a line down to an arrowhead; hollow and marked when disconnected
  const off = valueOf(e, 'connected') < 0.5;
  return (
    <>
      {lead(at.y - 14)}
      <path
        d={`M ${at.x - 12} ${at.y - 16} L ${at.x + 12} ${at.y - 16} L ${at.x} ${at.y + 4} Z`}
        strokeWidth={2}
        className={`${off ? 'fill-white' : 'fill-slate-600'} ${stroke}`}
      />
      <text x={at.x} y={at.y + 22} textAnchor="middle" className={label}>
        {e.name.replace(/^City: /, '').replace(/^(Load \d+) \(.*\)$/, '$1')}
      </text>
      {off && (
        <text
          x={at.x}
          y={at.y + 38}
          textAnchor="middle"
          className="fill-red-700 text-[12px]"
        >
          disconnected
        </text>
      )}
    </>
  );
}

// ---- palette -------------------------------------------------------------------------------------------------------

function Palette({
  tool,
  onArm,
  onCancel,
}: {
  tool: Tool | null;
  onArm: (tool: Tool) => void;
  onCancel: () => void;
}) {
  return (
    <div className="mb-4 grid grid-cols-2 gap-2">
      {TOOLS.map(({ tool: t, label }) => (
        <button
          key={t}
          type="button"
          draggable
          aria-pressed={tool === t}
          onDragStart={(ev) => {
            ev.dataTransfer.setData(DRAG_TYPE, t);
            ev.dataTransfer.effectAllowed = 'copy';
            onArm(t);
          }}
          onClick={() => (tool === t ? onCancel() : onArm(t))}
          className={`flex cursor-grab items-center gap-2 p-2 text-left text-sm active:cursor-grabbing ${
            tool === t
              ? 'bg-primary-600 text-white'
              : 'bg-primary-200 hover:bg-primary-300'
          }`}
        >
          <PaletteIcon tool={t} />
          {label}
        </button>
      ))}
    </div>
  );
}

/** Small versions of the diagram symbols */
function PaletteIcon({ tool }: { tool: Tool }) {
  const common = {
    fill: 'none',
    stroke: 'currentColor',
    strokeWidth: 2.5,
  } as const;
  const letter = (t: string) => (
    <text x={24} y={12} fontSize={10} fill="currentColor">
      {t}
    </text>
  );
  return (
    <svg viewBox="0 0 32 32" className="h-7 w-7 shrink-0" aria-hidden>
      {tool === 'bus' && (
        <line x1={4} y1={16} x2={28} y2={16} {...common} strokeWidth={5} />
      )}
      {tool === 'generator' && (
        <>
          <circle cx={16} cy={16} r={11} {...common} />
          <path d="M 10 16 q 3 -5 6 0 t 6 0" {...common} strokeWidth={2} />
        </>
      )}
      {(tool === 'solar' || tool === 'battery') && (
        <>
          <rect x={5} y={5} width={22} height={22} {...common} />
          <line x1={5} y1={27} x2={27} y2={5} {...common} strokeWidth={1.5} />
          <line x1={8} y1={11} x2={14} y2={11} {...common} strokeWidth={2} />
          <path d="M 17 21 q 2 -4 4 0 t 4 0" {...common} strokeWidth={2} />
          {tool === 'solar' && (
            <circle cx={27} cy={5} r={3.5} fill="currentColor" />
          )}
        </>
      )}
      {(tool === 'cp_load' || tool === 'res_load') && (
        <>
          <line x1={16} y1={3} x2={16} y2={18} {...common} />
          <path d="M 9 17 L 23 17 L 16 28 Z" fill="currentColor" />
          {letter(tool === 'cp_load' ? 'P' : 'R')}
        </>
      )}
      {tool === 'capacitor' && (
        <>
          <line x1={16} y1={3} x2={16} y2={13} {...common} />
          <line x1={7} y1={13} x2={25} y2={13} {...common} strokeWidth={3} />
          <line x1={7} y1={19} x2={25} y2={19} {...common} strokeWidth={3} />
          <line x1={16} y1={19} x2={16} y2={29} {...common} />
        </>
      )}
      {tool === 'reactor' && (
        <>
          <line x1={16} y1={2} x2={16} y2={7} {...common} />
          <path
            d="M 16 7 a 5 4 0 0 1 0 8 a 5 4 0 0 1 0 8 a 5 4 0 0 1 0 8"
            {...common}
            strokeWidth={2}
          />
        </>
      )}
      {tool === 'line' && <line x1={4} y1={26} x2={28} y2={6} {...common} />}
      {tool === 'transformer' && (
        <>
          <line x1={1} y1={16} x2={31} y2={16} {...common} />
          <circle cx={12} cy={16} r={7} {...common} />
          <circle cx={20} cy={16} r={7} {...common} fill="none" />
        </>
      )}
      {tool === 'breaker' && (
        <>
          <line x1={2} y1={16} x2={30} y2={16} {...common} />
          <rect x={10} y={10} width={12} height={12} fill="currentColor" />
        </>
      )}
      {tool === 'series_r' && (
        <path
          d="M 2 16 h 5 l 2 -6 l 4 12 l 4 -12 l 4 12 l 4 -12 l 2 6 h 3"
          {...common}
          strokeWidth={2}
        />
      )}
      {tool === 'series_l' && (
        <path
          d="M 2 18 h 4 a 4 5 0 0 1 8 0 a 4 5 0 0 1 8 0 a 4 5 0 0 1 8 0 h 0"
          {...common}
          strokeWidth={2}
        />
      )}
      {tool === 'series_c' && (
        <>
          <line x1={2} y1={16} x2={13} y2={16} {...common} />
          <line x1={13} y1={7} x2={13} y2={25} {...common} strokeWidth={3} />
          <line x1={19} y1={7} x2={19} y2={25} {...common} strokeWidth={3} />
          <line x1={19} y1={16} x2={30} y2={16} {...common} />
        </>
      )}
    </svg>
  );
}

// ---- small pieces --------------------------------------------------------------------------------------------------

function SideSection({
  title,
  children,
  ref,
}: {
  title: string;
  children: ReactNode;
  ref?: Ref<HTMLElement>;
}) {
  return (
    <section ref={ref} className="mb-10">
      <h2 className="mb-6 text-xl">{title}</h2>
      {children}
    </section>
  );
}

function ToolButton({
  children,
  onClick,
  disabled,
}: {
  children: ReactNode;
  onClick: () => void;
  disabled?: boolean;
}) {
  return (
    <button
      onClick={onClick}
      disabled={disabled}
      type="button"
      className="relative cursor-pointer bg-slate-500 p-2 px-3 text-white before:absolute before:-inset-1 before:block before:w-0 before:bg-slate-700 before:transition-all hover:before:w-[calc(100%+8px)] disabled:cursor-not-allowed disabled:opacity-50 disabled:before:hidden"
    >
      <span className="relative">{children}</span>
    </button>
  );
}
