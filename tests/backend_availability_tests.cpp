// SPDX-License-Identifier: MIT
// 1.12.2 (item 3): which frame generation methods have their files (backend_availability.hpp).
#include <cstdlib>
#include <iostream>

#include "../src/addons/mfgunlock/backend_availability.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::backendfiles;

int main() {
  const Files none{};
  // DLSS-G uses NVIDIA's files: never blocked here.
  CHECK(Decide(Method::kDlssG, none) == Availability::kReady);
  // XeMFG: both Intel files, beside the exe or in OptiScaler\.
  CHECK(Decide(Method::kXeMfg, none) == Availability::kMissingBoth);
  CHECK(Decide(Method::kXeMfg, Files{true, false}) == Availability::kMissingXell);
  CHECK(Decide(Method::kXeMfg, Files{false, true}) == Availability::kMissingFg);
  CHECK(Decide(Method::kXeMfg, Files{true, true}) == Availability::kReady);  // any version
  // XMX: beside the exe only, and libxess_fg.dll 1.3.1.78.
  CHECK(Decide(Method::kXmx, Files{true, true}) == Availability::kMissingBoth);  // only in OptiScaler\ .
  CHECK(Decide(Method::kXmx, Files{true, true, false, true, true}) == Availability::kWrongFgVersion);
  CHECK(Decide(Method::kXmx, Files{true, true, true, true, false}) == Availability::kMissingXell);
  CHECK(Decide(Method::kXmx, Files{true, false, false, false, true}) == Availability::kMissingFg);
  CHECK(Decide(Method::kXmx, Files{true, true, true, true, true}) == Availability::kReady);
  // An empty folder probes to nothing.
  const Files empty = Probe({});
  CHECK(!empty.fg && !empty.xell && !empty.fg_xmx_version && !empty.xmx_fg && !empty.xmx_xell);
  std::cout << "backend_availability: ok\n";
  return 0;
}
