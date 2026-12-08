#include "menu_overlay.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vise_menu {
namespace {

bool running_under_wine() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

} // namespace

bool MenuOverlay::start(MenuUi* ui,
                        std::function<HudState()> hud_provider,
                        std::function<void()> on_quick_waypoint) {
    if (started_) {
        return false;
    }

    const bool wine = running_under_wine();
    auto start_dx12 = [&]() {
        if (!dx12_.start(ui, hud_provider, on_quick_waypoint)) {
            return false;
        }
        using_dx12_ = true;
        return true;
    };
    auto start_d3d11 = [&]() {
        if (!d3d11_.start(ui, hud_provider, on_quick_waypoint)) {
            return false;
        }
        using_dx12_ = false;
        return true;
    };

    const bool ok = wine ? (start_dx12() || start_d3d11()) : (start_d3d11() || start_dx12());
    started_ = ok;
    return ok;
}

void MenuOverlay::stop() {
    if (!started_) {
        return;
    }
    dx12_.stop();
    d3d11_.stop();
    started_ = false;
}

} // namespace vise_menu
