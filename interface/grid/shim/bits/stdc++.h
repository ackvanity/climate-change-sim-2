// Stand-in for GCC's <bits/stdc++.h>, which Emscripten's libc++ does not ship. compute/grid/emt.h includes it; the
// WASM build puts this directory on the include path (build.sh) so the engine compiles unchanged.
#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <queue>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <typeindex>
#include <typeinfo>
#include <utility>
#include <vector>
