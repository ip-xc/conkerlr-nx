#pragma once
// The settings an in-game menu can read and change through host::MenuGet / MenuSet / MenuSave (switch/main.cpp).
// Without a menu of its own the port is set up in conkerlnr-settings.toml. referenz/fable/menu*.cpp in the base template
// shows how such pages were added to a game's own menu.
#include <cstdint>

namespace port_menu {

enum Action : uint32_t {
    kRenderScale = 0x5310,
    kDrawCopy,
    kReuseConstants,
    kGeometryCache,
    kStateTracking,
    kConstantPush,
    kFramerate,
    kGpuBoost,
    kButtonLayout = 0x5320,
    kAspectRatio = 0x5330,
    kFrameGeneration,
};

}  // namespace port_menu
