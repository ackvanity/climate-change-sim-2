#ifndef COMPONENT_GRID_H
#define COMPONENT_GRID_H

#include "components_base.h"
#include "emt.h"
#include "utils.h"

// Three single-phase transformers (one `Coupled` each) wired per side as wye
// (winding p between phase p and that side's neutral node_GND) or delta
// (winding p between phase p and phase p+1: A-B, B-C, C-A). The voltage ratio
// of one winding is sqrt(L2 / L1); wye-delta adds the usual 30 degree shift
// and a sqrt(3) factor on top. A delta side has no path to its node_GND.
struct TransformerThreePhase : public Component {
  enum class Winding : uint8_t { WYE, DELTA };

  int nodes_1[4], nodes_2[4]; // GND, A, B, C of each side
  Inductance L1, L2;
  double k;

  TransformerThreePhase(int node_1_GND, int node_1_A, int node_1_B,
                        int node_1_C, int node_2_GND, int node_2_A,
                        int node_2_B, int node_2_C, Inductance L1,
                        Inductance L2, double k, Winding winding_1,
                        Winding winding_2)
      : nodes_1{node_1_GND, node_1_A, node_1_B, node_1_C},
        nodes_2{node_2_GND, node_2_A, node_2_B, node_2_C}, L1(L1), L2(L2), k(k),
        winding_1(winding_1), winding_2(winding_2),
        // validates L1, L2 and k before any node is claimed
        phases{make(0), make(1), make(2)} {}

  SERIALIZABLE(TransformerThreePhase, "TransformerThreePhase", 1)
  explicit TransformerThreePhase(SerialTag)
      : phases{Coupled(SerialTag{}), Coupled(SerialTag{}),
               Coupled(SerialTag{})} {}
  template <class IO>
  static void serial_fields(IO &io, TransformerThreePhase &t) {
    Component::serial_fields(io, t);
    io("nodes_1", t.nodes_1);
    io("nodes_2", t.nodes_2);
    io("L1", t.L1);
    io("L2", t.L2);
    io("k", t.k);
    io("winding_1", t.winding_1);
    io("winding_2", t.winding_2);
    io("phases", t.phases);
  }

  void init(Simulation *simulation) {
    for (auto &phase : phases)
      phase.init(simulation);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    for (auto &phase : phases)
      phase.stamp(stamped);
  }

  void step(Simulation *simulation) {
    for (auto &phase : phases)
      phase.step(simulation);
  }

  void deinit(Simulation *simulation) {
    for (auto &phase : phases)
      phase.deinit(simulation);
  }

  Winding get_winding_1() const { return winding_1; }
  Winding get_winding_2() const { return winding_2; }

  // Rewires the windings and re-stamps the whole simulation. The winding
  // currents start again from zero.
  void set_windings(Winding winding_1, Winding winding_2,
                    Simulation *simulation) {
    if (winding_1 == this->winding_1 && winding_2 == this->winding_2)
      return;
    this->winding_1 = winding_1;
    this->winding_2 = winding_2;
    rebuild(simulation);
  }

  // New winding inductances and coupling (e.g. a new voltage rating) for all
  // three units; re-stamps the whole simulation. Throws std::invalid_argument
  // (changing nothing) for values Coupled rejects. The winding currents start
  // again from zero.
  void set_inductances(Inductance L1, Inductance L2, double k,
                       Simulation *simulation) {
    Coupled(0, 0, 0, 0, L1, L2, k); // validates only
    this->L1 = L1;
    this->L2 = L2;
    this->k = k;
    rebuild(simulation);
  }

private:
  void rebuild(Simulation *simulation) {
    for (int p = 0; p < 3; p++) {
      Coupled rewired = make(p);
      // claim the new nodes before freeing the old ones, so a node in use
      // on both sides never drops to zero users and lands in the free list
      rewired.init(simulation);
      phases[p].deinit(simulation);
      phases[p] = rewired;
    }
    simulation->notify_modification(true);
  }

  Winding winding_1, winding_2;
  Coupled phases[3];

  // winding of phase p on one side: {from, to}
  static std::pair<int, int> ends(const int (&nodes)[4], Winding winding,
                                  int p) {
    if (winding == Winding::WYE)
      return {nodes[1 + p], nodes[0]};
    return {nodes[1 + p], nodes[1 + (p + 1) % 3]};
  }

  Coupled make(int p) const {
    auto [a, b] = ends(nodes_1, winding_1, p);
    auto [c, d] = ends(nodes_2, winding_2, p);
    return Coupled(a, b, c, d, L1, L2, k);
  }
};

struct LineCommon {
  Conductance G;
  int delay = 1;
  int idx = 0;

  SERIALIZABLE(LineCommon, "LineCommon", 1)
  template <class IO> static void serial_fields(IO &io, LineCommon &c) {
    io("G", c.G);
    io("delay", c.delay);
    io("idx", c.idx);
  }

  std::pair<Current, Current> step(std::vector<Current> &I_hist_A_to_B,
                                   std::vector<Current> &I_hist_B_to_A,
                                   Voltage V_A, Voltage V_B) {
    Current last_inject_A = I_hist_B_to_A[idx];
    Current last_inject_B = I_hist_A_to_B[idx];
    I_hist_B_to_A[idx] = 2 * G * V_B - last_inject_B;
    I_hist_A_to_B[idx] = 2 * G * V_A - last_inject_A;
    idx++;
    idx %= delay;
    return {I_hist_B_to_A[idx], I_hist_A_to_B[idx]};
  }
};

// Lossless Bergeron (method-of-characteristics) line. Each end is a
// conductance G = 1/Z0 to the reference plus a history current taken from the
// far end `delay` steps ago:
//   inject_A(t) = 2*G*V_B(t - tau) - inject_B(t - tau)    (and symmetrically
//   for B)
// Because each end only sees the other through the delay, the matrix has no
// A-B coupling.
struct Line : public Component {
  int node_A, node_B;
  Time tau; // ideal travel time, length * sqrt(L*C)
  LineCommon common;
  std::vector<Current> I_hist_A_to_B; // value to inject into B, computed from A
  std::vector<Current> I_hist_B_to_A; // value to inject into A, computed from B

  // sqrt(L/C) and length * sqrt(L C) have the dimensions of a resistance and a
  // time, but are not ISQ recipes for them, so the conversions are explicit
  Line(int node_A, int node_B, InductancePerLength L_per_len,
       CapacitancePerLength C_per_len, Length length)
      : node_A(node_A), node_B(node_B),
        tau(isq::duration(length * sqrt(L_per_len * C_per_len))) {
    common.G = (1 / isq::resistance(sqrt(L_per_len / C_per_len)));
  }

  SERIALIZABLE(Line, "Line", 1)
  explicit Line(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, Line &l) {
    Component::serial_fields(io, l);
    io("node_A", l.node_A);
    io("node_B", l.node_B);
    io("tau", l.tau);
    io("common", l.common);
    io("I_hist_A_to_B", l.I_hist_A_to_B);
    io("I_hist_B_to_A", l.I_hist_B_to_A);
  }

  void init(Simulation *simulation) {
    common.delay = std::max(
        1, (int)std::llround((tau / simulation->dt).numerical_value_in(one)));
    common.idx = 0;
    // the line starts at zero voltage and current
    I_hist_A_to_B.assign(common.delay, 0 * unit::A);
    I_hist_B_to_A.assign(common.delay, 0 * unit::A);
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_A}, +common.G});
    stamped.push_back({{node_B, node_B}, +common.G});
  }

  void step(Simulation *simulation) {
    auto result = common.step(I_hist_A_to_B, I_hist_B_to_A,
                              simulation->V[node_A], simulation->V[node_B]);
    simulation->I_hist[node_A] += result.first.numerical_value_in(unit::A);
    simulation->I_hist[node_B] += result.second.numerical_value_in(unit::A);
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
  }
};

struct LineThreePhase : public Component {
  std::pair<int, int> nodes[4];
#define this_node_1_GND nodes[0].first
#define this_node_1_A nodes[1].first
#define this_node_1_B nodes[2].first
#define this_node_1_C nodes[3].first
#define this_node_2_GND nodes[0].second
#define this_node_2_A nodes[1].second
#define this_node_2_B nodes[2].second
#define this_node_2_C nodes[3].second

  LineCommon modes[3];
#define mode_1 modes[0]
#define mode_2 modes[1]
#define mode_3 modes[2]
  Time mode_1_delay, mode_2_3_delay;

  std::vector<Current> I_hist[6];

  static constexpr double matrix[3][3] = {
      {1 / C_SQRT_3, 1 / C_SQRT_3, 1 / C_SQRT_3},
      {2 / C_SQRT_6, -1 / C_SQRT_6, -1 / C_SQRT_6},
      {0, 1 / C_SQRT_2, -1 / C_SQRT_2},
  };

  LineThreePhase(int node_1_GND, int node_1_A, int node_1_B, int node_1_C,
                 int node_2_GND, int node_2_A, int node_2_B, int node_2_C,
                 InductancePerLength L_self_per_len,
                 CapacitancePerLength C_self_per_len,
                 InductancePerLength L_mutual_per_len,
                 CapacitancePerLength C_mutual_per_len, Length length) {
    this_node_1_GND = node_1_GND;
    this_node_1_A = node_1_A;
    this_node_1_B = node_1_B;
    this_node_1_C = node_1_C;
    this_node_2_GND = node_2_GND;
    this_node_2_A = node_2_A;
    this_node_2_B = node_2_B;
    this_node_2_C = node_2_C;

    mode_1.G =
        (1 / isq::resistance(sqrt((L_self_per_len + 2 * L_mutual_per_len) /
                                  (C_self_per_len + 2 * C_mutual_per_len))));
    mode_2.G = mode_3.G =
        (1 / isq::resistance(sqrt((L_self_per_len - L_mutual_per_len) /
                                  (C_self_per_len - C_mutual_per_len))));
    mode_1_delay =
        isq::duration(length * sqrt((L_self_per_len + 2 * L_mutual_per_len) *
                                    (C_self_per_len + 2 * C_mutual_per_len)));
    mode_2_3_delay =
        isq::duration(length * sqrt((L_self_per_len - L_mutual_per_len) *
                                    (C_self_per_len - C_mutual_per_len)));
  }

  SERIALIZABLE(LineThreePhase, "LineThreePhase", 1)
  explicit LineThreePhase(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, LineThreePhase &l) {
    Component::serial_fields(io, l);
    io("nodes", l.nodes);
    io("modes", l.modes);
    io("mode_1_delay", l.mode_1_delay);
    io("mode_2_3_delay", l.mode_2_3_delay);
    io("I_hist", l.I_hist);
  }

  void init(Simulation *simulation) {
    mode_1.delay = std::max(
        1, (int)std::llround(
               (mode_1_delay / simulation->dt).numerical_value_in(one)));
    mode_1.idx = 0;
    mode_2.delay = std::max(
        1, (int)std::llround(
               (mode_2_3_delay / simulation->dt).numerical_value_in(one)));
    mode_2.idx = 0;
    mode_3.delay = std::max(
        1, (int)std::llround(
               (mode_2_3_delay / simulation->dt).numerical_value_in(one)));
    mode_3.idx = 0;
    // the line starts at zero voltage and current
    for (int i = 0; i < 3; i++) {
      I_hist[i * 2].assign(modes[i].delay, 0 * unit::A);
      I_hist[i * 2 + 1].assign(modes[i].delay, 0 * unit::A);
    }
    simulation->connect_to_node(this_node_1_GND);
    simulation->connect_to_node(this_node_1_A);
    simulation->connect_to_node(this_node_1_B);
    simulation->connect_to_node(this_node_1_C);
    simulation->connect_to_node(this_node_2_GND);
    simulation->connect_to_node(this_node_2_A);
    simulation->connect_to_node(this_node_2_B);
    simulation->connect_to_node(this_node_2_C);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    for (int i = 1; i < 4; i++) {
      for (int k = 1; k < 4; k++) {
        for (int j = 0; j < 3; j++) {
          stamped.push_back({{nodes[i].first, nodes[k].first},
                             modes[j].G * matrix[j][i - 1] * matrix[j][k - 1]});
          stamped.push_back({{nodes[i].second, nodes[k].second},
                             modes[j].G * matrix[j][i - 1] * matrix[j][k - 1]});
        }
      }
    }
  }

  void step(Simulation *simulation) {
    for (int i = 0; i < 3; i++) {
      Voltage V_1 = 0 * unit::V;
      Voltage V_2 = 0 * unit::V;
      for (int j = 0; j < 3; j++) {
        V_1 += matrix[i][j] * simulation->V[nodes[j + 1].first];
        V_2 += matrix[i][j] * simulation->V[nodes[j + 1].second];
      }
      const auto [I_hist_1, I_hist_2] =
          modes[i].step(I_hist[i * 2], I_hist[i * 2 + 1], V_1, V_2);

      for (int j = 0; j < 3; j++) {
        simulation->I_hist[nodes[j + 1].first] +=
            matrix[i][j] * I_hist_1.numerical_value_ref_in(unit::A);
        simulation->I_hist[nodes[j + 1].second] +=
            matrix[i][j] * I_hist_2.numerical_value_ref_in(unit::A);
      }
    }
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(this_node_1_GND);
    simulation->free_node(this_node_1_A);
    simulation->free_node(this_node_1_B);
    simulation->free_node(this_node_1_C);
    simulation->free_node(this_node_2_GND);
    simulation->free_node(this_node_2_A);
    simulation->free_node(this_node_2_B);
    simulation->free_node(this_node_2_C);
  }
#undef mode_1
#undef mode_2
#undef mode_3
};

struct Bank;
struct Governor;
struct Supplier;
struct Policy;
struct IdealGenerator;
struct Inverter;

// Energy bank: stores energy for later use
struct Bank {
private:
  Energy stored = 0 * unit::J;
  Energy maximum = 0 * unit::J;

public:
  Bank(Energy maximum, Energy stored = 0 * unit::J)
      : maximum(maximum), stored(stored) {}

  SERIALIZABLE(Bank, "Bank", 1)
  explicit Bank(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, Bank &b) {
    io("stored", b.stored);
    io("maximum", b.maximum);
  }

  Energy get_stored() { return stored; }
  Energy get_maximum() { return maximum; }

  // A new capacity; the stored energy is clamped to it
  void set_maximum(Energy maximum) {
    this->maximum = std::max<Energy>(maximum, 0 * unit::J);
    if (stored > this->maximum)
      stored = this->maximum;
  }
  // Sets the stored energy, clamped to [0, maximum]
  void set_stored(Energy stored) {
    this->stored = std::clamp<Energy>(stored, 0 * unit::J, maximum);
  }

  // Silently clamps. Not informative, only needs if statements.
  void store_energy_forced(Energy E) {
    stored += E;
    if (stored > maximum)
      stored = maximum;
    if (stored < (0 * unit::J))
      stored = 0 * unit::J;
  }

  // Returns false if clamped. Informative, adds branching returns
  bool store_energy_checking(Energy E) {
    stored += E;
    if (stored > maximum) {
      stored = maximum;
      return false;
    }
    if (stored < (0 * unit::J)) {
      stored = 0 * unit::J;
      return false;
    }
    return true;
  }

  // Returns applied/absorbed E. Most informative, uses one extra memory
  Energy store_energy(Energy E) {
    Energy old = stored;
    store_energy_forced(E);
    return stored - old;
  }
};

// Fills a Bank at a constant rate (e.g. the sunlight a solar farm collects, or
// fuel delivered to a plant). It has no nodes: it only moves energy into the
// bank, which a Supplier sharing the same Bank then delivers to the grid. A
// full bank discards the surplus (curtailment); a negative power drains it.
struct Source : public Component {
  std::shared_ptr<Bank> bank;
  Power power = 0 * unit::W;

  Source(std::shared_ptr<Bank> bank, Power power)
      : bank(std::move(bank)), power(power) {
    if (!this->bank)
      throw std::invalid_argument("Source: needs a bank");
  }

  SERIALIZABLE(Source, "Source", 1)
  explicit Source(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, Source &s) {
    Component::serial_fields(io, s);
    io("bank", s.bank);
    io("power", s.power);
  }

  void init(Simulation *) {}
  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {}
  void step(Simulation *simulation) {
    bank->store_energy_forced(power * simulation->dt);
  }
  void deinit(Simulation *) {}
};

// A policy determines the power setpoints for a Supplier and a Bank
struct Policy {
  // root of the policy hierarchy for serialization (held as unique_ptr<Policy>)
  static constexpr const char *name = "Policy";

  virtual Power _get_power_setpoint(std::shared_ptr<Bank> bank,
                                    Supplier *supplier) = 0;

  Power get_power_setpoint(std::shared_ptr<Bank> bank, Supplier *supplier);
  virtual ~Policy() = default;
};

// A supplier interfaces a Bank to the grid via some mechanism
// e.g. generators and inverters.
struct Supplier : public Component {
  std::shared_ptr<Bank> bank;
  std::unique_ptr<Policy> policy;
  int run_policy_freq = 100;
  int run_policy_counter = 0;

  int node_A, node_B, node_C, node_GND;

  template <class IO> static void serial_fields(IO &io, Supplier &s) {
    Component::serial_fields(io, s);
    io("bank", s.bank);
    io("policy", s.policy);
    io("run_policy_freq", s.run_policy_freq);
    io("run_policy_counter", s.run_policy_counter);
    io("node_A", s.node_A);
    io("node_B", s.node_B);
    io("node_C", s.node_C);
    io("node_GND", s.node_GND);
  }

  // Power limits
  virtual Power get_P_max() = 0;
  virtual Power get_P_min() = 0;

  virtual Power get_power_target() = 0; // Target output
  virtual Power get_power_output() = 0; // Actual output
  virtual void set_power_target(Power target) = 0;

  void init(Simulation *simulation) {}

  void step(Simulation *simulation) {
    if (run_policy_counter >= run_policy_freq) {
      this->set_power_target(policy->get_power_setpoint(bank, this));
      run_policy_counter = 0;
    }

    run_policy_counter++;

    if (!bank->store_energy_checking(-this->get_power_output() *
                                     simulation->dt)) {
      this->set_power_target(0 * unit::W);
      this->set_power_target(policy->get_power_setpoint(bank, this));
    }
  }

  Supplier() = default;
  Supplier(Supplier &&) = default;
  Supplier &operator=(Supplier &&) = default;
  virtual ~Supplier() = default;
};

Power Policy::get_power_setpoint(std::shared_ptr<Bank> bank,
                                 Supplier *supplier) {
  return std::clamp(this->_get_power_setpoint(bank, supplier),
                    supplier->get_P_min(), supplier->get_P_max());
}

// Steam Turbine

// Turbine + governor: turns the speed error into mechanical power, in pu of
// the generator's S_base
struct Governor {
  // root of the governor hierarchy (held as unique_ptr<Governor>)
  static constexpr const char *name = "Governor";
  template <class IO> static void serial_fields(IO &io, Governor &g) {
    io("min_P", g.min_P);
    io("max_P", g.max_P);
    io("target_P", g.target_P);
  }

  virtual ~Governor() = default;
  // Advances the governor by dt seconds and returns the mechanical power P_m
  // (pu)
  virtual quantity<one> get_power(IdealGenerator *generator, Time dt) = 0;
  // Reports mechanical power only
  virtual quantity<one> get_power() = 0;
  // Puts the governor in the steady state that delivers P (pu) at nominal
  // speed
  virtual void initialize(double P) = 0;
  // Its smallest time constant, for the explicit Euler step size check
  virtual Time min_time_constant() const = 0;

  double min_P = 0, max_P = 1; // valve position limits (pu)
  quantity<one> target_P =
      0; // power setpoint at nominal speed (pu), user-configurable
};

// Parameters of IdealGenerator. Dimensioned values are quantities; per-unit
// values are plain numbers on the generator's own Vp0 / S_base.
struct GeneratorParams {
  Voltage Vp0 = 1 * unit::V;    // base peak phase voltage
  Power S_base = 1 * unit::W;   // rated three-phase power (VA)
  Time H = 5 * unit::s;         // inertia constant
  double D = 1;                 // damping (pu power per pu speed)
  Frequency f0 = 60 * unit::Hz; // nominal frequency; must equal omega0 (60 Hz)
  Time T_R = 0.02 * unit::s;    // AVR measurement filter
  Time T_A = 0.05 * unit::s;    // exciter lag
  double K_A = 5;               // AVR proportional gain
  double K_I = 2;               // AVR integral weight (AVR_I_weight)
  Time AVR_I_T = 1 * unit::s;   // AVR integral time: AVR_I grows by err * dt /
                                // AVR_I_T; effective gain K_I / AVR_I_T
  double V_min = 0.1;           // exciter limits on the EMF amplitude Vp (pu)
  double V_max = 2;
  int AVR_loop_period = 1; // AVR and governor run every this many steps
  double V_ref = 1;        // terminal voltage setpoint (pu)
  double P_set =
      0; // scheduled power (pu); also the governor setpoint before initialize()
  bool is_slack = false; // see Simulation::initialize
};

// hoisted data for control loops
struct IdealGeneratorHoisted {
  std::unique_ptr<Governor> governor;

  Time T_A;                // response constant
  quantity<one> K_A;       // response constant, weight of the proportional term
  double AVR_I_weight = 0; // Weight of the I-term for the AVR (set in init)
  quantity<one> AVR_I = 0; // AVR error integral term
  quantity<one> Efd0 = 1;  // Initial EMF for zero error when no load SET EQUAL
                           // TO INITIAL VALUE OF Vp

  // minimum and maximum voltage (pu) which can be output by the system
  quantity<one> V_min = 0.1;
  quantity<one> V_max = 2;

  bool is_slack = false; // initialize() keeps a slack machine's angle at 0
                         // and lets its power float

  double P_set = 0; // scheduled power (pu) used by Simulation::initialize;
                    // ignored for a slack machine

  // Parameters that only become ratios once dt is known (see init)
  Time H, T_R, AVR_I_T;
  double D = 0, K_I = 0;

  SERIALIZABLE(IdealGeneratorHoisted, "IdealGeneratorHoisted", 1)
  template <class IO>
  static void serial_fields(IO &io, IdealGeneratorHoisted &h) {
    io("governor", h.governor);
    io("T_A", h.T_A);
    io("K_A", h.K_A);
    io("AVR_I_weight", h.AVR_I_weight);
    io("AVR_I", h.AVR_I);
    io("Efd0", h.Efd0);
    io("V_min", h.V_min);
    io("V_max", h.V_max);
    io("is_slack", h.is_slack);
    io("P_set", h.P_set);
    io("H", h.H);
    io("T_R", h.T_R);
    io("AVR_I_T", h.AVR_I_T);
    io("D", h.D);
    io("K_I", h.K_I);
  }
};

// Three-phase synchronous machine, classical model: an ideal EMF (3 auxiliary
// MNA rows) whose angle follows the swing equation and whose amplitude
// follows the AVR. The machine's own R_a + L'd is NOT included: connect it
// externally between node_A/B/C (the EMF) and the terminals, and point
// node_mon_* at the terminals. Call Simulation::initialize() after building
// the network to start from steady state.
struct IdealGenerator : public Supplier {
  Voltage Vp0; // base peak phase voltage (V); the EMF amplitude is Vp0 * Vp
  quantity<one> Vp = 1;     // Peak EMF from generator in pu
  quantity<one> Vp_mon = 1; // Monited peak voltage in pu
  quantity<one> V_ref =
      1; // terminal setpoint / target Vp (pu), used by Simulation::initialize

  Power S_base;   // rated three-phase power (VA), base for P and torque
  double H_ratio; // H=inertia constant (s), this is simulation->dt / (2 * H)
  quantity<one>
      H_D_ratio;    // damping (pu power per pu speed), multiplied by H_ratio
  double T_R_ratio; // dt / time constant for averaging stator voltage

  Phase theta = 0 * unit::rad; // current theta, radian
  quantity<one> omega = 1;     // current rotor speed, pu

  int node_mon_A, node_mon_B, node_mon_C; // terminals monitored by the AVR
  int node_MNA_A, node_MNA_B, node_MNA_C; // 3 auxiliary rows (their unknowns
                                          // are the currents INTO the source)

  uint16_t AVR_loop_period =
      1; // run the AVR and governor every AVR_loop_period'th step
  uint16_t AVR_loop_time = 0;

  quantity<one> tau_m = 0, tau_e = 0; // electric and mechanical torques

  std::unique_ptr<IdealGeneratorHoisted> hoisted;

  Power get_P_min() override { return hoisted->governor->min_P * S_base; }
  Power get_P_max() override { return hoisted->governor->max_P * S_base; }

  Power get_power_output() override {
    return hoisted->governor->get_power() * S_base;
  }

  Power get_power_target() override {
    return hoisted->governor->target_P * S_base;
  }

  void set_power_target(Power P) override {
    hoisted->governor->target_P = P / S_base;
  }

  // Throws std::invalid_argument for parameters that make no sense. The checks
  // that need the time step run in init.
  IdealGenerator(int node_GND, int node_A, int node_B, int node_C,
                 int node_mon_A, int node_mon_B, int node_mon_C,
                 const GeneratorParams &p, std::unique_ptr<Governor> governor,
                 std::shared_ptr<Bank> bank, std::unique_ptr<Policy> policy)
      : Vp0(p.Vp0), S_base(p.S_base), node_mon_A(node_mon_A),
        node_mon_B(node_mon_B), node_mon_C(node_mon_C) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_GND = node_GND;
    this->bank = bank;
    this->policy = std::move(policy);

    if (!(p.Vp0 > 0 * unit::V) || !(p.S_base > 0 * unit::W) ||
        !(p.H > 0 * unit::s) || !(p.f0 > 0 * unit::Hz))
      throw std::invalid_argument(
          "IdealGenerator: Vp0, S_base, H and f0 must be positive");
    if (std::abs((to_angular(p.f0) / omega0).numerical_value_in(one) - 1) >
        1e-9)
      throw std::invalid_argument(
          "IdealGenerator: f0 must be the grid's nominal 60 Hz (omega0)");
    if (p.AVR_loop_period < 1 ||
        p.AVR_loop_period > std::numeric_limits<uint16_t>::max())
      throw std::invalid_argument(
          "IdealGenerator: AVR_loop_period must be between 1 and 65535");
    if (!(p.AVR_I_T > 0 * unit::s) || !(p.T_R > 0 * unit::s) ||
        !(p.T_A > 0 * unit::s))
      throw std::invalid_argument(
          "IdealGenerator: AVR_I_T, T_R and T_A must be positive");
    if (!(0 <= p.V_min && p.V_min <= p.V_max))
      throw std::invalid_argument("IdealGenerator: need 0 <= V_min <= V_max");

    governor->initialize(p.P_set);

    hoisted = std::make_unique<IdealGeneratorHoisted>();
    hoisted->T_A = p.T_A;
    hoisted->K_A = p.K_A * one;
    hoisted->V_min = p.V_min * one;
    hoisted->V_max = p.V_max * one;
    hoisted->P_set = p.P_set;
    hoisted->is_slack = p.is_slack;
    hoisted->H = p.H;
    hoisted->T_R = p.T_R;
    hoisted->AVR_I_T = p.AVR_I_T;
    hoisted->D = p.D;
    hoisted->K_I = p.K_I;
    hoisted->governor = std::move(governor);

    AVR_loop_period = p.AVR_loop_period;
    V_ref = p.V_ref * one;
    Vp = hoisted->Efd0 = Vp_mon = p.V_ref * one;
    tau_m = p.P_set * one;
  }

  SERIALIZABLE(IdealGenerator, "IdealGenerator", 1)
  explicit IdealGenerator(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, IdealGenerator &g) {
    Supplier::serial_fields(io, g);
    io("Vp0", g.Vp0);
    io("Vp", g.Vp);
    io("Vp_mon", g.Vp_mon);
    io("V_ref", g.V_ref);
    io("S_base", g.S_base);
    io("H_ratio", g.H_ratio);
    io("H_D_ratio", g.H_D_ratio);
    io("T_R_ratio", g.T_R_ratio);
    io("theta", g.theta);
    io("omega", g.omega);
    io("node_mon_A", g.node_mon_A);
    io("node_mon_B", g.node_mon_B);
    io("node_mon_C", g.node_mon_C);
    io("node_MNA_A", g.node_MNA_A);
    io("node_MNA_B", g.node_MNA_B);
    io("node_MNA_C", g.node_MNA_C);
    io("AVR_loop_period", g.AVR_loop_period);
    io("AVR_loop_time", g.AVR_loop_time);
    io("tau_m", g.tau_m);
    io("tau_e", g.tau_e);
    io("hoisted", g.hoisted);
  }

  // The AVR, measurement filter and governor lags are explicit Euler steps x
  // += dt/T (u - x): they overshoot once dt/T >= 1 and diverge at 2. dt is
  // simulation->dt for T_R and dt * AVR_loop_period for the others.
  void init(Simulation *simulation) {
    Supplier::init(simulation);
    const Time dt = simulation->dt, dta = dt * AVR_loop_period;
    const std::pair<const char *, quantity<one>> lags[] = {
        {"T_R", dt / hoisted->T_R},
        {"T_A", dta / hoisted->T_A},
        {"the governor time constant",
         dta / hoisted->governor->min_time_constant()}};
    for (auto &[name, ratio] : lags)
      if (!(ratio < 1 * one))
        throw std::invalid_argument(
            std::string("IdealGenerator: time step too large for ") + name +
            " (dt" + (std::string(name) == "T_R" ? "" : " * AVR_loop_period") +
            " / " + name + " = " + std::to_string(pu(ratio)) +
            ", must be < 1)");

    H_ratio = (dt / (2 * hoisted->H)).numerical_value_in(one);
    H_D_ratio = H_ratio * hoisted->D * one;
    T_R_ratio = (dt / hoisted->T_R).numerical_value_in(one);
    // the integral is sampled once per AVR loop, so it integrates over dta
    hoisted->AVR_I_weight =
        hoisted->K_I * (dta / hoisted->AVR_I_T).numerical_value_in(one);

    for (int node :
         {node_GND, node_A, node_B, node_C, node_mon_A, node_mon_B, node_mon_C})
      simulation->connect_to_node(node);
    node_MNA_A = simulation->get_node();
    node_MNA_B = simulation->get_node();
    node_MNA_C = simulation->get_node();
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    // hack the units because we use MNA
    stamped.push_back({{node_MNA_A, node_A}, +1 * unit::S});
    stamped.push_back({{node_MNA_A, node_GND}, -1 * unit::S});
    stamped.push_back({{node_MNA_B, node_B}, +1 * unit::S});
    stamped.push_back({{node_MNA_B, node_GND}, -1 * unit::S});
    stamped.push_back({{node_MNA_C, node_C}, +1 * unit::S});
    stamped.push_back({{node_MNA_C, node_GND}, -1 * unit::S});

    stamped.push_back({{node_A, node_MNA_A}, +1 * unit::S});
    stamped.push_back({{node_GND, node_MNA_A}, -1 * unit::S});
    stamped.push_back({{node_B, node_MNA_B}, +1 * unit::S});
    stamped.push_back({{node_GND, node_MNA_B}, -1 * unit::S});
    stamped.push_back({{node_C, node_MNA_C}, +1 * unit::S});
    stamped.push_back({{node_GND, node_MNA_C}, -1 * unit::S});
  }

  void step(Simulation *simulation) {
    Supplier::step(simulation);
    Voltage V_A, V_B, V_C; // calculation here!
    V_A = simulation->V[node_A] - simulation->V[node_GND];
    V_B = simulation->V[node_B] - simulation->V[node_GND];
    V_C = simulation->V[node_C] - simulation->V[node_GND];

    // hack the units because we use MNA
    Current I_A = -simulation->V[node_MNA_A] * unit::A / unit::V;
    Current I_B = -simulation->V[node_MNA_B] * unit::A / unit::V;
    Current I_C = -simulation->V[node_MNA_C] * unit::A / unit::V;

    const Power P = V_A * I_A + V_B * I_B + V_C * I_C;
    tau_e = P / (S_base * omega);

    Voltage V_mon_A = simulation->V[node_mon_A];
    Voltage V_mon_B = simulation->V[node_mon_B];
    Voltage V_mon_C = simulation->V[node_mon_C];

    Vp_mon += T_R_ratio *
              (mp_units::sqrt(
                   (V_mon_A * V_mon_A + V_mon_B * V_mon_B + V_mon_C * V_mon_C) *
                   2.0 / 3.0) /
                   Vp0 -
               Vp_mon); // pu

    if (++AVR_loop_time >= AVR_loop_period) {
      hoisted->AVR_I += (V_ref - Vp_mon);
      AVR_loop_time = 0;

      // AVR loop part (basic PI term)
      Vp += (simulation->dt * AVR_loop_period) / hoisted->T_A *
            (hoisted->Efd0 + hoisted->K_A * (V_ref - Vp_mon) +
             hoisted->AVR_I * hoisted->AVR_I_weight + -Vp);
      Vp = std::clamp(Vp, hoisted->V_min, hoisted->V_max);

      // Governor part
      tau_m =
          hoisted->governor->get_power(this, simulation->dt * AVR_loop_period) /
          (omega);
    }

    omega += H_ratio * (tau_m - tau_e) - H_D_ratio * (omega - 1);
    theta += omega * omega0 * simulation->dt;

    const double sinx = sin(double(theta / unit::rad));
    const double cosx = cos(double(theta / unit::rad));

    V_A = Vp0 * Vp * sinx;
    V_B = Vp0 * Vp * (-sinx - C_SQRT_3 * cosx) / 2.0;
    V_C = Vp0 * Vp * (-sinx + C_SQRT_3 * cosx) / 2.0;

    simulation->I_hist[node_MNA_A] = V_A.numerical_value_in(unit::V);
    simulation->I_hist[node_MNA_B] = V_B.numerical_value_in(unit::V);
    simulation->I_hist[node_MNA_C] = V_C.numerical_value_in(unit::V);
  }

  void deinit(Simulation *simulation) {
    for (int node : {node_GND, node_A, node_B, node_C, node_mon_A, node_mon_B,
                     node_mon_C, node_MNA_A, node_MNA_B, node_MNA_C})
      simulation->free_node(node); // free_node also zeroes V of a freed node
  }

  // Readouts and setpoints (the pu values omega, Vp, Vp_mon, theta are members)
  Frequency frequency() const { return to_frequency(omega * omega0); }
  // pu air-gap power from the last solve (EMF times delivered current)
  double P_e(const Simulation &simulation) const {
    const int node[3] = {node_A, node_B, node_C};
    Power P = 0 * unit::W;
    for (int k = 0; k < 3; k++)
      P += (simulation.V[node[k]] - simulation.V[node_GND]) *
           current(simulation, k);
    return pu(P / S_base);
  }
  double P_m() const { return pu(tau_m * omega); } // pu mechanical power
  double AVR_I() const { return pu(hoisted->AVR_I); }
  // Current delivered by the EMF on phase 0, 1 or 2. The aux unknown is the
  // current INTO the source, stored in a volt slot of V (see stamp).
  Current current(const Simulation &simulation, int phase) const {
    const int aux[3] = {node_MNA_A, node_MNA_B, node_MNA_C};
    if (phase < 0 || phase > 2)
      throw std::out_of_range(
          "IdealGenerator::current: phase must be 0, 1 or 2");
    return -simulation.V[aux[phase]].numerical_value_in(unit::V) * unit::A;
  }

  double get_V_ref() const { return pu(V_ref); }
  void set_V_ref(double v) { V_ref = v * one; }
  double get_P_ref() const { return pu((*hoisted->governor).target_P); }
  void set_P_ref(double P) { (*hoisted->governor).target_P = P * one; }
  double get_V_min() const { return pu(hoisted->V_min); }
  void set_V_min(double v) { hoisted->V_min = v * one; }
  double get_V_max() const { return pu(hoisted->V_max); }
  void set_V_max(double v) { hoisted->V_max = v * one; }
};

struct NoPolicy : public Policy {
  SERIALIZABLE(NoPolicy, "NoPolicy", 1)
  template <class IO> static void serial_fields(IO &, NoPolicy &) {}

  Power _get_power_setpoint(std::shared_ptr<Bank> bank,
                            Supplier *supplier) override {
    return supplier->get_power_target();
  }
};

struct FillRefillPolicy : public Policy {
  SERIALIZABLE(FillRefillPolicy, "FillRefillPolicy", 1)
  template <class IO> static void serial_fields(IO &, FillRefillPolicy &) {}

  Power _get_power_setpoint(std::shared_ptr<Bank> bank,
                            Supplier *supplier) override {
    if (bank->get_stored() < 0.1 * bank->get_maximum()) {
      if (supplier->get_P_min() < 0 * unit::W)
        return supplier->get_P_min();
    } else if (bank->get_stored() > 0.9 * bank->get_maximum()) {
      if (supplier->get_P_max() > 0 * unit::W)
        return supplier->get_P_max();
    }
    // If in the middle, just continue what we were doing.
    return supplier->get_power_target();
  }
};

struct ConstantPowerPolicy : public Policy {
  Power target;

  ConstantPowerPolicy(Power target) : target(target) {}

  SERIALIZABLE(ConstantPowerPolicy, "ConstantPowerPolicy", 1)
  explicit ConstantPowerPolicy(SerialTag) {}
  template <class IO>
  static void serial_fields(IO &io, ConstantPowerPolicy &p) {
    io("target", p.target);
  }

  Power _get_power_setpoint(std::shared_ptr<Bank> bank,
                            Supplier *supplier) override {
    return target;
  }
};

// Delivers what keeps the bank near a target charge: full output above
// target + band, full charging (if allowed) below target - band, in
// proportion between. With a small bank behind a Source (a solar farm's
// buffer) the output follows what the Source delivers.
struct HoldChargePolicy : public Policy {
  double target = 0.5;    // fraction of the capacity
  double band = 0.25;     // fraction of the capacity for full output
  bool may_charge = true; // draw from the grid below the target

  HoldChargePolicy() = default;
  HoldChargePolicy(double target, double band, bool may_charge)
      : target(target), band(band), may_charge(may_charge) {}

  SERIALIZABLE(HoldChargePolicy, "HoldChargePolicy", 1)
  template <class IO> static void serial_fields(IO &io, HoldChargePolicy &p) {
    io("target", p.target);
    io("band", p.band);
    io("may_charge", p.may_charge);
  }

  Power _get_power_setpoint(std::shared_ptr<Bank> bank,
                            Supplier *supplier) override {
    const double max = bank->get_maximum().numerical_value_in(unit::J);
    if (!(max > 0) || !(band > 0))
      return 0 * unit::W;
    const double soc = bank->get_stored().numerical_value_in(unit::J) / max;
    const double x = std::clamp((soc - target) / band, -1.0, 1.0);
    if (x >= 0)
      return x * supplier->get_P_max();
    return may_charge ? -x * supplier->get_P_min() : 0 * unit::W;
  }
};

// Parameters of the steam turbine governor (pu of the generator's S_base)
struct SteamTurbineParams {
  Time T_g = 0.2 * unit::s; // valve servo lag
  Time T_t = 0.3 * unit::s; // steam chest lag
  double R_droop = 0.05;
  quantity<one / unit::s> r_open =
      0.1 / unit::s; // valve opening rate, pu of max_P per second
  quantity<one / unit::s> r_close = 1 / unit::s; // valve closing rate
  double min_P = 0;
  double max_P = 1;
};

// Simplified IEEE TGOV1: droop on the speed error, valve servo lag with rate
// and position limits, steam chest lag
struct SteamTurbine : public Governor {
  quantity<one> P_m = 0;        // mechanical output power (pu)
  quantity<one> P_v = 0;        // valve position, as power (pu)
  Time T_g = 0.2 * unit::s;     // valve servo lag (s)
  Time T_t = 0.3 * unit::s;     // steam chest lag (s)
  quantity<one> R_droop = 0.05; // droop (pu speed per pu power)
  quantity<one / unit::s>
      r_close = 1 / unit::s,
      r_open = 0.1 / unit::s; // maximum valve rates, pu of max_P per second

  SteamTurbine() = default;

  SERIALIZABLE(SteamTurbine, "SteamTurbine", 1)
  template <class IO> static void serial_fields(IO &io, SteamTurbine &t) {
    Governor::serial_fields(io, t);
    io("P_m", t.P_m);
    io("P_v", t.P_v);
    io("T_g", t.T_g);
    io("T_t", t.T_t);
    io("R_droop", t.R_droop);
    io("r_close", t.r_close);
    io("r_open", t.r_open);
  }
  explicit SteamTurbine(const SteamTurbineParams &t)
      : T_g(t.T_g), T_t(t.T_t), R_droop(t.R_droop * one), r_close(t.r_close),
        r_open(t.r_open) {
    min_P = t.min_P;
    max_P = t.max_P;
    if (!(t.R_droop > 0) || !(t.min_P <= t.max_P) ||
        !(t.r_open > 0 / unit::s) || !(t.r_close > 0 / unit::s) ||
        !(t.T_g > 0 * unit::s) || !(t.T_t > 0 * unit::s))
      throw std::invalid_argument(
          "IdealGenerator: R_droop, r_open, r_close, T_g and T_t must be "
          "positive and min_P <= max_P");
  }

  quantity<one> get_power(IdealGenerator *generator, Time dt) override {
    quantity<one / unit::s> dPdt =
        (target_P - (generator->omega - 1) / R_droop - P_v) / T_g;
    dPdt = std::clamp<quantity<one / unit::s>>(dPdt, (-r_close * max_P),
                                               r_open * max_P);
    P_v = std::clamp<quantity<one>>(P_v + dPdt * dt, min_P, max_P);

    P_m += (P_v - P_m) / T_t * dt;
    return P_m;
  }

  quantity<one> get_power() override { return P_m; }

  void initialize(double P) override {
    if (P < min_P || P > max_P)
      throw std::runtime_error(
          "SteamTurbine: initial power " + std::to_string(P) +
          " pu is outside [min_P, max_P] = [" + std::to_string(min_P) + ", " +
          std::to_string(max_P) + "]");
    target_P = P_v = P_m = P;
  }

  Time min_time_constant() const override { return std::min(T_g, T_t); }
};

// Three-phase phase-locked loop: tracks the angle, speed and amplitude of the
// voltage it is given. Same phase convention as IdealGenerator: a balanced set
// V_A = Vp sin(theta), V_B = Vp sin(theta - 120 deg), V_C = Vp sin(theta + 120
// deg). The phase error is the q component of the voltage on the tracked
// frame over the tracked amplitude, about sin(theta_grid - theta); a PI on it
// sets the speed offset from omega0. With Kp = 2 zeta wn and Ki = wn^2 it is a
// second-order loop of natural frequency wn. Used by FollowingInverter
// (synchronising) and LoadProtection (frequency measurement).
struct PhaseLockedLoop {
  Phase theta = 0 * unit::rad;     // tracked
  AngularFrequency omega = omega0; // tracked
  Voltage Vp = 1 * unit::V;        // tracked peak phase voltage
  Voltage Vp0 = 1 * unit::V; // reference amplitude; below Vp0 / 1000 (a dead
                             // bus) the phase error is taken as zero
  Time T_V = 0.02 * unit::s; // time constant for tracking Vp

  quantity<one / unit::s> Kp = 44 / unit::s;                 // P term
  quantity<one / unit::s / unit::s> Ki = 987 / unit::s / unit::s; // I term

  quantity<unit::rad * unit::s> I_error =
      0 * unit::rad * unit::s; // Integral term of the error
  AngularFrequency I_max_rocof =
      5 * unit::rad / unit::s; // clamps Ki * I_error
  AngularFrequency I_max_total =
      10 * unit::rad / unit::s; // clamps the total offset from omega0

  SERIALIZABLE(PhaseLockedLoop, "PhaseLockedLoop", 1)
  template <class IO> static void serial_fields(IO &io, PhaseLockedLoop &p) {
    io("theta", p.theta);
    io("omega", p.omega);
    io("Vp", p.Vp);
    io("Vp0", p.Vp0);
    io("T_V", p.T_V);
    io("Kp", p.Kp);
    io("Ki", p.Ki);
    io("I_error", p.I_error);
    io("I_max_rocof", p.I_max_rocof);
    io("I_max_total", p.I_max_total);
  }

  // Advances by dt with the phase voltages (to the neutral) of this step
  void step(Voltage V_A, Voltage V_B, Voltage V_C, Time dt) {
    Vp += dt / T_V *
          (mp_units::sqrt((V_A * V_A + V_B * V_B + V_C * V_C) * 2.0 / 3.0) -
           Vp);

    theta += omega * dt;

    // Clarke transform: vst = Vp sin(theta_grid), vct = Vp cos(theta_grid)
    Voltage vst = (V_A - V_B * 0.5 - V_C * 0.5) * 2.0 / 3.0;
    Voltage vct = (V_C - V_B) / std::sqrt(3.0);
    double c = std::cos(theta.numerical_value_in(unit::rad));
    double s = std::sin(theta.numerical_value_in(unit::rad));

    Voltage q = vst * c - vct * s;
    Phase error = Vp > Vp0 * 1e-3 ? isq::phase_angle(q / Vp * unit::rad)
                                  : 0 * unit::rad;
    I_error += (quantity<unit::rad * unit::s>)(error * dt);
    if (I_error * Ki > I_max_rocof) {
      I_error = (quantity<unit::rad * unit::s>)(I_max_rocof / Ki);
    } else if (I_error * Ki < (-I_max_rocof)) {
      I_error = -(quantity<unit::rad * unit::s>)(I_max_rocof / Ki);
    }

    // The PI output is the frequency offset from nominal
    omega = std::clamp<AngularFrequency>(omega0 + Ki * I_error + Kp * error,
                                         omega0 - I_max_total,
                                         omega0 + I_max_total);
  }

  // Starts locked onto a balanced set (the phase voltages to the neutral),
  // e.g. when connecting to a live bus. A dead bus leaves the state as it is.
  void lock(Voltage V_A, Voltage V_B, Voltage V_C) {
    const Voltage alpha = (V_A - V_B * 0.5 - V_C * 0.5) * 2.0 / 3.0;
    const Voltage beta = (V_C - V_B) / std::sqrt(3.0);
    const Voltage amplitude = mp_units::hypot(alpha, beta);
    if (!(amplitude > Vp0 * 0.05))
      return;
    theta = std::atan2(alpha.numerical_value_in(unit::V),
                       beta.numerical_value_in(unit::V)) *
            unit::rad;
    omega = omega0;
    Vp = amplitude;
    I_error = 0 * unit::rad * unit::s;
  }

  Frequency frequency() const { return to_frequency(omega); }
};

// Parameters of FollowingInverter, forwarded to its members of the same name
// (the PLL's to FollowingInverter::pll)
struct FollowingInverterParams {
  Current I_MAX;               // maximum peak current
  Voltage Vp_MIN, Vp_MAX, Vp0; // Minimum, maximum, and reference peak voltage
  Conductance Q_factor; // V to I, hence conductance. How aggressively reactive
                        // power is injected to the system in case of dips
  Time fault_tolerance; // Maximum permissible time with Vp outside of
                        // [Vp_MIN, Vp_MAX] before the inverter trips
  Time T_V;             // time constant for tracking Vp

  quantity<one / unit::s> Kp;           // Constant for P term
  quantity<one / unit::s / unit::s> Ki; // Constant for I term

  AngularFrequency I_max_rocof =
      5 * unit::rad /
      unit::s; // Maximum ROCOF caused by I term, clamps integral
  AngularFrequency I_max_total =
      10 * unit::rad / unit::s; // Maximum ROCOF applied
};

// grid-following inverter, also supports drawing power to charge the power
// bank
struct FollowingInverter : public Supplier {
  enum class State : uint8_t {
    FOLLOWING = 0, // the system is synchronizing
    WORKING = 1,   // the system is conveying power (P > 0 means output, P < 0
                   // means sink, P == 0 means idling)
    ISOLATED = 2   // the system is isolated after a fault (shut down)
  };

  State state = State::FOLLOWING;

  PhaseLockedLoop pll; // tracks the terminal voltage (theta, omega, Vp)

  Power P = 0 * unit::W;     // target power output, set by output policy
  Power P_out = 0 * unit::W; // power actually injected on the last step

  Current I_MAX;               // maximum peak current
  Voltage Vp_MIN, Vp_MAX, Vp0; // Minimum, maximum, and reference peak voltage
  Conductance Q_factor; // V to I, hence conductance. How aggressively reactive
                        // power is injected to the system in case of dips
  Time fault_tolerance; // Maximum permissible time with Vp outside of
                        // [Vp_MIN, Vp_MAX] (or the PLL frequency outside
                        // [f_MIN, f_MAX]) before the inverter trips
  Time in_fault = 0 * unit::s;
  // frequency ride-through band; the defaults never trip
  Frequency f_MIN = 0 * unit::Hz, f_MAX = 1e9 * unit::Hz;

  FollowingInverter(int node_GND, int node_A, int node_B, int node_C,
                    const FollowingInverterParams &p,
                    std::shared_ptr<Bank> bank, std::unique_ptr<Policy> policy)
      : I_MAX(p.I_MAX), Vp_MIN(p.Vp_MIN), Vp_MAX(p.Vp_MAX), Vp0(p.Vp0),
        Q_factor(p.Q_factor), fault_tolerance(p.fault_tolerance) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_GND = node_GND;
    this->bank = bank;
    this->policy = std::move(policy);
    pll.Vp = pll.Vp0 = p.Vp0;
    pll.T_V = p.T_V;
    pll.Kp = p.Kp;
    pll.Ki = p.Ki;
    pll.I_max_rocof = p.I_max_rocof;
    pll.I_max_total = p.I_max_total;
  }

  SERIALIZABLE(FollowingInverter, "FollowingInverter", 1)
  explicit FollowingInverter(SerialTag) {}
  template <class IO>
  static void serial_fields(IO &io, FollowingInverter &f) {
    Supplier::serial_fields(io, f);
    io("state", f.state);
    io("pll", f.pll);
    io("P", f.P);
    io("P_out", f.P_out);
    io("I_MAX", f.I_MAX);
    io("Vp_MIN", f.Vp_MIN);
    io("Vp_MAX", f.Vp_MAX);
    io("Vp0", f.Vp0);
    io("Q_factor", f.Q_factor);
    io("fault_tolerance", f.fault_tolerance);
    io("in_fault", f.in_fault);
    io("f_MIN", f.f_MIN);
    io("f_MAX", f.f_MAX);
  }

  void init(Simulation *simulation) {
    Supplier::init(simulation);
    for (int node : {node_GND, node_A, node_B, node_C})
      simulation->connect_to_node(node);
  }

  // A current source: nothing to stamp
  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {}

  // Peak phase current at the reference voltage: P = 3/2 Vp i_d
  Power get_P_max() override { return 1.5 * Vp0 * I_MAX; }
  Power get_P_min() override { return -get_P_max(); }

  Power get_power_target() override { return P; }
  Power get_power_output() override { return P_out; }
  void set_power_target(Power target) override {
    P = std::clamp(target, get_P_min(), get_P_max());
  }

  void step(Simulation *simulation) {
    Supplier::step(simulation);

    // Fault detection
    const Frequency f = pll.frequency();
    if (pll.Vp > Vp_MAX || pll.Vp < Vp_MIN || f < f_MIN || f > f_MAX) {
      in_fault += simulation->dt;
      if (in_fault > fault_tolerance) {
        state = State::ISOLATED;
      }
    } else {
      in_fault = 0 * unit::s;
    }

    if (state == State::ISOLATED) {
      P_out = 0 * unit::W;
      return;
    }

    // Following the grid
    Voltage V_A = simulation->V[node_A] - simulation->V[node_GND];
    Voltage V_B = simulation->V[node_B] - simulation->V[node_GND];
    Voltage V_C = simulation->V[node_C] - simulation->V[node_GND];
    pll.step(V_A, V_B, V_C, simulation->dt);

    const double c = std::cos(pll.theta.numerical_value_in(unit::rad));
    const double s = std::sin(pll.theta.numerical_value_in(unit::rad));
    const Voltage Vp = pll.Vp;

    P_out = 0 * unit::W;
    if (state == State::WORKING) {
      // Let the system interact with power. Reactive current first, in dips
      const double i_max = I_MAX.numerical_value_in(unit::A);
      double i_q = 0;
      if (Vp < Vp0)
        i_q = std::min((Q_factor * (Vp0 - Vp)).numerical_value_in(unit::A),
                       i_max);
      const double i_d_max =
          std::sqrt(std::max(0.0, i_max * i_max - i_q * i_q));
      const double i_d = std::clamp(2.0 * P.numerical_value_in(unit::W) /
                                        (3.0 * Vp.numerical_value_in(unit::V)),
                                    -i_d_max, i_d_max);
      P_out = 1.5 * Vp * i_d * unit::A;

      // i_d in phase with the voltage, i_q lagging it by 90 degrees (supplies
      // vars). Same phase convention as IdealGenerator
      const double sB = (-s - C_SQRT_3 * c) / 2.0,
                   cB = (-c + C_SQRT_3 * s) / 2.0;
      const double sC = (-s + C_SQRT_3 * c) / 2.0,
                   cC = (-c - C_SQRT_3 * s) / 2.0;
      const double i_A = i_d * s - i_q * c;
      const double i_B = i_d * sB - i_q * cB;
      const double i_C = i_d * sC - i_q * cC;
      simulation->I_hist[node_A] += i_A;
      simulation->I_hist[node_B] += i_B;
      simulation->I_hist[node_C] += i_C;
      simulation->I_hist[node_GND] -= i_A + i_B + i_C; // 0 for a balanced set
    }
  }

  void deinit(Simulation *simulation) {
    for (int node : {node_GND, node_A, node_B, node_C})
      simulation->free_node(node);
  }
};

// Under/over-frequency and under/over-voltage protection of a load: a PLL
// measures the frequency and amplitude of the voltage at the load; when either
// stays outside its band for longer than `delay` the load disconnects (as a
// load-shedding relay does when the grid is in trouble). It stays
// disconnected until reconnected by hand (set_connected).
struct LoadProtection {
  PhaseLockedLoop pll;
  bool enabled = false;
  Frequency f_min = 59.6 * unit::Hz, f_max = 60.4 * unit::Hz;
  double V_min = 0.5, V_max = 1.3; // pu of pll.Vp0
  Time delay = 0.2 * unit::s;      // time out of band before tripping
  Time out_of_band = 0 * unit::s;
  bool tripped = false;

  LoadProtection() {
    // a wider pull-in range than an inverter's: it only measures
    pll.I_max_rocof = pll.I_max_total = 2 * M_PI * 5 * unit::rad / unit::s;
  }

  SERIALIZABLE(LoadProtection, "LoadProtection", 1)
  template <class IO> static void serial_fields(IO &io, LoadProtection &p) {
    io("pll", p.pll);
    io("enabled", p.enabled);
    io("f_min", p.f_min);
    io("f_max", p.f_max);
    io("V_min", p.V_min);
    io("V_max", p.V_max);
    io("delay", p.delay);
    io("out_of_band", p.out_of_band);
    io("tripped", p.tripped);
  }

  // Measures (always, also while disconnected) and checks the bands. Returns
  // true on the step it trips.
  bool step(Voltage V_A, Voltage V_B, Voltage V_C, Time dt) {
    pll.step(V_A, V_B, V_C, dt);
    if (tripped || !enabled) {
      out_of_band = 0 * unit::s;
      return false;
    }
    const Frequency f = pll.frequency();
    const double v = (pll.Vp / pll.Vp0).numerical_value_in(one);
    if (f < f_min || f > f_max || v < V_min || v > V_max) {
      out_of_band += dt;
      if (out_of_band >= delay) {
        tripped = true;
        return true;
      }
    } else {
      out_of_band = 0 * unit::s;
    }
    return false;
  }
};

// Ideal single-pole switch on an MNA branch row: the unknown (stored in the V
// slot of node_aux) is the current from A to B. Closed, the row forces
// V_A = V_B; open, it forces the current to 0. The entries are always stamped
// (with value 0 when open), so the sparsity pattern never changes.
struct Breaker : public Component {
  int node_A, node_B;
  int node_aux;

private:
  bool opened = false;

public:
  bool is_opened() { return opened; }
  void set_opened(bool opened, Simulation *simulation) {
    if (this->opened == opened)
      return;
    this->opened = opened;
    simulation->notify_modification(false);
  }

  Breaker(int node_A, int node_B) : node_A(node_A), node_B(node_B) {}

  SERIALIZABLE(Breaker, "Breaker", 1)
  explicit Breaker(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, Breaker &b) {
    Component::serial_fields(io, b);
    io("node_A", b.node_A);
    io("node_B", b.node_B);
    io("node_aux", b.node_aux);
    io("opened", b.opened);
  }

  void init(Simulation *simulation) {
    node_aux = simulation->get_node();
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    const Conductance on = (1 - opened) * unit::S; // hack the units, MNA
    stamped.push_back({{node_A, node_aux}, +on});
    stamped.push_back({{node_aux, node_A}, +on});
    stamped.push_back({{node_B, node_aux}, -on});
    stamped.push_back({{node_aux, node_B}, -on});
  }

  void step(Simulation *simulation) {}

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
    simulation->free_node(node_aux);
  }

  // Current from A to B, from the last solve
  Current current(Simulation *simulation) {
    return simulation->V[node_aux] / unit::V * unit::A;
  }
};

// Three-pole breaker (the poles open and close together) with two overcurrent
// elements, both on the peak phase current:
//  - instantaneous: opens as soon as any phase current exceeds I_instant;
//  - time-delayed (I^2 t): heat grows by (I / I_timed)^2 - 1 per second while
//    the amplitude I is above I_timed and drains (to 0) while it is below. It
//    opens when the heat reaches T_delay, so the trip time is T_delay at
//    sqrt(2) * I_timed and shorter for larger overloads.
// The amplitude of each phase is sqrt(2 * mean(i^2)), the mean taken by a
// first-order filter of time constant T_avg (about one cycle). A trip latches
// until set_opened(false) closes the breaker again. The ground nodes are
// stored but not switched.
struct BreakerThreePhase : public Component {
  int node_GND_1, node_GND_2;
  Breaker A, B, C;
  Current I_instant; // instantaneous trip level (peak)
  Current I_timed;   // pickup of the time-delayed element (peak amplitude)
  Time T_delay;      // trip time of the time-delayed element at sqrt(2) I_timed
  Time T_avg;        // averaging time of the amplitude estimate

  bool tripped = false; // opened by the protection, not by set_opened

  BreakerThreePhase(int node_GND_1, int node_GND_2, int node_A_1, int node_A_2,
                    int node_B_1, int node_B_2, int node_C_1, int node_C_2,
                    Current I_instant, Current I_timed,
                    Time T_delay = 1 * unit::s, Time T_avg = 0.02 * unit::s)
      : node_GND_1(node_GND_1), node_GND_2(node_GND_2), A(node_A_1, node_A_2),
        B(node_B_1, node_B_2), C(node_C_1, node_C_2), I_instant(I_instant),
        I_timed(I_timed), T_delay(T_delay), T_avg(T_avg) {}

  SERIALIZABLE(BreakerThreePhase, "BreakerThreePhase", 1)
  explicit BreakerThreePhase(SerialTag)
      : A(SerialTag{}), B(SerialTag{}), C(SerialTag{}) {}
  template <class IO>
  static void serial_fields(IO &io, BreakerThreePhase &b) {
    Component::serial_fields(io, b);
    io("node_GND_1", b.node_GND_1);
    io("node_GND_2", b.node_GND_2);
    io("A", b.A);
    io("B", b.B);
    io("C", b.C);
    io("I_instant", b.I_instant);
    io("I_timed", b.I_timed);
    io("T_delay", b.T_delay);
    io("T_avg", b.T_avg);
    io("tripped", b.tripped);
    io("ratio", b.ratio);
    io("mean_square", b.mean_square);
    io("heat", b.heat);
  }

  bool is_opened() { return A.is_opened(); }
  // State of the time-delayed element (s); it trips at T_delay
  double get_heat() const { return heat; }

  // Open or close all three poles by hand. Closing clears a latched trip
  void set_opened(bool opened, Simulation *simulation) {
    A.set_opened(opened, simulation);
    B.set_opened(opened, simulation);
    C.set_opened(opened, simulation);
    if (!opened)
      tripped = false;
  }

  void init(Simulation *simulation) {
    ratio = (simulation->dt / T_avg).numerical_value_in(one);
    if (!(ratio < 1))
      throw std::invalid_argument(
          "BreakerThreePhase: time step too large for T_avg (dt / T_avg = " +
          std::to_string(ratio) + ", must be < 1)");
    A.init(simulation);
    B.init(simulation);
    C.init(simulation);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    A.stamp(stamped);
    B.stamp(stamped);
    C.stamp(stamped);
  }

  void step(Simulation *simulation) {
    const double dt = simulation->dt.numerical_value_in(unit::s);
    const double i_instant = I_instant.numerical_value_in(unit::A);
    const double i_timed = I_timed.numerical_value_in(unit::A);

    const double i[3] = {A.current(simulation).numerical_value_in(unit::A),
                         B.current(simulation).numerical_value_in(unit::A),
                         C.current(simulation).numerical_value_in(unit::A)};
    bool instant = false;
    double amplitude = 0;
    for (int k = 0; k < 3; k++) {
      instant = instant || std::abs(i[k]) > i_instant;
      mean_square[k] += ratio * (i[k] * i[k] - mean_square[k]);
      amplitude = std::max(amplitude, std::sqrt(2 * mean_square[k]));
    }
    const double r = amplitude / i_timed;
    heat = std::max(0.0, heat + (r * r - 1) * dt);

    if (!is_opened() &&
        (instant || heat >= T_delay.numerical_value_in(unit::s))) {
      set_opened(true, simulation);
      tripped = true;
    }
  }

  void deinit(Simulation *simulation) {
    A.deinit(simulation);
    B.deinit(simulation);
    C.deinit(simulation);
  }

private:
  double ratio = 0;                  // dt / T_avg
  double mean_square[3] = {0, 0, 0}; // filtered i^2 per phase, A^2
  double heat = 0;                   // time-delayed element, seconds
};

// Under/over-frequency protection of a generator: when the machine's speed
// stays outside [f_min, f_max] for `delay`, it opens the generator's breaker
// (a BreakerThreePhase between the machine and the grid), as a real plant's
// protection does to save the turbine. Both are referenced by id.
struct GeneratorProtection : public Component {
  int generator_id = -1, breaker_id = -1;
  bool enabled = true;
  Frequency f_min = 58.5 * unit::Hz, f_max = 61.5 * unit::Hz;
  Time delay = 1 * unit::s;
  Time out_of_band = 0 * unit::s;
  bool tripped = false; // opened the breaker (cleared when it is closed again)

  GeneratorProtection(int generator_id, int breaker_id)
      : generator_id(generator_id), breaker_id(breaker_id) {}

  SERIALIZABLE(GeneratorProtection, "GeneratorProtection", 1)
  explicit GeneratorProtection(SerialTag) {}
  template <class IO>
  static void serial_fields(IO &io, GeneratorProtection &g) {
    Component::serial_fields(io, g);
    io("generator_id", g.generator_id);
    io("breaker_id", g.breaker_id);
    io("enabled", g.enabled);
    io("f_min", g.f_min);
    io("f_max", g.f_max);
    io("delay", g.delay);
    io("out_of_band", g.out_of_band);
    io("tripped", g.tripped);
  }

  void init(Simulation *) {}
  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {}
  void deinit(Simulation *) {}

  void step(Simulation *simulation) {
    BreakerThreePhase &breaker =
        simulation->group<BreakerThreePhase>().get(breaker_id);
    if (!enabled || breaker.is_opened()) {
      out_of_band = 0 * unit::s;
      return;
    }
    tripped = false;
    const Frequency f =
        simulation->group<IdealGenerator>().get(generator_id).frequency();
    if (f < f_min || f > f_max) {
      out_of_band += simulation->dt;
      if (out_of_band >= delay) {
        breaker.set_opened(true, simulation);
        tripped = true;
        out_of_band = 0 * unit::s;
      }
    } else {
      out_of_band = 0 * unit::s;
    }
  }
};

struct ConstantPowerLoad : public Component {
  int node_GND, node_A, node_B, node_C;
  Power target_power;
  Voltage V_min;
  LoadProtection protection; // off unless enabled; draws nothing when tripped
  // Below V_min the load is a fixed conductance P / (1.5 V_min^2). That part
  // is stamped into the matrix (implicit), not injected from the last step's
  // voltage: applied explicitly it oscillates from step to step on a weak or
  // dead bus. `low` switches with 10% hysteresis on sum(V^2) and re-factors.
  bool low = false;

  ConstantPowerLoad(int node_GND, int node_A, int node_B, int node_C,
                    Power target_power, Voltage V_min)
      : node_GND(node_GND), node_A(node_A), node_B(node_B), node_C(node_C),
        target_power(target_power), V_min(V_min) {}

  SERIALIZABLE(ConstantPowerLoad, "ConstantPowerLoad", 1)
  explicit ConstantPowerLoad(SerialTag) {}
  template <class IO>
  static void serial_fields(IO &io, ConstantPowerLoad &c) {
    Component::serial_fields(io, c);
    io("node_GND", c.node_GND);
    io("node_A", c.node_A);
    io("node_B", c.node_B);
    io("node_C", c.node_C);
    io("target_power", c.target_power);
    io("V_min", c.V_min);
    io("protection", c.protection);
    io("low", c.low);
  }

  bool is_connected() const { return !protection.tripped; }
  // Disconnect or reconnect by hand (reconnecting also resets the relay)
  void set_connected(bool connected, Simulation *simulation) {
    protection.out_of_band = 0 * unit::s;
    if (protection.tripped == !connected)
      return;
    protection.tripped = !connected;
    simulation->notify_modification(false);
  }
  // Call after changing target_power or V_min (the stamped part depends on
  // them)
  void settings_changed(Simulation *simulation) {
    simulation->notify_modification(false);
  }
  Conductance low_conductance() const {
    return isq::conductance(target_power / (V_min * V_min * 1.5));
  }

  void init(Simulation *simulation) {
    simulation->connect_to_node(node_GND);
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
    simulation->connect_to_node(node_C);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    // always stamped (0 unless low and connected) so the pattern never changes
    const Conductance g =
        low && !protection.tripped && V_min > 0 * unit::V ? low_conductance()
                                                          : 0 * unit::S;
    for (int node : {node_A, node_B, node_C}) {
      stamped.push_back({{node, node}, +g});
      stamped.push_back({{node, node_GND}, -g});
      stamped.push_back({{node_GND, node}, -g});
      stamped.push_back({{node_GND, node_GND}, +g});
    }
  }

  void step(Simulation *simulation) {
    Voltage V_A = simulation->V[node_A] - simulation->V[node_GND];
    Voltage V_B = simulation->V[node_B] - simulation->V[node_GND];
    Voltage V_C = simulation->V[node_C] - simulation->V[node_GND];
    if (protection.step(V_A, V_B, V_C, simulation->dt) && low)
      simulation->notify_modification(false); // the stamped part goes
    if (protection.tripped)
      return;
    const auto sum = V_A * V_A + V_B * V_B + V_C * V_C;
    const auto threshold = V_min * V_min * 1.5;
    const bool want_low = low ? sum < threshold * 1.1 : sum < threshold * 0.9;
    if (want_low != low) {
      low = want_low;
      simulation->notify_modification(false);
    }
    if (low)
      return; // stamped
    // W / V^2 is a conductance in dimension, not along ISQ's recipe
    Conductance ratio = isq::conductance(
        target_power / std::max<decltype(V_A * V_A)>(
                           (V_A * V_A + V_B * V_B + V_C * V_C),
                           V_min * V_min * 1.5));

    simulation->I_hist[node_A] -= (V_A * ratio).numerical_value_in(unit::A);
    simulation->I_hist[node_B] -= (V_B * ratio).numerical_value_in(unit::A);
    simulation->I_hist[node_C] -= (V_C * ratio).numerical_value_in(unit::A);
    simulation->I_hist[node_GND] += (V_A * ratio).numerical_value_in(unit::A);
    simulation->I_hist[node_GND] += (V_B * ratio).numerical_value_in(unit::A);
    simulation->I_hist[node_GND] += (V_C * ratio).numerical_value_in(unit::A);
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_GND);
    simulation->free_node(node_A);
    simulation->free_node(node_B);
    simulation->free_node(node_C);
  }
};

// Three-phase resistive load: conductance G from each phase to node_GND (a
// wye of resistors), with the same LoadProtection as ConstantPowerLoad. A
// trip removes the conductances from the matrix (re-factored, same pattern).
struct ResistiveLoad : public Component {
  int node_GND, node_A, node_B, node_C;
  Conductance G; // per phase
  LoadProtection protection;

  ResistiveLoad(int node_GND, int node_A, int node_B, int node_C,
                Conductance G)
      : node_GND(node_GND), node_A(node_A), node_B(node_B), node_C(node_C),
        G(G) {
    if (!(G >= 0 * unit::S))
      throw std::invalid_argument("ResistiveLoad: G must be >= 0");
  }

  SERIALIZABLE(ResistiveLoad, "ResistiveLoad", 1)
  explicit ResistiveLoad(SerialTag) {}
  template <class IO> static void serial_fields(IO &io, ResistiveLoad &r) {
    Component::serial_fields(io, r);
    io("node_GND", r.node_GND);
    io("node_A", r.node_A);
    io("node_B", r.node_B);
    io("node_C", r.node_C);
    io("G", r.G);
    io("protection", r.protection);
  }

  void init(Simulation *simulation) {
    for (int node : {node_GND, node_A, node_B, node_C})
      simulation->connect_to_node(node);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    // always stamped (0 when disconnected) so the pattern never changes
    const Conductance g = protection.tripped ? 0 * unit::S : G;
    for (int node : {node_A, node_B, node_C}) {
      stamped.push_back({{node, node}, +g});
      stamped.push_back({{node, node_GND}, -g});
      stamped.push_back({{node_GND, node}, -g});
      stamped.push_back({{node_GND, node_GND}, +g});
    }
  }

  void step(Simulation *simulation) {
    if (protection.step(simulation->V[node_A] - simulation->V[node_GND],
                        simulation->V[node_B] - simulation->V[node_GND],
                        simulation->V[node_C] - simulation->V[node_GND],
                        simulation->dt))
      simulation->notify_modification(false);
  }

  void deinit(Simulation *simulation) {
    for (int node : {node_GND, node_A, node_B, node_C})
      simulation->free_node(node);
  }

  void set_G(Conductance G, Simulation *simulation) {
    if (!(G >= 0 * unit::S))
      throw std::invalid_argument("ResistiveLoad: G must be >= 0");
    this->G = G;
    simulation->notify_modification(false);
  }

  bool is_connected() const { return !protection.tripped; }
  // Disconnect or reconnect by hand (reconnecting also resets the relay)
  void set_connected(bool connected, Simulation *simulation) {
    protection.out_of_band = 0 * unit::s;
    if (protection.tripped == !connected)
      return;
    protection.tripped = !connected;
    simulation->notify_modification(false);
  }

  // Three-phase power drawn, from the last solve
  Power power(const Simulation &simulation) const {
    if (protection.tripped)
      return 0 * unit::W;
    Power P = 0 * unit::W;
    for (int node : {node_A, node_B, node_C}) {
      const Voltage v = simulation.V[node] - simulation.V[node_GND];
      P += v * v * G;
    }
    return P;
  }
};

#endif // COMPONENT_GRID_H
