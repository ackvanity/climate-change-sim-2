// Performance test: a random three-phase network of generators, transmission
// lines and resistive loads.
//
// Build + run (KLU objects come from build_sparse_suite.sh -> build/*.o):
//   ./build_sparse_suite.sh   # once, to compile the KLU objects
//   ./build_script.sh performance_test && ./build/performance_test [buses]
//   [steps] [seed]
//
// Topology: `buses` three-phase buses (3 nodes each) joined by a random
// spanning tree plus extra random lines (so the grid is connected and has
// loops). Each edge is three Bergeron lines (one per phase, referenced to the
// common ground node). A fraction of the buses get a generator (EMF behind
// R_a + L'd); every other bus gets a wye resistive load.
#include "components_base.h"
#include "components_grid.h"

// Keeps every generator at whatever target it already has
struct HoldPolicy : Policy {
  Power _get_power_setpoint(std::shared_ptr<Bank>, Supplier *supplier) override {
    return supplier->get_power_target();
  }
};

int main(int argc, char **argv) {
  const int n_buses = argc > 1 ? std::atoi(argv[1]) : 50;
  const int n_steps = argc > 2 ? std::atoi(argv[2]) : 20000;
  const unsigned seed = argc > 3 ? std::atoi(argv[3]) : 1;
  const double extra_edges = 0.5;  // extra lines per bus beyond the tree
  const double gen_fraction = 0.2; // fraction of buses with a generator

  std::mt19937 rng(seed);
  auto uniform = [&](double a, double b) {
    return std::uniform_real_distribution<double>(a, b)(rng);
  };
  using clock = std::chrono::steady_clock;
  auto seconds = [](clock::time_point a, clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
  };

  const Time dt = 50e-6 * unit::s;
  Simulation sim(dt);
  const int gnd = sim.get_node();

  // Base values: 100 kV peak phase voltage, 100 MVA machines
  const Voltage Vp0 = 100e3 * unit::V;
  const Power S_base = 100e6 * unit::W;

  auto t_build0 = clock::now();

  // Bus nodes
  std::vector<std::array<int, 3>> bus(n_buses);
  for (auto &b : bus)
    for (int &node : b)
      node = sim.get_node();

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
      sim.group<Line>().insert(bus[a][p], bus[b][p],
                               1e-6 * unit::H / unit::m,
                               10e-12 * unit::F / unit::m, len);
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
        node = sim.get_node();
      for (int p = 0; p < 3; p++) {
        // R_a = 0.45 ohm, L'd = 59 mH (about 0.003 pu and 0.15 pu)
        const int mid = sim.get_node();
        sim.group<Resistor>().insert(emf[p], mid, 1 / (0.45 * unit::ohm));
        sim.group<Inductor>().insert(mid, bus[i][p], 59e-3 * unit::H);
      }
      sim.group<IdealGenerator>().insert(
          gnd, emf[0], emf[1], emf[2], bus[i][0], bus[i][1], bus[i][2], gp,
          std::make_unique<SteamTurbine>(SteamTurbineParams{}),
          std::make_shared<Bank>(1e18 * unit::J, 5e17 * unit::J),
          std::make_unique<HoldPolicy>());
    } else {
      // wye load: P_phase = Vrms^2 / R with Vrms = Vp / sqrt 2
      const double P_phase = load_per_bus_W * uniform(0.5, 1.5) / 3;
      const double R = 0.5 * 100e3 * 100e3 / P_phase;
      for (int p = 0; p < 3; p++)
        sim.group<Resistor>().insert(bus[i][p], gnd, 1 / (R * unit::ohm));
    }
  }
  auto t_build1 = clock::now();

  auto &generators = sim.group<IdealGenerator>().components;
  std::printf("buses %d, edges %zu (%zu lines), generators %d, loads %d, "
              "nodes %zu, dt %.0f us, seed %u\n",
              n_buses, edges.size(), sim.group<Line>().components.size(),
              (int)generators.size(), n_buses - (int)generators.size(),
              sim.V.size(), dt.numerical_value_in(unit::s) * 1e6, seed);
  std::printf("network build (inserts): %.3f s\n",
              seconds(t_build0, t_build1));

  // No initialize(): the run starts from rest, which costs the same per step
  sim.build_matrix(); // stamps, sort, KLU analyse + factor
  auto t_matrix = clock::now();
  std::printf("matrix build (stamp + sort + KLU analyse/factor): %.3f s\n",
              seconds(t_build1, t_matrix));

  sim.step();
  auto t2 = clock::now();
  std::printf("first step: %.3f ms\n", 1e3 * seconds(t_matrix, t2));

  for (int i = 1; i < n_steps; i++)
    sim.step();
  auto t3 = clock::now();
  const double run = seconds(t2, t3);
  std::printf("%d steps: %.3f s, %.2f us/step, %.0f steps/s, %.2fx real time\n",
              n_steps, run, 1e6 * run / n_steps, n_steps / run,
              n_steps * dt.numerical_value_in(unit::s) / run);

  // Sanity: the run should stay finite
  double fmin = 1e9, fmax = 0;
  for (auto &g : generators) {
    const double f = g.frequency().numerical_value_in(unit::Hz);
    fmin = std::min(fmin, f);
    fmax = std::max(fmax, f);
  }
  std::printf("generator frequency after run: %.4f - %.4f Hz\n", fmin, fmax);
  return std::isfinite(fmin) && std::isfinite(fmax) ? 0 : 2;
}
