// Browser-side binding for the grid EMT engine built by interface/grid/build.sh (compute/grid plus src/grid_wasm.cpp).
// The engine runs in the browser. grid_wasm.cpp builds a demo network and describes it once as a list of elements with
// properties; afterwards `read()` returns the current value of every property in one array, in the same order.

interface GridModule {
  HEAPF64: Float64Array;
  UTF8ToString(ptr: number): string;
  stringToNewUTF8(text: string): number;
  _malloc(bytes: number): number;
  _free(ptr: number): void;
  _gr_create(): number;
  _gr_describe(): number;
  _gr_error(): number;
  _gr_prop_count(): number;
  _gr_dt(): number;
  _gr_time(): number;
  _gr_step(n: number): number;
  _gr_read(out: number): void;
  _gr_set(element: number, prop: number, value: number): number;
  _gr_save(): number;
  _gr_load(text: number): number;
  _gr_edit(text: number): number;
}

export type ElementKind =
  | 'bus'
  | 'generator'
  | 'inverter'
  | 'transformer'
  | 'line'
  | 'breaker'
  | 'series'
  | 'load'
  | 'shunt'
  | 'earth'
  /** The global sunlight setting (no bus; drawn at `dx`, `dy`). */
  | 'sun'
  /** A deleted component: kept (without name, buses or properties) so every other index stays the same. */
  | 'removed';

export interface GridProp {
  /** Heading the property is listed under (e.g. "Power", "Governor (steam turbine)", "Readouts"). */
  group: string;
  key: string;
  label: string;
  /** Empty for unitless values and choices. */
  unit: string;
  decimals: number;
  editable: boolean;
  /** Range of an editable number; for a choice 0 … options.length − 1. */
  min: number;
  max: number;
  step: number;
  /** Non-empty for a choice: the value is the index of the chosen option (e.g. a breaker's Open / Closed). */
  options: string[];
}

export interface GridElement {
  /** Index of the element, as `set()` expects it. */
  index: number;
  kind: ElementKind;
  /** Which kind of a kind: `solar`/`battery` (inverter), `capacitor`/`reactor` (shunt), `r`/`l`/`c` (series), `cp`/`res` (load); else empty. */
  variant: string;
  name: string;
  description: string;
  /**
   * Bus indices: one for a bus or a one-bus element (generator, inverter, load, shunt); two (from, to) for a branch
   * (transformer, line, breaker, series element); none for the earthing.
   */
  buses: number[];
  /** Diagram offset of a one-bus element from its bus; the diagram position of an element without a bus. */
  dx: number;
  dy: number;
  props: GridProp[];
  /** Position of the element's first property in the array `read()` returns. */
  offset: number;
}

export interface GridBus {
  name: string;
  /** Diagram position, in a 1000 × 600 box. */
  x: number;
  y: number;
  /** Length of the bus bar in the diagram. */
  width: number;
  /** A junction drawn as a point; it has no element of its own. */
  hidden: boolean;
  /** Deleted (not drawn; kept so bus indices stay the same). */
  removed: boolean;
}

export interface GridDescription {
  buses: GridBus[];
  elements: GridElement[];
}

/**
 * A component the user adds: a bus at a diagram position (in the 1000 × 600 box), a one-bus component on a bus, or a
 * branch between two buses (bus indices into `network.buses`). New components are rated at the voltage of their bus.
 */
export type GridEdit =
  | { op: 'bus'; x: number; y: number }
  | { op: OneBusOp; bus: number }
  | { op: BranchOp; from: number; to: number }
  /** Deletes an element (a bus together with everything connected to it); the earthing cannot be deleted. */
  | { op: 'remove'; element: number }
  /** Renames an element (unique, at most 48 characters). */
  | { op: 'rename'; element: number; name: string };
export type OneBusOp =
  | 'generator'
  | 'solar'
  | 'battery'
  | 'cp_load'
  | 'res_load'
  | 'capacitor'
  | 'reactor';
export type BranchOp =
  'line' | 'breaker' | 'transformer' | 'series_r' | 'series_l' | 'series_c';

/** Why `step()` stopped. */
export type StepStatus = 'ok' | 'diverged' | 'unstable' | 'error';
const STATUS: Record<number, StepStatus> = {
  0: 'ok',
  1: 'diverged',
  2: 'unstable',
  [-1]: 'error',
};

export class Grid {
  /** The network, as described by the engine. Stable until `reset()`. */
  network: GridDescription = { buses: [], elements: [] };
  /** Time step in seconds. */
  readonly dt: number;

  private count = 0;
  private ptr = 0;

  constructor(private readonly m: GridModule) {
    this.dt = m._gr_dt();
    this.reset();
  }

  /** Builds the demo network again, from rest (without any added components). */
  reset(): void {
    if (this.m._gr_create() !== 0) throw new Error(this.error());
    this.describe();
  }

  /** Re-reads the network description and sizes the read buffer (after reset, load or edit). */
  private describe(): void {
    const raw = JSON.parse(this.m.UTF8ToString(this.m._gr_describe())) as {
      buses: GridBus[];
      elements: Omit<GridElement, 'index' | 'offset'>[];
    };
    let offset = 0;
    const elements = raw.elements.map((e, index) => {
      const el = { ...e, index, offset };
      offset += e.props.length;
      return el;
    });
    this.network = { buses: raw.buses, elements };
    const count = this.m._gr_prop_count();
    if (count !== offset) throw new Error('Grid: property count mismatch');
    if (count !== this.count) {
      if (this.ptr) this.m._free(this.ptr);
      this.ptr = this.m._malloc(8 * Math.max(count, 1));
      this.count = count;
    }
  }

  /** Simulated time in seconds since the last reset. */
  get time(): number {
    return this.m._gr_time();
  }

  /**
   * Advances `n` steps of `dt`. `diverged`: a voltage is no longer finite; `unstable`: the voltage of a bus with a
   * constant-power load oscillates from step to step (the explicit load is too large for its bus). Stop on anything but
   * `ok`.
   */
  step(n: number): StepStatus {
    return STATUS[this.m._gr_step(n)] ?? 'error';
  }

  /** Every property value, in description order (element.offset + property index). A fresh copy. */
  read(): Float64Array {
    this.m._gr_read(this.ptr);
    return this.m.HEAPF64.slice(this.ptr / 8, this.ptr / 8 + this.count);
  }

  /**
   * Sets an editable property. Returns true when the description changed as well (a range that depends on this
   * setting; `network` has been re-read). Throws with the engine's reason when the value is rejected.
   */
  set(element: number, prop: number, value: number): boolean {
    const r = this.m._gr_set(element, prop, value);
    if (r < 0) throw new Error(this.error());
    if (r === 1) this.describe();
    return r === 1;
  }

  /**
   * The whole state (engine, simulated time and the network description) as JSON text. Exact: loading it and running
   * on gives the same results as never having saved.
   */
  save(): string {
    const ptr = this.m._gr_save();
    if (!ptr) throw new Error(this.error());
    return this.m.UTF8ToString(ptr);
  }

  /**
   * Replaces the running state with a `save()` result (or a shipped snapshot), including the components added before
   * it was saved. Throws, leaving the state unchanged, when the text is not such a snapshot.
   */
  load(text: string): void {
    const ptr = this.m.stringToNewUTF8(text);
    try {
      if (this.m._gr_load(ptr) !== 0) throw new Error(this.error());
      this.describe(); // the state may contain added components
    } finally {
      this.m._free(ptr);
    }
  }

  /**
   * Adds a component and returns the index of the new element. `network` is re-read: existing elements keep their
   * indices and property offsets, the new one comes last. Throws (nothing changed) when the addition is not possible.
   */
  edit(change: GridEdit): number {
    const ptr = this.m.stringToNewUTF8(JSON.stringify(change));
    try {
      const index = this.m._gr_edit(ptr);
      if (index < 0) throw new Error(this.error());
      this.describe();
      return index;
    } finally {
      this.m._free(ptr);
    }
  }

  /** The engine's last error message. */
  error(): string {
    return this.m.UTF8ToString(this.m._gr_error());
  }
}

/** A snapshot of the demo network after it has settled (15 s from rest), made by the native build (see README). */
export const SETTLED_SNAPSHOT_URL = '/data/grid/settled.json';

/** Fetches a snapshot file as text, e.g. `SETTLED_SNAPSHOT_URL`, for `Grid.load`. */
export async function fetchSnapshot(url: string): Promise<string> {
  const res = await fetch(url);
  if (!res.ok) throw new Error(`Cannot load ${url} (${res.status})`);
  return res.text();
}

let instance: Promise<Grid> | undefined;

/** Loads the WASM engine once and builds the demo network. */
export function loadGrid(): Promise<Grid> {
  instance ??= init();
  return instance;
}

async function init(): Promise<Grid> {
  // Built into public/wasm/grid by interface/grid/build.sh; kept out of the bundler's module graph on purpose.
  const url = '/wasm/grid/grid.js';
  const { default: createGrid } = (await import(
    /* webpackIgnore: true */ url
  )) as { default: () => Promise<GridModule> };
  return new Grid(await createGrid());
}
