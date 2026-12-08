#pragma once

#include "menu_ui.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>

namespace vise::core {
class Dx12ImGuiOverlay;
}

namespace vise_menu {

// Draws MenuUi into the game's own D3D12 backbuffer through the core's
// Dx12ImGuiOverlay (Present / ExecuteCommandLists / ResizeBuffers hooks).
//
// The Windows runner presents D3D12, so the old D3D11 window overlay could never
// draw here (a layered window plus a flip-model swapchain is not possible under
// DXVK). This uses the same renderer as the working Luau overlay: one ImGui
// instance compiled into this plugin, one DX12 ImGui backend, drawing into the
// swapchain the game already presents.
class OverlayDx12 {
public:
    OverlayDx12();
    ~OverlayDx12();

    OverlayDx12(const OverlayDx12&) = delete;
    OverlayDx12& operator=(const OverlayDx12&) = delete;
    OverlayDx12(OverlayDx12&&) = delete;
    OverlayDx12& operator=(OverlayDx12&&) = delete;

    // `on_quick_waypoint` kept for call-site compatibility (polled on the script
    // thread by the trainer, as with the D3D11 overlay).
    bool start(MenuUi* ui,
               std::function<HudState()> hud_provider,
               std::function<void()> on_quick_waypoint = {});
    void stop();

    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    void render();

    MenuUi* ui_ = nullptr;
    std::function<HudState()> hud_provider_;
    std::function<void()> on_quick_waypoint_;

    std::unique_ptr<vise::core::Dx12ImGuiOverlay> overlay_;
    std::atomic<bool> running_{false};

    float font_density_ = 0.0f;
    std::uint32_t font_body_ = 0u;
    std::uint32_t font_bold_ = 0u;
    std::uint32_t font_title_ = 0u;
};

} // namespace vise_menu
