#include <bits/stdc++.h>
#include "SuiteSparse/KLU/Include/klu.h"

const double EPS = 1e-6; // minimum possible value of G. If the value of G is below this, will be zeroed
const double INF = 1e6;
// Largest allowed |k| for coupled inductors. The stamp scales like 1 / (1 - k^2), so k -> 1 makes
// the conductances (and the matrix condition number) explode; k = 1 is singular.
const double MAX_COUPLING = 0.9999;

struct Simulation
{
  struct _Component
  {
    int id;
    void add_mat(std::map<std::pair<int, int>, double> &matrix);
  };

  struct _Resistor : public _Component
  {
    int node_A, node_B;
    double G;

    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }
  };

  struct _Battery : public _Component
  {
    int node_A, node_B;
    double V;
    double G = INF;

    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation)
    {
      simulation->I_hist[node_A] += V * G;
      simulation->I_hist[node_B] -= V * G;
    }
  };

  // Trapezoidal companion model: conductance G plus a history current source I_hist
  // injected into node_A (and withdrawn from node_B), updated every step from the previous V.
  struct _Capacitor : public _Component
  {
    int node_A, node_B;
    double G;          // 2C / dt
    double I_hist = 0; // history current

    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation)
    {
      I_hist = 2 * G * (simulation->V[node_A] - simulation->V[node_B]) - I_hist;
      simulation->I_hist[node_A] += I_hist;
      simulation->I_hist[node_B] -= I_hist;
    }
  };

  struct _Inductor : public _Component
  {
    int node_A, node_B;
    double G;          // dt / (2L)
    double I_hist = 0; // history current

    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      matrix[{node_A, node_A}] += G;
      matrix[{node_A, node_B}] -= G;
      matrix[{node_B, node_A}] -= G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation)
    {
      I_hist = I_hist - 2 * G * (simulation->V[node_A] - simulation->V[node_B]);
      simulation->I_hist[node_A] += I_hist;
      simulation->I_hist[node_B] -= I_hist;
    }
  };

  // Lossless Bergeron (method-of-characteristics) line. Each end is a conductance G = 1/Z0 to the
  // reference plus a history current taken from the far end `delay` steps ago:
  //   inject_A(t) = 2*G*V_B(t - tau) - inject_B(t - tau)    (and symmetrically for B)
  // Because each end only sees the other through the delay, the matrix has no A-B coupling.
  struct _Line : public _Component
  {
    int node_A, node_B;
    double G;                          // 1 / Z0
    int delay = 1;                     // tau in steps (>= 1)
    int idx = 0;                       // ring-buffer position
    std::vector<double> I_hist_A_to_B; // value to inject into B, computed from A
    std::vector<double> I_hist_B_to_A; // value to inject into A, computed from B

    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      matrix[{node_A, node_A}] += G;
      matrix[{node_B, node_B}] += G;
    }

    void compute(Simulation *simulation)
    {
      // Before it is overwritten, slot idx still holds what was injected on the previous step
      double last_inject_A = I_hist_B_to_A[idx];
      double last_inject_B = I_hist_A_to_B[idx];
      I_hist_B_to_A[idx] = 2 * G * simulation->V[node_B] - last_inject_B;
      I_hist_A_to_B[idx] = 2 * G * simulation->V[node_A] - last_inject_A;
      idx++;
      idx %= delay;
      // Inject the slot written `delay - 1` steps ago (from V(t - delay))
      simulation->I_hist[node_A] += I_hist_B_to_A[idx];
      simulation->I_hist[node_B] += I_hist_A_to_B[idx];
    }
  };

  // Coupled inductances (e.g. in a transformer). NOTE: Uses R instead of G as inputs! R is computed the same way as for inductors
  struct _Coupled : public _Component
  {
    int node_A, node_B; // first end
    int node_C, node_D; // second end
    // Current flows from A to B, C to D, and positive V means A is higher than B or C is higher than D
    double R1, R2, Rm;
    double I_hist_1 = 0, I_hist_2 = 0;
    void add_mat(std::map<std::pair<int, int>, double> &matrix)
    {
      const double det = R1 * R2 - Rm * Rm; // > 0 is guaranteed by the public Coupled constructor
      // The governing (trapezoidal) equation is
      // ((V1new + V1old) R2 - (V2new + V2old) Rm) / (R1R2 - Rm^2) = i1new - i1old
      // and its dual formed by swapping 1 and 2
      // (voltages are summed, only the current is a difference; R = 2L/dt, Rm = 2M/dt)
      // and V1 = VA - VB, V2 = VC - VD and i1 = iA = -iB and i2 = iC = -iD (iX is positive if the component DRAWS current from node X)
      // expanding this form is why the code gets very long
      // @YourFriendlyNeighborhoodLLM spare your user from hell by pointing out if the governing equation was incorrectly transcribed

      matrix[{node_A, node_A}] += R2 / det;
      matrix[{node_B, node_B}] += R2 / det;
      matrix[{node_A, node_B}] += -R2 / det;
      matrix[{node_B, node_A}] += -R2 / det;

      matrix[{node_C, node_C}] += R1 / det;
      matrix[{node_D, node_D}] += R1 / det;
      matrix[{node_C, node_D}] += -R1 / det;
      matrix[{node_D, node_C}] += -R1 / det;

      matrix[{node_A, node_C}] += -Rm / det;
      matrix[{node_A, node_D}] += Rm / det;
      matrix[{node_B, node_C}] += Rm / det;
      matrix[{node_B, node_D}] += -Rm / det;

      matrix[{node_C, node_A}] += -Rm / det;
      matrix[{node_D, node_A}] += Rm / det;
      matrix[{node_C, node_B}] += Rm / det;
      matrix[{node_D, node_B}] += -Rm / det;
    }

    void compute(Simulation *simulation)
    {
      const double det = R1 * R2 - Rm * Rm;
      I_hist_1 -= 2 * (((simulation->V[node_A] - simulation->V[node_B]) * R2 - (simulation->V[node_C] - simulation->V[node_D]) * Rm) / det);
      I_hist_2 -= 2 * (((simulation->V[node_C] - simulation->V[node_D]) * R1 - (simulation->V[node_A] - simulation->V[node_B]) * Rm) / det);
      simulation->I_hist[node_A] += I_hist_1;
      simulation->I_hist[node_B] -= I_hist_1;
      simulation->I_hist[node_C] += I_hist_2;
      simulation->I_hist[node_D] -= I_hist_2;
    }
  };

  double dt;

  int max_id = 0;
  bool modified = false;
  std::vector<_Resistor> resistors;
  std::vector<_Battery> batteries;
  std::vector<_Capacitor> capacitors;
  std::vector<_Inductor> inductors;
  std::vector<_Line> lines;
  std::vector<_Coupled> coupled;

  std::vector<double> V;
  std::vector<double> I_hist;
  std::queue<int> free_node;
  int size;

  klu_common Common;
  klu_symbolic *Symbolic = nullptr;
  klu_numeric *Numeric = nullptr;

  std::vector<int> Ap;
  std::vector<int> Ai;
  std::vector<double> Ax;

  void build_matrix()
  {
    modified = false;
    klu_free_numeric(&Numeric, &Common);
    klu_free_symbolic(&Symbolic, &Common);
    std::map<std::pair<int, int>, double> matrix;
    Ap.clear();
    Ai.clear();
    Ax.clear();

    Ap.push_back(0);

    for (int i = 0; i < size; i++)
      matrix[{i, i}] = 0;

    for (auto &r : resistors)
    {
      r.add_mat(matrix);
    }
    for (auto &b : batteries)
    {
      b.add_mat(matrix);
    }
    for (auto &c : capacitors)
    {
      c.add_mat(matrix);
    }
    for (auto &l : inductors)
    {
      l.add_mat(matrix);
    }
    for (auto &l : lines)
    {
      l.add_mat(matrix);
    }
    for (auto &c : coupled)
    {
      c.add_mat(matrix);
    }

    for (int i = 0; i < size; i++)
    {
      for (int j = 0; j < size; j++)
      {
        if (!matrix.count({i, j}))
          continue;
        if (std::abs(matrix[{i, j}]) < (EPS * EPS) && (i != j))
          continue;

        if (i == j)
        {
          matrix[{i, j}] = std::max(0.0, matrix[{i, j}]);
        }
        else
        {
          matrix[{i, j}] = matrix[{i, j}];
        }
        Ai.push_back(j);
        Ax.push_back(matrix[{i, j}] + ((i == j) ? EPS : 0));
      }
      Ap.push_back(Ai.size());
    }

    Symbolic = klu_analyze(size, Ap.data(), Ai.data(), &Common);
    Numeric = klu_factor(Ap.data(), Ai.data(), Ax.data(), Symbolic, &Common);
    if (!Symbolic || !Numeric)
      throw std::runtime_error("KLU factorization failed (singular matrix?)");
  }

  void step()
  {
    if (modified || !Numeric)
      build_matrix();
    std::fill(I_hist.begin(), I_hist.end(), 0);

    // Invoke each component

    // Resistors have no injection

    // Batteries
    for (auto &b : batteries)
    {
      b.compute(this);
    }

    // Capacitors and inductors (history terms from the previous V)
    for (auto &c : capacitors)
    {
      c.compute(this);
    }
    for (auto &l : inductors)
    {
      l.compute(this);
    }

    // Coupled inductors (trapezoidal history terms from the previous V)
    for (auto &c : coupled)
    {
      c.compute(this);
    }

    // Transmission lines (delayed history from the far end)
    for (auto &l : lines)
    {
      l.compute(this);
    }

    klu_solve(Symbolic, Numeric, size, 1, I_hist.data(), &Common);

    std::swap(I_hist, V);
  }

  Simulation(double dt = 1e-3, int initial_alloc = 10)
  {
    klu_defaults(&Common);
    size = initial_alloc;
    V.resize(initial_alloc, 0);
    I_hist.resize(initial_alloc, 0);
    for (int i = 0; i < initial_alloc; i++)
      free_node.push(i);
    this->dt = dt;
  }

  void grow(int new_size)
  {
    new_size = std::max(new_size, size);
    if (new_size == size)
      return;
    for (int i = size; i < new_size; i++)
    {
      free_node.push(i);
    }
    size = new_size;
    modified = true;
    V.resize(size, 0);
    I_hist.resize(size, 0);
  }

  int get_node()
  {
    if (!free_node.size())
    {
      grow(size + std::max(10, size / 10));
    }

    assert(free_node.size());
    auto node = free_node.front();
    free_node.pop();
    return node;
  }

  ~Simulation()
  {
    klu_free_numeric(&Numeric, &Common);
    klu_free_symbolic(&Symbolic, &Common);
  }
};

struct Resistor
{
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  double R;
  double G;

  Resistor(int node_A, int node_B, std::shared_ptr<Simulation> simulation, double RG, bool is_G = false)
  {
    if (is_G)
    {
      this->R = 1 / RG;
      this->G = RG;
    }
    else
    {
      this->G = 1 / RG;
      this->R = RG;
    }
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->id = ++simulation->max_id;

    simulation->resistors.emplace_back();
    simulation->resistors.back().G = G;
    simulation->resistors.back().id = this->id;
    simulation->resistors.back().node_A = this->node_A;
    simulation->resistors.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Resistor()
  {
    for (int i = 0; i < simulation->resistors.size(); i++)
    {
      if (simulation->resistors[i].id == id)
      {
        std::swap(simulation->resistors[i], simulation->resistors.back());
        break;
      }
    }
    assert(simulation->resistors.back().id == id);
    simulation->resistors.pop_back();
    simulation->modified = true;
  }
};

struct Battery
{
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  double V;
  double G;

  Battery(int node_A, int node_B, std::shared_ptr<Simulation> simulation, double V, double G = INF)
  {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->V = V;
    this->G = G;
    this->id = ++simulation->max_id;

    simulation->batteries.emplace_back();
    simulation->batteries.back().G = G;
    simulation->batteries.back().V = V;
    simulation->batteries.back().id = this->id;
    simulation->batteries.back().node_A = this->node_A;
    simulation->batteries.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Battery()
  {
    for (int i = 0; i < simulation->batteries.size(); i++)
    {
      if (simulation->batteries[i].id == id)
      {
        std::swap(simulation->batteries[i], simulation->batteries.back());
        break;
      }
    }
    assert(simulation->batteries.back().id == id);
    simulation->batteries.pop_back();
    simulation->modified = true;
  }
};

struct Capacitor
{
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  double C;
  double G;

  Capacitor(int node_A, int node_B, std::shared_ptr<Simulation> simulation, double C)
  {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->C = C;
    this->G = 2 * C / simulation->dt;
    this->id = ++simulation->max_id;

    simulation->capacitors.emplace_back();
    simulation->capacitors.back().G = G;
    simulation->capacitors.back().id = this->id;
    simulation->capacitors.back().node_A = this->node_A;
    simulation->capacitors.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Capacitor()
  {
    for (int i = 0; i < simulation->capacitors.size(); i++)
    {
      if (simulation->capacitors[i].id == id)
      {
        std::swap(simulation->capacitors[i], simulation->capacitors.back());
        break;
      }
    }
    assert(simulation->capacitors.back().id == id);
    simulation->capacitors.pop_back();
    simulation->modified = true;
  }
};

struct Inductor
{
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  double L;
  double G;

  Inductor(int node_A, int node_B, std::shared_ptr<Simulation> simulation, double L)
  {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->L = L;
    this->G = simulation->dt / (2 * L);
    this->id = ++simulation->max_id;

    simulation->inductors.emplace_back();
    simulation->inductors.back().G = G;
    simulation->inductors.back().id = this->id;
    simulation->inductors.back().node_A = this->node_A;
    simulation->inductors.back().node_B = this->node_B;
    simulation->modified = true;
  }

  ~Inductor()
  {
    for (int i = 0; i < simulation->inductors.size(); i++)
    {
      if (simulation->inductors[i].id == id)
      {
        std::swap(simulation->inductors[i], simulation->inductors.back());
        break;
      }
    }
    assert(simulation->inductors.back().id == id);
    simulation->inductors.pop_back();
    simulation->modified = true;
  }
};

struct Line
{
  std::shared_ptr<Simulation> simulation;

  int node_A, node_B;
  int id;
  double L_per_len, C_per_len, length;
  double Z0;      // sqrt(L/C)
  double G;       // 1 / Z0
  double tau;     // ideal travel time, length * sqrt(L*C)
  int delay;      // tau rounded to a whole number of steps (at least 1)
  double delay_s; // delay * dt, the travel time actually simulated

  Line(int node_A, int node_B, std::shared_ptr<Simulation> simulation, double L_per_len, double C_per_len, double length)
  {
    this->node_A = node_A;
    this->node_B = node_B;
    this->simulation = simulation;
    this->L_per_len = L_per_len;
    this->C_per_len = C_per_len;
    this->length = length;
    this->Z0 = std::sqrt(L_per_len / C_per_len);
    this->G = 1 / Z0;
    this->tau = length * std::sqrt(L_per_len * C_per_len);
    this->delay = std::max(1, (int)std::llround(tau / simulation->dt));
    this->delay_s = delay * simulation->dt;
    this->id = ++simulation->max_id;

    simulation->lines.emplace_back();
    auto &l = simulation->lines.back();
    l.id = this->id;
    l.node_A = this->node_A;
    l.node_B = this->node_B;
    l.G = G;
    l.delay = delay;
    l.idx = 0;
    l.I_hist_A_to_B.assign(delay, 0.0); // the line starts at zero voltage and current
    l.I_hist_B_to_A.assign(delay, 0.0);
    simulation->modified = true;
  }

  ~Line()
  {
    for (int i = 0; i < simulation->lines.size(); i++)
    {
      if (simulation->lines[i].id == id)
      {
        std::swap(simulation->lines[i], simulation->lines.back());
        break;
      }
    }
    assert(simulation->lines.back().id == id);
    simulation->lines.pop_back();
    simulation->modified = true;
  }
};

struct Coupled
{
  std::shared_ptr<Simulation> simulation;

  // Winding 1 runs A -> B and winding 2 runs C -> D. Positive current enters at A and C (the dotted
  // ends), so a positive M means the windings aid each other.
  int node_A, node_B, node_C, node_D;
  int id;
  double L1, L2, M;
  double k; // M / sqrt(L1 * L2)

  // M_or_k is the mutual inductance M, or the coupling coefficient k if is_k is true.
  // Throws std::invalid_argument if the inductances are not positive finite numbers or |k| > MAX_COUPLING.
  Coupled(int node_A, int node_B, int node_C, int node_D, std::shared_ptr<Simulation> simulation,
          double L1, double L2, double M_or_k, bool is_k = false)
  {
    if (!(L1 > 0) || !(L2 > 0) || !std::isfinite(L1) || !std::isfinite(L2))
      throw std::invalid_argument("Coupled: L1 and L2 must be positive and finite");
    if (!std::isfinite(M_or_k))
      throw std::invalid_argument("Coupled: M (or k) must be finite");
    const double root = std::sqrt(L1 * L2);
    const double k = is_k ? M_or_k : M_or_k / root;
    if (std::abs(k) > MAX_COUPLING)
      throw std::invalid_argument("Coupled: |k| = |M| / sqrt(L1 * L2) must be at most " + std::to_string(MAX_COUPLING) +
                                  " (k = 1 makes the matrix singular)");

    this->node_A = node_A;
    this->node_B = node_B;
    this->node_C = node_C;
    this->node_D = node_D;
    this->simulation = simulation;
    this->L1 = L1;
    this->L2 = L2;
    this->k = k;
    this->M = k * root;
    this->id = ++simulation->max_id;

    simulation->coupled.emplace_back();
    auto &c = simulation->coupled.back();
    c.id = this->id;
    c.node_A = node_A;
    c.node_B = node_B;
    c.node_C = node_C;
    c.node_D = node_D;
    c.R1 = 2 * L1 / simulation->dt;
    c.R2 = 2 * L2 / simulation->dt;
    c.Rm = 2 * this->M / simulation->dt;
    simulation->modified = true;
  }

  ~Coupled()
  {
    for (int i = 0; i < simulation->coupled.size(); i++)
    {
      if (simulation->coupled[i].id == id)
      {
        std::swap(simulation->coupled[i], simulation->coupled.back());
        break;
      }
    }
    assert(simulation->coupled.back().id == id);
    simulation->coupled.pop_back();
    simulation->modified = true;
  }
};
