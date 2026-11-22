#ifndef COMPONENT_BASE_H
#define COMPONENT_BASE_H

#include "emt.h"
#include "utils.h"
#include <utility>
#include <vector>

struct Resistor : public Component {
  int node_A, node_B;
  Conductance G;

  Resistor(int node_A, int node_B, Conductance G)
      : node_A(node_A), node_B(node_B), G(G) {}

  void init(Simulation *simulation) {
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_A}, +G});
    stamped.push_back({{node_A, node_B}, -G});
    stamped.push_back({{node_B, node_A}, -G});
    stamped.push_back({{node_B, node_B}, +G});
  }

  void step(Simulation *simulation) { return; }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
  }
};

struct Battery : public Component {
  int node_A, node_B;
  int node_aux;
  Voltage V;

  Battery(int node_A, int node_B, Voltage V)
      : node_A(node_A), node_B(node_B), V(V) {}

  void init(Simulation *simulation) {
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
    node_aux = simulation->get_node();
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_aux}, +1 * unit::S});
    stamped.push_back({{node_aux, node_A}, +1 * unit::S});
    stamped.push_back({{node_B, node_aux}, -1 * unit::S});
    stamped.push_back({{node_aux, node_B}, -1 * unit::S});
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
    simulation->free_node(node_aux);
  }

  void step(Simulation *simulation) {
    simulation->I_hist[node_aux] += V.numerical_value_in(unit::V);
  }
};

struct Capacitor : public Component {
  int node_A, node_B;
  Conductance G;                // 2C / dt
  Current I_hist = 0 * unit::A; // history current

  Capacitor(int node_A, int node_B, Capacitance C)
      : node_A(node_A), node_B(node_B), G(2 * C / (1 * unit::s)) {}

  void init(Simulation *simulation) {
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
    G *= (1 * unit::s) / simulation->dt;
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_A}, +G});
    stamped.push_back({{node_A, node_B}, -G});
    stamped.push_back({{node_B, node_A}, -G});
    stamped.push_back({{node_B, node_B}, +G});
  }

  void step(Simulation *simulation) {
    I_hist = 2 * G * (simulation->V[node_A] - simulation->V[node_B]) - I_hist;
    simulation->I_hist[node_A] += I_hist.numerical_value_in(unit::A);
    simulation->I_hist[node_B] -= I_hist.numerical_value_in(unit::A);
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
  }
};

struct Inductor : public Component {
  int node_A, node_B;
  Conductance G;                // dt / (2L)
  Current I_hist = 0 * unit::A; // history current

  Inductor(int node_A, int node_B, Inductance L)
      : node_A(node_A), node_B(node_B), G(1 * unit::s / (2 * L)) {}

  void init(Simulation *simulation) {
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
    G *= simulation->dt / (1 * unit::s);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    stamped.push_back({{node_A, node_A}, +G});
    stamped.push_back({{node_A, node_B}, -G});
    stamped.push_back({{node_B, node_A}, -G});
    stamped.push_back({{node_B, node_B}, +G});
  }

  void step(Simulation *simulation) {
    I_hist = I_hist - 2 * G * (simulation->V[node_A] - simulation->V[node_B]);
    simulation->I_hist[node_A] += I_hist.numerical_value_in(unit::A);
    simulation->I_hist[node_B] -= I_hist.numerical_value_in(unit::A);
  }

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
  }
};

// Coupled inductances (e.g. in a transformer). Winding 1 runs A -> B and
// winding 2 runs C -> D. Positive current enters at A and C (the dotted ends),
// so a positive M means the windings aid each other.
struct Coupled : public Component {
  int node_A, node_B, node_C, node_D;
  Inductance L1, L2, M;
  double k; // M / sqrt(L1 * L2)

  // NOTE: Uses R instead of G (R = 2L/dt, like for inductors), set in init.
  Resistance R1, R2, Rm;
  Current I_hist_1 = 0 * unit::A, I_hist_2 = 0 * unit::A;

  // Mutual inductance given as M, or as the coupling coefficient k. Throw
  // std::invalid_argument if the inductances are not positive finite numbers
  // or |k| > MAX_COUPLING.
  Coupled(int node_A, int node_B, int node_C, int node_D, Inductance L1,
          Inductance L2, Inductance M)
      : Coupled(node_A, node_B, node_C, node_D, L1, L2,
                coefficient(L1, L2, M)) {}
  Coupled(int node_A, int node_B, int node_C, int node_D, Inductance L1,
          Inductance L2, double k)
      : node_A(node_A), node_B(node_B), node_C(node_C), node_D(node_D), L1(L1),
        L2(L2), M(0 * unit::H), k(k) {
    check_self(L1, L2);
    if (!std::isfinite(k))
      throw std::invalid_argument("Coupled: M (or k) must be finite");
    if (std::abs(k) > MAX_COUPLING)
      throw std::invalid_argument(
          "Coupled: |k| = |M| / sqrt(L1 * L2) must be at most " +
          std::to_string(MAX_COUPLING) + " (k = 1 makes the matrix singular)");
    this->M = k * sqrt(L1 * L2);
  }

  void init(Simulation *simulation) {
    // inductance / time is a resistance in dimension, but not along ISQ's
    // recipe (voltage / current), so the conversion is explicit
    R1 = isq::resistance(2 * L1 / simulation->dt);
    R2 = isq::resistance(2 * L2 / simulation->dt);
    Rm = isq::resistance(2 * M / simulation->dt);
    simulation->connect_to_node(node_A);
    simulation->connect_to_node(node_B);
    simulation->connect_to_node(node_C);
    simulation->connect_to_node(node_D);
  }

  void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) {
    // The governing (trapezoidal) equation is
    // ((V1new + V1old) R2 - (V2new + V2old) Rm) / (R1R2 - Rm^2) = i1new -
    // i1old and its dual formed by swapping 1 and 2 (voltages are summed,
    // only the current is a difference; R = 2L/dt, Rm = 2M/dt) and V1 = VA -
    // VB, V2 = VC - VD and i1 = iA = -iB and i2 = iC = -iD (iX is positive if
    // the component DRAWS current from node X)
    const auto det = R1 * R2 - Rm * Rm; // > 0 is guaranteed by the constructor
    const Conductance g1 = R2 / det, g2 = R1 / det, gm = Rm / det;

    stamped.push_back({{node_A, node_A}, +g1});
    stamped.push_back({{node_B, node_B}, +g1});
    stamped.push_back({{node_A, node_B}, -g1});
    stamped.push_back({{node_B, node_A}, -g1});

    stamped.push_back({{node_C, node_C}, +g2});
    stamped.push_back({{node_D, node_D}, +g2});
    stamped.push_back({{node_C, node_D}, -g2});
    stamped.push_back({{node_D, node_C}, -g2});

    stamped.push_back({{node_A, node_C}, -gm});
    stamped.push_back({{node_A, node_D}, +gm});
    stamped.push_back({{node_B, node_C}, +gm});
    stamped.push_back({{node_B, node_D}, -gm});

    stamped.push_back({{node_C, node_A}, -gm});
    stamped.push_back({{node_D, node_A}, +gm});
    stamped.push_back({{node_C, node_B}, +gm});
    stamped.push_back({{node_D, node_B}, -gm});
  }

  void step(Simulation *simulation) {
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

  void deinit(Simulation *simulation) {
    simulation->free_node(node_A);
    simulation->free_node(node_B);
    simulation->free_node(node_C);
    simulation->free_node(node_D);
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
};

#endif // COMPONENT_BASE_H