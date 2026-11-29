// Python bindings
//
// Components are created through `Simulation::group<C>().insert(...)`; the
// Python object is a `Handle<C>` (emt.h: simulation + id) that removes the
// component from its group when it is garbage collected, and keeps the
// simulation alive while it exists. Not bound yet: Simulation::initialize (not ported to the
// Group structure), FollowingInverter, Breaker, BreakerThreePhase.
#include "components_base.h"
#include "components_grid.h"
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

namespace py = pybind11;

// Python sees plain numbers in SI units (V, A, S, W/VA, s, Hz, rad, 1/s);
// quantities are converted at this boundary.
#define QUANTITY_RW(Class, member, U)                                          \
  def_property(                                                                \
      #member, [](const Class &o) { return o.member.numerical_value_in(U); },  \
      [](Class &o, double v) { o.member = v * U; })
#define QUANTITY_RO(Class, member, U)                                          \
  def_property_readonly(                                                       \
      #member, [](const Class &o) { return o.member.numerical_value_in(U); })

// Keeps every supplier at the target it already has
struct HoldPolicy : Policy {
  Power _get_power_setpoint(std::shared_ptr<Bank>, Supplier *supplier) override {
    return supplier->get_power_target();
  }
};

// The component behind a Handle (emt.h): the Python object keeps the
// Simulation alive (keep_alive) and removes the component when it dies.
template <class C> static C &component(const Handle<C> &h) {
  return h.simulation->template group<C>().get(h.id);
}

// Seconds of one step, as a plain number
static double dt_s(const Simulation &s) {
  return s.dt.numerical_value_in(unit::s);
}

PYBIND11_MODULE(grid, m) {
  m.doc() = "Bindings for simulation"; // optional module docstring

  py::class_<Simulation>(m, "Simulation")
      .def(py::init([](double dt, int initial_alloc) {
             return std::make_unique<Simulation>(dt * unit::s, initial_alloc);
           }),
           py::arg("dt") = 1e-3, py::arg("initial_alloc") = 10)
      .def("get_node", &Simulation::get_node)
      .def("build_matrix", &Simulation::build_matrix)
      .def("step", &Simulation::step)
      .def_property_readonly("V",
                             [](const Simulation &s) {
                               std::vector<double> v;
                               v.reserve(s.V.size());
                               for (auto &x : s.V)
                                 v.push_back(x.numerical_value_in(unit::V));
                               return v;
                             })
      .def_property_readonly("size",
                             [](const Simulation &s) { return s.V.size(); })
      .QUANTITY_RO(Simulation, dt, unit::s);

  py::class_<Bank, std::shared_ptr<Bank>>(m, "Bank")
      .def(py::init([](double maximum, double stored) {
             return std::make_shared<Bank>(maximum * unit::J, stored * unit::J);
           }),
           py::arg("maximum"), py::arg("stored") = 0.0)
      .def_property_readonly(
          "stored", [](Bank &b) { return b.get_stored().numerical_value_in(unit::J); })
      .def_property_readonly("maximum", [](Bank &b) {
        return b.get_maximum().numerical_value_in(unit::J);
      });

  using HResistor = Handle<Resistor>;
  py::class_<HResistor>(m, "Resistor")
      .def(py::init([](int a, int b, Simulation &sim, double RG, bool is_G) {
             return std::make_unique<HResistor>(
                 &sim, a, b,
                 is_G ? Conductance(RG * unit::S) : Conductance(1 / (RG * unit::ohm)));
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"),
           py::arg("RG"), py::arg("is_G") = false, py::keep_alive<1, 4>())
      .def_property_readonly(
          "R",
          [](const HResistor &h) {
            return 1 / component(h).G.numerical_value_in(unit::S);
          })
      .def_property_readonly("G", [](const HResistor &h) {
        return component(h).G.numerical_value_in(unit::S);
      });

  using HBattery = Handle<Battery>;
  py::class_<HBattery>(m, "Battery")
      .def(py::init([](int a, int b, Simulation &sim, double V) {
             return std::make_unique<HBattery>(&sim, a, b, V * unit::V);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"),
           py::arg("V"), py::keep_alive<1, 4>())
      .def_property_readonly("V", [](const HBattery &h) {
        return component(h).V.numerical_value_in(unit::V);
      });

  using HCapacitor = Handle<Capacitor>;
  py::class_<HCapacitor>(m, "Capacitor")
      .def(py::init([](int a, int b, Simulation &sim, double C) {
             return std::make_unique<HCapacitor>(&sim, a, b, C * unit::F);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"),
           py::arg("C"), py::keep_alive<1, 4>())
      .def_property_readonly(
          "C",
          [](const HCapacitor &h) { // G = 2C / dt
            return component(h).G.numerical_value_in(unit::S) *
                   dt_s(*h.simulation) / 2;
          })
      .def_property_readonly("G", [](const HCapacitor &h) {
        return component(h).G.numerical_value_in(unit::S);
      });

  using HInductor = Handle<Inductor>;
  py::class_<HInductor>(m, "Inductor")
      .def(py::init([](int a, int b, Simulation &sim, double L) {
             return std::make_unique<HInductor>(&sim, a, b, L * unit::H);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"),
           py::arg("L"), py::keep_alive<1, 4>())
      .def_property_readonly(
          "L",
          [](const HInductor &h) { // G = dt / (2L)
            return dt_s(*h.simulation) /
                   (2 * component(h).G.numerical_value_in(unit::S));
          })
      .def_property_readonly("G", [](const HInductor &h) {
        return component(h).G.numerical_value_in(unit::S);
      });

  using HLine = Handle<Line>;
  py::class_<HLine>(m, "Line")
      .def(py::init([](int a, int b, Simulation &sim, double L_per_len,
                       double C_per_len, double length) {
             return std::make_unique<HLine>(&sim, a, b,
                                            L_per_len * unit::H / unit::m,
                                            C_per_len * unit::F / unit::m,
                                            length * unit::m);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"),
           py::arg("L_per_len"), py::arg("C_per_len"), py::arg("length"),
           py::keep_alive<1, 4>())
      .def_property_readonly(
          "Z0",
          [](const HLine &h) {
            return 1 / component(h).common.G.numerical_value_in(unit::S);
          })
      .def_property_readonly(
          "G",
          [](const HLine &h) { return component(h).common.G.numerical_value_in(unit::S); })
      .def_property_readonly(
          "tau",
          [](const HLine &h) { return component(h).tau.numerical_value_in(unit::s); })
      .def_property_readonly("delay",
                             [](const HLine &h) { return component(h).common.delay; })
      .def_property_readonly("delay_s", [](const HLine &h) {
        return component(h).common.delay * dt_s(*h.simulation);
      });

  using HCoupled = Handle<Coupled>;
  py::class_<HCoupled>(m, "Coupled")
      .def(py::init([](int a, int b, int c, int d, Simulation &sim, double L1,
                       double L2, double M_or_k, bool is_k) {
             return is_k ? std::make_unique<HCoupled>(
                               &sim, a, b, c, d, L1 * unit::H, L2 * unit::H,
                               M_or_k)
                         : std::make_unique<HCoupled>(
                               &sim, a, b, c, d, L1 * unit::H, L2 * unit::H,
                               M_or_k * unit::H);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("node_C"),
           py::arg("node_D"), py::arg("simulation"), py::arg("L1"),
           py::arg("L2"), py::arg("M_or_k"), py::arg("is_k") = false,
           py::keep_alive<1, 6>())
      .def_property_readonly(
          "L1",
          [](const HCoupled &h) { return component(h).L1.numerical_value_in(unit::H); })
      .def_property_readonly(
          "L2",
          [](const HCoupled &h) { return component(h).L2.numerical_value_in(unit::H); })
      .def_property_readonly(
          "M",
          [](const HCoupled &h) { return component(h).M.numerical_value_in(unit::H); })
      .def_property_readonly("k", [](const HCoupled &h) { return component(h).k; });

  py::class_<GeneratorParams>(m, "GeneratorParams")
      .def(py::init<>())
      .QUANTITY_RW(GeneratorParams, Vp0, unit::V)
      .QUANTITY_RW(GeneratorParams, S_base, unit::W)
      .QUANTITY_RW(GeneratorParams, H, unit::s)
      .def_readwrite("D", &GeneratorParams::D)
      .QUANTITY_RW(GeneratorParams, f0, unit::Hz)
      .QUANTITY_RW(GeneratorParams, T_R, unit::s)
      .QUANTITY_RW(GeneratorParams, T_A, unit::s)
      .def_readwrite("K_A", &GeneratorParams::K_A)
      .def_readwrite("K_I", &GeneratorParams::K_I)
      .QUANTITY_RW(GeneratorParams, AVR_I_T, unit::s)
      .def_readwrite("V_min", &GeneratorParams::V_min)
      .def_readwrite("V_max", &GeneratorParams::V_max)
      .def_readwrite("AVR_loop_period", &GeneratorParams::AVR_loop_period)
      .def_readwrite("V_ref", &GeneratorParams::V_ref)
      .def_readwrite("P_set", &GeneratorParams::P_set)
      .def_readwrite("is_slack", &GeneratorParams::is_slack);

  py::class_<SteamTurbineParams>(m, "SteamTurbineParams")
      .def(py::init<>())
      .QUANTITY_RW(SteamTurbineParams, T_g, unit::s)
      .QUANTITY_RW(SteamTurbineParams, T_t, unit::s)
      .def_readwrite("R_droop", &SteamTurbineParams::R_droop)
      .QUANTITY_RW(SteamTurbineParams, r_open, one / unit::s)
      .QUANTITY_RW(SteamTurbineParams, r_close, one / unit::s)
      .def_readwrite("min_P", &SteamTurbineParams::min_P)
      .def_readwrite("max_P", &SteamTurbineParams::max_P);

  // The generator's fuel store. Without a bank of its own it gets one that
  // never runs out; its policy keeps the power target it has
  using HGenerator = Handle<IdealGenerator>;
  py::class_<HGenerator>(m, "IdealGenerator")
      .def(py::init([](int GND, int A, int B, int C, int mon_A, int mon_B,
                       int mon_C, Simulation &sim, const GeneratorParams &p,
                       const SteamTurbineParams &t,
                       std::shared_ptr<Bank> bank) {
             if (!bank)
               bank = std::make_shared<Bank>(1e18 * unit::J, 5e17 * unit::J);
             return std::make_unique<HGenerator>(
                 &sim, GND, A, B, C, mon_A, mon_B, mon_C, p,
                 std::make_unique<SteamTurbine>(t), bank,
                 std::make_unique<HoldPolicy>());
           }),
           py::arg("node_GND"), py::arg("node_A"), py::arg("node_B"),
           py::arg("node_C"), py::arg("node_mon_A"), py::arg("node_mon_B"),
           py::arg("node_mon_C"), py::arg("simulation"),
           py::arg("params") = GeneratorParams(),
           py::arg("turbine") = SteamTurbineParams(),
           py::arg("bank") = std::shared_ptr<Bank>(), py::keep_alive<1, 9>())
      .def_property_readonly("node_MNA_A", [](const HGenerator &h) { return component(h).node_MNA_A; })
      .def_property_readonly("node_MNA_B", [](const HGenerator &h) { return component(h).node_MNA_B; })
      .def_property_readonly("node_MNA_C", [](const HGenerator &h) { return component(h).node_MNA_C; })
      .def_property_readonly("omega", [](const HGenerator &h) { return pu(component(h).omega); })
      .def_property_readonly("frequency", [](const HGenerator &h) { return component(h).frequency().numerical_value_in(unit::Hz); })
      .def_property_readonly("theta", [](const HGenerator &h) { return component(h).theta.numerical_value_in(unit::rad); })
      .def_property_readonly("P_e", [](const HGenerator &h) { return component(h).P_e(*h.simulation); })
      .def_property_readonly("P_m", [](const HGenerator &h) { return component(h).P_m(); })
      .def_property_readonly("Vp", [](const HGenerator &h) { return pu(component(h).Vp); })
      .def_property_readonly("V_terminal", [](const HGenerator &h) { return pu(component(h).Vp_mon); })
      .def_property_readonly("AVR_I", [](const HGenerator &h) { return component(h).AVR_I(); })
      .def("current", [](const HGenerator &h, int phase) { return component(h).current(*h.simulation, phase).numerical_value_in(unit::A); }, py::arg("phase"))
      .def_property("V_ref", [](const HGenerator &h) { return component(h).get_V_ref(); }, [](HGenerator &h, double v) { component(h).set_V_ref(v); })
      .def_property("P_ref", [](const HGenerator &h) { return component(h).get_P_ref(); }, [](HGenerator &h, double v) { component(h).set_P_ref(v); })
      .def_property("V_min", [](const HGenerator &h) { return component(h).get_V_min(); }, [](HGenerator &h, double v) { component(h).set_V_min(v); })
      .def_property("V_max", [](const HGenerator &h) { return component(h).get_V_max(); }, [](HGenerator &h, double v) { component(h).set_V_max(v); });
}
