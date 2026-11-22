#include "SuiteSparse/KLU/Include/klu.h"
#include "utils.h"
#include <bits/stdc++.h>

// Plain number of a per-unit quantity
inline double pu(quantity<one> q) { return q.numerical_value_in(one); }

// One full cycle as a phase angle. ISQ defines angular frequency as phase per
// duration, so w = (2 pi rad) / period and f = 1 / period.
inline const auto FULL_CYCLE = isq::phase_angle(2 * M_PI * unit::rad);
inline AngularFrequency to_angular(Frequency f) {
  return FULL_CYCLE / isq::period_duration(1 / f);
}
inline Frequency to_frequency(AngularFrequency w) {
  return 1 / isq::period_duration(FULL_CYCLE / w);
}

// Grid nominal speed
const AngularFrequency omega0 =
    2 * M_PI * 60 * unit::rad / unit::s; // nominal speed, rad/s

struct Simulation {

  Time dt;

  int max_id = 0;
  bool modified = false;
  std::vector<Resistor> resistors;
  std::vector<Battery> batteries;
  std::vector<Capacitor> capacitors;
  std::vector<Inductor> inductors;
  std::vector<Line> lines;
  std::vector<Coupled> coupled;
  std::vector<IdealGenerator> generators;

  std::vector<Voltage> V;
  std::vector<double> I_hist;
  std::queue<int> free_node;
  int size;

  klu_common Common;
  klu_symbolic *Symbolic = nullptr;
  klu_numeric *Numeric = nullptr;

  std::vector<int> Ap;
  std::vector<int> Ai;
  std::vector<double> Ax;

  void build_matrix() {
    modified = false;
    klu_free_numeric(&Numeric, &Common);
    klu_free_symbolic(&Symbolic, &Common);
    std::map<std::pair<int, int>, Conductance> matrix;
    Ap.clear();
    Ai.clear();
    Ax.clear();

    Ap.push_back(0);

    for (int i = 0; i < size; i++)
      matrix[{i, i}] = 0 * unit::S;

    for (auto &r : resistors) {
      r.add_mat(matrix);
    }
    for (auto &b : batteries) {
      b.add_mat(matrix);
    }
    for (auto &c : capacitors) {
      c.add_mat(matrix);
    }
    for (auto &l : inductors) {
      l.add_mat(matrix);
    }
    for (auto &l : lines) {
      l.add_mat(matrix);
    }
    for (auto &c : coupled) {
      c.add_mat(matrix);
    }
    for (auto &g : generators) {
      g.add_mat(matrix);
    }

    for (int i = 0; i < size; i++) {
      for (int j = 0; j < size; j++) {
        if (!matrix.count({i, j}))
          continue;

        if (i == j) {
          matrix[{i, j}] = std::max<Conductance>(0.0 * unit::S, matrix[{i, j}]);
        } else {
          matrix[{i, j}] = matrix[{i, j}];
        }
        Ai.push_back(j);
        Ax.push_back(matrix[{i, j}].numerical_value_in(unit::S) +
                     ((i == j) ? EPS.numerical_value_in(unit::S) : 0));
      }
      Ap.push_back(Ai.size());
    }

    Symbolic = klu_analyze(size, Ap.data(), Ai.data(), &Common);
    Numeric = klu_factor(Ap.data(), Ai.data(), Ax.data(), Symbolic, &Common);
    if (!Symbolic || !Numeric)
      throw std::runtime_error("KLU factorization failed (singular matrix?)");
  }

  void step() {
    if (modified || !Numeric)
      build_matrix();
    std::fill(I_hist.begin(), I_hist.end(), 0);

    // Invoke each component

    // Resistors have no injection

    // Batteries
    for (auto &b : batteries) {
      b.compute(this);
    }

    // Capacitors and inductors (history terms from the previous V)
    for (auto &c : capacitors) {
      c.compute(this);
    }
    for (auto &l : inductors) {
      l.compute(this);
    }

    // Coupled inductors (trapezoidal history terms from the previous V)
    for (auto &c : coupled) {
      c.compute(this);
    }

    // Transmission lines (delayed history from the far end)
    for (auto &l : lines) {
      l.compute(this);
    }

    // Generators (swing equation, AVR and governor from the previous V; EMF for
    // the new step)
    for (auto &g : generators) {
      g.compute(this);
    }

    klu_solve(Symbolic, Numeric, size, 1, I_hist.data(), &Common);

    for (int i = 0; i < I_hist.size(); i++) {
      V[i] = I_hist[i] * unit::V;
    }
  }

  Simulation(Time dt = 1e-3 * unit::s, int initial_alloc = 10) {
    klu_defaults(&Common);
    size = initial_alloc;
    V.resize(initial_alloc, 0 * unit::V);
    I_hist.resize(initial_alloc, 0);
    for (int i = 0; i < initial_alloc; i++)
      free_node.push(i);
    this->dt = dt;
  }

  void grow(int new_size) {
    new_size = std::max(new_size, size);
    if (new_size == size)
      return;
    for (int i = size; i < new_size; i++) {
      free_node.push(i);
    }
    size = new_size;
    modified = true;
    V.resize(size, 0 * unit::V);
    I_hist.resize(size, 0);
  }

  int get_node() {
    if (!free_node.size()) {
      grow(size + std::max(10, size / 10));
    }

    assert(free_node.size());
    auto node = free_node.front();
    free_node.pop();
    return node;
  }

  ~Simulation() {
    klu_free_numeric(&Numeric, &Common);
    klu_free_symbolic(&Symbolic, &Common);
  }
};

struct Resistor {
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  Resistance R;
  Conductance G;

  Resistor(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
           Resistance R)
      : Resistor(node_A, node_B, simulation, R, 1 / R) {}
  Resistor(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
           Conductance G)
      : Resistor(node_A, node_B, simulation, 1 / G, G) {}

private:
  Resistor(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
           Resistance R, Conductance G) {
    this->R = R;
    this->G = G;
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->id = ++simulation->max_id;

    simulation->resistors.emplace_back();
    simulation->resistors.back().G = G;
    simulation->resistors.back().id = this->id;
    simulation->resistors.back().node_A = this->node_A;
    simulation->resistors.back().node_B = this->node_B;
    simulation->modified = true;
  }

public:
  ~Resistor() {
    for (int i = 0; i < simulation->resistors.size(); i++) {
      if (simulation->resistors[i].id == id) {
        std::swap(simulation->resistors[i], simulation->resistors.back());
        break;
      }
    }
    assert(simulation->resistors.back().id == id);
    simulation->resistors.pop_back();
    simulation->modified = true;
  }
};

struct Battery {
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  Voltage V;
  Conductance G;

  Battery(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
          Voltage V, Conductance G = INF) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->V = V;
    this->G = G;
    this->id = ++simulation->max_id;

    simulation->batteries.emplace_back();
    simulation->batteries.back().V = V;
    simulation->batteries.back().id = this->id;
    simulation->batteries.back().node_A = this->node_A;
    simulation->batteries.back().node_B = this->node_B;
    simulation->batteries.back().node_aux = simulation->get_node();
    simulation->modified = true;
  }

  ~Battery() {
    for (int i = 0; i < simulation->batteries.size(); i++) {
      if (simulation->batteries[i].id == id) {
        std::swap(simulation->batteries[i], simulation->batteries.back());
        break;
      }
    }
    assert(simulation->batteries.back().id == id);
    simulation->batteries.pop_back();
    simulation->modified = true;
  }
};

struct Capacitor {
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  Capacitance C;
  Conductance G;

  Capacitor(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
            Capacitance C) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->C = C;
    // capacitance / time is a conductance in dimension, but not along ISQ's
    // recipe for conductance (1 / resistance), so the conversion is explicit
    this->G = isq::conductance(2 * C / simulation->dt);
    this->id = ++simulation->max_id;

    simulation->capacitors.emplace_back();
    simulation->capacitors.back().G = G;
    simulation->capacitors.back().id = this->id;
    simulation->capacitors.back().node_A = this->node_A;
    simulation->capacitors.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Capacitor() {
    for (int i = 0; i < simulation->capacitors.size(); i++) {
      if (simulation->capacitors[i].id == id) {
        std::swap(simulation->capacitors[i], simulation->capacitors.back());
        break;
      }
    }
    assert(simulation->capacitors.back().id == id);
    simulation->capacitors.pop_back();
    simulation->modified = true;
  }
};

struct Inductor {
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  Inductance L;
  Conductance G;

  Inductor(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
           Inductance L) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->L = L;
    this->G = isq::conductance(simulation->dt / (2 * L)); // see Capacitor
    this->id = ++simulation->max_id;

    simulation->inductors.emplace_back();
    simulation->inductors.back().G = G;
    simulation->inductors.back().id = this->id;
    simulation->inductors.back().node_A = this->node_A;
    simulation->inductors.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Inductor() {
    for (int i = 0; i < simulation->inductors.size(); i++) {
      if (simulation->inductors[i].id == id) {
        std::swap(simulation->inductors[i], simulation->inductors.back());
        break;
      }
    }
    assert(simulation->inductors.back().id == id);
    simulation->inductors.pop_back();
    simulation->modified = true;
  }
};

struct Line {
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  CapacitancePerLength C_per_len;
  InductancePerLength L_per_len;
  Length length;
  Resistance Z0; // sqrt(L/C)
  Conductance G; // 1 / Z0
  Time tau;      // ideal travel time, length * sqrt(L*C)
  int delay;     // tau rounded to a whole number of steps (at least 1)
  Time delay_s;  // delay * dt, the travel time actually simulated

  Line(int node_A, int node_B, std::shared_ptr<Simulation> simulation,
       InductancePerLength L_per_len, CapacitancePerLength C_per_len,
       Length length) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->L_per_len = L_per_len;
    this->C_per_len = C_per_len;
    this->length = length;
    // sqrt(L/C) and length * sqrt(L C) have the dimensions of a resistance and
    // a time, but are not ISQ recipes for them, so the conversions are explicit
    this->Z0 = isq::resistance(sqrt(L_per_len / C_per_len));
    this->G = 1 / Z0;
    this->tau = isq::duration(length * sqrt(L_per_len * C_per_len));
    this->delay = std::max(
        1, (int)std::llround((tau / simulation->dt).numerical_value_in(one)));
    this->delay_s = delay * simulation->dt;
    this->id = ++simulation->max_id;

    simulation->lines.emplace_back();
    auto &l = simulation->lines.back();
    l.id = this->id;
    l.node_A = this->node_A;
    l.node_B = this->node_B;
    l.G = G;
    l.delay = delay;
    l.idx = 0;
    l.I_hist_A_to_B.assign(
        delay, 0 * unit::A); // the line starts at zero voltage and current
    l.I_hist_B_to_A.assign(delay, 0 * unit::A);
    simulation->modified = true;
  }

  ~Line() {
    for (int i = 0; i < simulation->lines.size(); i++) {
      if (simulation->lines[i].id == id) {
        std::swap(simulation->lines[i], simulation->lines.back());
        break;
      }
    }
    assert(simulation->lines.back().id == id);
    simulation->lines.pop_back();
    simulation->modified = true;
  }
};

struct Coupled {
  std::shared_ptr<Simulation> simulation;

  // Winding 1 runs A -> B and winding 2 runs C -> D. Positive current enters at
  // A and C (the dotted ends), so a positive M means the windings aid each
  // other.
  int node_A, node_B, node_C, node_D;
  int id;
  Inductance L1, L2, M;
  double k; // M / sqrt(L1 * L2)

  // Mutual inductance given as M, or as the coupling coefficient k. Throw
  // std::invalid_argument if the inductances are not positive finite numbers
  // or |k| > MAX_COUPLING.
  Coupled(int node_A, int node_B, int node_C, int node_D,
          std::shared_ptr<Simulation> simulation, Inductance L1, Inductance L2,
          Inductance M)
      : Coupled(node_A, node_B, node_C, node_D, simulation, L1, L2,
                coefficient(L1, L2, M)) {}
  Coupled(int node_A, int node_B, int node_C, int node_D,
          std::shared_ptr<Simulation> simulation, Inductance L1, Inductance L2,
          double k) {
    check_self(L1, L2);
    if (!std::isfinite(k))
      throw std::invalid_argument("Coupled: M (or k) must be finite");
    if (std::abs(k) > MAX_COUPLING)
      throw std::invalid_argument(
          "Coupled: |k| = |M| / sqrt(L1 * L2) must be at most " +
          std::to_string(MAX_COUPLING) + " (k = 1 makes the matrix singular)");

    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_D = node_D;
    this->simulation = simulation;
    this->L1 = L1;
    this->L2 = L2;
    this->k = k;
    this->M = k * sqrt(L1 * L2);
    this->id = ++simulation->max_id;

    simulation->coupled.emplace_back();
    auto &c = simulation->coupled.back();
    c.id = this->id;
    c.node_A = node_A;
    c.node_B = node_B;
    c.node_C = node_C;
    c.node_D = node_D;
    // inductance / time is a resistance in dimension, but not along ISQ's
    // recipe (voltage / current), so the conversion is explicit
    c.R1 = isq::resistance(2 * L1 / simulation->dt);
    c.R2 = isq::resistance(2 * L2 / simulation->dt);
    c.Rm = isq::resistance(2 * this->M / simulation->dt);
    simulation->modified = true;
  }

private:
  static void check_self(Inductance L1, Inductance L2) {
    if (!(L1 > 0 * unit::H) || !(L2 > 0 * unit::H) ||
        !std::isfinite(L1.numerical_value_in(unit::H)) ||
        !std::isfinite(L2.numerical_value_in(unit::H)))
      throw std::invalid_argument(
          "Coupled: L1 and L2 must be positive and finite");
  }
  static double coefficient(Inductance L1, Inductance L2, Inductance M) {
    check_self(L1, L2);
    return (M / sqrt(L1 * L2)).numerical_value_in(one);
  }

public:
  ~Coupled() {
    for (int i = 0; i < simulation->coupled.size(); i++) {
      if (simulation->coupled[i].id == id) {
        std::swap(simulation->coupled[i], simulation->coupled.back());
        break;
      }
    }
    assert(simulation->coupled.back().id == id);
    simulation->coupled.pop_back();
    simulation->modified = true;
  }
};

// Parameters of IdealGenerator. Dimensioned values are quantities; per-unit
// values are plain numbers on the generator's own Vp0 / S_base.
struct GeneratorParams {
  Voltage Vp0 = 1 * unit::V;    // base peak phase voltage
  Power S_base = 1 * unit::W;   // rated three-phase power (VA)
  Time H = 5 * unit::s;         // inertia constant
  double D = 1;                 // damping (pu power per pu speed)
  Frequency f0 = 60 * unit::Hz; // nominal frequency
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

// Three-phase synchronous generator with a steam turbine governor. The EMF sits
// between node_GND and node_A/B/C; the machine's internal R_a + L'd must be
// added externally (e.g. a Resistor and an Inductor per phase) between
// node_A/B/C and the terminals node_mon_A/B/C, which the AVR regulates. Call
// Simulation::initialize() after building the network to start from steady
// state.
struct IdealGenerator {
  std::shared_ptr<Simulation> simulation;

  int node_GND, node_A, node_B, node_C;
  int node_mon_A, node_mon_B, node_mon_C;
  int node_MNA_A, node_MNA_B, node_MNA_C;
  int id;

  IdealGenerator(int node_GND, int node_A, int node_B, int node_C,
                 int node_mon_A, int node_mon_B, int node_mon_C,
                 std::shared_ptr<Simulation> simulation,
                 const GeneratorParams &p = {},
                 const SteamTurbineParams &t = {}) {
    if (!(p.Vp0 > 0 * unit::V) || !(p.S_base > 0 * unit::W) ||
        !(p.H > 0 * unit::s) || !(p.f0 > 0 * unit::Hz))
      throw std::invalid_argument(
          "IdealGenerator: Vp0, S_base, H and f0 must be positive");
    if (p.AVR_loop_period < 1)
      throw std::invalid_argument(
          "IdealGenerator: AVR_loop_period must be at least 1");
    if (!(p.AVR_I_T > 0 * unit::s) || !(p.T_R > 0 * unit::s) ||
        !(p.T_A > 0 * unit::s))
      throw std::invalid_argument(
          "IdealGenerator: AVR_I_T, T_R and T_A must be positive");
    if (!(0 <= p.V_min && p.V_min <= p.V_max))
      throw std::invalid_argument("IdealGenerator: need 0 <= V_min <= V_max");
    if (!(t.R_droop > 0) || !(t.min_P <= t.max_P) ||
        !(t.r_open > 0 / unit::s) || !(t.r_close > 0 / unit::s) ||
        !(t.T_g > 0 * unit::s) || !(t.T_t > 0 * unit::s))
      throw std::invalid_argument(
          "IdealGenerator: R_droop, r_open, r_close, T_g and T_t must be "
          "positive and min_P <= max_P");
    // The AVR, measurement filter and governor lags are explicit Euler steps x
    // += dt/T (u - x): they overshoot once dt/T >= 1 and diverge at 2. dt is
    // simulation->dt for T_R and dt * AVR_loop_period for the others.
    {
      const Time dt = simulation->dt, dta = dt * p.AVR_loop_period;
      const std::pair<const char *, quantity<one>> lags[] = {
          {"T_R", dt / p.T_R},
          {"T_A", dta / p.T_A},
          {"T_g", dta / t.T_g},
          {"T_t", dta / t.T_t}};
      for (auto &[name, ratio] : lags)
        if (!(ratio < 1 * one))
          throw std::invalid_argument(
              std::string("IdealGenerator: time step too large for ") + name +
              " (dt" +
              (std::string(name) == "T_R" ? "" : " * AVR_loop_period") + " / " +
              name + " = " + std::to_string(pu(ratio)) + ", must be < 1)");
    }

    this->node_GND = node_GND;
    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_mon_A = node_mon_A;
    this->node_mon_B = node_mon_B;
    this->node_mon_C = node_mon_C;
    this->simulation = simulation;
    // Allocate the auxiliary rows before taking a reference into the vector
    this->node_MNA_A = simulation->get_node();
    this->node_MNA_B = simulation->get_node();
    this->node_MNA_C = simulation->get_node();
    this->id = ++simulation->max_id;

    auto governor = std::make_unique<Simulation::SteamTurbine>();
    governor->T_g = t.T_g;
    governor->T_t = t.T_t;
    governor->R_droop = t.R_droop * one;
    governor->r_open = t.r_open;
    governor->r_close = t.r_close;
    governor->min_P = t.min_P;
    governor->max_P = t.max_P;
    governor->initialize(p.P_set);

    simulation->generators.emplace_back();
    auto &g = simulation->generators.back();
    g.hoisted = std::make_unique<Simulation::IdealGeneratorHoisted>();
    g.id = this->id;
    g.node_GND = node_GND;
    g.node_A = node_A;
    g.node_B = node_B;
    g.node_C = node_C;
    g.node_mon_A = node_mon_A;
    g.node_mon_B = node_mon_B;
    g.node_mon_C = node_mon_C;
    g.node_MNA_A = node_MNA_A;
    g.node_MNA_B = node_MNA_B;
    g.node_MNA_C = node_MNA_C;
    g.Vp0 = p.Vp0;
    g.S_base = p.S_base;
    g.H_ratio = (simulation->dt / (2 * p.H)).numerical_value_in(one);
    g.H_D_ratio = g.H_ratio * p.D * one;
    g.T_R_ratio = (simulation->dt / (p.T_R)).numerical_value_in(one);
    g.hoisted->T_A = p.T_A;
    g.hoisted->K_A = p.K_A * one;
    g.hoisted->AVR_I_weight =
        p.K_I * (simulation->dt / (p.AVR_I_T)).numerical_value_in(one);
    g.hoisted->V_min = p.V_min * one;
    g.hoisted->V_max = p.V_max * one;
    g.AVR_loop_period = p.AVR_loop_period;
    g.V_ref = p.V_ref * one;
    g.Vp = g.hoisted->Efd0 = g.Vp_mon = p.V_ref * one;
    g.hoisted->P_set = p.P_set;
    g.hoisted->is_slack = p.is_slack;
    g.tau_m = p.P_set * one;
    g.hoisted->governor = std::move(governor);
    simulation->modified = true;
  }

  IdealGenerator(const IdealGenerator &) = delete;
  IdealGenerator &operator=(const IdealGenerator &) = delete;

  ~IdealGenerator() {
    for (int i = 0; i < simulation->generators.size(); i++) {
      if (simulation->generators[i].id == id) {
        std::swap(simulation->generators[i], simulation->generators.back());
        break;
      }
    }
    assert(simulation->generators.back().id == id);
    simulation->generators.pop_back();
    for (int node : {node_MNA_A, node_MNA_B, node_MNA_C}) {
      simulation->V[node] = 0 * unit::V;
      simulation->free_node.push(node);
    }
    simulation->modified = true;
  }

  Simulation::IdealGenerator &state() const {
    for (auto &g : simulation->generators)
      if (g.id == id)
        return g;
    throw std::logic_error("IdealGenerator: not found in its simulation");
  }

  double omega() const { return pu(state().omega); } // pu speed
  Frequency frequency() const { return to_frequency(state().omega * omega0); }
  Phase theta() const { return state().theta; }
  // pu air-gap power from the last solve (EMF times delivered current)
  double P_e() const {
    const auto &g = state();
    const auto &V = simulation->V;
    const int node[3] = {g.node_A, g.node_B, g.node_C};
    Power P = 0 * unit::W;
    for (int k = 0; k < 3; k++)
      P += (V[node[k]] - V[g.node_GND]) * current(k);
    return pu(P / g.S_base);
  }
  double P_m() const {
    return pu(state().tau_m * state().omega);
  } // pu mechanical power
  double Vp() const { return pu(state().Vp); } // pu EMF amplitude
  double V_terminal() const {
    return pu(state().Vp_mon);
  } // pu filtered terminal amplitude
  double AVR_I() const {
    return pu(state().hoisted->AVR_I);
  } // AVR integral state
  // Current delivered by the EMF on phase 0, 1 or 2. The aux unknown is the
  // current INTO the source, stored in a volt slot of V (see
  // IdealGenerator::add_mat).
  Current current(int phase) const {
    const int aux[3] = {node_MNA_A, node_MNA_B, node_MNA_C};
    if (phase < 0 || phase > 2)
      throw std::out_of_range(
          "IdealGenerator::current: phase must be 0, 1 or 2");
    return -simulation->V[aux[phase]].numerical_value_in(unit::V) * unit::A;
  }

  double get_V_ref() const { return pu(state().V_ref); }
  void set_V_ref(double V_ref) { state().V_ref = V_ref * one; }
  double get_P_ref() const {
    return pu(
        dynamic_cast<Simulation::SteamTurbine &>(*state().hoisted->governor)
            .target_P);
  }
  void set_P_ref(double P) {
    dynamic_cast<Simulation::SteamTurbine &>(*state().hoisted->governor)
        .target_P = P * one;
  }
  double get_V_min() const { return pu(state().hoisted->V_min); }
  void set_V_min(double v) { state().hoisted->V_min = v * one; }
  double get_V_max() const { return pu(state().hoisted->V_max); }
  void set_V_max(double v) { state().hoisted->V_max = v * one; }
};
