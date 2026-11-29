#ifndef GRID_SERIALIZATION_H
#define GRID_SERIALIZATION_H

// Whole-state serialization to structured JSON (an internal artifact format,
// not meant for hand editing).
//
//  - Manager: the type registry (name -> Entity) plus the per-document pointer
//    table. Pass the same Manager explicitly to every call; register types with
//    add<T>() / add<T, Root>().
//  - Archiver: a position in the JSON document (j) plus the document root
//    (root), which holds the shared "__pointers__" table.
//  - Entity<T, R>: the type-erased handler of T, where R is the root of T's
//    polymorphic hierarchy (R = T for a type that is never held through a base
//    pointer). Pointers crossing the type-erased boundary always point at the
//    R part of the object.
//
// A serializable class lists its fields once, in
//   template <class IO> static void serial_fields(IO &io, T &t)
// calling io("field", t.member) per field (and Base::serial_fields(io, t) for
// its bases); SERIALIZABLE(T, "Name", version) then generates encode/decode.
// Supported field types: arithmetic, enums, std::string, mp-units quantities,
// std::vector, C arrays, std::pair, std::queue, other serializable objects
// (written inline, with their own __type__/__version__), std::unique_ptr and
// std::shared_ptr (written to "__pointers__", see below). Raw pointers are
// rejected at compile time: they are deferred (see IMPROVEMENTS.md, grid).
//
// Document layout:
//   { "__format__": 1,
//     "__root__": { "__type__": "Simulation", "__version__": 1, ...fields },
//     "__pointers__": { "0": { "__type__": "Bank", ... }, "1": {...} } }
// A unique_ptr / shared_ptr field is { "__type__": "__unique_ptr__" or
// "__shared_ptr__", "__addr__": "<key>" or null }; the pointed-to object is
// encoded polymorphically at "__pointers__"[key]. Keys are sequential numbers
// assigned per document from the object's address, so a save is reproducible
// and an object shared by several shared_ptrs is written once and restored as
// one object.

#include "nlohmann/json.hpp" // symlink into dependencies/nlohmann-json (v3.12.0)
#include "utils.h"
#include <bits/stdc++.h>

using json = nlohmann::json;

struct Manager;
struct Archiver;

// Tag for the constructor decode uses on classes without a default
// constructor: it leaves the members to be filled in by serial_fields.
struct SerialTag {};

template <typename T>
concept SerializableObject = requires(T &t, Manager &m, Archiver &a, int ver) {
  { T::encode(m, a, t) } -> std::convertible_to<void>;
  { T::decode(m, a, ver) } -> std::convertible_to<T *>;
  { T::name } -> std::convertible_to<std::string>;
  { T::version } -> std::convertible_to<int>;
};

template <typename T>
concept NameableObject = requires(T &t) {
  { T::name } -> std::convertible_to<std::string>;
};

struct EntityBase {
  int version = 1;

  virtual std::string get_type_id() = 0;
  virtual std::string get_root_type_id() = 0;
  virtual void encode(Manager &, Archiver &, void *) = 0;
  virtual void *decode(Manager &, Archiver &) = 0;

  // Works with pointers to the root type
  virtual void encode_base(Manager &, Archiver &, void *) = 0;
  // Works with pointers to the root type
  virtual void *decode_base(Manager &, Archiver &) = 0;
  // Whether the object behind this pointer to the root type is exactly this
  // entity's type (not a further derived one). Runtime only, never stored.
  virtual bool is_exactly(void *root) = 0;

  virtual ~EntityBase() = default;
};

// was going to be _T but that's ill-formed NDR!
template <typename T_, typename R_ = T_>
  requires SerializableObject<T_> && NameableObject<R_> &&
           std::is_base_of_v<R_, T_>
struct Entity : public EntityBase {
  std::string get_type_id() override { return T_::name; }
  std::string get_root_type_id() override { return R_::name; }

  virtual void encode(Manager &, Archiver &, void *) override;
  virtual void encode_base(Manager &, Archiver &, void *) override;
  virtual void *decode(Manager &, Archiver &) override;
  virtual void *decode_base(Manager &, Archiver &) override;
  bool is_exactly(void *root) override {
    // the dynamic type of a polymorphic root, the static type otherwise
    return typeid(*static_cast<R_ *>(root)) == typeid(T_);
  }

  Entity() { this->version = T_::version; }
};

struct Manager {
  int id_count = 0; // next pointer key of the current document
  std::map<std::string, std::unique_ptr<EntityBase>>
      entities_id_to_obj; // deserialization

  // Per-document state, reset by save() / load()
  std::unordered_map<std::uintptr_t, int> pointer_ids; // encode: address -> key
  std::map<int, std::shared_ptr<void>> shared_objects; // decode: key -> object

  // Registers T, held through pointers to R (R = T: never through a base)
  template <typename T, typename R = T> void add() {
    std::string type = T::name;
    if (type.rfind("__", 0) == 0)
      throw std::invalid_argument(
          "Manager::add: names starting with __ are reserved: " + type);
    if (!entities_id_to_obj.emplace(type, std::make_unique<Entity<T, R>>())
             .second)
      throw std::invalid_argument("Manager::add: type registered twice: " +
                                  type);
  }

  void begin_document() {
    id_count = 0;
    pointer_ids.clear();
    shared_objects.clear();
  }

  // Whole document with `object` (held through its root type T) at __root__
  template <typename T>
    requires NameableObject<T>
  json save(T &object);
  // Inverse of save; the caller owns the result
  template <typename T>
    requires NameableObject<T>
  std::unique_ptr<T> load(const json &document);

  // decodes the object stored at the archiver's location
  template <typename T>
    requires SerializableObject<T>
  T *decode(Archiver a);

  // decodes the object, accounting for polymorphism. T is the root type.
  template <typename T>
    requires NameableObject<T>
  T *decode_polymorphic(Archiver a);

  template <typename T>
    requires SerializableObject<T>
  void encode(Archiver, T *object);

  // encodes the object as its dynamic type. T is the root type.
  template <typename T>
    requires NameableObject<T>
  void encode_polymorphic(Archiver, T *object);

  Manager() = default;
  Manager(const Manager &) = delete;

private:
  EntityBase &entity(const std::string &type) {
    auto it = entities_id_to_obj.find(type);
    if (it == entities_id_to_obj.end())
      throw std::runtime_error("Cannot find this type of entity in registry: " +
                               type);
    return *it->second;
  }
};

struct Archiver {
  json *j;
  std::shared_ptr<json> root;

  template <typename T> T get_parameter(std::string name) {
    return j->at(name).get<T>();
  }

  template <typename T> void set_parameter(std::string name, T val) {
    (*j)[name] = val;
  }

  // Any supported field type (see the top of this file)
  template <typename V> void set(Manager &m, const std::string &name, V &v);
  template <typename V> void get(Manager &m, const std::string &name, V &v);

  template <typename T>
    requires SerializableObject<T>
  T *get_object(Manager &m, std::string name) {
    Archiver a(&j->at(name), root);
    T *ptr = m.decode<T>(a);
    assert(ptr);
    return ptr;
  };

  template <typename T>
    requires SerializableObject<T>
  void set_object(Manager &m, std::string name, T &t) {
    // a child in this document, so its pointers land in this document's table
    m.encode<T>(Archiver(&(*j)[name], root), &t);
  }

  // Does not take pointers to avoid lifecycle issues
  Archiver(json j) {
    this->root = std::make_shared<json>(j);
    this->j = root.get();
  }
  Archiver(json *j, std::shared_ptr<json> root) {
    this->j = j;
    this->root = root;
  }
  Archiver() {
    this->root = std::make_shared<json>();
    this->j = root.get();
  }

  ~Archiver() = default;
};

// ---- field codec -----------------------------------------------------------

namespace serial_detail {
template <typename> struct is_vector : std::false_type {};
template <typename T, typename A>
struct is_vector<std::vector<T, A>> : std::true_type {};
template <typename> struct is_queue : std::false_type {};
template <typename T, typename C>
struct is_queue<std::queue<T, C>> : std::true_type {};
template <typename> struct is_pair : std::false_type {};
template <typename A, typename B>
struct is_pair<std::pair<A, B>> : std::true_type {};
template <typename> struct is_unique : std::false_type {};
template <typename T, typename D>
struct is_unique<std::unique_ptr<T, D>> : std::true_type {};
template <typename> struct is_shared : std::false_type {};
template <typename T> struct is_shared<std::shared_ptr<T>> : std::true_type {};

// JSON has no NaN or infinity (nlohmann writes null): use strings
inline void put_double(json &slot, double x) {
  if (std::isnan(x))
    slot = "nan";
  else if (std::isinf(x))
    slot = x > 0 ? "inf" : "-inf";
  else
    slot = x;
}
inline double take_double(const json &slot) {
  if (slot.is_string()) {
    const std::string s = slot.get<std::string>();
    if (s == "nan")
      return std::numeric_limits<double>::quiet_NaN();
    if (s == "inf")
      return std::numeric_limits<double>::infinity();
    if (s == "-inf")
      return -std::numeric_limits<double>::infinity();
    throw std::runtime_error("not a number: " + s);
  }
  return slot.get<double>();
}

inline json &pointer_slot(const std::shared_ptr<json> &root, int key) {
  return (*root)["__pointers__"][std::to_string(key)];
}
inline const json &pointer_slot_const(const std::shared_ptr<json> &root,
                                      const std::string &key) {
  return root->at("__pointers__").at(key);
}

template <typename V>
void put(Manager &m, json &slot, V &v, const std::shared_ptr<json> &root) {
  if constexpr (std::is_pointer_v<V>) {
    static_assert(!std::is_pointer_v<V>,
                  "raw pointer field: not serializable yet (deferred, see "
                  "IMPROVEMENTS.md, grid); restore it after decoding instead");
  } else if constexpr (std::is_same_v<V, bool>) {
    slot = v;
  } else if constexpr (std::is_enum_v<V>) {
    slot = static_cast<long long>(v);
  } else if constexpr (std::is_floating_point_v<V>) {
    put_double(slot, v);
  } else if constexpr (std::is_arithmetic_v<V>) {
    slot = v;
  } else if constexpr (std::is_same_v<V, std::string>) {
    slot = v;
  } else if constexpr (mp_units::Quantity<V>) {
    put_double(slot, v.numerical_value_in(V::unit));
  } else if constexpr (std::is_array_v<V>) {
    slot = json::array();
    for (size_t i = 0; i < std::extent_v<V>; i++)
      slot.push_back(json());
    // the array is sized first: elements' addresses stay valid below
    for (size_t i = 0; i < std::extent_v<V>; i++)
      put(m, slot[i], v[i], root);
  } else if constexpr (is_vector<V>::value) {
    slot = json::array();
    for (size_t i = 0; i < v.size(); i++)
      slot.push_back(json());
    for (size_t i = 0; i < v.size(); i++)
      put(m, slot[i], v[i], root);
  } else if constexpr (is_queue<V>::value) {
    std::vector<typename V::value_type> items;
    for (V copy = v; !copy.empty(); copy.pop())
      items.push_back(copy.front());
    put(m, slot, items, root);
  } else if constexpr (is_pair<V>::value) {
    slot = json::array({json(), json()});
    put(m, slot[0], v.first, root);
    put(m, slot[1], v.second, root);
  } else if constexpr (is_unique<V>::value || is_shared<V>::value) {
    using T = typename V::element_type;
    slot = json::object();
    slot["__type__"] =
        is_unique<V>::value ? "__unique_ptr__" : "__shared_ptr__";
    if (!v) {
      slot["__addr__"] = nullptr;
      return;
    }
    // T is the root type: the address of the root part identifies the object
    const auto address = reinterpret_cast<std::uintptr_t>(v.get());
    auto [it, first] = m.pointer_ids.emplace(address, m.id_count);
    if (first)
      m.id_count++;
    slot["__addr__"] = std::to_string(it->second);
    if (!first) {
      if constexpr (is_unique<V>::value)
        throw std::runtime_error(
            "an object is owned by two unique_ptrs, or also by a shared_ptr");
      return; // already written (shared)
    }
    json &body = pointer_slot(root, it->second);
    m.encode_polymorphic<T>(Archiver(&body, root), v.get());
  } else if constexpr (SerializableObject<V>) {
    slot = json::object();
    m.encode<V>(Archiver(&slot, root), &v);
  } else {
    static_assert(!sizeof(V *), "field type is not serializable");
  }
}

template <typename V>
void take(Manager &m, const json &slot, V &v,
          const std::shared_ptr<json> &root) {
  if constexpr (std::is_pointer_v<V>) {
    static_assert(!std::is_pointer_v<V>,
                  "raw pointer field: not serializable yet (deferred, see "
                  "IMPROVEMENTS.md, grid); restore it after decoding instead");
  } else if constexpr (std::is_same_v<V, bool>) {
    v = slot.get<bool>();
  } else if constexpr (std::is_enum_v<V>) {
    v = static_cast<V>(slot.get<long long>());
  } else if constexpr (std::is_floating_point_v<V>) {
    v = static_cast<V>(take_double(slot));
  } else if constexpr (std::is_arithmetic_v<V>) {
    v = slot.get<V>();
  } else if constexpr (std::is_same_v<V, std::string>) {
    v = slot.get<std::string>();
  } else if constexpr (mp_units::Quantity<V>) {
    v = V(take_double(slot) * V::reference);
  } else if constexpr (std::is_array_v<V>) {
    if (slot.size() != std::extent_v<V>)
      throw std::runtime_error("array field has the wrong length");
    for (size_t i = 0; i < std::extent_v<V>; i++)
      take(m, slot[i], v[i], root);
  } else if constexpr (is_vector<V>::value) {
    using T = typename V::value_type;
    v.clear();
    v.reserve(slot.size());
    for (const json &item : slot) {
      if constexpr (SerializableObject<T>) {
        // no default constructor needed: decode builds the element
        std::unique_ptr<T> p(
            m.decode<T>(Archiver(const_cast<json *>(&item), root)));
        v.push_back(std::move(*p));
      } else {
        v.emplace_back();
        take(m, item, v.back(), root);
      }
    }
  } else if constexpr (is_queue<V>::value) {
    std::vector<typename V::value_type> items;
    take(m, slot, items, root);
    v = V();
    for (auto &x : items)
      v.push(x);
  } else if constexpr (is_pair<V>::value) {
    take(m, slot.at(0), v.first, root);
    take(m, slot.at(1), v.second, root);
  } else if constexpr (is_unique<V>::value || is_shared<V>::value) {
    using T = typename V::element_type;
    const std::string kind = slot.at("__type__").get<std::string>();
    if (kind != (is_unique<V>::value ? "__unique_ptr__" : "__shared_ptr__"))
      throw std::runtime_error(
          std::string("expected a ") +
          (is_unique<V>::value ? "unique" : "shared") + "_ptr, found " + kind);
    if (slot.at("__addr__").is_null()) {
      v = nullptr;
      return;
    }
    const std::string key = slot.at("__addr__").get<std::string>();
    if constexpr (is_shared<V>::value) {
      auto it = m.shared_objects.find(std::stoi(key));
      if (it != m.shared_objects.end()) {
        // the void pointer was made from a T*: back to T* is exact
        v = std::static_pointer_cast<T>(it->second);
        return;
      }
    }
    const json &body = pointer_slot_const(root, key);
    T *object =
        m.decode_polymorphic<T>(Archiver(const_cast<json *>(&body), root));
    v = V(object);
    if constexpr (is_shared<V>::value)
      m.shared_objects[std::stoi(key)] = std::static_pointer_cast<void>(v);
  } else if constexpr (SerializableObject<V>) {
    std::unique_ptr<V> p(
        m.decode<V>(Archiver(const_cast<json *>(&slot), root)));
    v = std::move(*p);
  } else {
    static_assert(!sizeof(V *), "field type is not serializable");
  }
}
} // namespace serial_detail

template <typename V>
void Archiver::set(Manager &m, const std::string &name, V &v) {
  serial_detail::put(m, (*j)[name], v, root);
}
template <typename V>
void Archiver::get(Manager &m, const std::string &name, V &v) {
  auto it = j->find(name);
  if (it == j->end())
    throw std::runtime_error("missing field: " + name);
  serial_detail::take(m, *it, v, root);
}

// The two visitors passed to serial_fields
struct SerialWriter {
  Manager &m;
  Archiver &a;
  template <typename V> void operator()(const char *field, V &v) {
    a.set(m, field, v);
  }
};
struct SerialReader {
  Manager &m;
  Archiver &a;
  int version; // of the stored object
  template <typename V> void operator()(const char *field, V &v) {
    a.get(m, field, v);
  }
};

// decode for a SERIALIZABLE class: build an empty object (default or SerialTag
// constructor), read the fields, then run T::serial_after_decode if it has one
template <typename T> T *serial_decode(Manager &m, Archiver &a, int ver) {
  std::unique_ptr<T> t;
  if constexpr (std::is_constructible_v<T, SerialTag>)
    t.reset(new T(SerialTag{}));
  else
    t.reset(new T());
  SerialReader r{m, a, ver};
  T::serial_fields(r, *t);
  if constexpr (requires { T::serial_after_decode(*t); })
    T::serial_after_decode(*t);
  return t.release();
}

#define SERIALIZABLE_BODY(T, VERSION)                                          \
  static constexpr int version = VERSION;                                      \
  static void encode(Manager &m, Archiver &a, T &t) {                          \
    SerialWriter w{m, a};                                                      \
    T::serial_fields(w, t);                                                    \
  }                                                                            \
  static T *decode(Manager &m, Archiver &a, int ver) {                         \
    return serial_decode<T>(m, a, ver);                                        \
  }
// Inside a class: name, version, encode and decode from serial_fields
#define SERIALIZABLE(T, NAME, VERSION)                                         \
  static constexpr const char *name = NAME;                                    \
  SERIALIZABLE_BODY(T, VERSION)

// ---- Manager ---------------------------------------------------------------

template <typename T>
  requires NameableObject<T>
json Manager::save(T &object) {
  begin_document();
  auto document = std::make_shared<json>(json::object());
  (*document)["__format__"] = 1;
  json &slot = (*document)["__root__"];
  encode_polymorphic<T>(Archiver(&slot, document), &object);
  json result = std::move(*document);
  begin_document();
  return result;
}

template <typename T>
  requires NameableObject<T>
std::unique_ptr<T> Manager::load(const json &document) {
  begin_document();
  auto copy = std::make_shared<json>(document);
  if (copy->at("__format__").get<int>() != 1)
    throw std::runtime_error("unknown document format");
  std::unique_ptr<T> result(
      decode_polymorphic<T>(Archiver(&copy->at("__root__"), copy)));
  begin_document();
  return result;
}

template <typename T>
  requires SerializableObject<T>
T *Manager::decode(Archiver a) {
  std::string type = a.get_parameter<std::string>("__type__");
  EntityBase &e = entity(type);
  if (T::name != e.get_type_id()) {
    throw std::runtime_error("Registry type does not match expected type: " +
                             type + " is not " + std::string(T::name));
  }
  return static_cast<T *>(e.decode(*this, a));
}

template <typename T>
  requires NameableObject<T>
T *Manager::decode_polymorphic(Archiver a) {
  std::string type = a.get_parameter<std::string>("__type__");
  EntityBase &e = entity(type);
  if (T::name != e.get_root_type_id()) {
    throw std::runtime_error("Registry root does not match required root: " +
                             type + " is not held as a " +
                             std::string(T::name));
  }
  return static_cast<T *>(e.decode_base(*this, a));
}

template <typename T>
  requires SerializableObject<T>
void Manager::encode(Archiver a, T *object) {
  std::string type = T::name;
  EntityBase &e = entity(type);
  if (T::name != e.get_type_id()) {
    throw std::runtime_error("Registry type does not match expected type");
  }
  e.encode(*this, a, object);
  a.set_parameter("__type__", type);
}

template <typename T>
  requires NameableObject<T>
void Manager::encode_polymorphic(Archiver a, T *object) {
  // static cast to the root (T is the root), then let each entity of this
  // root check whether it is the object's real type
  void *root = static_cast<void *>(object);
  EntityBase *found = nullptr;
  for (auto &[type, e] : entities_id_to_obj)
    if (e->get_root_type_id() == T::name && e->is_exactly(root)) {
      found = e.get();
      break;
    }
  if (!found)
    throw std::runtime_error(
        "encode_polymorphic: the object's type is not registered with root " +
        std::string(T::name));
  // encode_base dynamic_casts from the root to the real type
  found->encode_base(*this, a, root);
  a.set_parameter("__type__", found->get_type_id());
}

// ---- Entity ----------------------------------------------------------------

template <typename T_, typename R_>
  requires SerializableObject<T_> && NameableObject<R_> &&
           std::is_base_of_v<R_, T_>
void Entity<T_, R_>::encode(Manager &m, Archiver &a, void *obj) {
  auto ptr = static_cast<T_ *>(obj);
  assert(ptr);
  auto &ref = *ptr;
  T_::encode(m, a, ref);
  a.set_parameter("__version__", version);
}

template <typename T_, typename R_>
  requires SerializableObject<T_> && NameableObject<R_> &&
           std::is_base_of_v<R_, T_>
void *Entity<T_, R_>::decode(Manager &m, Archiver &a) {
  return T_::decode(m, a, a.get_parameter<int>("__version__"));
}

template <typename T_, typename R_>
  requires SerializableObject<T_> && NameableObject<R_> &&
           std::is_base_of_v<R_, T_>
void Entity<T_, R_>::encode_base(Manager &m, Archiver &a, void *obj) {
  T_ *ptr;
  if constexpr (std::is_same_v<T_, R_>)
    ptr = static_cast<T_ *>(obj);
  else
    ptr = dynamic_cast<T_ *>(static_cast<R_ *>(obj));
  if (!ptr)
    throw std::runtime_error(std::string("encode_base: object is not a ") +
                             T_::name);
  T_::encode(m, a, *ptr);
  a.set_parameter("__version__", version);
}

template <typename T_, typename R_>
  requires SerializableObject<T_> && NameableObject<R_> &&
           std::is_base_of_v<R_, T_>
void *Entity<T_, R_>::decode_base(Manager &m, Archiver &a) {
  // upcast to the root before erasing the type
  return static_cast<R_ *>(
      T_::decode(m, a, a.get_parameter<int>("__version__")));
}

// ---- registration of the engine's types ------------------------------------

// Declared here, defined in emt.h, components_base.h and components_grid.h.
// do_register is a template so that these names are only needed to be complete
// where it is called, i.e. after the component headers are included.
struct Simulation;
struct GroupBase;
template <typename C>
  requires std::is_base_of_v<struct Component, C>
struct Group;
struct Resistor;
struct Battery;
struct Capacitor;
struct Inductor;
struct Coupled;
struct TransformerThreePhase;
struct Line;
struct LineCommon;
struct LineThreePhase;
struct Bank;
struct Policy;
struct NoPolicy;
struct FillRefillPolicy;
struct ConstantPowerPolicy;
struct HoldChargePolicy;
struct Governor;
struct SteamTurbine;
struct IdealGeneratorHoisted;
struct IdealGenerator;
struct FollowingInverter;
struct Breaker;
struct BreakerThreePhase;
struct ConstantPowerLoad;
struct ResistiveLoad;
struct Source;
struct PhaseLockedLoop;
struct LoadProtection;
struct GeneratorProtection;

// A component type and the Group that holds it (through unique_ptr<GroupBase>)
template <typename C, typename M = Manager> void do_register_component(M &m) {
  m.template add<C>();
  m.template add<Group<C>, GroupBase>();
}

// Registers every serializable engine type: the simulation, each component
// with its Group, and the types held through pointers (with their roots).
// Types defined elsewhere (a test's own Policy, interface/grid's Earth, ...)
// must be added by their owner with m.add<T>() / m.add<T, Root>().
template <typename M = Manager> void do_register(M &m) {
  m.template add<Simulation>();
  // components
  do_register_component<Resistor>(m);
  do_register_component<Battery>(m);
  do_register_component<Capacitor>(m);
  do_register_component<Inductor>(m);
  do_register_component<Coupled>(m);
  do_register_component<TransformerThreePhase>(m);
  do_register_component<Line>(m);
  do_register_component<LineThreePhase>(m);
  do_register_component<IdealGenerator>(m);
  do_register_component<FollowingInverter>(m);
  do_register_component<Breaker>(m);
  do_register_component<BreakerThreePhase>(m);
  do_register_component<ConstantPowerLoad>(m);
  do_register_component<ResistiveLoad>(m);
  do_register_component<Source>(m);
  do_register_component<GeneratorProtection>(m);
  // members written inline or through pointers
  m.template add<LineCommon>();
  m.template add<Bank>();
  m.template add<IdealGeneratorHoisted>();
  m.template add<PhaseLockedLoop>();
  m.template add<LoadProtection>();
  m.template add<SteamTurbine, Governor>();
  m.template add<NoPolicy, Policy>();
  m.template add<FillRefillPolicy, Policy>();
  m.template add<ConstantPowerPolicy, Policy>();
  m.template add<HoldChargePolicy, Policy>();
}
#endif
