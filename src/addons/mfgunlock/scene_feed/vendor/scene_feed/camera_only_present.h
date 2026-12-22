#pragma once
// The two calls the swap chain proxy makes for the camera-only switch (camera_only_motion.h), kept apart from the Streamline
// types so the proxy, and the tests that compile it, don't need Streamline's headers.
#include <Windows.h>

namespace scene_feed::camera_only
{
void NotePresentQueue(IUnknown* queue) noexcept; // the game's swap chain creation queue
void BeforePresent() noexcept;                   // the game's Present, before the next layer
}
