// Python bindings
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include "compute.cpp"

namespace py = pybind11;

PYBIND11_MODULE(grid, m)
{
  m.doc() = "Bindings for simulation"; // optional module docstring

  py::class_<Simulation, std::shared_ptr<Simulation>>(m, "Simulation")
      .def(py::init<double, int>(), py::arg("dt") = 1e-3, py::arg("initial_alloc") = 10)
      .def("get_node", &Simulation::get_node)
      .def("build_matrix", &Simulation::build_matrix)
      .def("step", &Simulation::step)
      .def("initialize", &Simulation::initialize, py::arg("max_iter") = 50, py::arg("tol") = 1e-9)
      .def_readonly("V", &Simulation::V)
      .def_readonly("size", &Simulation::size)
      .def_readonly("dt", &Simulation::dt);

  py::class_<Resistor, std::shared_ptr<Resistor>>(m, "Resistor")
      .def(py::init<int, int, std::shared_ptr<Simulation>, double, bool>(), py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("RG"), py::arg("is_G") = false)
      .def_readonly("R", &Resistor::R)
      .def_readonly("G", &Resistor::G);

  py::class_<Battery, std::shared_ptr<Battery>>(m, "Battery")
      .def(py::init<int, int, std::shared_ptr<Simulation>, double, double>(), py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("V"), py::arg("G") = INF)
      .def_readonly("V", &Battery::V)
      .def_readonly("G", &Battery::G);

  py::class_<Capacitor, std::shared_ptr<Capacitor>>(m, "Capacitor")
      .def(py::init<int, int, std::shared_ptr<Simulation>, double>(), py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("C"))
      .def_readonly("C", &Capacitor::C)
      .def_readonly("G", &Capacitor::G);

  py::class_<Inductor, std::shared_ptr<Inductor>>(m, "Inductor")
      .def(py::init<int, int, std::shared_ptr<Simulation>, double>(), py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("L"))
      .def_readonly("L", &Inductor::L)
      .def_readonly("G", &Inductor::G);

  py::class_<Line, std::shared_ptr<Line>>(m, "Line")
      .def(py::init<int, int, std::shared_ptr<Simulation>, double, double, double>(), py::arg("node_A"), py::arg("node_B"), py::arg("simulation"), py::arg("L_per_len"), py::arg("C_per_len"), py::arg("length"))
      .def_readonly("Z0", &Line::Z0)
      .def_readonly("G", &Line::G)
      .def_readonly("tau", &Line::tau)
      .def_readonly("delay", &Line::delay)
      .def_readonly("delay_s", &Line::delay_s);

  py::class_<Coupled, std::shared_ptr<Coupled>>(m, "Coupled")
      .def(py::init<int, int, int, int, std::shared_ptr<Simulation>, double, double, double, bool>(),
           py::arg("node_A"), py::arg("node_B"), py::arg("node_C"), py::arg("node_D"), py::arg("simulation"),
           py::arg("L1"), py::arg("L2"), py::arg("M_or_k"), py::arg("is_k") = false)
      .def_readonly("L1", &Coupled::L1)
      .def_readonly("L2", &Coupled::L2)
      .def_readonly("M", &Coupled::M)
      .def_readonly("k", &Coupled::k);

  py::class_<GeneratorParams>(m, "GeneratorParams")
      .def(py::init<>())
      .def_readwrite("Vp0", &GeneratorParams::Vp0)
      .def_readwrite("S_base", &GeneratorParams::S_base)
      .def_readwrite("H", &GeneratorParams::H)
      .def_readwrite("D", &GeneratorParams::D)
      .def_readwrite("f0", &GeneratorParams::f0)
      .def_readwrite("T_R", &GeneratorParams::T_R)
      .def_readwrite("T_A", &GeneratorParams::T_A)
      .def_readwrite("K_A", &GeneratorParams::K_A)
      .def_readwrite("K_I", &GeneratorParams::K_I)
      .def_readwrite("AVR_I_T", &GeneratorParams::AVR_I_T)
      .def_readwrite("AVR_loop_period", &GeneratorParams::AVR_loop_period)
      .def_readwrite("V_ref", &GeneratorParams::V_ref)
      .def_readwrite("P_set", &GeneratorParams::P_set)
      .def_readwrite("is_slack", &GeneratorParams::is_slack);

  py::class_<SteamTurbineParams>(m, "SteamTurbineParams")
      .def(py::init<>())
      .def_readwrite("T_g", &SteamTurbineParams::T_g)
      .def_readwrite("T_t", &SteamTurbineParams::T_t)
      .def_readwrite("R_droop", &SteamTurbineParams::R_droop)
      .def_readwrite("r_open", &SteamTurbineParams::r_open)
      .def_readwrite("r_close", &SteamTurbineParams::r_close)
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
      .def_property_readonly("frequency", &IdealGenerator::frequency)
      .def_property_readonly("theta", &IdealGenerator::theta)
      .def_property_readonly("P_e", &IdealGenerator::P_e)
      .def_property_readonly("P_m", &IdealGenerator::P_m)
      .def_property_readonly("Vp", &IdealGenerator::Vp)
      .def_property_readonly("V_terminal", &IdealGenerator::V_terminal)
      .def("current", &IdealGenerator::current, py::arg("phase"))
      .def_property("V_ref", &IdealGenerator::get_V_ref, &IdealGenerator::set_V_ref)
      .def_property("P_ref", &IdealGenerator::get_P_ref, &IdealGenerator::set_P_ref);
}
