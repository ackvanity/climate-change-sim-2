// C ABI around the grid EMT engine (compute/grid, header-only) for the browser. Built by build.sh together with the
// KLU sources. There is exactly one simulation at a time (gr_create replaces it). grid.ts is the typed side.
//
// The page knows nothing about the engine's types. This file builds a demo network and describes it as a list of
// elements (buses, generators, lines, ...), each with a list of properties (settings and readouts, in groups).
// gr_describe() returns that list as JSON; gr_read() writes the current value of every property into one array of
// doubles (in the order of the description) and gr_set() writes one editable property. gr_edit() adds components.
//
// Voltages: buses have no fixed voltage. Each bus gets a base voltage (for its per-unit readout) from the network:
// the generators' voltage settings, carried along lines, breakers and series elements and scaled by transformers
// (then inverters, then any other rated element, for buses no generator reaches). See rebase().
//
// Build natively for a quick check: g++ -std=c++20 -DGRID_NATIVE ... (see README.md for the command).
#ifndef GRID_NATIVE
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "components_base.h"
#include "components_grid.h"

namespace {

constexpr double DT = 50e-6;           // s
constexpr double OMEGA = 2 * M_PI * 60; // rad/s
const double PEAK_PER_LL = std::sqrt(2.0 / 3.0); // peak phase voltage per line-to-line rms voltage

double Vp_of_kV(double kV) { return kV * 1e3 * PEAK_PER_LL; } // line-to-line rms kV -> peak phase V
double kV_of_Vp(double Vp) { return Vp / PEAK_PER_LL / 1e3; }

using Get = std::function<double()>;
using Set = std::function<void(double)>;

struct Prop {
  std::string group; // heading in the panel; settings and readouts are grouped separately
  std::string key, label, unit;
  int decimals = 2;
  // editable properties: a number input (min/max/step) or, with options, a choice whose value is the option index
  bool editable = false;
  double min = 0, max = 0, step = 0;
  std::vector<std::string> options;
  Get get;
  Set set;
  std::function<std::pair<double, double>()> range; // replaces min/max when the range depends on other settings
  std::function<std::string()> label_fn;             // replaces label when it names another element (renaming)
};

Prop readout(std::string group, std::string key, std::string label, std::string unit, int decimals, Get get) {
  Prop p;
  p.group = std::move(group), p.key = std::move(key), p.label = std::move(label), p.unit = std::move(unit);
  p.decimals = decimals, p.get = std::move(get);
  return p;
}
Prop number(std::string group, std::string key, std::string label, std::string unit, int decimals, double min,
            double max, double step, Get get, Set set) {
  Prop p = readout(std::move(group), std::move(key), std::move(label), std::move(unit), decimals, std::move(get));
  p.editable = true, p.min = min, p.max = max, p.step = step, p.set = std::move(set);
  return p;
}
Prop choice(std::string group, std::string key, std::string label, std::vector<std::string> options, Get get,
            Set set) {
  Prop p = readout(std::move(group), std::move(key), std::move(label), "", 0, std::move(get));
  p.editable = true, p.min = 0, p.max = (double)options.size() - 1, p.step = 1, p.options = std::move(options);
  p.set = std::move(set);
  return p;
}
// A readout shown as one of several texts
Prop status(std::string group, std::string key, std::string label, std::vector<std::string> options, Get get) {
  Prop p = readout(std::move(group), std::move(key), std::move(label), "", 0, std::move(get));
  p.options = std::move(options);
  return p;
}

struct Element {
  std::string kind, name, description;
  std::string variant; // which kind of a kind, for the drawing: solar/battery, capacitor/reactor, r/l/c, cp/res
  std::vector<int> buses; // indices into `buses`: one for a bus or a one-bus element, two for branches, none for earth
  double dx = 0, dy = 0;  // diagram offset of a one-bus element from its bus (absolute position without a bus)
  std::vector<Prop> props;
  // Settings this file keeps (not engine state, e.g. a solar farm's area); saved with the state
  json params = json::object();
  // Base voltage (peak phase V) this element sets on its bus, and how strongly (see rebase); 0 = none
  std::function<double()> rated_Vp;
  int seed = 0;
  // Line-to-line voltage ratio bus 2 / bus 1 across a two-bus element (transformers); null = 1
  std::function<double()> ratio;
  // Takes the element's engine components out of the simulation (and frees nodes it claimed); null = cannot be removed
  std::function<void()> remove;
  // Called before every step with the sunlight (W/m2), for solar farms
  std::function<void(double)> sunlight;
};

struct Bus {
  std::string name;
  double x, y;          // diagram position (0..1000 x 0..600)
  double width = 120;   // diagram length of the bus bar
  bool hidden = false;  // junction drawn as a point
  bool removed = false; // deleted by the user (kept so bus indices stay stable)
  int node[3];
  double Vp_base = 0;         // peak phase V of 1 pu here (rebase); 0 = unknown
  std::vector<int> cp_loads; // ConstantPowerLoad ids here: while one is connected, gr_step checks the bus for
                              // step-to-step oscillation (the explicit load's own instability)
  double watch_V = 0;         // its scale for that check (peak phase V)
  double previous[3][2] = {}; // the last two solved voltages of each phase, for that check
};

std::unique_ptr<Simulation> sim;
int gnd = -1;
int earth_id = -1;
std::vector<Bus> buses;
std::vector<Element> elements;
std::string description;
std::string last_error;
double time_s = 0;
bool describe_needed = false; // a setter changed a range in the description (gr_set returns 1)
// Components added by the user (gr_edit), in order. A saved state stores them so gr_load can rebuild the same network
// (same ids, nodes and property list) before restoring the engine.
std::vector<json> edits;
// Fraction of recent steps in which the voltage of a watched bus (one with a constant-power load) jumped by more than
// ROUGH_JUMP (exponential average over ROUGH_WINDOW steps). A smooth 60 Hz wave changes its slope by about 4e-4 Vp per
// step; a travelling wave arriving makes one rough step now and then. A step-to-step (period 2) oscillation makes every
// step rough: that is how the explicit constant-power load shows when it is too large for its bus, and it stays
// finite. Only those buses are watched because interrupting an inductive current (opening breaker 1) leaves the same
// pattern at the north bus, the trapezoidal rule's undamped "chatter", which does not spread or grow.
double roughness = 0;
constexpr double ROUGH_JUMP = 0.05, ROUGH_WINDOW = 400, ROUGH_LIMIT = 0.5;

// Ties a node to the solver's reference (the implicit node behind every diagonal entry) with a conductance. The engine
// has no component for this yet: every two-terminal component takes two nodes.
struct Earth : Component {
  int node;
  Conductance G;
  Earth(int node, Conductance G) : node(node), G(G) {}
  SERIALIZABLE(Earth, "Earth", 1)
  explicit Earth(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, Earth &e) {
    Component::serial_fields(io, e);
    io("node", e.node);
    io("G", e.G);
  }
  void init(Simulation *simulation) { simulation->connect_to_node(node); }
  void stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) { stamped.push_back({{node, node}, G}); }
  void step(Simulation *) {}
  void deinit(Simulation *simulation) { simulation->free_node(node); }
};

// ---- small helpers ---------------------------------------------------------------------------------------------------

double volts(int node) { return sim->V[node].numerical_value_in(unit::V); }
double phase_v(const int node[3], int p) { return volts(node[p]) - volts(gnd); }

double amplitude(const int node[3]) {
  double s = 0;
  for (int p = 0; p < 3; p++)
    s += phase_v(node, p) * phase_v(node, p);
  return std::sqrt(2.0 / 3.0 * s); // peak phase voltage of a balanced set
}

// Angle of a balanced set relative to a 60 Hz reference starting at t = 0, in degrees (IdealGenerator's convention)
double angle_deg(const int node[3]) {
  const double alpha = 2.0 / 3.0 * (phase_v(node, 0) - 0.5 * phase_v(node, 1) - 0.5 * phase_v(node, 2));
  const double beta = (phase_v(node, 2) - phase_v(node, 1)) / std::sqrt(3.0);
  if (std::hypot(alpha, beta) < 1e-6)
    return NAN;
  return std::remainder(std::atan2(alpha, beta) - OMEGA * time_s, 2 * M_PI) * 180 / M_PI;
}

// Three-phase reactive power delivered into the bus by a three-phase current set (A, into the bus)
double reactive(const int node[3], const double i[3]) {
  const double a = phase_v(node, 0), b = phase_v(node, 1), c = phase_v(node, 2);
  return ((b - c) * i[0] + (c - a) * i[1] + (a - b) * i[2]) / std::sqrt(3.0);
}

double par(int e, const char *key) { return elements[e].params.at(key).get<double>(); }
void put(int e, const char *key, double v) { elements[e].params[key] = v; }

// The bus's base in kV (line-to-line rms), or 115 kV when nothing sets it yet: the default rating of a new element
double bus_kV(int bus) { return buses[bus].Vp_base > 0 ? kV_of_Vp(buses[bus].Vp_base) : 115; }

double pu_at(int bus) {
  const double base = buses[bus].Vp_base;
  return base > 0 ? amplitude(buses[bus].node) / base : NAN;
}

template <class C> C &comp(int id) { return sim->group<C>().get(id); }

// Replaces a component in place (same id): the new one claims its nodes before the old one frees them
template <class C> void replace_component(int id, C fresh) {
  C &old = comp<C>(id);
  fresh.init(sim.get());
  old.deinit(sim.get());
  fresh.id = id;
  old = std::move(fresh);
  sim->notify_modification(true);
}

// ---- bases (per unit) ------------------------------------------------------------------------------------------------

// Gives every bus the voltage 1 pu stands for there: from the generators' voltage settings, carried along branches
// and scaled by transformers; buses no generator reaches take an inverter's rating, then any other element's.
void rebase() {
  for (Bus &b : buses)
    b.Vp_base = 0;
  auto spread = [](int start) {
    std::vector<int> queue{start};
    while (!queue.empty()) {
      const int u = queue.back();
      queue.pop_back();
      for (const Element &e : elements) {
        if (e.buses.size() != 2 || (e.buses[0] != u && e.buses[1] != u))
          continue;
        const double r = e.ratio ? e.ratio() : 1;
        const int v = e.buses[0] == u ? e.buses[1] : e.buses[0];
        if (buses[v].Vp_base > 0 || !(r > 0) || !std::isfinite(r))
          continue;
        buses[v].Vp_base = buses[u].Vp_base * (e.buses[0] == u ? r : 1 / r);
        queue.push_back(v);
      }
    }
  };
  for (int seed = 1; seed <= 3; seed++)
    for (const Element &e : elements)
      if (e.seed == seed && e.rated_Vp && e.buses.size() == 1 && buses[e.buses[0]].Vp_base == 0) {
        buses[e.buses[0]].Vp_base = e.rated_Vp();
        spread(e.buses[0]);
      }
}

// ---- shared property sets --------------------------------------------------------------------------------------------

const std::vector<std::string> POLICIES = {
    "Manual: hold the setpoint", "Constant power: hold the setpoint, retry after the bank runs out",
    "Fill / refill: full power above 90% charge, charge at full power below 10%",
    "Hold charge: deliver what keeps the bank half full (follows its source)"};

using SupplierRef = std::function<Supplier &()>;

int policy_index(Supplier &s) {
  if (dynamic_cast<ConstantPowerPolicy *>(s.policy.get()))
    return 1;
  if (dynamic_cast<FillRefillPolicy *>(s.policy.get()))
    return 2;
  if (dynamic_cast<HoldChargePolicy *>(s.policy.get()))
    return 3;
  return 0;
}

void set_policy(Supplier &s, int i, bool may_charge = true) {
  if (i == 0)
    s.policy = std::make_unique<NoPolicy>();
  else if (i == 1)
    s.policy = std::make_unique<ConstantPowerPolicy>(s.get_power_target());
  else if (i == 2)
    s.policy = std::make_unique<FillRefillPolicy>();
  else if (i == 3)
    // a solar farm never charges from the grid; a battery may
    s.policy = std::make_unique<HoldChargePolicy>(0.5, 0.25, may_charge);
  else
    throw std::invalid_argument("no such policy");
}

// Power setpoint (MW) of a supplier; a constant-power policy holds the new value
void set_target_MW(Supplier &s, double MW) {
  s.set_power_target(MW * 1e6 * unit::W);
  if (auto *c = dynamic_cast<ConstantPowerPolicy *>(s.policy.get()))
    c->target = s.get_power_target();
}

// may_charge: whether the hold-charge policy may draw from the grid (not for a solar farm)
void supplier_props(Element &e, SupplierRef s, const std::string &group, bool may_charge = true) {
  Prop P = number(group, "P_set", "Power setpoint", "MW", 1, 0, 0, 0.5,
                  [s] { return s().get_power_target().numerical_value_in(unit::W) / 1e6; },
                  [s](double v) { set_target_MW(s(), v); });
  P.range = [s] {
    return std::pair{s().get_P_min().numerical_value_in(unit::W) / 1e6,
                     s().get_P_max().numerical_value_in(unit::W) / 1e6};
  };
  e.props.push_back(P);
  e.props.push_back(choice(group, "policy", "Setpoint policy", POLICIES, [s] { return (double)policy_index(s()); },
                           [s, may_charge](double v) { set_policy(s(), (int)std::lround(v), may_charge); }));
  e.props.push_back(number(group, "policy_period", "Policy runs every", "ms", 2, DT * 1e3, 1000, DT * 1e3,
                           [s] { return s().run_policy_freq * DT * 1e3; },
                           [s](double v) { s().run_policy_freq = std::max(1, (int)std::lround(v / 1e3 / DT)); }));
}

void bank_props(Element &e, std::function<Bank &()> bank, const std::string &group) {
  e.props.push_back(number(group, "capacity", "Storage capacity", "MWh", 1, 0, 2000, 1,
                           [bank] { return bank().get_maximum().numerical_value_in(unit::J) / 3.6e9; },
                           [bank](double v) { bank().set_maximum(v * 3.6e9 * unit::J); }));
  e.props.push_back(number(group, "charge", "Charge", "%", 1, 0, 100, 1,
                           [bank] {
                             const double max = bank().get_maximum().numerical_value_in(unit::J);
                             return max > 0 ? 100 * bank().get_stored().numerical_value_in(unit::J) / max : 0;
                           },
                           [bank](double v) { bank().set_stored(v / 100 * bank().get_maximum()); }));
  e.props.push_back(readout("Readouts", "stored", "Stored energy", "MWh", 2,
                            [bank] { return bank().get_stored().numerical_value_in(unit::J) / 3.6e9; }));
}

// Settings and readouts of a PLL (frequency in Hz for the limits)
void pll_props(Element &e, std::function<PhaseLockedLoop &()> pll, const std::string &group) {
  e.props.push_back(number(group, "pll_Kp", "Proportional gain Kp", "1/s", 1, 1, 1000, 1,
                           [pll] { return pll().Kp.numerical_value_in(one / unit::s); },
                           [pll](double v) { pll().Kp = v / unit::s; }));
  e.props.push_back(number(group, "pll_Ki", "Integral gain Ki", "1/s²", 0, 10, 100000, 10,
                           [pll] { return pll().Ki.numerical_value_in(one / unit::s / unit::s); },
                           [pll](double v) { pll().Ki = v / unit::s / unit::s; }));
  e.props.push_back(number(group, "pll_T_V", "Amplitude filter", "ms", 1, 1, 500, 1,
                           [pll] { return pll().T_V.numerical_value_in(unit::s) * 1e3; },
                           [pll](double v) { pll().T_V = v / 1e3 * unit::s; }));
  e.props.push_back(number(group, "pll_range", "Frequency range (±)", "Hz", 2, 0.1, 10, 0.1,
                           [pll] { return pll().I_max_total.numerical_value_in(unit::rad / unit::s) / (2 * M_PI); },
                           [pll](double v) { pll().I_max_total = 2 * M_PI * v * unit::rad / unit::s; }));
  e.props.push_back(number(group, "pll_rocof", "Integral limit (±)", "Hz", 2, 0.1, 10, 0.1,
                           [pll] { return pll().I_max_rocof.numerical_value_in(unit::rad / unit::s) / (2 * M_PI); },
                           [pll](double v) { pll().I_max_rocof = 2 * M_PI * v * unit::rad / unit::s; }));
}

// Connection and the under/over-frequency and voltage relay of a load
void protection_props(Element &e, std::function<LoadProtection &()> prot, Get connected, Set connect) {
  e.props.push_back(choice("Connection", "connected", "Connection", {"Disconnected", "Connected"}, connected, connect));
  e.props.push_back(choice("Protection", "prot_on", "Frequency and voltage relay", {"Off", "On"},
                           [prot] { return prot().enabled ? 1.0 : 0.0; },
                           [prot](double v) { prot().enabled = v > 0.5; }));
  e.props.push_back(number("Protection", "f_min", "Disconnect below", "Hz", 2, 55, 60, 0.05,
                           [prot] { return prot().f_min.numerical_value_in(unit::Hz); },
                           [prot](double v) { prot().f_min = v * unit::Hz; }));
  e.props.push_back(number("Protection", "f_max", "Disconnect above", "Hz", 2, 60, 65, 0.05,
                           [prot] { return prot().f_max.numerical_value_in(unit::Hz); },
                           [prot](double v) { prot().f_max = v * unit::Hz; }));
  e.props.push_back(number("Protection", "prot_V_min", "Disconnect below voltage", "pu", 2, 0, 1, 0.05,
                           [prot] { return prot().V_min; }, [prot](double v) { prot().V_min = v; }));
  e.props.push_back(number("Protection", "prot_V_max", "Disconnect above voltage", "pu", 2, 1, 2, 0.05,
                           [prot] { return prot().V_max; }, [prot](double v) { prot().V_max = v; }));
  e.props.push_back(number("Protection", "delay", "Time out of range before disconnecting", "s", 2, 0.02, 10, 0.02,
                           [prot] { return prot().delay.numerical_value_in(unit::s); },
                           [prot](double v) { prot().delay = v * unit::s; }));
  pll_props(e, [prot]() -> PhaseLockedLoop & { return prot().pll; }, "Protection: frequency measurement");
  e.props.push_back(readout("Readouts", "f", "Measured frequency", "Hz", 3,
                            [prot] { return prot().pll.frequency().numerical_value_in(unit::Hz); }));
  e.props.push_back(readout("Readouts", "V_meas", "Measured voltage", "pu", 3,
                            [prot] { return (prot().pll.Vp / prot().pll.Vp0).numerical_value_in(one); }));
  e.props.push_back(readout("Readouts", "out_of_band", "Time out of range", "s", 2,
                            [prot] { return prot().out_of_band.numerical_value_in(unit::s); }));
}

// Locks a PLL onto the voltage at a bus (a component connected to a live bus starts in step with it)
void lock_to(PhaseLockedLoop &pll, int bus) {
  const int *n = buses[bus].node;
  pll.lock(phase_v(n, 0) * unit::V, phase_v(n, 1) * unit::V, phase_v(n, 2) * unit::V);
}

// ---- components ------------------------------------------------------------------------------------------------------

int add_bus(const std::string &name, double x, double y, double width = 120) {
  Bus b{name, x, y, width, false, {}};
  for (int &n : b.node)
    n = sim->get_node();
  buses.push_back(b);
  const int index = (int)buses.size() - 1;
  Element e{"bus", name,
            "A bus: the three phase conductors at one place, where components connect. Its voltage is shown in per "
            "unit (1 pu = the voltage the generators and transformers feeding it are set to)."};
  e.variant = "";
  e.buses = {index};
  e.props.push_back(readout("Readouts", "Vpu", "Voltage", "pu", 3, [index] { return pu_at(index); }));
  e.props.push_back(readout("Readouts", "angle", "Voltage angle", "°", 1, [index] { return angle_deg(buses[index].node); }));
  e.remove = [index] {
    for (int n : buses[index].node)
      sim->free_node(n);
    buses[index].removed = true;
  };
  elements.push_back(e);
  return index;
}

// What an automatic synchroniser does before closing a generator's breaker onto a live bus: match the machine's angle
// and speed to the bus voltage (from the last solve). A dead bus needs no matching: the machine energises it.
void match_phase(IdealGenerator &g, int bus) {
  const int *n = buses[bus].node;
  const double alpha = 2.0 / 3.0 * (phase_v(n, 0) - 0.5 * phase_v(n, 1) - 0.5 * phase_v(n, 2));
  const double beta = (phase_v(n, 2) - phase_v(n, 1)) / std::sqrt(3.0);
  if (std::hypot(alpha, beta) < 0.05 * g.Vp0.numerical_value_in(unit::V))
    return;
  g.theta = std::atan2(alpha, beta) * unit::rad;
  g.omega = 1 * one;
}

// The engine components and nodes of one generator: EMF -> R_a (rid) -> L'd (lid, with a damping resistor did in
// parallel) -> machine terminal (term) -> breaker -> bus; the protection opens the breaker
struct GenParts {
  int id = -1, breaker = -1, protection = -1;
  std::array<int, 3> emf{}, mid{}, term{}, rid{}, lid{}, did{};
};

// Recomputes the engine fields of a generator that follow from its base (rated voltage): R_a and L'd. The resistor
// across L'd is 2 L'd / dt: it damps the trapezoidal rule's step-to-step "chatter" when the breaker interrupts the
// machine current, and takes about 1% of the current at 60 Hz.
void generator_impedance(int ei, const GenParts &gp) {
  IdealGenerator &g = comp<IdealGenerator>(gp.id);
  const double Vp = g.Vp0.numerical_value_in(unit::V), S = g.S_base.numerical_value_in(unit::W);
  const double Z_base = 1.5 * Vp * Vp / S;
  const double R = par(ei, "Ra") * Z_base, L = par(ei, "Xd") * Z_base / OMEGA;
  for (int p = 0; p < 3; p++) {
    comp<Resistor>(gp.rid[p]).G = (1 / R) * unit::S;
    comp<Inductor>(gp.lid[p]).G = (DT / (2 * L)) * unit::S;
    comp<Resistor>(gp.did[p]).G = (DT / (2 * L)) * unit::S;
  }
  sim->notify_modification(false);
}

// The ratios IdealGenerator::init derives from its settings (and its checks), after a setting changed
void regen(IdealGenerator &g) {
  const Time dt = sim->dt, dta = dt * g.AVR_loop_period;
  auto &h = *g.hoisted;
  if (!(dt / h.T_R < 1 * one) || !(dta / h.T_A < 1 * one) || !(dta / h.governor->min_time_constant() < 1 * one))
    throw std::invalid_argument("time constant too short for the time step and control period");
  g.H_ratio = (dt / (2 * h.H)).numerical_value_in(one);
  g.H_D_ratio = g.H_ratio * h.D * one;
  g.T_R_ratio = (dt / h.T_R).numerical_value_in(one);
  h.AVR_I_weight = h.K_I * (dta / h.AVR_I_T).numerical_value_in(one);
}

// Generator: EMF -> R_a + L'd per phase -> terminal bus. Values in pu of its own S_base and Vp0.
void add_generator(const std::string &name, const std::string &description, int bus, double S_MVA, double P_MW,
                   double H_s, double kV, double dx, double dy) {
  const Bus &b = buses[bus];
  const double S = S_MVA * 1e6;

  GeneratorParams gp;
  gp.Vp0 = Vp_of_kV(kV) * unit::V;
  gp.S_base = S * unit::W;
  gp.H = H_s * unit::s;
  gp.P_set = P_MW / S_MVA;
  // With the default D = 1 the two plants swing against each other with growing amplitude (lossless lines, no power
  // system stabiliser); D = 10 settles the demo within about 5 s.
  gp.D = 10;
  GenParts parts;
  for (int p = 0; p < 3; p++) {
    parts.emf[p] = sim->get_node();
    parts.mid[p] = sim->get_node();
    parts.term[p] = sim->get_node();
    parts.rid[p] = sim->group<Resistor>().insert(parts.emf[p], parts.mid[p], 1 * unit::S);
    parts.lid[p] = sim->group<Inductor>().insert(parts.mid[p], parts.term[p], 1 * unit::H);
    parts.did[p] = sim->group<Resistor>().insert(parts.mid[p], parts.term[p], 1 * unit::S);
  }
  // the generator breaker: no overcurrent elements of its own (the protection below opens it)
  parts.breaker = sim->group<BreakerThreePhase>().insert(gnd, gnd, parts.term[0], b.node[0], parts.term[1],
                                                          b.node[1], parts.term[2], b.node[2], 1e9 * unit::A,
                                                          1e9 * unit::A);
  const auto &emf = parts.emf, &term = parts.term;
  const int id = sim->group<IdealGenerator>().insert(
      gnd, emf[0], emf[1], emf[2], term[0], term[1], term[2], gp,
      std::make_unique<SteamTurbine>(SteamTurbineParams{}), std::make_shared<Bank>(1e18 * unit::J, 1e18 * unit::J),
      std::make_unique<NoPolicy>());
  parts.id = id;
  parts.protection = sim->group<GeneratorProtection>().insert(id, parts.breaker);
  auto gen = [id]() -> IdealGenerator & { return comp<IdealGenerator>(id); };
  auto gov = [gen]() -> SteamTurbine & { return dynamic_cast<SteamTurbine &>(*gen().hoisted->governor); };
  auto hs = [gen]() -> IdealGeneratorHoisted & { return *gen().hoisted; };
  const int ei = (int)elements.size();

  Element e{"generator", name, description, "", {bus}, dx, dy};
  e.params = {{"Ra", 0.003}, {"Xd", 0.2}};
  e.rated_Vp = [gen] { return gen().Vp0.numerical_value_in(unit::V); };
  e.seed = 1;
  // Power
  supplier_props(e, [gen]() -> Supplier & { return gen(); }, "Power");
  // Connection and protection
  auto br = [parts]() -> BreakerThreePhase & { return comp<BreakerThreePhase>(parts.breaker); };
  auto prot = [parts]() -> GeneratorProtection & { return comp<GeneratorProtection>(parts.protection); };
  e.props.push_back(choice("Connection", "connected", "Connection",
                           {"Disconnected (breaker open)", "Connected (synchronised to the bus first)"},
                           [br] { return br().is_opened() ? 0.0 : 1.0; },
                           [br, gen, bus](double v) {
                             if (v < 0.5) {
                               br().set_opened(true, sim.get());
                             } else if (br().is_opened()) {
                               match_phase(gen(), bus);
                               br().set_opened(false, sim.get());
                             }
                           }));
  e.props.push_back(choice("Protection", "prot_on", "Frequency protection", {"Off", "On"},
                           [prot] { return prot().enabled ? 1.0 : 0.0; },
                           [prot](double v) { prot().enabled = v > 0.5; }));
  e.props.push_back(number("Protection", "f_min", "Disconnect below", "Hz", 2, 55, 60, 0.05,
                           [prot] { return prot().f_min.numerical_value_in(unit::Hz); },
                           [prot](double v) { prot().f_min = v * unit::Hz; }));
  e.props.push_back(number("Protection", "f_max", "Disconnect above", "Hz", 2, 60, 65, 0.05,
                           [prot] { return prot().f_max.numerical_value_in(unit::Hz); },
                           [prot](double v) { prot().f_max = v * unit::Hz; }));
  e.props.push_back(number("Protection", "delay", "Time out of range before disconnecting", "s", 2, 0.05, 10, 0.05,
                           [prot] { return prot().delay.numerical_value_in(unit::s); },
                           [prot](double v) { prot().delay = v * unit::s; }));
  // Voltage
  e.props.push_back(number("Voltage", "kV", "Voltage setting (rated)", "kV", 1, 1, 800, 0.1,
                           [gen] { return kV_of_Vp(gen().Vp0.numerical_value_in(unit::V)); },
                           [gen, ei, parts](double v) {
                             // the machine is re-rated: the per-unit state (field, EMF) is kept, so the EMF steps to
                             // the new voltage at once; R_a and L'd keep their per-unit values
                             gen().Vp0 = Vp_of_kV(v) * unit::V;
                             generator_impedance(ei, parts);
                           }));
  e.props.push_back(number("Voltage", "V_ref", "Regulator target", "pu", 3, 0.8, 1.2, 0.005,
                           [gen] { return gen().get_V_ref(); }, [gen](double v) { gen().set_V_ref(v); }));
  // Voltage regulator
  const std::string avr = "Voltage regulator (AVR)";
  e.props.push_back(number(avr, "K_A", "Proportional gain", "", 2, 0, 100, 0.5, [hs] { return pu(hs().K_A); },
                           [hs](double v) { hs().K_A = v * one; }));
  e.props.push_back(number(avr, "K_I", "Integral weight", "", 2, 0, 50, 0.1, [hs] { return hs().K_I; },
                           [hs, gen](double v) {
                             hs().K_I = v;
                             regen(gen());
                           }));
  e.props.push_back(number(avr, "AVR_I_T", "Integral time", "s", 2, 0.05, 20, 0.05,
                           [hs] { return hs().AVR_I_T.numerical_value_in(unit::s); },
                           [hs, gen](double v) {
                             hs().AVR_I_T = v * unit::s;
                             regen(gen());
                           }));
  e.props.push_back(number(avr, "T_A", "Exciter time constant", "s", 3, 0.005, 2, 0.005,
                           [hs] { return hs().T_A.numerical_value_in(unit::s); },
                           [hs, gen](double v) {
                             const Time old = hs().T_A;
                             hs().T_A = v * unit::s;
                             try {
                               regen(gen());
                             } catch (...) {
                               hs().T_A = old;
                               throw;
                             }
                           }));
  e.props.push_back(number(avr, "T_R", "Measurement filter", "s", 3, 0.001, 1, 0.001,
                           [hs] { return hs().T_R.numerical_value_in(unit::s); },
                           [hs, gen](double v) {
                             hs().T_R = v * unit::s;
                             regen(gen());
                           }));
  e.props.push_back(number(avr, "V_min", "Lowest EMF", "pu", 2, 0, 2, 0.05, [gen] { return gen().get_V_min(); },
                           [gen](double v) {
                             if (v > gen().get_V_max())
                               throw std::invalid_argument("the lowest EMF must not exceed the highest");
                             gen().set_V_min(v);
                           }));
  e.props.push_back(number(avr, "V_max", "Highest EMF", "pu", 2, 0.5, 4, 0.05, [gen] { return gen().get_V_max(); },
                           [gen](double v) {
                             if (v < gen().get_V_min())
                               throw std::invalid_argument("the highest EMF must not be below the lowest");
                             gen().set_V_max(v);
                           }));
  e.props.push_back(number(avr, "loop", "Control period (AVR and governor)", "steps", 0, 1, 20, 1,
                           [gen] { return (double)gen().AVR_loop_period; },
                           [gen](double v) {
                             const uint16_t old = gen().AVR_loop_period;
                             gen().AVR_loop_period = (uint16_t)std::lround(v);
                             gen().AVR_loop_time = 0;
                             try {
                               regen(gen());
                             } catch (...) {
                               gen().AVR_loop_period = old;
                               throw;
                             }
                           }));
  // Machine
  e.props.push_back(number("Machine", "H", "Inertia constant H", "s", 2, 0.5, 15, 0.1,
                           [hs] { return hs().H.numerical_value_in(unit::s); },
                           [hs, gen](double v) {
                             hs().H = v * unit::s;
                             regen(gen());
                           }));
  e.props.push_back(number("Machine", "D", "Damping D", "pu", 1, 0, 50, 0.5, [hs] { return hs().D; },
                           [hs, gen](double v) {
                             hs().D = v;
                             regen(gen());
                           }));
  e.props.push_back(number("Machine", "Ra", "Armature resistance", "pu", 4, 0.0005, 0.05, 0.0005,
                           [ei] { return par(ei, "Ra"); },
                           [ei, parts](double v) {
                             put(ei, "Ra", v);
                             generator_impedance(ei, parts);
                           }));
  e.props.push_back(number("Machine", "Xd", "Transient reactance X'd", "pu", 3, 0.05, 0.6, 0.005,
                           [ei] { return par(ei, "Xd"); },
                           [ei, parts](double v) {
                             put(ei, "Xd", v);
                             generator_impedance(ei, parts);
                           }));
  // Governor
  const std::string tg = "Governor (steam turbine)";
  e.props.push_back(number(tg, "R_droop", "Droop", "%", 1, 1, 20, 0.5, [gov] { return 100 * pu(gov().R_droop); },
                           [gov](double v) { gov().R_droop = v / 100 * one; }));
  e.props.push_back(number(tg, "T_g", "Valve servo time constant", "s", 2, 0.01, 2, 0.01,
                           [gov] { return gov().T_g.numerical_value_in(unit::s); },
                           [gov, gen](double v) {
                             gov().T_g = v * unit::s;
                             regen(gen());
                           }));
  e.props.push_back(number(tg, "T_t", "Steam chest time constant", "s", 2, 0.01, 5, 0.01,
                           [gov] { return gov().T_t.numerical_value_in(unit::s); },
                           [gov, gen](double v) {
                             gov().T_t = v * unit::s;
                             regen(gen());
                           }));
  e.props.push_back(number(tg, "r_open", "Fastest valve opening", "%/s", 0, 1, 500, 1,
                           [gov] { return 100 * gov().r_open.numerical_value_in(one / unit::s); },
                           [gov](double v) { gov().r_open = v / 100 / unit::s; }));
  e.props.push_back(number(tg, "r_close", "Fastest valve closing", "%/s", 0, 1, 1000, 1,
                           [gov] { return 100 * gov().r_close.numerical_value_in(one / unit::s); },
                           [gov](double v) { gov().r_close = v / 100 / unit::s; }));
  e.props.push_back(number(tg, "min_P", "Lowest output", "MW", 1, 0, S_MVA, S_MVA / 100,
                           [gov, S] { return gov().min_P * S / 1e6; },
                           [gov, S](double v) {
                             if (v * 1e6 / S > gov().max_P)
                               throw std::invalid_argument("the lowest output must not exceed the highest");
                             gov().min_P = v * 1e6 / S;
                             describe_needed = true;
                           }));
  e.props.push_back(number(tg, "max_P", "Highest output", "MW", 1, 0, 1.2 * S_MVA, S_MVA / 100,
                           [gov, S] { return gov().max_P * S / 1e6; },
                           [gov, S](double v) {
                             if (v * 1e6 / S < gov().min_P)
                               throw std::invalid_argument("the highest output must not be below the lowest");
                             gov().max_P = v * 1e6 / S;
                             describe_needed = true;
                           }));
  // Readouts
  e.props.push_back(readout("Readouts", "f", "Frequency", "Hz", 3,
                            [gen] { return gen().frequency().numerical_value_in(unit::Hz); }));
  e.props.push_back(readout("Readouts", "P_e", "Electrical power", "MW", 1, [gen, S] { return gen().P_e(*sim) * S / 1e6; }));
  e.props.push_back(readout("Readouts", "Q", "Reactive power", "Mvar", 1, [gen, bus] {
    double i[3];
    for (int p = 0; p < 3; p++)
      i[p] = gen().current(*sim, p).numerical_value_in(unit::A);
    return reactive(buses[bus].node, i) / 1e6;
  }));
  e.props.push_back(readout("Readouts", "P_m", "Mechanical power", "MW", 1, [gen, S] { return gen().P_m() * S / 1e6; }));
  e.props.push_back(readout("Readouts", "valve", "Valve position", "MW", 1, [gov, S] { return pu(gov().P_v) * S / 1e6; }));
  e.props.push_back(readout("Readouts", "Vt", "Terminal voltage (measured)", "pu", 3, [gen] { return pu(gen().Vp_mon); }));
  e.props.push_back(readout("Readouts", "Vp", "Internal EMF", "pu", 3, [gen] { return pu(gen().Vp); }));
  e.props.push_back(readout("Readouts", "AVR_I", "Regulator integral", "pu", 3, [gen] { return gen().AVR_I(); }));
  e.props.push_back(readout("Readouts", "angle", "Rotor angle", "°", 1, [gen] {
    const double t = gen().theta.numerical_value_in(unit::rad) - OMEGA * time_s;
    return std::remainder(t, 2 * M_PI) * 180 / M_PI;
  }));
  e.props.push_back(readout("Readouts", "I", "Current (peak)", "A", 0, [gen] {
    double s = 0;
    for (int p = 0; p < 3; p++) {
      const double i = gen().current(*sim, p).numerical_value_in(unit::A);
      s += i * i;
    }
    return std::sqrt(2.0 / 3.0 * s);
  }));
  e.props.push_back(readout("Readouts", "S", "Rating", "MVA", 0, [S] { return S / 1e6; }));
  e.props.push_back(status("Readouts", "tripped", "Disconnected by its protection", {"No", "Yes"},
                           [prot] { return prot().tripped ? 1.0 : 0.0; }));
  e.props.push_back(readout("Readouts", "out_of_band", "Time out of range", "s", 2,
                            [prot] { return prot().out_of_band.numerical_value_in(unit::s); }));
  e.remove = [parts] {
    sim->group<GeneratorProtection>().remove_id(parts.protection);
    sim->group<IdealGenerator>().remove_id(parts.id);
    sim->group<BreakerThreePhase>().remove_id(parts.breaker);
    for (int p = 0; p < 3; p++) {
      sim->group<Resistor>().remove_id(parts.rid[p]);
      sim->group<Inductor>().remove_id(parts.lid[p]);
      sim->group<Resistor>().remove_id(parts.did[p]);
      for (int n : {parts.emf[p], parts.mid[p], parts.term[p]})
        sim->free_node(n); // claimed by get_node above
    }
  };
  elements.push_back(e);
  generator_impedance(ei, parts);
}

// ---- sunlight (one global setting for every solar farm) ---------------------------------------------------------------

int sun_index = -1; // the "Sunlight" element; its params hold the settings

// Hour of the simulated day: a day lasts day_s simulated seconds and started at start_h
double hour_now() {
  const double h = std::fmod(par(sun_index, "start_h") + 24 * time_s / par(sun_index, "day_s"), 24.0);
  return h < 0 ? h + 24 : h;
}

// Sunlight on the panels (W/m2): constant; or a day (sunrise 6:00, sunset 18:00, highest at noon); or that day with
// passing clouds (a fixed pattern in time, so a saved state continues the same way)
double sunlight_now() {
  if (sun_index < 0)
    return 0;
  const double peak = par(sun_index, "peak");
  const int mode = (int)par(sun_index, "mode");
  if (mode == 0)
    return peak;
  const double h = hour_now();
  double light = h > 6 && h < 18 ? peak * std::sin(M_PI * (h - 6) / 12) : 0;
  if (mode == 2) {
    const double c = std::sin(2 * M_PI * time_s / 9.7) * std::sin(2 * M_PI * time_s / 4.1 + 1.3);
    light *= 1 - 0.8 * std::max(0.0, c);
  }
  return light;
}

void add_sun() {
  sun_index = (int)elements.size();
  const int ei = sun_index;
  Element e{"sun", "Sunlight",
            "The sunlight on every solar farm's panels: constant, or following a day (sunrise at 6:00, sunset at 18:00, "
            "brightest at noon), optionally with passing clouds. A simulated day is much shorter than a real one so "
            "that you can watch it.",
            "", {}, 950, 40};
  e.params = {{"mode", 0.0}, {"peak", 1000.0}, {"day_s", 120.0}, {"start_h", 12.0}};
  auto set_hour = [ei](double h) { put(ei, "start_h", h - 24 * time_s / par(ei, "day_s")); };
  e.props.push_back(choice("Sunlight", "mode", "Pattern",
                           {"Constant", "Day and night", "Day and night with passing clouds"},
                           [ei] { return par(ei, "mode"); }, [ei](double v) { put(ei, "mode", std::round(v)); }));
  e.props.push_back(number("Sunlight", "peak", "Brightest sunlight", "W/m²", 0, 0, 1200, 10,
                           [ei] { return par(ei, "peak"); }, [ei](double v) { put(ei, "peak", v); }));
  e.props.push_back(number("Sunlight", "day_s", "Length of a simulated day", "s", 0, 10, 3600, 10,
                           [ei] { return par(ei, "day_s"); },
                           [ei, set_hour](double v) {
                             const double h = hour_now(); // keep the time of day
                             put(ei, "day_s", v);
                             set_hour(h);
                           }));
  e.props.push_back(number("Sunlight", "hour", "Time of day", "h", 2, 0, 24, 0.25, [] { return hour_now(); },
                           set_hour));
  e.props.push_back(readout("Readouts", "light", "Sunlight now", "W/m²", 0, [] { return sunlight_now(); }));
  elements.push_back(e);
}

// Inverter-based plant: a grid-following inverter with an energy bank; a solar farm also has a Source (its panels)
// filling the bank at area x irradiance x efficiency.
void add_inverter(bool solar, const std::string &name, const std::string &description, int bus, double S_MVA,
                  double kV, double bank_MWh, double dx, double dy) {
  const double Vp = Vp_of_kV(kV), S = S_MVA * 1e6;
  auto bank = std::make_shared<Bank>(bank_MWh * 3.6e9 * unit::J, 0.5 * bank_MWh * 3.6e9 * unit::J);
  const int ei = (int)elements.size();
  Element e{"inverter", name, description, solar ? "solar" : "battery", {bus}, dx, dy};
  e.params = {{"kV", kV}, {"S", S_MVA}, {"Q_pu", 2.0}, {"Vmin_pu", 0.5}, {"Vmax_pu", 1.3}, {"solar", solar}};
  if (solar)
    e.params.update({{"area", S / (1000 * 0.2) / 1e6}, {"efficiency", 20.0}});

  FollowingInverterParams p;
  p.Vp0 = Vp * unit::V;
  p.I_MAX = S / (1.5 * Vp) * unit::A;
  p.Vp_MIN = 0.5 * Vp * unit::V;
  p.Vp_MAX = 1.3 * Vp * unit::V;
  p.Q_factor = 2.0 * S / (1.5 * Vp) / Vp * unit::S;
  p.fault_tolerance = 0.5 * unit::s;
  p.T_V = 0.02 * unit::s;
  p.Kp = 44 / unit::s;
  p.Ki = 987 / unit::s / unit::s;
  p.fault_tolerance = 0.16 * unit::s; // the classic inverter trip time
  // a solar farm's small bank is a buffer: by default it delivers what the panels collect
  std::unique_ptr<Policy> policy = solar ? std::unique_ptr<Policy>(std::make_unique<HoldChargePolicy>(0.5, 0.25, false))
                                         : std::unique_ptr<Policy>(std::make_unique<NoPolicy>());
  const int id = sim->group<FollowingInverter>().insert(gnd, buses[bus].node[0], buses[bus].node[1],
                                                         buses[bus].node[2], p, bank, std::move(policy));
  auto inv = [id]() -> FollowingInverter & { return comp<FollowingInverter>(id); };
  // ride-through band of older inverters (59.3 Hz under-frequency trip)
  inv().f_MIN = 59.3 * unit::Hz;
  inv().f_MAX = 60.5 * unit::Hz;
  lock_to(inv().pll, bus);
  int src = -1;
  if (solar)
    src = sim->group<Source>().insert(bank, 0 * unit::W);
  auto source = [src]() -> Source & { return comp<Source>(src); };

  // engine fields that follow from this file's settings
  auto apply = [ei, inv, source, solar] {
    FollowingInverter &f = inv();
    const double Vp = Vp_of_kV(par(ei, "kV")), S = par(ei, "S") * 1e6;
    f.Vp0 = f.pll.Vp0 = Vp * unit::V;
    f.I_MAX = S / (1.5 * Vp) * unit::A;
    f.Q_factor = par(ei, "Q_pu") * S / (1.5 * Vp) / Vp * unit::S;
    f.Vp_MIN = par(ei, "Vmin_pu") * Vp * unit::V;
    f.Vp_MAX = par(ei, "Vmax_pu") * Vp * unit::V;
    f.set_power_target(f.get_power_target()); // within the new limits
    if (solar)
      source().power = par(ei, "area") * 1e6 * sunlight_now() * par(ei, "efficiency") / 100 * unit::W;
  };
  auto setter = [ei, apply](const char *key, bool range_changes = false) {
    return [ei, apply, key, range_changes](double v) {
      put(ei, key, v);
      apply();
      describe_needed = describe_needed || range_changes;
    };
  };
  e.rated_Vp = [inv] { return inv().Vp0.numerical_value_in(unit::V); };
  e.seed = 2;

  using St = FollowingInverter::State;
  e.props.push_back(choice("Operation", "state", "State",
                           {"Following: synchronised with the grid, no power", "Injecting power into the grid",
                            "Pulling power from the grid (charging)", "Isolated: shut down"},
                           [inv] {
                             const FollowingInverter &f = inv();
                             if (f.state == St::ISOLATED)
                               return 3.0;
                             if (f.state == St::FOLLOWING)
                               return 0.0;
                             return f.P < 0 * unit::W ? 2.0 : 1.0;
                           },
                           [inv, bus](double v) {
                             FollowingInverter &f = inv();
                             const int i = (int)std::lround(v);
                             const Power half = 0.5 * f.get_P_max();
                             // leaving shutdown: synchronise the PLL to the bus first (its state is stale)
                             if (f.state == St::ISOLATED && i != 3)
                               lock_to(f.pll, bus);
                             if (i == 0 || i == 3) {
                               f.state = i == 0 ? St::FOLLOWING : St::ISOLATED;
                             } else {
                               f.state = St::WORKING;
                               // the sign of the setpoint is the direction; an idle setpoint starts at half power
                               const Power mag = f.P == 0 * unit::W ? half : f.P < 0 * unit::W ? -f.P : f.P;
                               f.set_power_target(i == 1 ? mag : -mag);
                               if (auto *c = dynamic_cast<ConstantPowerPolicy *>(f.policy.get()))
                                 c->target = f.P;
                             }
                             f.in_fault = 0 * unit::s;
                           }));
  supplier_props(e, [inv]() -> Supplier & { return inv(); }, "Operation", !solar);
  e.props.push_back(number("Rating", "kV", "Voltage setting (rated)", "kV", 1, 1, 800, 0.1,
                           [ei] { return par(ei, "kV"); }, setter("kV")));
  e.props.push_back(number("Rating", "S", "Rated power", "MVA", 0, 1, 2000, 1, [ei] { return par(ei, "S"); },
                           setter("S", true)));
  bank_props(e, [inv]() -> Bank & { return *inv().bank; }, "Storage");
  if (solar) {
    e.props.push_back(number("Solar panels", "area", "Total panel area", "km²", 3, 0, 20, 0.005,
                             [ei] { return par(ei, "area"); }, setter("area")));
    e.sunlight = [ei, source](double light) {
      source().power = par(ei, "area") * 1e6 * light * par(ei, "efficiency") / 100 * unit::W;
    };
    e.props.push_back(number("Solar panels", "efficiency", "Panel efficiency", "%", 1, 5, 40, 0.5,
                             [ei] { return par(ei, "efficiency"); }, setter("efficiency")));
  }
  const std::string ride = "Voltage support and fault ride-through";
  e.props.push_back(number(ride, "Q_pu", "Reactive current per voltage dip", "pu/pu", 1, 0, 10, 0.1,
                           [ei] { return par(ei, "Q_pu"); }, setter("Q_pu")));
  e.props.push_back(number(ride, "Vmin_pu", "Shut down below", "pu", 2, 0, 1, 0.05, [ei] { return par(ei, "Vmin_pu"); },
                           setter("Vmin_pu")));
  e.props.push_back(number(ride, "Vmax_pu", "Shut down above", "pu", 2, 1, 2, 0.05, [ei] { return par(ei, "Vmax_pu"); },
                           setter("Vmax_pu")));
  e.props.push_back(number(ride, "f_MIN", "Shut down below frequency", "Hz", 2, 55, 60, 0.05,
                           [inv] { return inv().f_MIN.numerical_value_in(unit::Hz); },
                           [inv](double v) { inv().f_MIN = v * unit::Hz; }));
  e.props.push_back(number(ride, "f_MAX", "Shut down above frequency", "Hz", 2, 60, 65, 0.05,
                           [inv] { return inv().f_MAX.numerical_value_in(unit::Hz); },
                           [inv](double v) { inv().f_MAX = v * unit::Hz; }));
  e.props.push_back(number(ride, "fault_tolerance", "Time outside before shutting down", "s", 2, 0, 5, 0.01,
                           [inv] { return inv().fault_tolerance.numerical_value_in(unit::s); },
                           [inv](double v) { inv().fault_tolerance = v * unit::s; }));
  pll_props(e, [inv]() -> PhaseLockedLoop & { return inv().pll; }, "Phase-locked loop");

  e.props.push_back(readout("Readouts", "P_out", "Power delivered", "MW", 1,
                            [inv] { return inv().P_out.numerical_value_in(unit::W) / 1e6; }));
  if (solar)
    e.props.push_back(readout("Readouts", "P_sun", "Power collected by the panels", "MW", 1,
                              [source] { return source().power.numerical_value_in(unit::W) / 1e6; }));
  e.props.push_back(readout("Readouts", "f", "Frequency (PLL)", "Hz", 3,
                            [inv] { return inv().pll.frequency().numerical_value_in(unit::Hz); }));
  e.props.push_back(readout("Readouts", "Vt", "Terminal voltage (PLL)", "pu", 3,
                            [inv] { return (inv().pll.Vp / inv().Vp0).numerical_value_in(one); }));
  e.props.push_back(readout("Readouts", "in_fault", "Time outside the voltage range", "s", 2,
                            [inv] { return inv().in_fault.numerical_value_in(unit::s); }));
  e.remove = [id, src] {
    sim->group<FollowingInverter>().remove_id(id);
    if (src >= 0)
      sim->group<Source>().remove_id(src);
  };
  elements.push_back(e);
  apply();
}

void add_line_element(const std::string &name, int from, int to, double km) {
  const int ei = (int)elements.size();
  Element e{"line", name,
            "Overhead three-phase transmission line (lossless, transposed). Waves travel along it at nearly the speed "
            "of light; the phases are coupled through their mutual inductance and capacitance. Changing a setting "
            "rebuilds the line empty (a short transient).",
            "", {from, to}};
  // per km: positive sequence L1 (mH/km), C1 (nF/km); zero sequence L0, C0
  e.params = {{"km", km}, {"L1", 1.0}, {"C1", 11.5}, {"L0", 3.0}, {"C0", 6.0}};
  auto make = [ei, from, to] {
    const double L1 = par(ei, "L1") * 1e-6, L0 = par(ei, "L0") * 1e-6; // H/m
    const double C1 = par(ei, "C1") * 1e-12, C0 = par(ei, "C0") * 1e-12; // F/m
    const double Ls = (L0 + 2 * L1) / 3, Lm = (L0 - L1) / 3, Cs = (C0 + 2 * C1) / 3, Cm = (C0 - C1) / 3;
    const Bus &a = buses[from], &b = buses[to];
    return LineThreePhase(gnd, a.node[0], a.node[1], a.node[2], gnd, b.node[0], b.node[1], b.node[2],
                          Ls * unit::H / unit::m, Cs * unit::F / unit::m, Lm * unit::H / unit::m,
                          Cm * unit::F / unit::m, par(ei, "km") * 1e3 * unit::m);
  };
  // params are read by make(), so the element must exist first
  elements.push_back(e);
  const int id = sim->group<LineThreePhase>().insert(make());
  Element &el = elements.back();
  auto line = [id]() -> LineThreePhase & { return comp<LineThreePhase>(id); };
  auto setter = [ei, id, make](const char *key) {
    return [ei, id, make, key](double v) {
      const double old = par(ei, key);
      put(ei, key, v);
      try {
        replace_component(id, make());
      } catch (...) {
        put(ei, key, old);
        throw;
      }
    };
  };
  const std::string g = "Line";
  el.props.push_back(number(g, "length", "Length", "km", 0, 1, 1000, 1, [ei] { return par(ei, "km"); }, setter("km")));
  el.props.push_back(number(g, "L1", "Inductance (positive sequence)", "mH/km", 3, 0.3, 3, 0.01,
                            [ei] { return par(ei, "L1"); }, setter("L1")));
  el.props.push_back(number(g, "C1", "Capacitance (positive sequence)", "nF/km", 2, 5, 30, 0.1,
                            [ei] { return par(ei, "C1"); }, setter("C1")));
  el.props.push_back(number(g, "L0", "Inductance (zero sequence)", "mH/km", 3, 0.5, 10, 0.01,
                            [ei] { return par(ei, "L0"); }, setter("L0")));
  el.props.push_back(number(g, "C0", "Capacitance (zero sequence)", "nF/km", 2, 2, 20, 0.1,
                            [ei] { return par(ei, "C0"); }, setter("C0")));
  // power from a bus into the line: sum over the modes of v (G v - injection), the injection being the history
  // current of the last solve (the transform is orthonormal, so the power is the same in modal and phase variables)
  auto power = [line](bool far) {
    LineThreePhase &l = line();
    double P = 0;
    for (int k = 0; k < 3; k++) {
      double v = 0;
      for (int j = 0; j < 3; j++)
        v += LineThreePhase::matrix[k][j] * volts(far ? l.nodes[j + 1].second : l.nodes[j + 1].first);
      const auto &hist = l.I_hist[2 * k + (far ? 0 : 1)];
      const double inj = hist[l.modes[k].idx].numerical_value_in(unit::A);
      P += v * (l.modes[k].G.numerical_value_in(unit::S) * v - inj);
    }
    return P;
  };
  el.props.push_back(readout("Readouts", "P_from", "Power sent from the first end", "MW", 1,
                             [power] { return power(false) / 1e6; }));
  el.props.back().label_fn = [from] { return "Power sent from " + buses[from].name; };
  el.props.push_back(readout("Readouts", "P_to", "Power arriving at the second end", "MW", 1,
                             [power] { return -power(true) / 1e6; }));
  el.props.back().label_fn = [to] { return "Power arriving at " + buses[to].name; };
  el.props.push_back(readout("Readouts", "dV", "Voltage difference between ends", "pu", 3,
                             [from, to] { return pu_at(from) - pu_at(to); }));
  el.props.push_back(readout("Readouts", "Z0", "Surge impedance", "Ω", 0,
                             [ei] { return std::sqrt(par(ei, "L1") * 1e-6 / (par(ei, "C1") * 1e-12)); }));
  el.props.push_back(readout("Readouts", "Z0_zero", "Surge impedance (zero sequence)", "Ω", 0,
                             [ei] { return std::sqrt(par(ei, "L0") * 1e-6 / (par(ei, "C0") * 1e-12)); }));
  el.props.push_back(readout("Readouts", "tau", "Travel time", "ms", 3, [ei] {
    return par(ei, "km") * 1e3 * std::sqrt(par(ei, "L1") * 1e-6 * par(ei, "C1") * 1e-12) * 1e3;
  }));
  el.remove = [id] { sim->group<LineThreePhase>().remove_id(id); };
  el.props.push_back(readout("Readouts", "SIL", "Surge impedance loading", "MW", 0, [ei, from] {
    const double Z0 = std::sqrt(par(ei, "L1") * 1e-6 / (par(ei, "C1") * 1e-12)), Vp = buses[from].Vp_base;
    return Vp > 0 ? 1.5 * Vp * Vp / Z0 / 1e6 : NAN;
  }));
}

double winding_factor(TransformerThreePhase::Winding w) {
  return w == TransformerThreePhase::Winding::WYE ? std::sqrt(3.0) : 1.0; // line-to-line voltage per winding voltage
}

// 3 single-phase transformers; inductances from the two rated voltages, the rating and the wiring
void add_transformer(const std::string &name, int from, int to, double kV1, double kV2, double S_MVA,
                     TransformerThreePhase::Winding w1, TransformerThreePhase::Winding w2) {
  using W = TransformerThreePhase::Winding;
  const int ei = (int)elements.size();
  Element e{"transformer", name,
            "Transformer: three single-phase units, each a pair of magnetically coupled windings, wired wye (star) or "
            "delta on each side. Its rated voltages set the turns ratio for the present wiring. Rewiring keeps the "
            "windings, so it changes the voltage ratio (by √3 between wye and delta) and the phase shift.",
            "", {from, to}};
  // magnetising reactance and leakage reactance in pu of the rating
  e.params = {{"kV1", kV1}, {"kV2", kV2}, {"S", S_MVA}, {"Xm", 500.0}, {"Xl", 0.1}};
  // inductances for the settings and the given wiring
  auto inductances = [ei](W w1, W w2) {
    const double Vw1 = par(ei, "kV1") * 1e3 / winding_factor(w1), Vw2 = par(ei, "kV2") * 1e3 / winding_factor(w2);
    const double X_m = par(ei, "Xm") * Vw1 * Vw1 / (par(ei, "S") * 1e6 / 3);
    const double L1 = X_m / OMEGA, r = Vw2 / Vw1;
    // total leakage of a pair is about 2 (1 - k) X_m; k is capped where the stamp becomes ill-conditioned
    const double k = std::min(1 - par(ei, "Xl") / (2 * par(ei, "Xm")), MAX_COUPLING);
    return std::tuple{L1 * unit::H, L1 * r * r * unit::H, k};
  };
  elements.push_back(e);
  const auto [L1, L2, k] = inductances(w1, w2);
  Bus &a = buses[from], &b = buses[to];
  const int id = sim->group<TransformerThreePhase>().insert(gnd, a.node[0], a.node[1], a.node[2], gnd, b.node[0],
                                                            b.node[1], b.node[2], L1, L2, k, w1, w2);
  auto tx = [id]() -> TransformerThreePhase & { return comp<TransformerThreePhase>(id); };
  // actual line-to-line ratio of the windings as wired
  auto ratio = [tx] {
    TransformerThreePhase &t = tx();
    return std::sqrt((t.L2 / t.L1).numerical_value_in(one)) * winding_factor(t.get_winding_2()) /
           winding_factor(t.get_winding_1());
  };
  Element &el = elements.back();
  el.ratio = ratio;
  el.remove = [id] { sim->group<TransformerThreePhase>().remove_id(id); };
  auto setter = [ei, tx, inductances](const char *key) {
    return [ei, tx, inductances, key](double v) {
      const double old = par(ei, key);
      put(ei, key, v);
      try {
        const auto [L1, L2, k] = inductances(tx().get_winding_1(), tx().get_winding_2());
        tx().set_inductances(L1, L2, k, sim.get());
      } catch (...) {
        put(ei, key, old);
        throw;
      }
    };
  };
  el.props.push_back(choice("Wiring", "windings", "Wiring (side 1 - side 2)",
                            {"Wye - wye", "Wye - delta", "Delta - wye", "Delta - delta"},
                            [tx] {
                              return 2.0 * (tx().get_winding_1() == W::DELTA) + (tx().get_winding_2() == W::DELTA);
                            },
                            [tx, ei, ratio](double v) {
                              const int i = (int)std::lround(v);
                              tx().set_windings(i & 2 ? W::DELTA : W::WYE, i & 1 ? W::DELTA : W::WYE, sim.get());
                              put(ei, "kV2", par(ei, "kV1") * ratio()); // same windings, new ratio
                            }));
  el.props.push_back(number("Rating", "kV1", "Rated voltage, side 1", "kV", 1, 1, 800, 0.1,
                            [ei] { return par(ei, "kV1"); }, setter("kV1")));
  el.props.back().label_fn = [from] { return "Rated voltage, side 1 (" + buses[from].name + ")"; };
  el.props.push_back(number("Rating", "kV2", "Rated voltage, side 2", "kV", 1, 1, 800, 0.1,
                            [ei] { return par(ei, "kV2"); }, setter("kV2")));
  el.props.back().label_fn = [to] { return "Rated voltage, side 2 (" + buses[to].name + ")"; };
  el.props.push_back(number("Rating", "S", "Rated power", "MVA", 0, 1, 3000, 1, [ei] { return par(ei, "S"); },
                            setter("S")));
  el.props.push_back(number("Rating", "Xm", "Magnetising reactance", "pu", 0, 100, 1000, 10,
                            [ei] { return par(ei, "Xm"); }, setter("Xm")));
  el.props.push_back(number("Rating", "Xl", "Leakage reactance", "pu", 3, 0.1, 0.5, 0.005,
                            [ei] { return par(ei, "Xl"); }, setter("Xl")));
  el.props.push_back(readout("Readouts", "ratio", "Voltage ratio (side 2 / side 1)", "", 3, ratio));
  el.props.push_back(readout("Readouts", "shift", "Phase shift of side 2", "°", 0, [tx] {
    const bool d1 = tx().get_winding_1() == W::DELTA, d2 = tx().get_winding_2() == W::DELTA;
    return d1 == d2 ? 0.0 : d1 ? 30.0 : -30.0;
  }));
  el.props.push_back(readout("Readouts", "k", "Coupling coefficient", "", 5, [tx] { return tx().k; }));
}

// Three-pole breaker between two buses, with an instantaneous and a time-delayed overcurrent element
void add_breaker(const std::string &name, int from, int to, double I_instant, double I_timed) {
  const Bus &a = buses[from], &b = buses[to];
  const int id = sim->group<BreakerThreePhase>().insert(gnd, gnd, a.node[0], b.node[0], a.node[1], b.node[1],
                                                         a.node[2], b.node[2], I_instant * unit::A,
                                                         I_timed * unit::A);
  auto br = [id]() -> BreakerThreePhase & { return comp<BreakerThreePhase>(id); };

  Element e{"breaker", name,
            "Circuit breaker: a switch that opens by itself on overcurrent (immediately above the instantaneous "
            "level; above the timed level after a delay that is shorter the larger the overload).",
            "", {from, to}};
  e.props.push_back(choice("Breaker", "closed", "State", {"Open", "Closed"},
                           [br] { return br().is_opened() ? 0.0 : 1.0; },
                           [br](double v) { br().set_opened(v < 0.5, sim.get()); }));
  e.props.push_back(number("Protection", "I_instant", "Instantaneous trip level", "A", 0, 100, 50000, 50,
                           [br] { return br().I_instant.numerical_value_in(unit::A); },
                           [br](double v) { br().I_instant = v * unit::A; }));
  e.props.push_back(number("Protection", "I_timed", "Timed trip level", "A", 0, 100, 50000, 50,
                           [br] { return br().I_timed.numerical_value_in(unit::A); },
                           [br](double v) { br().I_timed = v * unit::A; }));
  e.props.push_back(number("Protection", "T_delay", "Trip time at 1.41 × the timed level", "s", 2, 0.05, 30, 0.05,
                           [br] { return br().T_delay.numerical_value_in(unit::s); },
                           [br](double v) { br().T_delay = v * unit::s; }));
  e.props.push_back(status("Readouts", "tripped", "Tripped by protection", {"No", "Yes"},
                           [br] { return br().tripped ? 1.0 : 0.0; }));
  e.props.push_back(readout("Readouts", "I", "Current (peak)", "A", 0, [br] {
    double s = 0;
    for (Breaker *p : {&br().A, &br().B, &br().C}) {
      const double i = p->current(sim.get()).numerical_value_in(unit::A);
      s += i * i;
    }
    return std::sqrt(2.0 / 3.0 * s);
  }));
  e.props.push_back(readout("Readouts", "heat", "Timed element progress", "%", 0, [br] {
    return 100 * br().get_heat() / br().T_delay.numerical_value_in(unit::s);
  }));
  e.props.push_back(readout("Readouts", "T_avg", "Current averaging time", "ms", 0,
                            [br] { return br().T_avg.numerical_value_in(unit::s) * 1e3; }));
  e.remove = [id] { sim->group<BreakerThreePhase>().remove_id(id); };
  elements.push_back(e);
}

const char *PROTECTION_TEXT =
    " A relay measures the frequency (with a phase-locked loop, like an inverter's) and the voltage: when either stays "
    "outside its range for longer than the set time, the load disconnects, as loads do when the grid is in trouble. "
    "Reconnect it by hand.";

void add_constant_power_load(const std::string &name, int bus, double P_MW, double kV, double dx, double dy) {
  const double Vp = Vp_of_kV(kV);
  const Bus &b = buses[bus];
  const int id = sim->group<ConstantPowerLoad>().insert(gnd, b.node[0], b.node[1], b.node[2], P_MW * 1e6 * unit::W,
                                                         0.5 * Vp * unit::V);
  auto load = [id]() -> ConstantPowerLoad & { return comp<ConstantPowerLoad>(id); };
  LoadProtection &prot = load().protection;
  prot.enabled = true;
  prot.pll.Vp = prot.pll.Vp0 = Vp * unit::V;
  lock_to(prot.pll, bus);
  buses[bus].cp_loads.push_back(id);
  buses[bus].watch_V = std::max(buses[bus].watch_V, Vp);
  const int ei = (int)elements.size();

  Element e{"load", name,
            std::string("Constant-power load (motors and electronics behind regulators): it draws the same power "
                        "whatever the voltage, so a lower voltage means a larger current. Below its minimum voltage it "
                        "acts as a fixed resistance.") +
                PROTECTION_TEXT,
            "cp", {bus}, dx, dy};
  e.params = {{"kV", kV}, {"Vmin_pu", 0.5}};
  e.rated_Vp = [ei] { return Vp_of_kV(par(ei, "kV")); };
  e.seed = 3;
  auto apply = [ei, load] {
    const double Vp = Vp_of_kV(par(ei, "kV"));
    load().V_min = par(ei, "Vmin_pu") * Vp * unit::V;
    load().protection.pll.Vp0 = Vp * unit::V;
    load().settings_changed(sim.get());
  };
  e.props.push_back(number("Demand", "P", "Power demand", "MW", 1, 0, 300, 0.5,
                           [load] { return load().target_power.numerical_value_in(unit::W) / 1e6; },
                           [load](double v) {
                             load().target_power = v * 1e6 * unit::W;
                             load().settings_changed(sim.get());
                           }));
  e.props.push_back(number("Demand", "V_min", "Constant power down to", "pu", 2, 0.1, 1, 0.05,
                           [ei] { return par(ei, "Vmin_pu"); },
                           [ei, apply](double v) {
                             put(ei, "Vmin_pu", v);
                             apply();
                           }));
  e.props.push_back(number("Demand", "kV", "Rated voltage", "kV", 1, 1, 800, 0.1, [ei] { return par(ei, "kV"); },
                           [ei, apply](double v) {
                             put(ei, "kV", v);
                             apply();
                           }));
  protection_props(
      e, [load]() -> LoadProtection & { return load().protection; },
      [load] { return load().is_connected() ? 1.0 : 0.0; },
      [load](double v) { load().set_connected(v > 0.5, sim.get()); });
  e.props.push_back(readout("Readouts", "P_drawn", "Power drawn", "MW", 1, [load] {
    ConstantPowerLoad &l = load();
    if (!l.is_connected())
      return 0.0;
    double s = 0;
    for (int n : {l.node_A, l.node_B, l.node_C})
      s += (volts(n) - volts(l.node_GND)) * (volts(n) - volts(l.node_GND));
    const double vmin = l.V_min.numerical_value_in(unit::V);
    return l.target_power.numerical_value_in(unit::W) * s / std::max(s, 1.5 * vmin * vmin) / 1e6;
  }));
  e.remove = [id, bus] {
    sim->group<ConstantPowerLoad>().remove_id(id);
    auto &list = buses[bus].cp_loads;
    list.erase(std::remove(list.begin(), list.end(), id), list.end());
  };
  elements.push_back(e);
}

void add_resistive_load(const std::string &name, int bus, double P_MW, double kV, double dx, double dy) {
  const double Vp = Vp_of_kV(kV);
  const Bus &b = buses[bus];
  // P = 3 * G * Vrms^2 = 1.5 * G * Vp^2 at the rated voltage
  const int id = sim->group<ResistiveLoad>().insert(gnd, b.node[0], b.node[1], b.node[2],
                                                     P_MW * 1e6 / (1.5 * Vp * Vp) * unit::S);
  auto load = [id]() -> ResistiveLoad & { return comp<ResistiveLoad>(id); };
  LoadProtection &prot = load().protection;
  prot.enabled = true;
  prot.pll.Vp = prot.pll.Vp0 = Vp * unit::V;
  lock_to(prot.pll, bus);
  const int ei = (int)elements.size();

  Element e{"load", name,
            std::string("Resistive load (heaters, lamps): a fixed resistance, so the power it draws falls with the "
                        "square of the voltage. It also damps the grid's oscillations.") +
                PROTECTION_TEXT,
            "res", {bus}, dx, dy};
  e.params = {{"kV", kV}, {"P", P_MW}};
  e.rated_Vp = [ei] { return Vp_of_kV(par(ei, "kV")); };
  e.seed = 3;
  auto apply = [ei, load] {
    const double Vp = Vp_of_kV(par(ei, "kV"));
    load().set_G(par(ei, "P") * 1e6 / (1.5 * Vp * Vp) * unit::S, sim.get());
    load().protection.pll.Vp0 = Vp * unit::V;
  };
  e.props.push_back(number("Demand", "P_nominal", "Power at rated voltage", "MW", 1, 0, 1000, 1,
                           [ei] { return par(ei, "P"); },
                           [ei, apply](double v) {
                             put(ei, "P", v);
                             apply();
                           }));
  e.props.push_back(number("Demand", "kV", "Rated voltage", "kV", 1, 1, 800, 0.1, [ei] { return par(ei, "kV"); },
                           [ei, apply](double v) {
                             put(ei, "kV", v);
                             apply();
                           }));
  protection_props(
      e, [load]() -> LoadProtection & { return load().protection; },
      [load] { return load().is_connected() ? 1.0 : 0.0; },
      [load](double v) { load().set_connected(v > 0.5, sim.get()); });
  e.props.push_back(readout("Readouts", "P_drawn", "Power drawn", "MW", 1,
                            [load] { return load().power(*sim).numerical_value_in(unit::W) / 1e6; }));
  e.remove = [id] { sim->group<ResistiveLoad>().remove_id(id); };
  elements.push_back(e);
}

// Shunt capacitor bank or reactor: a capacitor or inductor from each phase to the neutral, sized in Mvar at its rated
// voltage (Q = 1.5 Vp^2 w C, or 1.5 Vp^2 / (w L))
void add_shunt(bool capacitor, const std::string &name, int bus, double Q_Mvar, double kV, double dx, double dy) {
  const int ei = (int)elements.size();
  Element e{"shunt", name,
            capacitor ? "Shunt capacitor bank: supplies reactive power, which raises the voltage at its bus. With the "
                        "network's inductance it forms a resonant circuit."
                      : "Shunt reactor: absorbs reactive power, which lowers the voltage at its bus (used to hold "
                        "down the voltage of long, lightly loaded lines).",
            capacitor ? "capacitor" : "reactor", {bus}, dx, dy};
  e.params = {{"kV", kV}, {"Q", Q_Mvar}, {"capacitor", capacitor}};
  e.rated_Vp = [ei] { return Vp_of_kV(par(ei, "kV")); };
  e.seed = 3;
  std::array<int, 3> ids;
  for (int p = 0; p < 3; p++)
    ids[p] = capacitor ? sim->group<Capacitor>().insert(buses[bus].node[p], gnd, 1e-9 * unit::F)
                       : sim->group<Inductor>().insert(buses[bus].node[p], gnd, 1 * unit::H);
  auto apply = [ei, ids, capacitor] {
    const double Vp = Vp_of_kV(par(ei, "kV")), Q = par(ei, "Q") * 1e6;
    for (int id : ids) {
      if (capacitor)
        comp<Capacitor>(id).G = (2 * Q / (1.5 * Vp * Vp * OMEGA) / DT) * unit::S; // 2C / dt
      else
        comp<Inductor>(id).G = (DT * Q * OMEGA / (2 * 1.5 * Vp * Vp)) * unit::S; // dt / (2L)
    }
    sim->notify_modification(false);
  };
  e.props.push_back(number("Rating", "Q", capacitor ? "Reactive power supplied" : "Reactive power absorbed", "Mvar", 1,
                           capacitor ? 0 : 0.1, 500, 0.5, [ei] { return par(ei, "Q"); },
                           [ei, apply](double v) {
                             put(ei, "Q", v);
                             apply();
                           }));
  e.props.push_back(number("Rating", "kV", "Rated voltage", "kV", 1, 1, 800, 0.1, [ei] { return par(ei, "kV"); },
                           [ei, apply](double v) {
                             put(ei, "kV", v);
                             apply();
                           }));
  e.props.push_back(readout("Readouts", "Q_now", capacitor ? "Reactive power now" : "Reactive power absorbed now",
                            "Mvar", 1, [ei, bus] {
                              const double r = amplitude(buses[bus].node) / Vp_of_kV(par(ei, "kV"));
                              return par(ei, "Q") * r * r;
                            }));
  e.remove = [ids, capacitor] {
    for (int id : ids)
      capacitor ? sim->group<Capacitor>().remove_id(id) : sim->group<Inductor>().remove_id(id);
  };
  elements.push_back(e);
  apply();
}

// Series resistor, reactor or capacitor between two buses, one per phase
void add_series(char what, const std::string &name, int from, int to, double ohm) {
  const int ei = (int)elements.size();
  const char *text = what == 'r' ? "Series resistor: a resistance in each phase between the two buses. It takes "
                                   "power out of the flow (as heat) and damps oscillations."
                     : what == 'l' ? "Series reactor: an inductance in each phase between the two buses. It limits "
                                     "fault currents and shifts how power divides between parallel paths."
                                   : "Series capacitor: a capacitance in each phase between the two buses. It cancels "
                                     "part of a line's inductance, so more power can flow; with the network's "
                                     "inductance it forms a low-frequency resonance.";
  Element e{"series", name, text, std::string(1, what), {from, to}};
  e.params = {{"ohm", ohm}, {"what", std::string(1, what)}};
  std::array<int, 3> ids;
  for (int p = 0; p < 3; p++) {
    const int a = buses[from].node[p], b = buses[to].node[p];
    ids[p] = what == 'r'   ? sim->group<Resistor>().insert(a, b, 1 * unit::S)
             : what == 'l' ? sim->group<Inductor>().insert(a, b, 1 * unit::H)
                           : sim->group<Capacitor>().insert(a, b, 1e-6 * unit::F);
  }
  auto apply = [ei, ids, what] {
    const double X = par(ei, "ohm");
    for (int id : ids) {
      if (what == 'r')
        comp<Resistor>(id).G = (1 / X) * unit::S;
      else if (what == 'l')
        comp<Inductor>(id).G = (DT / (2 * X / OMEGA)) * unit::S;
      else
        comp<Capacitor>(id).G = (2 / (OMEGA * X) / DT) * unit::S;
    }
    sim->notify_modification(false);
  };
  e.props.push_back(number("Rating", "ohm", what == 'r' ? "Resistance" : "Reactance (at 60 Hz)", "Ω", 2, 0.1, 1000,
                           0.1, [ei] { return par(ei, "ohm"); },
                           [ei, apply](double v) {
                             put(ei, "ohm", v);
                             apply();
                           }));
  e.props.push_back(readout("Readouts", "I", "Current (peak, from the voltage across it)", "A", 0, [ei, from, to] {
    double s = 0;
    for (int p = 0; p < 3; p++) {
      const double d = volts(buses[from].node[p]) - volts(buses[to].node[p]);
      s += d * d;
    }
    return std::sqrt(2.0 / 3.0 * s) / par(ei, "ohm");
  }));
  e.remove = [ids, what] {
    for (int id : ids) {
      if (what == 'r')
        sim->group<Resistor>().remove_id(id);
      else if (what == 'l')
        sim->group<Inductor>().remove_id(id);
      else
        sim->group<Capacitor>().remove_id(id);
    }
  };
  elements.push_back(e);
  apply();
}

void add_earth() {
  earth_id = sim->group<Earth>().insert(gnd, 1e3 * unit::S);
  const int id = earth_id;
  Element e{"earth", "Earthing",
            "The common neutral of the generators, transformers and loads, tied to the earth through a conductance. "
            "Without it the neutral floats: the voltage regulators misread the voltages and the grid collapses.",
            "", {}, 40, 560};
  e.props.push_back(number("Earthing", "G", "Earthing conductance", "S", 0, 1, 10000, 1,
                           [id] { return comp<Earth>(id).G.numerical_value_in(unit::S); },
                           [id](double v) {
                             comp<Earth>(id).G = v * unit::S;
                             sim->notify_modification(false);
                           }));
  e.props.push_back(readout("Readouts", "V", "Neutral voltage (instantaneous)", "V", 1, [] { return volts(gnd); }));
  elements.push_back(e);
}

json describe_json() {
  json bs = json::array();
  for (const Bus &b : buses)
    bs.push_back(
        {{"name", b.name}, {"x", b.x}, {"y", b.y}, {"width", b.width}, {"hidden", b.hidden}, {"removed", b.removed}});
  json es = json::array();
  for (const Element &e : elements) {
    json ps = json::array();
    for (const Prop &p : e.props) {
      auto [lo, hi] = p.range ? p.range() : std::pair{p.min, p.max};
      ps.push_back({{"group", p.group},
                    {"key", p.key},
                    {"label", p.label_fn ? p.label_fn() : p.label},
                    {"unit", p.unit},
                    {"decimals", p.decimals},
                    {"editable", p.editable},
                    {"min", lo},
                    {"max", hi},
                    {"step", p.step},
                    {"options", p.options}});
    }
    es.push_back({{"kind", e.kind},
                  {"variant", e.variant},
                  {"name", e.name},
                  {"description", e.description},
                  {"buses", e.buses},
                  {"dx", e.dx},
                  {"dy", e.dy},
                  {"props", ps}});
  }
  return {{"dt", DT}, {"buses", bs}, {"elements", es}};
}

void describe() {
  description = describe_json().dump();
  describe_needed = false;
}

// What must match between a saved state and the rebuilt network: buses, element kinds and names, property keys
std::string signature(const json &d) {
  std::string s;
  for (const json &b : d.at("buses"))
    s += b.at("name").get<std::string>() + ";";
  for (const json &e : d.at("elements")) {
    s += "|" + e.at("kind").get<std::string>() + ":" + e.at("name").get<std::string>();
    for (const json &p : e.at("props"))
      s += "," + p.at("key").get<std::string>();
  }
  return s;
}

void build_demo() {
  sim = std::make_unique<Simulation>(DT * unit::s);
  buses.clear();
  elements.clear();
  time_s = 0;
  roughness = 0;
  gnd = sim->get_node();
  // Earth the common neutral. Lines are referenced to the solver's reference, the generators, transformer neutrals
  // and loads to gnd; the generator's AVR reads absolute node voltages. A floating gnd lets the zero-sequence voltage
  // drift, the AVR misreads the terminal voltage and the run collapses.
  add_earth();
  add_sun();

  using W = TransformerThreePhase::Winding;
  const int coal_lv = add_bus("Coal plant bus", 180, 120, 100);
  const int north = add_bus("North substation", 410, 120);
  const int gas = add_bus("Gas plant bus", 410, 430);
  const int city = add_bus("City substation", 790, 290, 190);
  const int line_end = add_bus("Line 1 city end", 660, 210, 40);

  add_generator("Coal plant", "Steam turbine and synchronous generator. Its governor raises the steam valve when the "
                "frequency falls (5% droop); its voltage regulator adjusts the field to hold the terminal voltage.",
                coal_lv, 300, 70, 6, 20, -110, 0);
  add_transformer("Step-up transformer", coal_lv, north, 20, 115, 300, W::DELTA, W::WYE);
  add_line_element("Line 1 (north)", north, line_end, 150);
  add_breaker("Breaker 1", line_end, city, 4000, 1500);
  add_generator("Gas plant", "Gas-fired steam unit with a smaller, lighter machine.", gas, 150, 40, 4, 115, -120, 0);
  add_line_element("Line 2 (south)", gas, city, 80);
  add_constant_power_load("City: electronics and motors", city, 30, 115, 70, 110);
  add_resistive_load("City: heating and lighting", city, 80, 115, -70, 110);

  edits.clear();
  rebase();
  describe();
}

// ---- user additions (gr_edit) ---------------------------------------------------------------------------------------

// Diagram distance to line length, for lines the user draws
constexpr double KM_PER_UNIT = 0.5, LINE_KM_MIN = 10, LINE_KM_MAX = 300;

int count_edits(std::initializer_list<const char *> ops) {
  int n = 0;
  for (auto &e : edits)
    for (const char *op : ops)
      n += e.at("op").get<std::string>() == op;
  return n;
}

int visible_bus(const json &op, const char *key) {
  const int b = op.at(key).get<int>();
  if (b < 0 || b >= (int)buses.size() || buses[b].hidden || buses[b].removed)
    throw std::invalid_argument("no such bus");
  return b;
}

// A free spot for a one-bus element: a slot along the bus bar, above (dy < 0) or below it, away from the others
double free_slot(int bus, double dy) {
  const Bus &b = buses[bus];
  std::vector<double> taken;
  for (auto &e : elements)
    if (e.buses.size() == 1 && e.kind != "bus" && e.buses[0] == bus && e.dy != 0 && (e.dy < 0) == (dy < 0))
      taken.push_back(e.dx);
  for (int k = 0; k < 40; k++) {
    // 0, -90, +90, -180, +180, ... from the middle of the bar
    const double dx = (k % 2 ? -1 : 1) * 90.0 * ((k + 1) / 2);
    if (std::abs(dx) > b.width / 2 + 90)
      continue;
    if (std::none_of(taken.begin(), taken.end(), [&](double t) { return std::abs(t - dx) < 70; }))
      return dx;
  }
  return 0;
}

// A spot for a source (generator, inverter): beside the bus like the demo's plants (left, then right), else above it
std::pair<double, double> source_slot(int bus) {
  const Bus &b = buses[bus];
  for (double side : {-1.0, 1.0}) {
    const double x = side * (b.width / 2 + 60);
    if (std::none_of(elements.begin(), elements.end(), [&](const Element &e) {
          return e.buses.size() == 1 && e.kind != "bus" && e.buses[0] == bus && e.dy == 0 && std::abs(e.dx - x) < 50;
        }))
      return {x, 0};
  }
  return {free_slot(bus, -1), -100};
}

// Starts a just-added generator in step with the voltage at its bus (as if synchronised before closing its breaker):
// EMF angle and amplitude from the bus voltages of the last solve. A dead bus leaves the defaults (angle 0, 1 pu).
void synchronise(IdealGenerator &g, int bus) {
  const int *n = buses[bus].node;
  const double alpha = 2.0 / 3.0 * (phase_v(n, 0) - 0.5 * phase_v(n, 1) - 0.5 * phase_v(n, 2));
  const double beta = (phase_v(n, 2) - phase_v(n, 1)) / std::sqrt(3.0);
  const double Vp = std::hypot(alpha, beta) / g.Vp0.numerical_value_in(unit::V);
  if (Vp < 0.05)
    return;
  g.theta = std::atan2(alpha, beta) * unit::rad;
  g.Vp = g.Vp_mon = g.hoisted->Efd0 = Vp * one;
}

// Deletes an element: its engine components leave the simulation, and the element stays in the list as an empty
// "removed" entry so every other index (readouts, history, saved edits) stays valid. Deleting a bus first deletes
// everything connected to it. Throws (changing nothing) for the earthing and for an element already removed.
void remove_element(int index) {
  Element &e = elements[index];
  if (e.kind == "removed")
    throw std::invalid_argument("this component was already removed");
  if (!e.remove)
    throw std::invalid_argument(e.name + " cannot be removed (without it the neutral floats and the grid collapses)");
  if (e.kind == "bus") {
    const int b = e.buses[0];
    for (int i = 0; i < (int)elements.size(); i++)
      if (i != index && elements[i].kind != "removed" && elements[i].kind != "bus" &&
          std::find(elements[i].buses.begin(), elements[i].buses.end(), b) != elements[i].buses.end())
        remove_element(i);
  }
  e.remove();
  sim->notify_modification(true);
  e.kind = "removed";
  e.name.clear();
  e.description.clear();
  e.props.clear();
  e.buses.clear();
  e.rated_Vp = nullptr;
  e.ratio = nullptr;
  e.remove = nullptr;
  e.sunlight = nullptr;
  e.seed = 0;
}

const char *ADDED_SOURCE_TEXT = " Added by you: it starts in step with its bus.";

// Applies one addition; returns the index of the element it created. Throws (before changing anything) when the
// addition is not possible.
int apply_edit(const json &op) {
  const std::string kind = op.at("op").get<std::string>();
  if (kind == "rename") {
    const int index = op.at("element").get<int>();
    if (index < 0 || index >= (int)elements.size() || elements[index].kind == "removed")
      throw std::invalid_argument("no such component");
    std::string name = op.at("name").get<std::string>();
    const auto first = name.find_first_not_of(" \t\n"), last = name.find_last_not_of(" \t\n");
    name = first == std::string::npos ? "" : name.substr(first, last - first + 1);
    if (name.empty())
      throw std::invalid_argument("a name cannot be empty");
    if (name.size() > 48)
      throw std::invalid_argument("a name can have at most 48 characters");
    for (int i = 0; i < (int)elements.size(); i++)
      if (i != index && elements[i].name == name)
        throw std::invalid_argument("another component is already called " + name);
    elements[index].name = name;
    if (elements[index].kind == "bus")
      buses[elements[index].buses[0]].name = name;
    return index;
  }
  if (kind == "remove") {
    const int index = op.at("element").get<int>();
    if (index < 0 || index >= (int)elements.size())
      throw std::invalid_argument("no such component");
    remove_element(index);
    return index;
  }
  const int before = (int)elements.size();
  auto n = [](std::initializer_list<const char *> ops) { return std::to_string(count_edits(ops) + 1); };
  if (kind == "bus") {
    const double x = std::clamp(op.at("x").get<double>(), 60.0, 940.0);
    // room above for the name and below for loads (drawn 110 below the bar, label under them)
    const double y = std::clamp(op.at("y").get<double>(), 60.0, 460.0);
    add_bus("Bus " + n({"bus"}), x, y);
  } else if (kind == "generator" || kind == "solar" || kind == "battery") {
    const int bus = visible_bus(op, "bus");
    const auto [dx, dy] = source_slot(bus);
    if (kind == "generator") {
      add_generator("Generator " + n({"generator"}),
                    std::string("A 100 MVA steam unit.") + ADDED_SOURCE_TEXT +
                        " It starts at zero power: raise its power setpoint to make it share the load.",
                    bus, 100, 0, 4, bus_kV(bus), dx, dy);
      synchronise(sim->group<IdealGenerator>().components.back(), bus);
    } else if (kind == "solar") {
      add_inverter(true, "Solar farm " + n({"solar"}),
                   std::string("Solar farm: panels (a Source) charge a small buffer bank at area × sunlight × "
                               "efficiency (the sunlight is the diagram's global Sunlight setting), and a "
                               "grid-following inverter delivers the bank's energy to the grid. Its hold-charge "
                               "policy delivers what the panels collect.") +
                       ADDED_SOURCE_TEXT + " It is following (no power) until you set it to inject.",
                   bus, 50, bus_kV(bus), 0.25, dx, dy);
    } else {
      add_inverter(false, "Battery " + n({"battery"}),
                   std::string("Battery storage: an energy bank behind a grid-following inverter, which can inject "
                               "power or pull it to charge.") +
                       ADDED_SOURCE_TEXT + " It is following (no power) until you set it to inject or pull.",
                   bus, 50, bus_kV(bus), 100, dx, dy);
    }
  } else if (kind == "cp_load" || kind == "res_load") {
    const int bus = visible_bus(op, "bus");
    const std::string number = n({"cp_load", "res_load"}); // one numbering for all added loads
    if (kind == "cp_load")
      add_constant_power_load("Load " + number + " (constant power)", bus, 10, bus_kV(bus), free_slot(bus, 1), 110);
    else
      add_resistive_load("Load " + number + " (resistive)", bus, 30, bus_kV(bus), free_slot(bus, 1), 110);
  } else if (kind == "capacitor" || kind == "reactor") {
    const int bus = visible_bus(op, "bus");
    const bool cap = kind == "capacitor";
    add_shunt(cap, (cap ? "Capacitor bank " : "Shunt reactor ") + n({kind.c_str()}), bus, 20, bus_kV(bus),
              free_slot(bus, 1), 110);
  } else if (kind == "line" || kind == "breaker" || kind == "transformer" || kind == "series_r" ||
             kind == "series_l" || kind == "series_c") {
    const int from = visible_bus(op, "from"), to = visible_bus(op, "to");
    if (from == to)
      throw std::invalid_argument("a branch needs two different buses");
    if (kind == "line") {
      const double km = std::clamp(
          KM_PER_UNIT * std::hypot(buses[to].x - buses[from].x, buses[to].y - buses[from].y), LINE_KM_MIN,
          LINE_KM_MAX);
      add_line_element("Line " + std::to_string(count_edits({"line"}) + 3), from, to, std::round(km));
    } else if (kind == "breaker") {
      add_breaker("Breaker " + std::to_string(count_edits({"breaker"}) + 2), from, to, 4000, 1500);
    } else if (kind == "transformer") {
      using W = TransformerThreePhase::Winding;
      // side 1 at the voltage of its bus; side 2 at its bus's voltage when that is known and different, else 1:1
      const double kV1 = bus_kV(from);
      const double kV2 = buses[to].Vp_base > 0 ? bus_kV(to) : kV1;
      // a step-up/down is delta-wye like the demo's; a 1:1 unit is wye-wye (no 30 degree shift)
      const W w1 = kV1 == kV2 ? W::WYE : W::DELTA;
      add_transformer("Transformer " + std::to_string(count_edits({"transformer"}) + 2), from, to, kV1, kV2, 100, w1,
                      W::WYE);
    } else {
      const char what = kind.back();
      const char *label = what == 'r' ? "Series resistor " : what == 'l' ? "Series reactor " : "Series capacitor ";
      add_series(what, label + n({kind.c_str()}), from, to, what == 'r' ? 10 : 20);
    }
  } else {
    throw std::invalid_argument("unknown component: " + kind);
  }
  if ((int)elements.size() != before + 1)
    throw std::logic_error("apply_edit: expected exactly one new element");
  return before;
}

// Every type a demo simulation contains: the engine's (do_register) plus this file's own
Manager &manager() {
  static Manager m;
  static const bool registered = [] {
    do_register(m);
    do_register_component<Earth>(m);
    return true;
  }();
  (void)registered;
  return m;
}
std::string saved; // gr_save's result

int prop_count() {
  int n = 0;
  for (auto &e : elements)
    n += (int)e.props.size();
  return n;
}

} // namespace

extern "C" {

// Builds the demo network (replacing any previous one). Returns 0, or -1 with gr_error() set.
EMSCRIPTEN_KEEPALIVE int gr_create() {
  try {
    build_demo();
    return 0;
  } catch (const std::exception &e) {
    last_error = e.what();
    sim.reset();
    return -1;
  }
}

// The whole state as JSON: { "network": <gr_describe()>, "edits": [...], "params": [per element], "time": <s>,
// "engine": <Manager::save document> }. Valid until the next gr_save. Returns nullptr (and sets gr_error) on failure.
EMSCRIPTEN_KEEPALIVE const char *gr_save() {
  if (!sim)
    return nullptr;
  try {
    json params = json::array();
    for (const Element &e : elements)
      params.push_back(e.params);
    json snapshot = {{"network", description},
                     {"edits", edits},
                     {"params", params},
                     {"time", time_s},
                     {"engine", manager().save<Simulation>(*sim)}};
    saved = snapshot.dump();
    return saved.c_str();
  } catch (const std::exception &e) {
    last_error = e.what();
    return nullptr;
  }
}

// Replaces the running state with a gr_save result of the same network (the buses, elements and property keys must
// match after replaying its additions). Returns 0, or -1 with gr_error() set (the running state is then unchanged).
EMSCRIPTEN_KEEPALIVE int gr_load(const char *text) {
  try {
    const json snapshot = json::parse(text);
    if (!snapshot.is_object() || !snapshot.contains("network") || !snapshot.contains("engine") ||
        !snapshot.contains("time") || !snapshot["network"].is_string() || !snapshot.contains("params"))
      throw std::runtime_error("this is not a saved state of this version of the grid simulation");
    const std::string wanted = signature(json::parse(snapshot.at("network").get<std::string>()));
    std::unique_ptr<Simulation> loaded = manager().load<Simulation>(snapshot.at("engine"));
    // rebuild the network's description (elements, properties, ids) by replaying the additions on a fresh demo; keep
    // the running state to put back if that fails
    auto old_sim = std::move(sim);
    auto old_buses = std::move(buses);
    auto old_elements = std::move(elements);
    auto old_edits = std::move(edits);
    auto old_description = description;
    const int old_gnd = gnd, old_earth = earth_id;
    const double old_time = time_s;
    try {
      build_demo();
      for (const json &op : snapshot.value("edits", json::array())) {
        apply_edit(op);
        edits.push_back(op);
      }
      if (signature(describe_json()) != wanted)
        throw std::runtime_error("the snapshot is of a different network");
      const json &params = snapshot.at("params");
      if (!params.is_array() || params.size() != elements.size())
        throw std::runtime_error("the snapshot's settings do not match its network");
      for (size_t i = 0; i < elements.size(); i++)
        elements[i].params = params[i];
    } catch (...) {
      sim = std::move(old_sim);
      buses = std::move(old_buses);
      elements = std::move(old_elements);
      edits = std::move(old_edits);
      description = old_description;
      gnd = old_gnd;
      earth_id = old_earth;
      time_s = old_time;
      throw;
    }
    sim = std::move(loaded);
    time_s = snapshot.at("time").get<double>();
    rebase();
    describe(); // ranges follow the loaded settings
    // the roughness check restarts from the loaded voltages
    roughness = 0;
    for (Bus &b : buses)
      for (int p = 0; p < 3; p++)
        b.previous[p][0] = b.previous[p][1] = volts(b.node[p]);
    return 0;
  } catch (const std::exception &e) {
    last_error = std::string("Cannot load the state: ") +
                 (dynamic_cast<const json::parse_error *>(&e) ? "the file is not valid JSON" : e.what());
    return -1;
  }
}

// Adds a component: {"op": "bus", "x", "y"} (diagram position); {"op": "generator" | "solar" | "battery" | "cp_load" |
// "res_load" | "capacitor" | "reactor", "bus"}; or {"op": "line" | "breaker" | "transformer" | "series_r" | "series_l"
// | "series_c", "from", "to"} (bus indices). Or deletes one: {"op": "remove", "element"} (a bus with everything on it).
// Returns the new (or deleted) element's index (the description is rebuilt; every other element keeps its index), or
// -1 with gr_error() set and nothing changed.
EMSCRIPTEN_KEEPALIVE int gr_edit(const char *text) {
  if (!sim)
    return -1;
  try {
    const json op = json::parse(text);
    const int index = apply_edit(op);
    edits.push_back(op);
    rebase();
    describe();
    return index;
  } catch (const std::exception &e) {
    last_error = dynamic_cast<const json::exception *>(&e) ? std::string("bad request: ") + e.what() : e.what();
    return -1;
  }
}

// JSON description of the network (see grid.ts for the shape). Valid until the next gr_create, gr_load, gr_edit or a
// gr_set that returned 1.
EMSCRIPTEN_KEEPALIVE const char *gr_describe() { return description.c_str(); }
EMSCRIPTEN_KEEPALIVE const char *gr_error() { return last_error.c_str(); }
EMSCRIPTEN_KEEPALIVE int gr_prop_count() { return prop_count(); }
EMSCRIPTEN_KEEPALIVE double gr_dt() { return DT; }
EMSCRIPTEN_KEEPALIVE double gr_time() { return time_s; }

// Advances n steps. Returns 0; 1 if a node voltage is no longer finite (the run has diverged); 2 if the bus voltages
// oscillate from step to step (numerically unstable, see `roughness`); -1 on an error.
EMSCRIPTEN_KEEPALIVE int gr_step(int n) {
  if (!sim)
    return -1;
  try {
    for (int i = 0; i < n; i++) {
      const double light = sunlight_now();
      for (Element &e : elements)
        if (e.sunlight)
          e.sunlight(light);
      sim->step();
      time_s += DT;
      bool rough = false;
      for (Bus &b : buses) {
        if (b.cp_loads.empty())
          continue;
        // a bus whose constant-power loads are all disconnected is not checked (nothing explicit draws there), but
        // its history is kept so the check is valid again at once after a reconnection
        const bool watched = std::any_of(b.cp_loads.begin(), b.cp_loads.end(),
                                         [](int id) { return comp<ConstantPowerLoad>(id).is_connected(); });
        for (int p = 0; p < 3; p++) {
          const double v = volts(b.node[p]);
          rough = rough || (watched && std::abs(v - 2 * b.previous[p][1] + b.previous[p][0]) > ROUGH_JUMP * b.watch_V);
          b.previous[p][0] = b.previous[p][1];
          b.previous[p][1] = v;
        }
      }
      roughness += ((rough ? 1.0 : 0.0) - roughness) / ROUGH_WINDOW;
      if (roughness > ROUGH_LIMIT)
        return 2;
    }
  } catch (const std::exception &e) {
    last_error = e.what();
    return -1;
  }
  for (auto &v : sim->V)
    if (!std::isfinite(v.numerical_value_in(unit::V)))
      return 1;
  return 0;
}

// Writes every property value, in description order, to out[0 .. gr_prop_count()).
EMSCRIPTEN_KEEPALIVE void gr_read(double *out) {
  int k = 0;
  for (auto &e : elements)
    for (auto &p : e.props)
      out[k++] = sim ? p.get() : NAN;
}

// Sets property `prop` of element `element`. Returns 0; 1 when the description changed too (a range that depends on
// this setting; re-read gr_describe); or -1 (not editable, out of range or rejected by the engine) with gr_error() set.
EMSCRIPTEN_KEEPALIVE int gr_set(int element, int prop, double value) {
  if (!sim || element < 0 || element >= (int)elements.size() || prop < 0 ||
      prop >= (int)elements[element].props.size()) {
    last_error = "no such property";
    return -1;
  }
  Prop &p = elements[element].props[prop];
  const auto [lo, hi] = p.range ? p.range() : std::pair{p.min, p.max};
  if (!p.editable || !p.set || !std::isfinite(value) || value < lo - 1e-9 || value > hi + 1e-9) {
    last_error = p.label + ": value not allowed";
    return -1;
  }
  try {
    p.set(value);
    rebase();
    if (describe_needed) {
      describe();
      return 1;
    }
    return 0;
  } catch (const std::exception &e) {
    last_error = p.label + ": " + e.what();
    return -1;
  }
}
}

#ifdef GRID_NATIVE
#include "scenarios.h"
#include <cstdio>
#include <fstream>
// ./grid_native [seconds]                    run and print readouts every 0.5 s
// ./grid_native --snapshot <seconds> <file>  run that long, then write gr_save() to <file>
// ./grid_native --scenario <name> <file>     build a tour scenario (scenarios.h) and write gr_save() to <file>
int main(int argc, char **argv) {
  if (argc == 4 && std::string(argv[1]) == "--scenario") {
    try {
      if (!scenario::build(argv[2])) {
        std::printf("unknown scenario %s\n", argv[2]);
        return 1;
      }
    } catch (const std::exception &e) {
      std::printf("scenario %s failed: %s\n", argv[2], e.what());
      return 2;
    }
    const char *text = gr_save();
    if (!text) {
      std::printf("save failed: %s\n", gr_error());
      return 2;
    }
    std::ofstream(argv[3]) << text;
    std::printf("wrote %s: %s at t = %.2f s, %zu bytes\n", argv[3], argv[2], gr_time(), std::string(text).size());
    return 0;
  }
  if (gr_create()) {
    std::printf("create failed: %s\n", gr_error());
    return 1;
  }
  if (argc == 4 && std::string(argv[1]) == "--snapshot") {
    const int status = gr_step((int)std::lround(std::atof(argv[2]) / DT));
    const char *text = status == 0 ? gr_save() : nullptr;
    if (!text) {
      std::printf("snapshot failed (step status %d): %s\n", status, gr_error());
      return 2;
    }
    std::ofstream(argv[3]) << text;
    std::printf("wrote %s: t = %.3f s, %zu bytes\n", argv[3], gr_time(), std::string(text).size());
    return 0;
  }
  std::vector<double> v(gr_prop_count());
  const double seconds = argc > 1 ? std::atof(argv[1]) : 10;
  auto print = [&] {
    gr_read(v.data());
    std::printf("t=%6.2f s", gr_time());
    int k = 0;
    for (auto &e : elements)
      for (auto &p : e.props) {
        if ((e.kind == "generator" && (p.key == "f" || p.key == "P_e")) || p.key == "Vpu" ||
            (e.kind == "load" && (p.key == "connected" || p.key == "P_drawn")) ||
            (e.kind == "line" && p.key == "P_from"))
          std::printf("  %s.%s=%.4g", e.name.substr(0, 6).c_str(), p.key.c_str(), v[k]);
        k++;
      }
    std::printf("\n");
  };
  for (double t = 0; t < seconds; t += 0.5) {
    const int r = gr_step((int)std::lround(0.5 / DT));
    print();
    if (r) {
      std::printf("step returned %d (%s)\n", r, gr_error());
      return 2;
    }
  }
}
#endif
