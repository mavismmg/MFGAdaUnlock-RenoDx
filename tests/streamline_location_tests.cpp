// SPDX-License-Identifier: MIT
// 1.12.2 (item 5): where MFG Unlock's own Streamline is looked for (streamline_location.hpp).
#include <cstdlib>
#include <iostream>

#include "../src/addons/mfgunlock/streamline_location.hpp"

#define CHECK(condition)                                                    \
  do {                                                                      \
    if (!(condition)) {                                                     \
      std::cerr << "CHECK failed at line " << __LINE__ << ": " #condition \
                << '\n';                                                    \
      std::abort();                                                         \
    }                                                                       \
  } while (false)

using namespace mfgunlock::sllocation;
using std::filesystem::path;

namespace {
bool Same(const path& a, const wchar_t* b) { return _wcsicmp(a.c_str(), b) == 0; }
}  // namespace

int main() {
  // No override, addon beside the game: the exe folder's, as before 1.12.2, then the launcher folders.
  {
    const auto c = Candidates(L"", L"C:\\Games\\Port\\engine\\out", L"C:\\Games\\Port\\engine\\out");
    CHECK(c.size() == 3);
    CHECK(Same(c[0], L"C:\\Games\\Port\\engine\\out\\MFGUnlock-Streamline"));
    CHECK(Same(c[1], L"C:\\Games\\Port\\engine\\MFGUnlock-Streamline"));
    CHECK(Same(c[2], L"C:\\Games\\Port\\MFGUnlock-Streamline"));
  }
  // The addon elsewhere: its folder comes right after the exe's.
  {
    const auto c = Candidates(L"", L"C:\\G\\bin", L"D:\\Mods");
    CHECK(c.size() == 4);
    CHECK(Same(c[0], L"C:\\G\\bin\\MFGUnlock-Streamline"));
    CHECK(Same(c[1], L"D:\\Mods\\MFGUnlock-Streamline"));
    CHECK(Same(c[2], L"C:\\G\\MFGUnlock-Streamline"));
    CHECK(Same(c[3], L"C:\\MFGUnlock-Streamline"));
  }
  // An override comes first: absolute as is, relative to the exe folder, quotes and spaces trimmed,
  // a trailing slash dropped; a repeat is listed once.
  {
    const auto c = Candidates(L"  \"D:\\SL\\\"  ", L"C:\\G\\bin", L"C:\\G\\bin");
    CHECK(Same(c[0], L"D:\\SL"));
    const auto r = Candidates(L"..\\sl", L"C:\\G\\bin", L"C:\\G\\bin");
    CHECK(Same(r[0], L"C:\\G\\sl"));
    const auto d = Candidates(L"MFGUnlock-Streamline", L"C:\\G\\bin", L"C:\\g\\BIN");
    CHECK(d.size() == 3 && Same(d[0], L"C:\\G\\bin\\MFGUnlock-Streamline"));
  }
  // A drive root: no folder above it.
  {
    const auto c = Candidates(L"", L"C:\\", L"");
    CHECK(c.size() == 1 && Same(c[0], L"C:\\MFGUnlock-Streamline"));
  }
  CHECK(Candidates(L"", L"", L"").empty());
  // The first complete folder wins; none, nothing.
  {
    const auto c = Candidates(L"D:\\Empty", L"C:\\G\\bin", L"D:\\Mods");
    const auto found = FirstComplete(c, [](const path& p) { return Same(p, L"D:\\Mods\\MFGUnlock-Streamline"); });
    CHECK(Same(found, L"D:\\Mods\\MFGUnlock-Streamline"));
    CHECK(FirstComplete(c, [](const path&) { return false; }).empty());
    CHECK(Same(FirstComplete(c, [](const path&) { return true; }), L"D:\\Empty"));
  }
  // The game's usual subfolders include the exe folder itself and Lantern Engine's Out.
  {
    const auto& subs = GameSubfolders();
    CHECK(!subs.empty() && subs.front().empty());
    bool out = false;
    for (const auto& s : subs) out = out || _wcsicmp(s.c_str(), L"Out") == 0;
    CHECK(out);
  }
  std::cout << "streamline_location: ok\n";
  return 0;
}
