// Builds the states the tour loads (native build only, included by grid_wasm.cpp under GRID_NATIVE):
//   ./grid_native --scenario <name> <file>
// Each starts from the demo, settled, and changes it through the same calls the page uses (gr_edit, gr_set), so the
// saved state replays in the browser. Regenerate all with interface/grid/make_scenarios.sh after changing the demo,
// the properties or the engine's fields.
#pragma once

#include <stdexcept>
#include <string>

namespace scenario {

inline int element(const std::string &name) {
  for (int i = 0; i < (int)elements.size(); i++)
    if (elements[i].name == name)
      return i;
  throw std::runtime_error("scenario: no element " + name);
}

inline int prop(int e, const std::string &key) {
  for (int j = 0; j < (int)elements[e].props.size(); j++)
    if (elements[e].props[j].key == key)
      return j;
  throw std::runtime_error("scenario: no property " + elements[e].name + "." + key);
}

inline double get(const std::string &name, const std::string &key) {
  const int e = element(name);
  return elements[e].props[prop(e, key)].get();
}

inline void set(const std::string &name, const std::string &key, double value) {
  const int e = element(name);
  if (gr_set(e, prop(e, key), value) < 0)
    throw std::runtime_error("scenario: " + std::string(gr_error()));
}

// Adds a component through gr_edit and names it
inline int add(json op, const std::string &name) {
  const int i = gr_edit(op.dump().c_str());
  if (i < 0)
    throw std::runtime_error("scenario: " + std::string(gr_error()));
  const json rename = {{"op", "rename"}, {"element", i}, {"name", name}};
  if (gr_edit(rename.dump().c_str()) < 0)
    throw std::runtime_error("scenario: " + std::string(gr_error()));
  return i;
}

inline int bus(const std::string &name) { return elements[element(name)].buses.at(0); }

inline void run(double seconds) {
  const int status = gr_step((int)std::lround(seconds / DT));
  if (status != 0)
    throw std::runtime_error("scenario: step status " + std::to_string(status) + " " + gr_error());
}

inline void loads_relays(bool on) {
  for (auto &e : elements)
    if (e.kind == "load")
      set(e.name, "prot_on", on ? 1 : 0);
}

// The demo plus an east substation with an oil-fired plant and a factory; the loads have no shedding relays. Three
// plants share 280 MW; the oil plant's protection is the most sensitive.
inline void large() {
  add({{"op", "bus"}, {"x", 880}, {"y", 470}}, "East substation");
  add({{"op", "line"}, {"from", bus("City substation")}, {"to", bus("East substation")}}, "Line 3 (east)");
  run(1);
  add({{"op", "generator"}, {"bus", bus("East substation")}}, "Oil plant");
  add({{"op", "res_load"}, {"bus", bus("East substation")}}, "Factory");
  set("City: heating and lighting", "P_nominal", 150);
  set("Factory", "P_nominal", 60);
  set("Coal plant", "P_set", 110);
  set("Gas plant", "P_set", 70);
  set("Oil plant", "P_set", 55);
  set("Oil plant", "f_min", 59);
  loads_relays(false);
  run(20);
}

// The demo with two solar farms delivering 80 MW of its 150 MW; the loads have no shedding relays
inline void solar() {
  add({{"op", "solar"}, {"bus", bus("City substation")}}, "City solar farm");
  add({{"op", "solar"}, {"bus", bus("North substation")}}, "North solar farm");
  for (const char *farm : {"City solar farm", "North solar farm"}) {
    set(farm, "area", 0.2); // 40 MW at 1000 W/m2 and 20%
    set(farm, "state", 1);  // injecting (hold-charge policy: what the panels collect)
  }
  set("City: heating and lighting", "P_nominal", 120);
  set("Coal plant", "P_set", 60);
  set("Gas plant", "P_set", 10);
  loads_relays(false);
  run(20);
}

// A sunny morning: a large solar park and a battery at the city; the day lasts two minutes
inline void storage() {
  add({{"op", "solar"}, {"bus", bus("Gas plant bus")}}, "Solar park");
  add({{"op", "battery"}, {"bus", bus("City substation")}}, "City battery");
  set("Solar park", "S", 150);
  set("Solar park", "area", 0.6); // 120 MW at noon
  set("Solar park", "state", 1);
  set("City battery", "S", 100);
  // energies are scaled down with the two-minute day: 2 MWh fills noticeably in an hour of it
  set("City battery", "capacity", 2);
  set("City battery", "charge", 20);
  set("City battery", "state", 2); // pulling: charging from the solar surplus
  set("City battery", "P_set", -50);
  set("Sunlight", "mode", 1);
  set("Sunlight", "day_s", 120);
  set("Sunlight", "hour", 9);
  set("Coal plant", "P_set", 30);
  set("Gas plant", "P_set", 20);
  run(10);
}

inline bool build(const std::string &name) {
  if (gr_create())
    throw std::runtime_error(gr_error());
  run(15);
  if (name == "settled") {
  } else if (name == "large") {
    large();
  } else if (name == "blackout") {
    large();
    set("Coal plant", "connected", 0);
    run(30);
  } else if (name == "solar") {
    solar();
  } else if (name == "solar_blackout") {
    solar();
    set("Coal plant", "connected", 0);
    run(30);
  } else if (name == "storage") {
    storage();
  } else {
    return false;
  }
  return true;
}

} // namespace scenario
