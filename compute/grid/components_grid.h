#ifndef COMPONENT_GRID_H
#define COMPONENT_GRID_H

#include "emt.h"
#include "utils.h"

// Lossless Bergeron (method-of-characteristics) line. Each end is a
// conductance G = 1/Z0 to the reference plus a history current taken from the
// far end `delay` steps ago:
//   inject_A(t) = 2*G*V_B(t - tau) - inject_B(t - tau)    (and symmetrically
//   for B)
// Because each end only sees the other through the delay, the matrix has no
// A-B coupling.
struct Line : public Component {
  int node_A, node_B;
  Conductance G;                      // 1 / Z0
  Time tau;                           // ideal travel time, length * sqrt(L*C)
  int delay = 1;                      // tau rounded to whole steps (>= 1)
  int idx = 0;                        // ring-buffer position
  std::vector<Current> I_hist_A_to_B; // value to inject into B, computed from A
  std::vector<Current> I_hist_B_to_A; // value to inject into A, computed from B

  // sqrt(L/C) and length * sqrt(L C) have the dimensions of a resistance and a
  // time, but are not ISQ recipes for them, so the conversions are explicit
  Line(int node_A, int node_B, InductancePerLength L_per_len,
       CapacitancePerLength C_per_len, Length length)
      : node_A(node_A), node_B(node_B),
        G(1 / isq::resistance(sqrt(L_per_len / C_per_len))),
        tau(isq::duration(length * sqrt(L_per_len * C_per_len))) {}

  void init(Simulation *simulation) {
    delay = std::max(
        1, (int)std::llround((tau / simulation->dt).numerical_value_in(one)));
    idx = 0;
    // the line starts at zero voltage and current
    I_hist_A_to_B.assign(delay, 0 * unit::A);
    I_hist_B_to_A.assign(delay, 0 * unit::A);
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_A}, +G});
    stamped.push_back({{node_B, node_B}, +G});
  }

  void step(Simulation *simulation) {
    // Before it is overwritten, slot idx still holds what was injected on the
    // previous step
    Current last_inject_A = I_hist_B_to_A[idx];
    Current last_inject_B = I_hist_A_to_B[idx];
    I_hist_B_to_A[idx] = 2 * G * simulation->V[node_B] - last_inject_B;
    I_hist_A_to_B[idx] = 2 * G * simulation->V[node_A] - last_inject_A;
    idx++;
    idx %= delay;
    // Inject the slot written `delay - 1` steps ago (from V(t - delay))
    simulation->I_hist[node_A] +=
        I_hist_B_to_A[idx].numerical_value_in(unit::A);
    simulation->I_hist[node_B] +=
        I_hist_A_to_B[idx].numerical_value_in(unit::A);
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
  }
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

  Energy get_stored() { return stored; }
  Energy get_maximum() { return maximum; }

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

// A policy determines the power setpoints for a Supplier and a Bank
struct Policy {
  virtual Power get_power_setpoint(std::shared_ptr<Bank> bank,
                                   Supplier *supplier) = 0;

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

// Steam Turbine

// Turbine + governor: turns the speed error into mechanical power, in pu of
// the generator's S_base
struct Governor {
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
    V_B = Vp0 * Vp * (-sinx - std::sqrt(3) * cosx) / 2.0;
    V_C = Vp0 * Vp * (-sinx + std::sqrt(3) * cosx) / 2.0;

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

// Parameters of FollowingInverter, forwarded to its members of the same name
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

  Phase theta = 0 * unit::rad;     // tracked
  AngularFrequency omega = omega0; // tracked

  Power P = 0 * unit::W;     // target power output, set by output policy
  Power P_out = 0 * unit::W; // power actually injected on the last step

  Current I_MAX;               // maximum peak current
  Voltage Vp_MIN, Vp_MAX, Vp0; // Minimum, maximum, and reference peak voltage
  Conductance Q_factor; // V to I, hence conductance. How aggressively reactive
                        // power is injected to the system in case of dips
  Time fault_tolerance; // Maximum permissible time with Vp outside of
                        // [Vp_MIN, Vp_MAX] before the inverter trips
  Time in_fault = 0 * unit::s;
  Voltage Vp; // detected Vp
  Time T_V;   // time constant for tracking Vp

  quantity<one / unit::s> Kp;           // Constant for P term
  quantity<one / unit::s / unit::s> Ki; // Constant for I term

  quantity<unit::rad * unit::s> I_error =
      0 * unit::rad * unit::s;  // Integral term of the error
  AngularFrequency I_max_rocof; // Maximum ROCOF caused by I term, clamps
                                // integral
  AngularFrequency I_max_total; // Maximum ROCOF applied

  FollowingInverter(int node_GND, int node_A, int node_B, int node_C,
                    const FollowingInverterParams &p,
                    std::shared_ptr<Bank> bank, std::unique_ptr<Policy> policy)
      : I_MAX(p.I_MAX), Vp_MIN(p.Vp_MIN), Vp_MAX(p.Vp_MAX), Vp0(p.Vp0),
        Q_factor(p.Q_factor), fault_tolerance(p.fault_tolerance), Vp(p.Vp0),
        T_V(p.T_V), Kp(p.Kp), Ki(p.Ki), I_max_rocof(p.I_max_rocof),
        I_max_total(p.I_max_total) {
    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_GND = node_GND;
    this->bank = bank;
    this->policy = std::move(policy);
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
    if (Vp > Vp_MAX || Vp < Vp_MIN) {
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

    Vp +=
        simulation->dt / T_V *
        (mp_units::sqrt((V_A * V_A + V_B * V_B + V_C * V_C) * 2.0 / 3.0) - Vp);

    theta += omega * simulation->dt;

    // Clarke transform but in a different perspective
    // See IdealGenerator for convention
    // I feel this still keeps the spirit somewhat
    Voltage vst = (V_A - V_B * 0.5 - V_C * 0.5) * 2.0 / 3.0;
    Voltage vct = (V_C - V_B) / std::sqrt(3.0);
    double c = std::cos(theta.numerical_value_in(unit::rad));
    double s = std::sin(theta.numerical_value_in(unit::rad));

    Voltage q = vst * c - vct * s;
    Phase error = (q / Vp * unit::rad);
    I_error += (quantity<unit::rad * unit::s>)(error * simulation->dt);
    if (I_error * Ki > I_max_rocof) {
      I_error = (quantity<unit::rad * unit::s>)(I_max_rocof / Ki);
    } else if (I_error * Ki < (-I_max_rocof)) {
      I_error = -(quantity<unit::rad * unit::s>)(I_max_rocof / Ki);
    }

    // The PI output is the frequency offset from nominal
    omega = std::clamp<AngularFrequency>(omega0 + Ki * I_error + Kp * error,
                                         omega0 - I_max_total,
                                         omega0 + I_max_total);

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
      const double r3 = std::sqrt(3.0);
      const double sB = (-s - r3 * c) / 2.0, cB = (-c + r3 * s) / 2.0;
      const double sC = (-s + r3 * c) / 2.0, cC = (-c - r3 * s) / 2.0;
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

  bool is_opened() { return A.is_opened(); }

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

#endif // COMPONENT_GRID_H
