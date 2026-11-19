// Python bindings
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "compute.cpp"

namespace py = pybind11;

// Python sees plain numbers in SI units (V, A, S, W/VA, s, Hz, rad, 1/s);
// quantities are converted at this boundary.
#define QUANTITY_RW(Class, member, U)                                        \
  def_property(                                                              \
      #member, [](const Class &o) { return o.member.numerical_value_in(U); }, \
      [](Class &o, double v) { o.member = v * U; })
#define QUANTITY_RO(Class, member, U)                                        \
  def_property_readonly(                                                     \
      #member, [](const Class &o) { return o.member.numerical_value_in(U); })

PYBIND11_MODULE(grid, m)
{
  m.doc() = "Bindings for simulation"; // optional module docstring

  py::class_<Simulation, std::shared_ptr<Simulation>>(m, "Simulation")
      .def(py::init([](double dt, int initial_alloc) { return std::make_shared<Simulation>(dt * unit::s, initial_alloc); }),
           py::arg("dt") = 1e-3, py::arg("initial_alloc") = 10)
      .def("get_node", &Simulation::get_node)
      .def("build_matrix", &Simulation::build_matrix)
      .def("step", &Simulation::step)
      .def("initialize", &Simulation::initialize, py::arg("max_iter") = 50, py::arg("tol") = 1e-9)
      .def_property_readonly("V",
                             [](const Simulation &s) {
                               std::vector<double> v;
                               for (auto &x : s.V)
                                 v.push_back(x.numerical_value_in(unit::V));
                               return v;
                             })
      .def_readonly("size", &Simulation::size)
      .QUANTITY_RO(Simulation, dt, unit::s);

  py::class_<Resistor, std::shared_ptr<Resistor>>(m, "Resistor")
      .def(py::init([](int a, int b, std::shared_ptr<Simulation> sim, double RG, bool is_G) {
             return is_G ? std::make_shared<Resistor>(a, b, sim, RG * unit::S) : std::make_shared<Resistor>(a, b, sim, RG * unit::ohm);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("RG"), py::arg("is_G") = false)
      .QUANTITY_RO(Resistor, R, unit::ohm)
      .QUANTITY_RO(Resistor, G, unit::S);

  py::class_<Battery, std::shared_ptr<Battery>>(m, "Battery")
      .def(py::init([](int a, int b, std::shared_ptr<Simulation> sim, double V, double G) { return std::make_shared<Battery>(a, b, sim, V * unit::V, G * unit::S); }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("V"), py::arg("G") = INF.numerical_value_in(unit::S))
      .QUANTITY_RO(Battery, V, unit::V)
      .QUANTITY_RO(Battery, G, unit::S);

  py::class_<Capacitor, std::shared_ptr<Capacitor>>(m, "Capacitor")
      .def(py::init([](int a, int b, std::shared_ptr<Simulation> sim, double C) { return std::make_shared<Capacitor>(a, b, sim, C * unit::F); }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("C"))
      .QUANTITY_RO(Capacitor, C, unit::F)
      .QUANTITY_RO(Capacitor, G, unit::S);

  py::class_<Inductor, std::shared_ptr<Inductor>>(m, "Inductor")
      .def(py::init([](int a, int b, std::shared_ptr<Simulation> sim, double L) { return std::make_shared<Inductor>(a, b, sim, L * unit::H); }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("L"))
      .QUANTITY_RO(Inductor, L, unit::H)
      .QUANTITY_RO(Inductor, G, unit::S);

  py::class_<Line, std::shared_ptr<Line>>(m, "Line")
      .def(py::init([](int a, int b, std::shared_ptr<Simulation> sim, double L_per_len, double C_per_len, double length) {
             return std::make_shared<Line>(a, b, sim, L_per_len * unit::H / unit::m, C_per_len * unit::F / unit::m, length * unit::m);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("L_per_len"), py::arg("C_per_len"), py::arg("length"))
      .QUANTITY_RO(Line, Z0, unit::ohm)
      .QUANTITY_RO(Line, G, unit::S)
      .QUANTITY_RO(Line, tau, unit::s)
      .def_readonly("delay", &Line::delay)
      .QUANTITY_RO(Line, delay_s, unit::s);

  py::class_<Coupled, std::shared_ptr<Coupled>>(m, "Coupled")
      .def(py::init([](int a, int b, int c, int d, std::shared_ptr<Simulation> sim, double L1, double L2, double M_or_k, bool is_k) {
             return is_k ? std::make_shared<Coupled>(a, b, c, d, sim, L1 * unit::H, L2 * unit::H, M_or_k)
                         : std::make_shared<Coupled>(a, b, c, d, sim, L1 * unit::H, L2 * unit::H, M_or_k * unit::H);
           }),
           py::arg("node_A"), py::arg("node_B"), py::arg("node_C"), py::arg("node_D"), py::arg("simulation"),
           py::arg("L1"), py::arg("L2"), py::arg("M_or_k"), py::arg("is_k") = false)
      .QUANTITY_RO(Coupled, L1, unit::H)
      .QUANTITY_RO(Coupled, L2, unit::H)
      .QUANTITY_RO(Coupled, M, unit::H)
      .def_readonly("k", &Coupled::k);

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

  py::class_<IdealGenerator, std::shared_ptr<IdealGenerator>>(m, "IdealGenerator")
      .def(py::init<int, int, int, int, int, int, int, std::shared_ptr<Simulation>, const GeneratorParams &, const SteamTurbineParams &>(),
           py::arg("node_GND"), py::arg("node_A"), py::arg("node_B"), py::arg("node_C"),
           py::arg("node_mon_A"), py::arg("node_mon_B"), py::arg("node_mon_C"), py::arg("simulation"),
           py::arg("params") = GeneratorParams(), py::arg("turbine") = SteamTurbineParams())
      .def_readonly("node_MNA_A", &IdealGenerator::node_MNA_A)
      .def_readonly("node_MNA_B", &IdealGenerator::node_MNA_B)
      .def_readonly("node_MNA_C", &IdealGenerator::node_MNA_C)
      .def_property_readonly("omega", &IdealGenerator::omega)
      .def_property_readonly("frequency", [](const IdealGenerator &g) { return g.frequency().numerical_value_in(unit::Hz); })
      .def_property_readonly("theta", [](const IdealGenerator &g) { return g.theta().numerical_value_in(unit::rad); })
      .def_property_readonly("P_e", &IdealGenerator::P_e)
      .def_property_readonly("P_m", &IdealGenerator::P_m)
      .def_property_readonly("Vp", &IdealGenerator::Vp)
      .def_property_readonly("V_terminal", &IdealGenerator::V_terminal)
      .def_property_readonly("AVR_I", &IdealGenerator::AVR_I)
      .def("current", [](const IdealGenerator &g, int phase) { return g.current(phase).numerical_value_in(unit::A); }, py::arg("phase"))
      .def_property("V_ref", &IdealGenerator::get_V_ref, &IdealGenerator::set_V_ref)
      .def_property("P_ref", &IdealGenerator::get_P_ref, &IdealGenerator::set_P_ref)
      .def_property("V_min", &IdealGenerator::get_V_min, &IdealGenerator::set_V_min)
      .def_property("V_max", &IdealGenerator::get_V_max, &IdealGenerator::set_V_max);
}
