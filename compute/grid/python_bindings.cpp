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
}
