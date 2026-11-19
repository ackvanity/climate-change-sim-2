// Performance test: a random three-phase network of generators, transmission
// lines and resistive loads.
//
// Build + run (KLU objects come from build_python_binding.sh -> build/*.o):
//   ./build_python_binding.sh   # once, to compile the KLU objects
//   ./performance_test.sh [buses] [steps] [seed]
//
// Topology: `buses` three-phase buses (3 nodes each) joined by a random
// spanning tree plus extra random lines (so the grid is connected and has
// loops). Each edge is three Bergeron lines (one per phase, referenced to the
// common ground node). A fraction of the buses get a generator (EMF behind
// R_a + L'd); every other bus gets a wye resistive load.

#define ANKERL_NANOBENCH_IMPLEMENT
#include "nanobench.h"
#include <bits/stdc++.h>
namespace KLU {
namespace std {
using namespace ::std;
}
#include "SuiteSparse/KLU/Include/klu.h"
}; // namespace KLU

#include "mp-units/math.h"
#include "mp-units/systems/isq.h"
#include "mp-units/systems/si.h"

namespace New {

namespace std {
using namespace ::std;
}
namespace mp_units {
using namespace ::mp_units;
}
using namespace KLU;

#include "compute.cpp"

std::shared_ptr<Simulation> sim;
using clock = std::chrono::steady_clock;
std::chrono::time_point t1 = clock::now(), t2 = clock::now();

std::vector<std::unique_ptr<Line>> lines;
std::vector<std::unique_ptr<Resistor>> resistors;
std::vector<std::unique_ptr<Inductor>> inductors;
std::vector<std::unique_ptr<IdealGenerator>> generators;

void setup_test(int n_buses, int seed) {
  const double extra_edges = 0.5;  // extra lines per bus beyond the tree
  const double gen_fraction = 0.2; // fraction of buses with a generator

  std::mt19937 rng(seed);
  auto uniform = [&](double a, double b) {
    return std::uniform_real_distribution<double>(a, b)(rng);
  };
  auto seconds = [](clock::time_point a, clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };

  const Time dt = 50e-6 * unit::s;
  sim = std::make_shared<Simulation>(dt);
  const int gnd = sim->get_node();

  // Base values: 100 kV peak phase voltage, 100 MVA machines
  const Voltage Vp0 = 100e3 * unit::V;
  const Power S_base = 100e6 * unit::W;

  // Bus nodes
  std::vector<std::array<int, 3>> bus(n_buses);
  for (auto &b : bus)
    for (int &node : b)
      node = sim->get_node();

  // Components are RAII handles, so they have to stay alive

  // Random connected topology: bus i links to a random earlier bus, then extras
  std::set<std::pair<int, int>> edges;
  for (int i = 1; i < n_buses; i++)
    edges.insert({(int)uniform(0, i), i});
  const int n_extra = (int)(extra_edges * n_buses);
  for (int k = 0, tries = 0; k < n_extra && tries < 20 * n_extra + 100;
       tries++) {
    int a = (int)uniform(0, n_buses), b = (int)uniform(0, n_buses);
    if (a == b)
      continue;
    if (edges.insert({std::min(a, b), std::max(a, b)}).second)
      k++;
  }
  for (auto [a, b] : edges) {
    // 20 - 200 km of line; 1 mH/km, 10 nF/km
    Length len = uniform(20, 200) * 1e3 * unit::m;
    for (int p = 0; p < 3; p++)
      lines.push_back(std::make_unique<Line>(bus[a][p], bus[b][p], sim,
                                             1e-6 * unit::H / unit::m * 1.0,
                                             10e-12 * unit::F / unit::m, len));
  }

  // Generators on a random subset (at least one), loads on the others
  std::vector<int> order(n_buses);
  std::iota(order.begin(), order.end(), 0);
  std::shuffle(order.begin(), order.end(), rng);
  const int n_gen = std::max(1, (int)(gen_fraction * n_buses));
  const double load_per_bus_W =
      0.5 * n_gen * 100e6 / std::max(1, n_buses - n_gen); // 50% of capacity
  for (int k = 0; k < n_buses; k++) {
    const int i = order[k];
    if (k < n_gen) {
      GeneratorParams gp;
      gp.Vp0 = Vp0;
      gp.S_base = S_base;
      gp.P_set = 0.5;
      gp.is_slack = (k == 0);
      std::array<int, 3> emf;
      for (int &node : emf)
        node = sim->get_node();
      for (int p = 0; p < 3; p++) {
        // R_a = 0.45 ohm, L'd = 59 mH (about 0.003 pu and 0.15 pu)
        const int mid = sim->get_node();
        resistors.push_back(
            std::make_unique<Resistor>(emf[p], mid, sim, 0.45 * unit::ohm));
        inductors.push_back(
            std::make_unique<Inductor>(mid, bus[i][p], sim, 59e-3 * unit::H));
      }
      generators.push_back(std::make_unique<IdealGenerator>(
          gnd, emf[0], emf[1], emf[2], bus[i][0], bus[i][1], bus[i][2], sim,
          gp));
    } else {
      // wye load: P_phase = Vrms^2 / R with Vrms = Vp / sqrt 2
      const double P_phase = load_per_bus_W * uniform(0.5, 1.5) / 3;
      const double R = 0.5 * 100e3 * 100e3 / P_phase;
      for (int p = 0; p < 3; p++)
        resistors.push_back(
            std::make_unique<Resistor>(bus[i][p], gnd, sim, R * unit::ohm));
    }
  }

  std::printf("buses %d, edges %zu (%zu lines), generators %d, loads %d, "
              "nodes %d, dt %.0f us, seed %u\n",
              n_buses, edges.size(), lines.size(), (int)generators.size(),
              n_buses - (int)generators.size(), sim->size,
              dt.numerical_value_in(unit::s) * 1e6, seed);

  // initialize() uses dense linear algebra, so it only suits small networks;
  // otherwise (or if the load flow fails) the run starts from rest, which
  // costs the same per step.
  auto t0 = clock::now();
  if (sim->size > 1500) {
    std::printf(
        "initialize skipped (%d nodes; dense solve), starting at rest\n",
        sim->size);
  } else {
    try {
      sim->initialize();
    } catch (const std::exception &e) {
      std::printf("initialize() failed (%s), starting at rest\n", e.what());
    }
  }
  t1 = clock::now();
  std::printf("initialize (load flow): %.3f s\n", seconds(t0, t1));

  sim->step(); // first step builds and factorises the matrix
  t2 = clock::now();
  std::printf("first step (matrix build + KLU analyse/factor): %.3f s, "
              "%zu nonzeros\n",
              seconds(t1, t2), sim->Ai.size());
}
void end_test(int n_steps) {
  auto seconds = [](clock::time_point a, clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };
  auto t3 = clock::now();
  const double run = seconds(t2, t3);
  std::printf("%d steps: %.3f s, %.2f us/step, %.0f steps/s, %.2fx real time\n",
              n_steps, run, 1e6 * run / n_steps, n_steps / run,
              n_steps * sim->dt.numerical_value_in(unit::s) / run);

  // Sanity: the grid should stay near nominal if the steady state is right
  double fmin = 1e9, fmax = 0;
  for (auto &g : generators) {
    const double f = g->frequency().numerical_value_in(unit::Hz);
    fmin = std::min(fmin, f);
    fmax = std::max(fmax, f);
  }
  std::printf("generator frequency after run: %.4f - %.4f Hz\n", fmin, fmax);
  assert(std::isfinite(fmin) && std::isfinite(fmax));
} // namespace void setup_test(intn_buses,intseed)
} // namespace New

namespace Old {

namespace std {
using namespace ::std;
}
namespace mp_units {
using namespace ::mp_units;
}
using namespace KLU;

#include "compute_old.cpp"

std::shared_ptr<Simulation> sim;
using clock = std::chrono::steady_clock;
std::chrono::time_point t1 = clock::now(), t2 = clock::now();

std::vector<std::unique_ptr<Line>> lines;
std::vector<std::unique_ptr<Resistor>> resistors;
std::vector<std::unique_ptr<Inductor>> inductors;
std::vector<std::unique_ptr<IdealGenerator>> generators;

void setup_test(int n_buses, int seed) {
  const double extra_edges = 0.5;  // extra lines per bus beyond the tree
  const double gen_fraction = 0.2; // fraction of buses with a generator

  std::mt19937 rng(seed);
  auto uniform = [&](double a, double b) {
    return std::uniform_real_distribution<double>(a, b)(rng);
  };
  auto seconds = [](clock::time_point a, clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };

  const Time dt = 50e-6 * unit::s;
  sim = std::make_shared<Simulation>(dt);
  const int gnd = sim->get_node();

  // Base values: 100 kV peak phase voltage, 100 MVA machines
  const Voltage Vp0 = 100e3 * unit::V;
  const Power S_base = 100e6 * unit::W;

  // Bus nodes
  std::vector<std::array<int, 3>> bus(n_buses);
  for (auto &b : bus)
    for (int &node : b)
      node = sim->get_node();

  // Components are RAII handles, so they have to stay alive

  // Random connected topology: bus i links to a random earlier bus, then extras
  std::set<std::pair<int, int>> edges;
  for (int i = 1; i < n_buses; i++)
    edges.insert({(int)uniform(0, i), i});
  const int n_extra = (int)(extra_edges * n_buses);
  for (int k = 0, tries = 0; k < n_extra && tries < 20 * n_extra + 100;
       tries++) {
    int a = (int)uniform(0, n_buses), b = (int)uniform(0, n_buses);
    if (a == b)
      continue;
    if (edges.insert({std::min(a, b), std::max(a, b)}).second)
      k++;
  }
  for (auto [a, b] : edges) {
    // 20 - 200 km of line; 1 mH/km, 10 nF/km
    Length len = uniform(20, 200) * 1e3 * unit::m;
    for (int p = 0; p < 3; p++)
      lines.push_back(std::make_unique<Line>(bus[a][p], bus[b][p], sim,
                                             1e-6 * unit::H / unit::m * 1.0,
                                             10e-12 * unit::F / unit::m, len));
  }

  // Generators on a random subset (at least one), loads on the others
  std::vector<int> order(n_buses);
  std::iota(order.begin(), order.end(), 0);
  std::shuffle(order.begin(), order.end(), rng);
  const int n_gen = std::max(1, (int)(gen_fraction * n_buses));
  const double load_per_bus_W =
      0.5 * n_gen * 100e6 / std::max(1, n_buses - n_gen); // 50% of capacity
  for (int k = 0; k < n_buses; k++) {
    const int i = order[k];
    if (k < n_gen) {
      GeneratorParams gp;
      gp.Vp0 = Vp0;
      gp.S_base = S_base;
      gp.P_set = 0.5;
      gp.is_slack = (k == 0);
      std::array<int, 3> emf;
      for (int &node : emf)
        node = sim->get_node();
      for (int p = 0; p < 3; p++) {
        // R_a = 0.45 ohm, L'd = 59 mH (about 0.003 pu and 0.15 pu)
        const int mid = sim->get_node();
        resistors.push_back(
            std::make_unique<Resistor>(emf[p], mid, sim, 0.45 * unit::ohm));
        inductors.push_back(
            std::make_unique<Inductor>(mid, bus[i][p], sim, 59e-3 * unit::H));
      }
      generators.push_back(std::make_unique<IdealGenerator>(
          gnd, emf[0], emf[1], emf[2], bus[i][0], bus[i][1], bus[i][2], sim,
          gp));
    } else {
      // wye load: P_phase = Vrms^2 / R with Vrms = Vp / sqrt 2
      const double P_phase = load_per_bus_W * uniform(0.5, 1.5) / 3;
      const double R = 0.5 * 100e3 * 100e3 / P_phase;
      for (int p = 0; p < 3; p++)
        resistors.push_back(
            std::make_unique<Resistor>(bus[i][p], gnd, sim, R * unit::ohm));
    }
  }

  std::printf("buses %d, edges %zu (%zu lines), generators %d, loads %d, "
              "nodes %d, dt %.0f us, seed %u\n",
              n_buses, edges.size(), lines.size(), (int)generators.size(),
              n_buses - (int)generators.size(), sim->size,
              dt.numerical_value_in(unit::s) * 1e6, seed);

  // initialize() uses dense linear algebra, so it only suits small networks;
  // otherwise (or if the load flow fails) the run starts from rest, which
  // costs the same per step.
  auto t0 = clock::now();
  if (sim->size > 1500) {
    std::printf(
        "initialize skipped (%d nodes; dense solve), starting at rest\n",
        sim->size);
  } else {
    try {
      sim->initialize();
    } catch (const std::exception &e) {
      std::printf("initialize() failed (%s), starting at rest\n", e.what());
    }
  }
  t1 = clock::now();
  std::printf("initialize (load flow): %.3f s\n", seconds(t0, t1));

  sim->step(); // first step builds and factorises the matrix
  t2 = clock::now();
  std::printf("first step (matrix build + KLU analyse/factor): %.3f s, "
              "%zu nonzeros\n",
              seconds(t1, t2), sim->Ai.size());
}
void end_test(int n_steps) {
  auto seconds = [](clock::time_point a, clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };
  auto t3 = clock::now();
  const double run = seconds(t2, t3);
  std::printf("%d steps: %.3f s, %.2f us/step, %.0f steps/s, %.2fx real time\n",
              n_steps, run, 1e6 * run / n_steps, n_steps / run,
              n_steps * sim->dt.numerical_value_in(unit::s) / run);

  // Sanity: the grid should stay near nominal if the steady state is right
  double fmin = 1e9, fmax = 0;
  for (auto &g : generators) {
    const double f = g->frequency().numerical_value_in(unit::Hz);
    fmin = std::min(fmin, f);
    fmax = std::max(fmax, f);
  }
  std::printf("generator frequency after run: %.4f - %.4f Hz\n", fmin, fmax);
  assert(std::isfinite(fmin) && std::isfinite(fmax));
} // namespace void setup_test(intn_buses,intseed)
} // namespace Old

int main(int argc, char **argv) {
  const int n_buses = argc > 1 ? std::atoi(argv[1]) : 50;
  const int n_steps = argc > 2 ? std::atoi(argv[2]) : 20000;
  const unsigned seed = argc > 3 ? std::atoi(argv[3]) : 1;

  New::setup_test(n_buses, seed);
  Old::setup_test(n_buses, seed);

  auto bench =
      ankerl::nanobench::Bench().relative(true).warmup(100).epochs(n_steps);

  bench.compare(
      "New", [&]() { New::sim->step(); }, "Old", [&]() { Old::sim->step(); });
  New::end_test(n_steps);
  Old::end_test(n_steps);
}
