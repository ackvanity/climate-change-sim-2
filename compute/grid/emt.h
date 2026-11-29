#ifndef EMT_H
#define EMT_H

#include "SuiteSparse/KLU/Include/klu.h"
#include "exceptions.h"
#include "serialization.h"
#include "utils.h"
#include <bits/stdc++.h>

// Minimum conductance value. Also used for matrix conditioning
const Conductance EPS = 1e-6 * unit::S;
// Maximum conductance value. NOTE: Using this for equating voltage between two
// nodes is not recommended. Use MNA instead
const Conductance INF = 1e6 * unit::S;

// Largest allowed |k| for coupled inductors. The stamp scales like 1 / (1 -
// k^2), so k -> 1 makes the conductances (and the matrix condition number)
// explode; k = 1 is singular.
const double MAX_COUPLING = 0.9999;

// Grid nominal speed
const AngularFrequency omega0 =
    2 * M_PI * 60 * unit::rad / unit::s; // nominal speed, rad/s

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

struct Simulation;

struct Component {
  int id;

  template <class IO> static void serial_fields(IO &io, Component &c) {
    io("id", c.id);
  }

  void init(Simulation *simulation);
  void step(Simulation *simulation);
  void stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped);
  void deinit(Simulation *simulation);
};

// Root of the Group<C> hierarchy for serialization (Simulation::registry holds
// unique_ptr<GroupBase>)
struct GroupBase {
  static constexpr const char *name = "GroupBase";

  // Not serialized (a raw pointer): Simulation's decode sets it again
  Simulation *simulation;
  virtual void step() = 0;
  virtual void
  stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped) = 0;

  virtual ~GroupBase() = default;
};

template <typename C>
  requires std::is_base_of_v<Component, C>
struct Group : public GroupBase {
  std::vector<C> components;
  std::vector<int> indexer;
  std::queue<int> free_index;

  Group() {}

  // Not constexpr: built from C::name (a constant) at start-up. Use it only
  // after static initialisation (e.g. not from another global's constructor).
  static inline const std::string name =
      std::string("Group<") + C::name + ">";
  SERIALIZABLE_BODY(Group, 1)
  template <class IO> static void serial_fields(IO &io, Group &g) {
    io("components", g.components);
    io("indexer", g.indexer);
    io("free_index", g.free_index);
  }

  void step() override {
    for (auto &component : components)
      component.step(simulation);
  }

  void stamp(std::vector<std::pair<std::pair<int, int>, Conductance>> &stamped)
      override {
    for (auto &component : components)
      component.stamp(stamped);
  }

  template <typename... _Args> int insert(_Args &&...__args);

  void remove_id(int id);

  // The component with this id (as returned by insert). Throws if there is none
  C &get(int id) {
    if (id < 0 || id >= (int)indexer.size() || indexer[id] < 0)
      throw std::out_of_range("Group::get: no component with this id");
    return components[indexer[id]];
  }
};

struct Simulation {
  static constexpr const char *name = "Simulation";
  SERIALIZABLE_BODY(Simulation, 1)
  // KLU's Common, Symbolic and Numeric are not stored: the first step after
  // loading rebuilds and refactors the matrix (same matrix, same result)
  template <class IO> static void serial_fields(IO &io, Simulation &s) {
    io("dt", s.dt);
    io("registry", s.registry);
    io("V", s.V);
    io("I_hist", s.I_hist);
    io("modified", s._modified);
    io("restructure", s._restructure);
    io("use_count", s.use_count);
    io("free_nodes", s.free_nodes);
    io("size", s.size);
  }
  static void serial_after_decode(Simulation &s) {
    for (auto &group : s.registry)
      group->simulation = &s;
  }

  Time dt;

  std::vector<std::unique_ptr<GroupBase>> registry;

  std::vector<Voltage> V;
  std::vector<double> I_hist;

  bool modified() { return _modified; }
  void notify_modification(bool restructure = true) {
    _modified = true;
    _restructure = _restructure || restructure;
  }

private:
  bool _modified = false;
  bool _restructure = true;
  std::vector<int> use_count;
  std::queue<int> free_nodes;
  int size;

  klu_common Common;
  klu_symbolic *Symbolic = nullptr;
  klu_numeric *Numeric = nullptr;

public:
  void build_matrix() {
    std::vector<std::pair<std::pair<int, int>, Conductance>> stamps;
    for (auto &group : registry) {
      group->stamp(stamps);
    }

    _modified = false;
    std::vector<int> Ap;
    std::vector<int> Ai;
    std::vector<double> Ax;

    for (int i = 0; i < size; i++) {
      stamps.emplace_back();
      stamps.back().first = {i, i};
      stamps.back().second = EPS;
    }

    std::sort(std::begin(stamps), std::end(stamps));
    Ap.push_back(0);
    Ai.push_back(0);
    Ax.push_back(0);
    for (auto &stamp : stamps) {
      if (stamp.first.first == (Ap.size() - 1) &&
          stamp.first.second == Ai.back()) {
        Ax.back() += stamp.second.numerical_value_in(unit::S);
      } else {
        while (Ap.size() < (stamp.first.first + 1))
          Ap.push_back(Ai.size());
        Ai.push_back(stamp.first.second);
        Ax.push_back(stamp.second.numerical_value_in(unit::S));
      }
    }
    Ap.push_back(Ai.size());

    if (_restructure || !Symbolic || !Numeric) {
      klu_free_numeric(&Numeric, &Common);
      klu_free_symbolic(&Symbolic, &Common);
      Symbolic = klu_analyze(size, Ap.data(), Ai.data(), &Common);
      Numeric = klu_factor(Ap.data(), Ai.data(), Ax.data(), Symbolic, &Common);
    } else {
      klu_free_numeric(&Numeric, &Common);
      Numeric = klu_factor(Ap.data(), Ai.data(), Ax.data(), Symbolic, &Common);
    }
    if (!Symbolic || !Numeric)
      throw klu_factorization_error();
  }

  void step() {
    if (modified() || !Numeric)
      build_matrix();

    std::fill(I_hist.begin(), I_hist.end(), 0);

    for (auto &group : registry) {
      group->step();
    }

    klu_solve(Symbolic, Numeric, size, 1, I_hist.data(), &Common);

    for (int i = 0; i < I_hist.size(); i++) {
      V[i] = I_hist[i] * unit::V;
    }
  }

private:
  void grow(int new_size) {
    new_size = std::max(new_size, size);
    if (new_size == size)
      return;
    for (int i = size; i < new_size; i++) {
      free_nodes.push(i);
    }
    size = new_size;
    _modified = true;
    V.resize(size, 0 * unit::V);
    use_count.resize(size, 0);
    I_hist.resize(size, 0);
  }

public:
  int get_node() {
    if (!free_nodes.size()) {
      grow(size + std::max(10, size / 10));
    }

    assert(free_nodes.size());
    auto node = free_nodes.front();
    free_nodes.pop();
    use_count[node]++;
    return node;
  }

  void connect_to_node(int node) { use_count[node]++; }

  void free_node(int node) {
    if (use_count[node] == 0)
      throw use_after_free_error();
    use_count[node]--;
    if (use_count[node] == 0)
      free_nodes.push(node), V[node] = 0 * unit::V;
  }

  template <typename C> Group<C> &group() {
    for (auto &group : registry) {
      if (auto *ptr = dynamic_cast<Group<C> *>(group.get()))
        return *ptr;
    }
    auto ptr = std::make_unique<Group<C>>();
    auto *addr = ptr.get();
    registry.push_back(std::move(ptr));
    addr->simulation = this;
    return *addr;
  }

  Simulation(Time dt = 1e-3 * unit::s, int initial_alloc = 10) {
    klu_defaults(&Common);
    size = initial_alloc;
    V.resize(initial_alloc, 0 * unit::V);
    I_hist.resize(initial_alloc, 0);
    use_count.resize(initial_alloc, 0);
    for (int i = 0; i < initial_alloc; i++)
      free_nodes.push(i);
    this->dt = dt;
  }

  // virtual so that a subclass can be serialized through Simulation (its root)
  virtual ~Simulation() {
    klu_free_numeric(&Numeric, &Common);
    klu_free_symbolic(&Symbolic, &Common);
  }
};

template <typename C>
  requires std::is_base_of_v<Component, C>
template <typename... _Args>
int Group<C>::insert(_Args &&...__args) {
  simulation->notify_modification();
  components.emplace_back(std::forward<_Args>(__args)...);
  try {
    components.back().init(simulation);
  } catch (...) {
    // init validates before it claims any node, so dropping it is enough
    components.pop_back();
    throw;
  }
  if (!free_index.size()) {
    indexer.emplace_back(components.size() - 1);
    return components.back().id = (indexer.size() - 1);
  } else {
    auto node = free_index.front();
    free_index.pop();
    indexer[node] = components.size() - 1;
    return components.back().id = node;
  }
}

template <typename C>
  requires std::is_base_of_v<Component, C>
void Group<C>::remove_id(int id) {
  simulation->notify_modification();
  auto idx = indexer[id];
  if (idx != (components.size() - 1)) {
    indexer[components.back().id] = idx;
    std::swap(components[components.size() - 1], components[idx]);
  }
  components.back().deinit(simulation);
  components.pop_back();
  indexer[id] = -1;
  free_index.push(id);
}

template <typename C>
  requires std::is_base_of_v<Component, C>
struct Handle {
  int id;
  Simulation *simulation;
  template <typename... Args> Handle(Simulation *simulation, Args &&...args) {
    auto &group = simulation->group<C>();
    id = group.insert(std::forward<Args>(args)...);
    this->simulation = simulation;
  }

  ~Handle() { simulation->group<C>().remove_id(id); }
};

#endif // EMT_H