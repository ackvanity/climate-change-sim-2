#include "components.h"
#include "utils.h"
#include <map>

// Lossless Bergeron (method-of-characteristics) line. Each end is a
// conductance G = 1/Z0 to the reference plus a history current taken from the
// far end `delay` steps ago:
//   inject_A(t) = 2*G*V_B(t - tau) - inject_B(t - tau)    (and symmetrically
//   for B)
// Because each end only sees the other through the delay, the matrix has no
// A-B coupling.
struct Line : public Component {
  int node_A, node_B;
  Conductance G;                      // 1 / Z0
  int delay = 1;                      // tau in steps (>= 1)
  int idx = 0;                        // ring-buffer position
  std::vector<Current> I_hist_A_to_B; // value to inject into B, computed from A
  std::vector<Current> I_hist_B_to_A; // value to inject into A, computed from B

  void add_mat(std::map<std::pair<int, int>, Conductance> &matrix) {
    matrix[{node_A, node_A}] += G;
    matrix[{node_B, node_B}] += G;
  }

  void compute(Simulation *simulation) {
    // Before it is overwritten, slot idx still holds what was injected on the
    // previous step
    Current last_inject_A = I_hist_B_to_A[idx];
    Current last_inject_B = I_hist_A_to_B[idx];
    I_hist_B_to_A[idx] = 2 * G * simulation->V[node_B] - last_inject_B;
    I_hist_A_to_B[idx] = 2 * G * simulation->V[node_A] - last_inject_A;
    idx++;
    idx %= delay;
    // Inject the slot written `delay - 1` steps ago (from V(t - delay))
    simulation->I_hist[node_A] +=
        I_hist_B_to_A[idx].numerical_value_in(unit::A);
    simulation->I_hist[node_B] +=
        I_hist_A_to_B[idx].numerical_value_in(unit::A);
  }
};
