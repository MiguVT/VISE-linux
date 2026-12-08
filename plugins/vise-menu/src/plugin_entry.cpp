#include "menu_ui.hpp"
#include "menu_overlay.hpp"
#include "plugin_menu_registry.hpp"
#include "trainer.hpp"

#include <vise.hpp>

#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace {

struct PluginRuntime {
    const vise_host_api_v1* host = nullptr;
    vise_handle_t tick_handle{};
    bool overlay_started = false;

    vise_menu::Trainer trainer;
    vise_menu::MenuUi ui;
    vise_menu::MenuOverlay overlay;

    // Cross-thread bridge: script thread queues toasts/settings; overlay thread drains
    // them inside the hud_provider callback right before MenuUi::render().
    std::mutex ui_bridge_mutex;
    std::deque<std::string> pending_toasts;
    std::optional<vise_menu::MenuSettings> pending_settings;
};

std::unique_ptr<PluginRuntime> g_runtime;

void VISE_CALL on_script_tick(void* user, double dt_seconds) {
    auto* rt = static_cast<PluginRuntime*>(user);
    if (rt == nullptr) {
        return;
    }
    try {
        rt->trainer.on_script_tick(dt_seconds);
    } catch (...) {
    }
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    try {
        vise::Host api(host);
        const auto checked = api.check();
        if (checked != VISE_OK) {
            return checked;
        }

        const auto filled = vise::fill_info(info, "vise-menu", "1.0.0", "VISE");
        if (filled != VISE_OK) {
            return filled;
        }

        if (g_runtime != nullptr) {
            return VISE_ERR_ALREADY_REGISTERED;
        }

        auto rt = std::make_unique<PluginRuntime>();
        rt->host = host;
        rt->trainer.attach_host(host);

        const auto initial_settings = rt->trainer.load_settings();
        rt->ui.set_settings(initial_settings);
        rt->ui.set_page_builder([raw = rt.get()](const std::string& menu_id) {
            return raw->trainer.build_page(menu_id);
        });

        rt->trainer.set_toast_sink([raw = rt.get()](std::string msg) {
            std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
            if (raw->pending_toasts.size() >= 8u) {
                raw->pending_toasts.pop_front();
            }
            raw->pending_toasts.push_back(std::move(msg));
        });

        rt->trainer.set_settings_sink([raw = rt.get()](const vise_menu::MenuSettings& s) {
            std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
            raw->pending_settings = s;
        });

        const auto tick_status = api.register_tick(&on_script_tick, rt.get(), &rt->tick_handle);
        if (tick_status != VISE_OK) {
            rt->trainer.set_toast_sink({});
            rt->trainer.set_settings_sink({});
            rt->trainer.detach_host();
            return tick_status;
        }

        // Only spin up the D3D11 overlay when live game natives are available.
        // Offline hosts (such as vise_menu_offline_smoke) suppress the overlay cleanly.
        if (api.has_natives()) {
            auto hud_provider = [raw = rt.get()]() -> vise_menu::HudState {
                std::deque<std::string> toasts;
                std::optional<vise_menu::MenuSettings> new_settings;
                {
                    std::lock_guard<std::mutex> lk(raw->ui_bridge_mutex);
                    toasts.swap(raw->pending_toasts);
                    new_settings.swap(raw->pending_settings);
                }
                if (new_settings.has_value()) {
                    raw->ui.set_settings(*new_settings);
                }
                for (auto& t : toasts) {
                    raw->ui.push_toast(std::move(t));
                }
                raw->trainer.set_menu_input_state(raw->ui.is_open(), raw->ui.is_filter_active());
                return raw->trainer.hud_snapshot();
            };

            auto on_quick_waypoint = [raw = rt.get()]() {
                raw->trainer.trigger_quick_waypoint();
            };

            rt->overlay_started = rt->overlay.start(&rt->ui, std::move(hud_provider), std::move(on_quick_waypoint));
            if (rt->overlay_started) {
                api.log(VISE_LOG_INFO, std::string("vise-menu loaded (live ") + rt->overlay.backend() + " overlay active; press F4 or Insert)");
            } else {
                api.log(VISE_LOG_WARN, "vise-menu loaded (live natives active, overlay failed to start)");
            }
        } else {
            api.log(VISE_LOG_INFO, "vise-menu loaded (offline mode; overlay suppressed)");
        }

        g_runtime = std::move(rt);
        return VISE_OK;
    } catch (...) {
        return VISE_ERR_INTERNAL;
    }
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    try {
        if (!g_runtime) {
            return;
        }

        auto rt = std::move(g_runtime);

        // Stop the overlay unconditionally so no render callback accesses MenuUi or Trainer during teardown.
        rt->overlay.stop();
        rt->overlay_started = false;
        vise_menu::global_plugin_menu_registry().clear();

        const vise_host_api_v1* active_host = host ? host : rt->host;
        if (active_host != nullptr) {
            vise::Host api(active_host);
            if (vise_handle_valid(rt->tick_handle)) {
                api.unregister_tick(rt->tick_handle);
                rt->tick_handle = {};
            }
        } else {
            rt->tick_handle = {};
        }

        rt->trainer.set_toast_sink({});
        rt->trainer.set_settings_sink({});
        rt->trainer.shutdown_restore();
        rt->trainer.detach_host();

        if (active_host != nullptr) {
            vise::Host(active_host).log(VISE_LOG_INFO, "vise-menu unloaded cleanly");
        }
    } catch (...) {
    }
}

extern "C" {

VISE_PLUGIN_EXPORT const vise_menu_ext_v1* VISE_CALL vise_menu_get_ext_v1(void) {
    return vise_menu::global_plugin_menu_ext_v1();
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_submenu(
    const char* page_id,
    const char* title,
    const char* description,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_submenu(
        page_id, title, description, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_unregister_submenu(
    vise_menu_ext_handle_t handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_unregister_submenu(handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_action(
    const char* page_id,
    const char* label,
    const char* description,
    vise_menu_action_fn fn,
    void* user,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_action(
        page_id, label, description, fn, user, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_register_toggle(
    const char* page_id,
    const char* label,
    const char* description,
    int32_t initial_value,
    vise_menu_toggle_fn fn,
    void* user,
    vise_menu_ext_handle_t* out_handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_register_toggle(
        page_id, label, description, initial_value, fn, user, out_handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_unregister_item(
    vise_menu_ext_handle_t handle) {
    return vise_menu::plugin_menu_abi_trampolines::ext_unregister_item(handle);
}

VISE_PLUGIN_EXPORT vise_status_t VISE_CALL vise_menu_set_toggle_state(
    vise_menu_ext_handle_t handle,
    int32_t enabled) {
    return vise_menu::plugin_menu_abi_trampolines::ext_set_toggle_state(handle, enabled);
}

} // extern "C"
