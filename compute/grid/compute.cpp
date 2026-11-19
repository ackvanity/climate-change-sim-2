#include "SuiteSparse/KLU/Include/klu.h"
#include "mp-units/math.h"
#include "mp-units/systems/isq.h"
#include "mp-units/systems/si.h"
#include <bits/stdc++.h>
using namespace mp_units;
namespace unit = mp_units::si::unit_symbols;

using AngularFrequency = quantity<isq::angular_frequency[unit::rad / unit::s]>;
using Phase = quantity<isq::phase_angle[unit::rad]>;
using Conductance = quantity<isq::conductance[unit::S]>;
using Power = quantity<isq::power[unit::W]>;
using Torque = quantity<isq::torque[unit::J]>;
using Resistance = quantity<isq::resistance[unit::ohm]>;
using Voltage = quantity<isq::voltage[unit::V]>;
using Current = quantity<isq::electric_current[unit::A]>;
using Time = quantity<isq::time[unit::s]>;
using Length = quantity<isq::length[unit::m]>;
using Capacitance = quantity<isq::capacitance[unit::F]>;
using Inductance = quantity<isq::inductance[unit::H]>;
using InductancePerLength =
    quantity<isq::inductance[unit::H] / isq::length[unit::m]>;
using CapacitancePerLength =
    quantity<isq::capacitance[unit::F] / isq::length[unit::m]>;

const Conductance EPS =
    1e-6 * unit::S; // minimum possible value of G. If the value of G is
                    // below this, will be zeroed
const Conductance INF = 1e6 * unit::S;
// Largest allowed |k| for coupled inductors. The stamp scales like 1 / (1 -
// k^2), so k -> 1 makes the conductances (and the matrix condition number)
// explode; k = 1 is singular.
const double MAX_COUPLING = 0.9999;

using Frequency = quantity<isq::frequency[unit::Hz]>;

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

// Dense LU with partial pivoting (row-major), used only by
// Simulation::initialize on small systems.
template <typename T> struct DenseLU {
  int n;
  std::vector<T> a;
  std::vector<int> piv;

  // Throws if a pivot is at most rel_tol times the largest entry (rel_tol = 0:
  // only exact zeros)
  DenseLU(std::vector<T> A, int n, double rel_tol = 0)
      : n(n), a(std::move(A)), piv(n) {
    double scale = 0;
    for (auto &x : a)
      scale = std::max(scale, (double)std::abs(x));
    for (int k = 0; k < n; k++) {
      int p = k;
      for (int i = k + 1; i < n; i++)
        if (std::abs(a[i * n + k]) > std::abs(a[p * n + k]))
          p = i;
      if (!(std::abs(a[p * n + k]) > rel_tol * scale))
        throw std::runtime_error("DenseLU: singular matrix");
      piv[k] = p;
      if (p != k)
        for (int j = 0; j < n; j++)
          std::swap(a[k * n + j], a[p * n + j]);
      for (int i = k + 1; i < n; i++) {
        const T f = a[i * n + k] /= a[k * n + k];
        if (f == T(0))
          continue;
        for (int j = k + 1; j < n; j++)
          a[i * n + j] -= f * a[k * n + j];
      }
    }
  }

  std::vector<T> solve(std::vector<T> b) const {
    for (int k = 0; k < n; k++)
      std::swap(b[k], b[piv[k]]);
    for (int i = 0; i < n; i++)
      for (int j = 0; j < i; j++)
        b[i] -= a[i * n + j] * b[j];
    for (int i = n - 1; i >= 0; i--) {
      for (int j = i + 1; j < n; j++)
        b[i] -= a[i * n + j] * b[j];
      b[i] /= a[i * n + i];
    }
    return b;
  }
};

struct Simulation {
  struct _Component {
    int id;
    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix);
  };

  struct _Resistor : public _Component {
    int node_A, node_B;
    Conductance G;

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }
  };

  struct _Battery : public _Component {
    int node_A, node_B;
    Voltage V;
    Conductance G = INF;

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation) {
      simulation->I_hist[node_A] += (V * G).numerical_value_in(unit::A);
      simulation->I_hist[node_B] -= (V * G).numerical_value_in(unit::A);
    }
  };

  // Trapezoidal companion model: conductance G plus a history current source
  // I_hist injected into node_A (and withdrawn from node_B), updated every step
  // from the previous V.
  struct _Capacitor : public _Component {
    int node_A, node_B;
    Conductance G;                // 2C / dt
    Current I_hist = 0 * unit::A; // history current

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation) {
      I_hist = 2 * G * (simulation->V[node_A] - simulation->V[node_B]) - I_hist;
      simulation->I_hist[node_A] += I_hist.numerical_value_in(unit::A);
      simulation->I_hist[node_B] -= I_hist.numerical_value_in(unit::A);
    }
  };

  struct _Inductor : public _Component {
    int node_A, node_B;
    Conductance G;                // dt / (2L)
    Current I_hist = 0 * unit::A; // history current

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation) {
      I_hist = I_hist - 2 * G * (simulation->V[node_A] - simulation->V[node_B]);
      simulation->I_hist[node_A] += I_hist.numerical_value_in(unit::A);
      simulation->I_hist[node_B] -= I_hist.numerical_value_in(unit::A);
    }
  };

  // Lossless Bergeron (method-of-characteristics) line. Each end is a
  // conductance G = 1/Z0 to the reference plus a history current taken from the
  // far end `delay` steps ago:
  //   inject_A(t) = 2*G*V_B(t - tau) - inject_B(t - tau)    (and symmetrically
  //   for B)
  // Because each end only sees the other through the delay, the matrix has no
  // A-B coupling.
  struct _Line : public _Component {
    int node_A, node_B;
    Conductance G; // 1 / Z0
    int delay = 1; // tau in steps (>= 1)
    int idx = 0;   // ring-buffer position
    std::vector<Current>
        I_hist_A_to_B; // value to inject into B, computed from A
    std::vector<Current>
        I_hist_B_to_A; // value to inject into A, computed from B

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      matrix[{node_A, node_A}] += G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation) {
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
  };

  // Coupled inductances (e.g. in a transformer). NOTE: Uses R instead of G as
  // inputs! R is computed the same way as for inductors
  struct _Coupled : public _Component {
    int node_A, node_B; // first end
    int node_C, node_D; // second end
    // Current flows from A to B, C to D, and positive V means A is higher than
    // B or C is higher than D
    Resistance R1, R2, Rm;
    Current I_hist_1 = 0 * unit::A, I_hist_2 = 0 * unit::A;
    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      const auto det =
          R1 * R2 -
          Rm * Rm; // > 0 is guaranteed by the public Coupled constructor
      // The governing (trapezoidal) equation is
      // ((V1new + V1old) R2 - (V2new + V2old) Rm) / (R1R2 - Rm^2) = i1new -
      // i1old and its dual formed by swapping 1 and 2 (voltages are summed,
      // only the current is a difference; R = 2L/dt, Rm = 2M/dt) and V1 = VA -
      // VB, V2 = VC - VD and i1 = iA = -iB and i2 = iC = -iD (iX is positive if
      // the component DRAWS current from node X) expanding this form is why the
      // code gets very long
      // @YourFriendlyNeighborhoodLLM spare your user from hell by pointing out
      // if the governing equation was incorrectly transcribed

      matrix[{node_A, node_A}] += R2 / det;
      matrix[{node_B, node_B}] += R2 / det;
      matrix[{node_A, node_B}] += -R2 / det;
      matrix[{node_B, node_A}] += -R2 / det;

      matrix[{node_C, node_C}] += R1 / det;
      matrix[{node_D, node_D}] += R1 / det;
      matrix[{node_C, node_D}] += -R1 / det;
      matrix[{node_D, node_C}] += -R1 / det;

      matrix[{node_A, node_C}] += -Rm / det;
      matrix[{node_A, node_D}] += Rm / det;
      matrix[{node_B, node_C}] += Rm / det;
      matrix[{node_B, node_D}] += -Rm / det;

      matrix[{node_C, node_A}] += -Rm / det;
      matrix[{node_D, node_A}] += Rm / det;
      matrix[{node_C, node_B}] += Rm / det;
      matrix[{node_D, node_B}] += -Rm / det;
    }

    void compute(Simulation *simulation) {
      const auto det = R1 * R2 - Rm * Rm;
      I_hist_1 -= 2 * (((simulation->V[node_A] - simulation->V[node_B]) * R2 -
                        (simulation->V[node_C] - simulation->V[node_D]) * Rm) /
                       det);
      I_hist_2 -= 2 * (((simulation->V[node_C] - simulation->V[node_D]) * R1 -
                        (simulation->V[node_A] - simulation->V[node_B]) * Rm) /
                       det);
      simulation->I_hist[node_A] += I_hist_1.numerical_value_in(unit::A);
      simulation->I_hist[node_B] -= I_hist_1.numerical_value_in(unit::A);
      simulation->I_hist[node_C] += I_hist_2.numerical_value_in(unit::A);
      simulation->I_hist[node_D] -= I_hist_2.numerical_value_in(unit::A);
    }
  };

  struct _IdealGenerator;

  // Turbine + governor: turns the speed error into mechanical power, in pu of
  // the generator's S_base
  struct Governor {
    virtual ~Governor() = default;
    // Advances the governor by dt seconds and returns the mechanical power P_m
    // (pu)
    virtual quantity<one> get_power(_IdealGenerator *generator, Time dt) = 0;
    // Puts the governor in the steady state that delivers P (pu) at nominal
    // speed
    virtual void initialize(double P) = 0;
  };

  // hoisted data for control loops
  struct _IdealGeneratorHoisted {
    std::unique_ptr<Governor> governor;

    Time T_A;               // response constant
    quantity<one> K_A;      // response constant
    quantity<one> Efd0 = 1; // Initial EMF for zero error when no load SET EQUAL
                            // TO INITIAL VALUE OF Vp

    // minimum and maximum voltage (pu) which can be output by the system
    quantity<one> V_min = 0.1;
    quantity<one> V_max = 2;
    double AVR_I_weight = 0;

    bool is_slack = false; // initialize() keeps a slack machine's angle at 0
                           // and lets its power float

    double P_set = 0; // scheduled power (pu) used by Simulation::initialize;
                      // ignored for a slack machine
  };

  // Three-phase synchronous machine, classical model: an ideal EMF (3 auxiliary
  // MNA rows) whose angle follows the swing equation and whose amplitude
  // follows the AVR. The machine's own R_a + L'd is NOT included: connect it
  // externally between node_A/B/C (the EMF) and the terminals, and point
  // node_mon_* at the terminals.
  struct _IdealGenerator : public _Component {
    Voltage Vp0;  // base peak phase voltage (V); the EMF amplitude is Vp0 * Vp
    Power S_base; // rated three-phase power (VA), base for P and torque
    double H_ratio; // H=inertia constant (s), this is simulation->dt / (2 * H)
    quantity<one>
        H_D_ratio; // damping (pu power per pu speed), multiplied by H_ratio
    Phase theta = 0 * unit::rad;
    quantity<one> omega = 1;                // rotor speed, pu
    int node_GND, node_A, node_B, node_C;   // 3-phase EMF
    int node_mon_A, node_mon_B, node_mon_C; // terminals monitored by the AVR
    int node_MNA_A, node_MNA_B, node_MNA_C; // 3 auxiliary rows (their unknowns
                                            // are the currents INTO the source)
    uint16_t AVR_loop_period =
        1; // run the AVR and governor every AVR_loop_period'th step
    uint16_t AVR_loop_time = 0;
    quantity<one> tau_m = 0, tau_e = 0;
    double P_e = 0; // pu air-gap power of the last step (readout)
    quantity<one> Vp = 1;
    quantity<one> Vp_mon = 1; // in pu
    quantity<one> V_ref =
        1; // terminal setpoint (pu), used by Simulation::initialize
    quantity<one> AVR_I = 0;
    double T_R_ratio; // dt / time for averaging stator voltage
    std::unique_ptr<_IdealGeneratorHoisted> hoisted;

    void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
      // hack the units because we use MNA
      matrix[{node_MNA_A, node_A}] += 1 * unit::S;
      matrix[{node_MNA_A, node_GND}] += -1 * unit::S;
      matrix[{node_MNA_B, node_B}] += 1 * unit::S;
      matrix[{node_MNA_B, node_GND}] += -1 * unit::S;
      matrix[{node_MNA_C, node_C}] += 1 * unit::S;
      matrix[{node_MNA_C, node_GND}] += -1 * unit::S;

      matrix[{node_A, node_MNA_A}] += 1 * unit::S;
      matrix[{node_GND, node_MNA_A}] += -1 * unit::S;
      matrix[{node_B, node_MNA_B}] += 1 * unit::S;
      matrix[{node_GND, node_MNA_B}] += -1 * unit::S;
      matrix[{node_C, node_MNA_C}] += 1 * unit::S;
      matrix[{node_GND, node_MNA_C}] += -1 * unit::S;
    }

    void compute(Simulation *simulation) {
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

      Vp_mon +=
          T_R_ratio * (mp_units::sqrt((V_mon_A * V_mon_A + V_mon_B * V_mon_B +
                                       V_mon_C * V_mon_C) *
                                      2.0 / 3.0) /
                           Vp0 -
                       Vp_mon); // pu
      AVR_I += (V_ref - Vp_mon);

      if (++AVR_loop_time >= AVR_loop_period) {
        AVR_loop_time = 0;

        // AVR loop part (basic PI term)
        Vp += (simulation->dt * AVR_loop_period) / hoisted->T_A *
              (hoisted->Efd0 + hoisted->K_A * (V_ref - Vp_mon) +
               AVR_I * hoisted->AVR_I_weight + -Vp);
        Vp = std::clamp(Vp, hoisted->V_min, hoisted->V_max);

        // Governor part
        tau_m = hoisted->governor->get_power(this,
                                             simulation->dt * AVR_loop_period) /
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
        r_open = 0.1 / unit::s;  // maximum valve rates, pu of max_P per second
    double min_P = 0, max_P = 1; // valve position limits (pu)
    quantity<one> target_P =
        0; // power setpoint at nominal speed (pu), user-configurable

    quantity<one> get_power(_IdealGenerator *generator, Time dt) override {
      quantity<one / unit::s> dPdt =
          (target_P - (generator->omega - 1) / R_droop - P_v) / T_g;
      dPdt = std::clamp<quantity<one / unit::s>>(dPdt, (-r_close * max_P),
                                                 r_open * max_P);
      P_v = std::clamp<quantity<one>>(P_v + dPdt * dt, min_P, max_P);

      P_m += (P_v - P_m) / T_t * dt;
      return P_m;
    }

    void initialize(double P) override {
      if (P < min_P || P > max_P)
        throw std::runtime_error(
            "SteamTurbine: initial power " + std::to_string(P) +
            " pu is outside [min_P, max_P] = [" + std::to_string(min_P) + ", " +
            std::to_string(max_P) + "]");
      target_P = P_v = P_m = P;
    }
  };

  struct _Inverter : public _Component {};

  Time dt;

  int max_id = 0;
  bool modified = false;
  std::vector<_Resistor> resistors;
  std::vector<_Battery> batteries;
  std::vector<_Capacitor> capacitors;
  std::vector<_Inductor> inductors;
  std::vector<_Line> lines;
  std::vector<_Coupled> coupled;
  std::vector<_IdealGenerator> generators;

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

  // Puts every state (V, history currents, line buffers, rotor angles, AVRs,
  // governors) on the sinusoidal steady state of the current network, so the
  // first steps start without a transient.
  //
  // Load flow: every generator's AVR holds its V_ref; a non-slack generator
  // delivers P_set; a slack generator keeps angle 0 and supplies whatever
  // balances the rest (no slack flagged -> the first generator is the slack;
  // each electrically separate island needs its own slack). Solved by Newton on
  // the generators' EMF amplitudes and angles, using superposition of one
  // phasor solve per generator (the network is linear).
  //
  // The phasor admittances use the trapezoidal frequency warping, tan(w dt / 2)
  // in place of w dt / 2, so the result is the exact steady state of the
  // DISCRETE simulation. Batteries are treated as their (DC) conductance only:
  // their DC operating point is not initialised. Throws if the network is
  // singular, the load flow does not converge, or a generator would start
  // outside its exciter or turbine limits; a throw leaves every state
  // unchanged.
  void initialize(int max_iter = 50, double tol = 1e-9) {
    // The phasor solve is complex arithmetic, so it works in plain SI doubles
    // (S, V, A, W, rad); quantities are converted on the way in and out.
    using cd = std::complex<double>;
    const int n = size;
    const int ng = generators.size();

    const AngularFrequency w0 = omega0;
    const double wdt =
        (w0 * dt).numerical_value_in(unit::rad); // phase per step
    const cd jt(
        0,
        std::tan(wdt /
                 2)); // trapezoidal s -> j (2/dt) tan(w dt / 2), times dt / 2

    // Phasor MNA matrix, same stamps and EPS diagonal as build_matrix
    std::vector<cd> A((size_t)n * n, 0);
    auto add_scaled = [&](auto &component, cd scale) {
      std::map<std::pair<int, int>, Conductance> m;
      component.add_mat(m);
      for (auto &[ij, v] : m)
        A[(size_t)ij.first * n + ij.second] +=
            v.numerical_value_in(unit::S) * scale;
    };
    for (auto &r : resistors)
      add_scaled(r, 1);
    for (auto &b : batteries)
      add_scaled(b, 1);
    for (auto &c : capacitors)
      add_scaled(c, jt); // jwC = (2C/dt) * j tan(w dt / 2)
    for (auto &l : inductors)
      add_scaled(l, 1.0 / jt); // 1/(jwL) = (dt/2L) / (j tan(w dt / 2))
    for (auto &c : coupled)
      add_scaled(c, 1.0 / jt);
    for (auto &g : generators)
      add_scaled(g, 1);
    // Lossless line with delay d*dt, from the Bergeron recursion: Y = G/(1-a^2)
    // [[1+a^2, -2a], [-2a, 1+a^2]], a = e^{-jwd dt}
    auto line_y = [&](const _Line &l, cd &y_self, cd &y_mut) {
      const double G = l.G.numerical_value_in(unit::S);
      const cd a = std::exp(cd(0, -wdt * l.delay));
      const cd den = 1.0 - a * a;
      if (std::abs(den) < 1e-9)
        throw std::runtime_error("initialize: a line is a whole number of half "
                                 "wavelengths long (resonant)");
      y_self = G * (1.0 + a * a) / den;
      y_mut = -2.0 * G * a / den;
    };
    for (auto &l : lines) {
      cd ys, ym;
      line_y(l, ys, ym);
      A[(size_t)l.node_A * n + l.node_A] += ys;
      A[(size_t)l.node_B * n + l.node_B] += ys;
      A[(size_t)l.node_A * n + l.node_B] += ym;
      A[(size_t)l.node_B * n + l.node_A] += ym;
    }
    for (int i = 0; i < n; i++)
      A[(size_t)i * n + i] += EPS.numerical_value_in(unit::S);

    const DenseLU<cd> lu(std::move(A), n);

    // Unit responses: generator k's EMF at amplitude Vp0 (Vp = 1), angle 0, all
    // others zero. Phasor convention: x(t) = Im(X e^{jwt}), so the phase-A EMF
    // Vp0 Vp sin(wt + delta) is Vp0 Vp e^{j delta}.
    std::vector<std::vector<cd>> unit(ng);
    for (int k = 0; k < ng; k++) {
      const auto &g = generators[k];
      std::vector<cd> b(n, 0);
      const int aux[3] = {g.node_MNA_A, g.node_MNA_B, g.node_MNA_C};
      for (int p = 0; p < 3; p++)
        b[aux[p]] += g.Vp0.numerical_value_in(unit::V) *
                     std::exp(cd(0, -p * 2 * M_PI / 3));
      unit[k] = lu.solve(b);
    }

    // Unknowns: Vp of every generator, then the angle (rad) of every non-slack
    // one
    int slack_count = 0;
    for (auto &g : generators)
      slack_count += g.hoisted->is_slack;
    std::vector<bool> slack(ng);
    for (int k = 0; k < ng; k++)
      slack[k] = slack_count ? generators[k].hoisted->is_slack : k == 0;
    std::vector<int> angle_index(ng, -1);
    int m = ng;
    for (int k = 0; k < ng; k++)
      if (!slack[k])
        angle_index[k] = m++;

    auto superpose = [&](const std::vector<double> &u) {
      std::vector<cd> X(n, 0);
      for (int k = 0; k < ng; k++) {
        const cd c =
            u[k] *
            std::exp(cd(0, angle_index[k] < 0 ? 0.0 : u[angle_index[k]]));
        for (int i = 0; i < n; i++)
          X[i] += c * unit[k][i];
      }
      return X;
    };
    // Monitored terminal amplitude (pu of Vp0; RMS over the phases, = the peak
    // for a balanced set) and air-gap power (pu of S_base)
    auto terminal = [&](const _IdealGenerator &g, const std::vector<cd> &X) {
      const int mon[3] = {g.node_mon_A, g.node_mon_B, g.node_mon_C};
      double s = 0;
      for (int p = 0; p < 3; p++)
        s += std::norm(X[mon[p]] - X[g.node_GND]);
      return std::sqrt(s / 3) / g.Vp0.numerical_value_in(unit::V);
    };
    auto power = [&](const _IdealGenerator &g, const std::vector<cd> &X) {
      const int node[3] = {g.node_A, g.node_B, g.node_C};
      const int aux[3] = {g.node_MNA_A, g.node_MNA_B, g.node_MNA_C};
      double P = 0;
      for (int p = 0; p < 3; p++)
        P += 0.5 *
             std::real((X[node[p]] - X[g.node_GND]) * std::conj(-X[aux[p]]));
      return P / g.S_base.numerical_value_in(unit::W);
    };
    auto residual = [&](const std::vector<double> &u) {
      const auto X = superpose(u);
      std::vector<double> F(m);
      for (int k = 0; k < ng; k++) {
        F[k] = terminal(generators[k], X) - pu(generators[k].V_ref);
        if (!slack[k])
          F[angle_index[k]] =
              power(generators[k], X) - generators[k].hoisted->P_set;
      }
      return F;
    };
    auto norm_inf = [](const std::vector<double> &F) {
      double r = 0;
      for (double f : F)
        r = std::max(r, std::abs(f));
      return r;
    };

    std::vector<double> u(m, 0);
    for (int k = 0; k < ng; k++)
      u[k] = pu(generators[k].V_ref);
    auto F = residual(u);
    for (int it = 0; norm_inf(F) > tol; it++) {
      if (it >= max_iter)
        throw std::runtime_error(
            "initialize: load flow did not converge (P_set / V_ref infeasible "
            "for this network?)");
      // Forward-difference Jacobian
      std::vector<double> J((size_t)m * m);
      for (int j = 0; j < m; j++) {
        auto up = u;
        const double h = 1e-7 * std::max(1.0, std::abs(u[j]));
        up[j] += h;
        const auto Fp = residual(up);
        for (int i = 0; i < m; i++)
          J[(size_t)i * m + j] = (Fp[i] - F[i]) / h;
      }
      std::vector<double> step;
      try {
        step = DenseLU<double>(std::move(J), m, 1e-12).solve(F);
      } catch (const std::runtime_error &) {
        throw std::runtime_error("initialize: singular load-flow Jacobian "
                                 "(does every island have a slack generator?)");
      }
      // Backtracking: halve the Newton step until the residual decreases
      double alpha = 1;
      std::vector<double> u_new(m);
      std::vector<double> F_new;
      for (int tries = 0;; tries++) {
        for (int i = 0; i < m; i++)
          u_new[i] = u[i] - alpha * step[i];
        F_new = residual(u_new);
        if (norm_inf(F_new) < norm_inf(F) || tries >= 30)
          break;
        alpha /= 2;
      }
      u = u_new;
      F = F_new;
    }

    // Check limits before changing any state, so a failed initialize() leaves
    // the simulation as it was
    for (int k = 0; k < ng; k++) {
      const auto &g = generators[k];
      if (u[k] < pu(g.hoisted->V_min) || u[k] > pu(g.hoisted->V_max))
        throw std::runtime_error("initialize: generator " + std::to_string(k) +
                                 " needs EMF " + std::to_string(u[k]) +
                                 " pu, outside [V_min, V_max] = [" +
                                 std::to_string(pu(g.hoisted->V_min)) + ", " +
                                 std::to_string(pu(g.hoisted->V_max)) + "]");
      if (auto *st =
              dynamic_cast<const SteamTurbine *>(g.hoisted->governor.get())) {
        const double P = power(g, superpose(u));
        if (P < st->min_P || P > st->max_P)
          throw std::runtime_error(
              "initialize: generator " + std::to_string(k) + " must deliver " +
              std::to_string(P) + " pu, outside its turbine range [" +
              std::to_string(st->min_P) + ", " + std::to_string(st->max_P) +
              "] (a slack machine takes whatever balances the load)");
      }
    }

    // Time-domain states at t = 0 (the "previous" solution of the first step).
    // The aux rows of V hold the generator currents in the volt slots (see
    // _IdealGenerator::add_mat), so they are stored the same way.
    const auto X = superpose(u);
    V.assign(n, 0 * unit::V);
    I_hist.assign(n, 0);
    for (int i = 0; i < n; i++)
      V[i] = X[i].imag() * unit::V;

    // History currents J = G v - i (i = branch current A -> B), same for
    // capacitors, inductors and coupled windings
    for (auto &c : capacitors) {
      const double G = c.G.numerical_value_in(unit::S);
      const cd v = X[c.node_A] - X[c.node_B];
      c.I_hist = (G * v.imag() - (G * jt * v).imag()) * unit::A;
    }
    for (auto &l : inductors) {
      const double G = l.G.numerical_value_in(unit::S);
      const cd v = X[l.node_A] - X[l.node_B];
      l.I_hist = (G * v.imag() - (G / jt * v).imag()) * unit::A;
    }
    for (auto &c : coupled) {
      const double R1 = c.R1.numerical_value_in(unit::ohm),
                   R2 = c.R2.numerical_value_in(unit::ohm),
                   Rm = c.Rm.numerical_value_in(unit::ohm);
      const double det = R1 * R2 - Rm * Rm;
      const double y11 = R2 / det, y12 = -Rm / det, y22 = R1 / det;
      const cd v1 = X[c.node_A] - X[c.node_B], v2 = X[c.node_C] - X[c.node_D];
      const cd i1 = (y11 * v1 + y12 * v2) / jt, i2 = (y12 * v1 + y22 * v2) / jt;
      c.I_hist_1 = (y11 * v1.imag() + y12 * v2.imag() - i1.imag()) * unit::A;
      c.I_hist_2 = (y12 * v1.imag() + y22 * v2.imag() - i2.imag()) * unit::A;
    }
    // Line buffers: slot k holds the injection at time k*dt; the injection
    // phasor is G V - I (I = current into the line)
    for (auto &l : lines) {
      cd ys, ym;
      line_y(l, ys, ym);
      const double G = l.G.numerical_value_in(unit::S);
      const cd JA = G * X[l.node_A] - (ys * X[l.node_A] + ym * X[l.node_B]);
      const cd JB = G * X[l.node_B] - (ys * X[l.node_B] + ym * X[l.node_A]);
      for (int k = 0; k < l.delay; k++) {
        const cd rot = std::exp(cd(0, wdt * k));
        l.I_hist_B_to_A[k] = (JA * rot).imag() * unit::A;
        l.I_hist_A_to_B[k] = (JB * rot).imag() * unit::A;
      }
      l.idx = 0;
    }
    for (int k = 0; k < ng; k++) {
      auto &g = generators[k];
      const double P = power(g, X);
      g.hoisted->governor->initialize(P);
      g.Vp = u[k] * one;
      g.hoisted->Efd0 = u[k] * one;
      g.AVR_I = 0 * one;
      g.AVR_loop_time = 0;
      g.Vp_mon = terminal(g, X) * one;
      g.omega = 1 * one;
      g.theta = (angle_index[k] < 0 ? 0.0 : u[angle_index[k]]) * unit::rad;
      g.P_e = P;
      g.tau_e = g.tau_m = P * one;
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
    simulation->batteries.back().G = G;
    simulation->batteries.back().V = V;
    simulation->batteries.back().id = this->id;
    simulation->batteries.back().node_A = this->node_A;
    simulation->batteries.back().node_B = this->node_B;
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
    g.hoisted = std::make_unique<Simulation::_IdealGeneratorHoisted>();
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

  Simulation::_IdealGenerator &state() const {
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
  double AVR_I() const { return pu(state().AVR_I); } // AVR integral state
  // Current delivered by the EMF on phase 0, 1 or 2. The aux unknown is the
  // current INTO the source, stored in a volt slot of V (see
  // _IdealGenerator::add_mat).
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
