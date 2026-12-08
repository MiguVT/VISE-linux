#include "overlay_dx12.hpp"

#include "menu_ui.hpp"

#include <vise/dx12_imgui_overlay.hpp>

#include <imgui.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>

namespace vise_menu {

namespace {

using Clock = std::chrono::steady_clock;

bool key_down(int vk) noexcept {
    return vk > 0 && vk < 256 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// One key: true on the frame it goes down, then every `repeat_ms` while held.
struct RepeatKey {
    bool was_down = false;
    std::int64_t last_ms = 0;

    bool poll(bool down, std::int64_t now_ms, std::int64_t repeat_ms) noexcept {
        bool fired = false;
        if (down && !was_down) {
            fired = true;
            last_ms = now_ms;
        } else if (down && repeat_ms > 0 && now_ms - last_ms >= repeat_ms) {
            fired = true;
            last_ms = now_ms;
        }
        was_down = down;
        return fired;
    }
    void reset() noexcept { was_down = false; last_ms = 0; }
};

struct NavKeys {
    RepeatKey toggle;
    RepeatKey up;
    RepeatKey down;
    RepeatKey left;
    RepeatKey right;
    RepeatKey select;
    RepeatKey back;
    RepeatKey secondary;

    void reset() noexcept {
        up.reset(); down.reset(); left.reset(); right.reset();
        select.reset(); back.reset(); secondary.reset();
    }
};

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);

struct PadState {
    WORD buttons = 0;
    BYTE left_trigger = 0;
    BYTE right_trigger = 0;
    SHORT lx = 0, ly = 0, rx = 0, ry = 0;
};

} // namespace

OverlayDx12::OverlayDx12() = default;

OverlayDx12::~OverlayDx12() {
    stop();
}

bool OverlayDx12::start(MenuUi* ui,
                        std::function<HudState()> hud_provider,
                        std::function<void()> on_quick_waypoint) {
    if (!ui) {
        return false;
    }
    if (running_.load(std::memory_order_acquire)) {
        return false;
    }

    ui_ = ui;
    hud_provider_ = std::move(hud_provider);
    on_quick_waypoint_ = std::move(on_quick_waypoint);

    overlay_ = std::make_unique<vise::core::Dx12ImGuiOverlay>();

    // Fonts live next to larp.exe (bin/viseFonts), not in the process CWD.
    std::filesystem::path exe_dir;
    {
        wchar_t path[MAX_PATH]{};
        const DWORD cap = static_cast<DWORD>(MAX_PATH);
        const DWORD len = GetModuleFileNameW(nullptr, path, cap);
        if (len > 0u && len < cap) {
            exe_dir = std::filesystem::path(path).parent_path();
        }
    }
    if (exe_dir.empty()) {
        std::error_code ec;
        exe_dir = std::filesystem::current_path(ec);
    }
    overlay_->set_asset_root(exe_dir / "viseFonts");

    overlay_->set_render_fn([this]() { render(); });

    vise::core::Dx12ImGuiOverlay::Config cfg{};
    cfg.enable_f2_toggle = false;
    cfg.use_default_window = true;
    overlay_->set_config(cfg);

    const HRESULT hr = overlay_->install_auto_hook(cfg);
    if (FAILED(hr)) {
        overlay_.reset();
        ui_ = nullptr;
        return false;
    }

    // MenuUi owns the open/closed state and draws nothing when closed, so the
    // overlay itself stays visible; Insert still toggles it as an escape hatch.
    overlay_->set_toggle_keys(0, 0);
    overlay_->set_visible(true);

    running_.store(true, std::memory_order_release);
    return true;
}

void OverlayDx12::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        // Still release a half-installed overlay, if any.
        if (overlay_) {
            overlay_->uninstall();
            overlay_.reset();
        }
        return;
    }
    if (overlay_) {
        overlay_->uninstall();
        overlay_.reset();
    }
    ui_ = nullptr;
    hud_provider_ = nullptr;
    on_quick_waypoint_ = nullptr;
}

void OverlayDx12::render() {
    if (!ui_ || !overlay_) {
        return;
    }

    ImGuiIO& io = ImGui::GetIO();

    // Rasterise the glyphs at the density the draw data is scaled by, so 17/30 px
    // text stays sharp when the UI fills a larger swap chain. The swap-chain size
    // is only known once a frame has presented, so this waits for it (and reloads
    // if it changes, e.g. after a resize).
    const auto font_stats = overlay_->stats();
    if (font_stats.width > 0u && font_stats.height > 0u && io.DisplaySize.y > 1.0f) {
        float density = static_cast<float>(font_stats.height) / io.DisplaySize.y;
        if (density < 1.0f) {
            density = 1.0f;
        } else if (density > 4.0f) {
            density = 4.0f;
        }
        if (std::fabs(density - font_density_) > 0.01f) {
            font_body_ = overlay_->load_font("LiberationSans-Regular.ttf", 17.0f, density);
            font_bold_ = overlay_->load_font("LiberationSans-Bold.ttf", 17.0f, density);
            font_title_ = overlay_->load_font("LiberationSans-Bold.ttf", 30.0f, density);
            font_density_ = density;
        }
    }

    // Keyboard / gamepad navigation, once per frame, from the same thread that
    // presents (safe for GetAsyncKeyState and MenuUi).
    static NavKeys keys{};
    static auto last = Clock::now();
    const auto now = Clock::now();
    const std::int64_t now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const float dt = std::chrono::duration<float>(now - last).count();
    last = now;

    const MenuSettings cfg = ui_->settings();
    const int toggle_vk = cfg.toggle_vk > 0 ? cfg.toggle_vk : VK_F4;
    if (keys.toggle.poll(key_down(toggle_vk) || key_down(VK_INSERT), now_ms, 0)) {
        ui_->toggle_open();
    }

    if (ui_->is_open()) {
        if (keys.up.poll(key_down(VK_UP) || key_down('W'), now_ms, 140)) {
            ui_->nav_up();
        }
        if (keys.down.poll(key_down(VK_DOWN) || key_down('S'), now_ms, 140)) {
            ui_->nav_down();
        }
        if (keys.left.poll(key_down(VK_LEFT) || key_down('A'), now_ms, 140)) {
            ui_->nav_left();
        }
        if (keys.right.poll(key_down(VK_RIGHT) || key_down('D'), now_ms, 140)) {
            ui_->nav_right();
        }
        if (keys.select.poll(key_down(VK_RETURN) || key_down(VK_SPACE), now_ms, 220)) {
            ui_->nav_select();
        }
        if (keys.back.poll(key_down(VK_ESCAPE) || key_down(VK_BACK), now_ms, 0)) {
            ui_->nav_back();
        }
        if (keys.secondary.poll(key_down(VK_TAB), now_ms, 0)) {
            ui_->nav_secondary();
        }
    } else {
        keys.reset();
    }

    HudState hud{};
    if (hud_provider_) {
        hud = hud_provider_();
    }

    // larp runs the title at 3840x2160 and presents 1920x1080: the Win32
    // backend reports the window (1080p) while the swapchain backbuffer is the
    // 4K surface, so the UI would draw into the top-left quarter. Take the
    // surface size from the swapchain and let ImGui::Render() project to it.
    // The overlay keeps ImGui in the window's client space and scales its draw
    // data onto the real surface itself, so the menu is laid out and drawn in
    // that same design space.
    const float screen_w = io.DisplaySize.x;
    const float screen_h = io.DisplaySize.y;

    ImFont* body = font_body_ ? overlay_->custom_font(font_body_) : nullptr;
    ImFont* bold = font_bold_ ? overlay_->custom_font(font_bold_) : nullptr;
    ImFont* title = font_title_ ? overlay_->custom_font(font_title_) : nullptr;

    ui_->render(ImGui::GetForegroundDrawList(), screen_w, screen_h, title, body, bold, hud, dt);
}

} // namespace vise_menu
