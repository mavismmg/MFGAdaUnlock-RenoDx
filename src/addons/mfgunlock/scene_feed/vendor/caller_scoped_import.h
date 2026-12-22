#pragma once
#include <Windows.h>

// Unaligned application imports remain untouched. The fallback changes only
// an identified public system entry, and dispatches to the replacement only
// when the original return address belongs to the main executable.
namespace caller_scoped_import {
bool Eligible(HMODULE importer, void** slot, void* expected, const char* name) noexcept;
// Prepare is transparent. Publish the returned trampoline into the typed
// forwarder's original pointer before Activate; never recurse via the entry.
bool Prepare(HMODULE importer, void** slot, void* expected, void* replacement, const char* name, void*& original) noexcept;
// Same main-executable caller scope for a loaded Streamline interposer's own
// public DXGI factory export, when the application reaches it without any
// import or resolver call we can observe (packed executables). These relays
// also dispatch callers inside the published Streamline host renderer image.
bool PrepareInterposerEntry(void* expected, void* replacement, const char* name, void*& original) noexcept;
// Publishes the pinned application renderer DLL that owns the game's slInit
// call (Dying Light 2 / The Beast) as the interposer relays' second caller
// scope. Published once for the process; a different module is refused.
bool SetInterposerHost(HMODULE host) noexcept;
bool Activate(void* expected, void* replacement) noexcept;
// Deactivate also clears the entry's foreign handler.
bool Deactivate(void* expected, void* replacement) noexcept;

// noslfactory.2 (Elden Ring under the Steam overlay). An overlay that hooks a scoped public entry after our relay
// calls on into the relay from its own detour, so the relay sees that module, not the executable, as the caller.
// Steam's detour engine follows the jumps already at the entry and patches the first code past them, which is our
// relay; MinHook-style hooks patch the entry itself. Both end in the overlay's detour when the entry's jumps are
// followed.
// SetForeign (on an active entry): callers outside the executable and the host scope then reach `foreign`, with the
// entry's arguments, instead of the trampoline; `foreign` decides with StackedApplicationCall and calls either the
// replacement or the trampoline.
bool SetForeign(void* expected, void* replacement, void* foreign) noexcept;
enum class Stacked : unsigned {
    eNotStacked,      // the caller's module does not own a detour on the entry: an ordinary foreign caller
    eShapeUnknown,    // its detour leads to code without unwind data, so its frame can't be told
    eNotApplication,  // the detour's frame is not directly beneath an executable frame (its own call, or middleware's)
    eApplication,     // the game's own call, passed on by the detour stacked on our relay
};
// `caller` is the return address the relay saw. eApplication when the entry's jumps (E9, EB, FF 25, mov+jmp) now lead
// into the caller's module (not the executable, this module or the entry's own), `caller` lies in that detour's
// function, and the frame after that single frame returns into the main executable. `forwarder` is the caller's
// module; `above` is the return address after the detour's frame when the stack was read (noslfactory.3: logged
// with eNotApplication so the module that made the call is named), else null.
Stacked StackedApplicationCall(void* entry, void* caller, HMODULE& forwarder, void*& above) noexcept;
}
