#pragma once

#include "menu_ui.hpp"
#include "overlay_d3d11.hpp"
#include "overlay_dx12.hpp"

#include <functional>

namespace vise_menu {

// Picks the renderer for the runner it finds itself in:
//   * Wine / Proton on a D3D12-only runner: the DX12 overlay (a layered D3D11
//     window plus a flip-model swap chain is not possible under DXVK, so the
//     D3D11 overlay draws nothing there).
//   * Native Windows: the trusted D3D11 overlay, as before.
// Each is the other's fallback if it fails to start.
class MenuOverlay {
public:
    MenuOverlay() = default;

    bool start(MenuUi* ui,
               std::function<HudState()> hud_provider,
               std::function<void()> on_quick_waypoint = {});
    void stop();

    [[nodiscard]] bool is_running() const noexcept {
        return using_dx12_ ? dx12_.is_running() : d3d11_.is_running();
    }
    [[nodiscard]] const char* backend() const noexcept {
        return using_dx12_ ? "DX12" : "D3D11";
    }

private:
    OverlayDx12 dx12_;
    OverlayD3D11 d3d11_;
    bool using_dx12_ = false;
    bool started_ = false;
};

} // namespace vise_menu
