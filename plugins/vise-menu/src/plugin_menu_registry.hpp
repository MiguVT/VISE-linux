#pragma once

#include "menu_settings.hpp"

#include <vise.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif

#define VISE_MENU_EXT_ABI_MAJOR 1
#define VISE_MENU_EXT_ABI_MINOR 0

typedef uint64_t vise_menu_ext_handle_t;

typedef void (VISE_CALL *vise_menu_action_fn)(void* user);
typedef void (VISE_CALL *vise_menu_toggle_fn)(void* user, int32_t enabled);

/*
 * Append-only C11 extension vtable exported by vise-menu.asi via
 * `vise_menu_get_ext_v1()`. Allows third-party C++ .asi plugins to mount
 * custom submenus, actions, and toggles inside vise-menu without touching
 * sdk/include/vise.h or building their own D3D11 overlay.
 */
typedef struct vise_menu_ext_v1 {
    uint32_t size;
    uint16_t abi_major;
    uint16_t abi_minor;

    vise_status_t (VISE_CALL *register_submenu)(
        const char* page_id,
        const char* title,
        const char* description,
        vise_menu_ext_handle_t* out_handle);

    vise_status_t (VISE_CALL *unregister_submenu)(
        vise_menu_ext_handle_t handle);

    vise_status_t (VISE_CALL *register_action)(
        const char* page_id,
        const char* label,
        const char* description,
        vise_menu_action_fn fn,
        void* user,
        vise_menu_ext_handle_t* out_handle);

    vise_status_t (VISE_CALL *register_toggle)(
        const char* page_id,
        const char* label,
        const char* description,
        int32_t initial_value,
        vise_menu_toggle_fn fn,
        void* user,
        vise_menu_ext_handle_t* out_handle);

    vise_status_t (VISE_CALL *unregister_item)(
        vise_menu_ext_handle_t handle);

    vise_status_t (VISE_CALL *set_toggle_state)(
        vise_menu_ext_handle_t handle,
        int32_t enabled);
} vise_menu_ext_v1;

static inline int vise_menu_ext_compatible(const vise_menu_ext_v1* ext)
{
    if (!ext || ext->size < sizeof(vise_menu_ext_v1))
        return 0;
    if (ext->abi_major != VISE_MENU_EXT_ABI_MAJOR)
        return 0;
    return 1;
}

#ifdef __cplusplus
}
#endif

namespace vise_menu {

inline constexpr std::size_t kMaxExtSubmenus = 64u;
inline constexpr std::size_t kMaxExtItems = 512u;
inline constexpr std::uintmax_t kMaxCustomMenuJsonBytes = 256u * 1024u;
inline constexpr std::wstring_view kCustomMenuFileName = L"custom_menu.json";
inline constexpr std::wstring_view kCustomMenuCmdFileName = L"custom_menu_cmd.json";

enum class ExtSource : uint8_t {
    NativePlugin = 0,
    LuauJson = 1,
};

enum class ExtItemKind : uint8_t {
    Action = 0,
    Toggle = 1,
};

struct ExtSubmenuSnapshot {
    vise_menu_ext_handle_t handle = 0u;
    std::string page_id;
    std::string title;
    std::string description;
    ExtSource source = ExtSource::NativePlugin;
    std::size_t item_count = 0u;
};

struct ExtItemSnapshot {
    vise_menu_ext_handle_t handle = 0u;
    std::string page_id;
    std::string command_id;
    ExtItemKind kind = ExtItemKind::Action;
    std::string label;
    std::string description;
    bool toggle_state = false;
    ExtSource source = ExtSource::NativePlugin;
};

namespace plugin_menu_detail {

[[nodiscard]] inline std::string sanitize_ext_id(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), 64u));
    for (char c : raw) {
        const auto uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
            if (out.size() >= 64u) {
                break;
            }
        }
    }
    return out;
}

[[nodiscard]] inline std::string sanitize_ext_text(std::string_view raw, std::size_t max_len) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), max_len));
    for (char c : raw) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) {
            continue;
        }
        out.push_back(c);
        if (out.size() >= max_len) {
            break;
        }
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) {
        out.erase(out.begin());
    }
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] inline std::filesystem::path default_vise_appdata_dir() {
#ifdef _WIN32
    wchar_t* local_app_data = nullptr;
    std::size_t len = 0u;
    if (((local_app_data = _wgetenv(L"LOCALAPPDATA")) != nullptr && local_app_data[0] != L'\0')) {
        std::filesystem::path dir = std::filesystem::path(local_app_data) / L"VISE";
        return dir;
    }
    std::error_code ec;
    return std::filesystem::temp_directory_path(ec) / L"VISE";
#else
    std::error_code ec;
    return std::filesystem::temp_directory_path(ec) / "VISE";
#endif
}

} // namespace plugin_menu_detail

// Thread-safe, append-only registry for third-party C++ .asi plugins and
// JSON-bridged .luau scripts to mount custom submenus, actions, and toggles
// inside vise-menu.
class PluginMenuRegistry {
public:
    PluginMenuRegistry() {
        const auto dir = plugin_menu_detail::default_vise_appdata_dir();
        menu_json_path_ = dir / kCustomMenuFileName;
        cmd_json_path_ = dir / kCustomMenuCmdFileName;
    }

    PluginMenuRegistry(const PluginMenuRegistry&) = delete;
    PluginMenuRegistry& operator=(const PluginMenuRegistry&) = delete;

    void set_json_bridge_paths(std::filesystem::path menu_json_path,
                               std::filesystem::path cmd_json_path) {
        std::lock_guard<std::mutex> lk(mutex_);
        menu_json_path_ = std::move(menu_json_path);
        cmd_json_path_ = std::move(cmd_json_path);
        last_json_mtime_ = {};
        last_json_size_ = 0u;
        has_json_fingerprint_ = false;
    }

    [[nodiscard]] std::filesystem::path custom_menu_json_path() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return menu_json_path_;
    }

    [[nodiscard]] std::filesystem::path custom_menu_cmd_path() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return cmd_json_path_;
    }

    vise_status_t register_submenu(std::string_view page_id,
                                   std::string_view title,
                                   std::string_view description,
                                   vise_menu_ext_handle_t* out_handle,
                                   ExtSource source = ExtSource::NativePlugin) {
        if (!out_handle) {
            return VISE_ERR_INVALID_ARG;
        }
        *out_handle = 0u;

        const std::string clean_id = plugin_menu_detail::sanitize_ext_id(page_id);
        const std::string clean_title = plugin_menu_detail::sanitize_ext_text(title, 80u);
        const std::string clean_desc = plugin_menu_detail::sanitize_ext_text(description, 240u);
        if (clean_id.empty() || clean_title.empty()) {
            return VISE_ERR_INVALID_ARG;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        if (submenus_.size() >= kMaxExtSubmenus) {
            return VISE_ERR_OUT_OF_MEMORY;
        }
        for (const auto& sub : submenus_) {
            if (sub.page_id == clean_id) {
                return VISE_ERR_ALREADY_REGISTERED;
            }
        }

        const vise_menu_ext_handle_t handle = next_handle_++;
        SubmenuEntry entry{};
        entry.handle = handle;
        entry.page_id = clean_id;
        entry.title = clean_title;
        entry.description = clean_desc.empty()
            ? ("Custom submenu registered by " + std::string(source == ExtSource::LuauJson ? ".luau script." : "C++ plugin."))
            : clean_desc;
        entry.source = source;
        submenus_.push_back(std::move(entry));
        *out_handle = handle;
        return VISE_OK;
    }

    vise_status_t unregister_submenu(vise_menu_ext_handle_t handle) {
        if (handle == 0u) {
            return VISE_ERR_INVALID_ARG;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::find_if(submenus_.begin(), submenus_.end(),
                               [&](const SubmenuEntry& s) { return s.handle == handle; });
        if (it == submenus_.end()) {
            return VISE_ERR_NOT_FOUND;
        }
        const std::string removed_page_id = it->page_id;
        submenus_.erase(it);
        items_.erase(
            std::remove_if(items_.begin(), items_.end(),
                           [&](const ItemEntry& item) { return item.page_id == removed_page_id; }),
            items_.end());
        return VISE_OK;
    }

    vise_status_t register_action(std::string_view page_id,
                                  std::string_view label,
                                  std::string_view description,
                                  std::function<void()> callback,
                                  vise_menu_ext_handle_t* out_handle,
                                  ExtSource source = ExtSource::NativePlugin,
                                  std::string_view command_id = {}) {
        if (!out_handle) {
            return VISE_ERR_INVALID_ARG;
        }
        *out_handle = 0u;

        const std::string clean_page = plugin_menu_detail::sanitize_ext_id(page_id);
        const std::string clean_label = plugin_menu_detail::sanitize_ext_text(label, 80u);
        const std::string clean_desc = plugin_menu_detail::sanitize_ext_text(description, 240u);
        const std::string clean_cmd = plugin_menu_detail::sanitize_ext_id(command_id);
        if (clean_label.empty()) {
            return VISE_ERR_INVALID_ARG;
        }
        if (source == ExtSource::NativePlugin && !callback) {
            return VISE_ERR_INVALID_ARG;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        if (items_.size() >= kMaxExtItems) {
            return VISE_ERR_OUT_OF_MEMORY;
        }
        if (!clean_page.empty()) {
            const bool page_exists = std::any_of(
                submenus_.begin(), submenus_.end(),
                [&](const SubmenuEntry& s) { return s.page_id == clean_page; });
            if (!page_exists) {
                return VISE_ERR_NOT_FOUND;
            }
        }

        const vise_menu_ext_handle_t handle = next_handle_++;
        ItemEntry item{};
        item.handle = handle;
        item.page_id = clean_page;
        item.command_id = clean_cmd.empty() ? clean_label : clean_cmd;
        item.kind = ExtItemKind::Action;
        item.label = clean_label;
        item.description = clean_desc;
        item.source = source;
        item.on_action = std::move(callback);
        items_.push_back(std::move(item));
        *out_handle = handle;
        return VISE_OK;
    }

    vise_status_t register_toggle(std::string_view page_id,
                                  std::string_view label,
                                  std::string_view description,
                                  bool initial_value,
                                  std::function<void(bool)> callback,
                                  vise_menu_ext_handle_t* out_handle,
                                  ExtSource source = ExtSource::NativePlugin,
                                  std::string_view command_id = {}) {
        if (!out_handle) {
            return VISE_ERR_INVALID_ARG;
        }
        *out_handle = 0u;

        const std::string clean_page = plugin_menu_detail::sanitize_ext_id(page_id);
        const std::string clean_label = plugin_menu_detail::sanitize_ext_text(label, 80u);
        const std::string clean_desc = plugin_menu_detail::sanitize_ext_text(description, 240u);
        const std::string clean_cmd = plugin_menu_detail::sanitize_ext_id(command_id);
        if (clean_label.empty()) {
            return VISE_ERR_INVALID_ARG;
        }
        if (source == ExtSource::NativePlugin && !callback) {
            return VISE_ERR_INVALID_ARG;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        if (items_.size() >= kMaxExtItems) {
            return VISE_ERR_OUT_OF_MEMORY;
        }
        if (!clean_page.empty()) {
            const bool page_exists = std::any_of(
                submenus_.begin(), submenus_.end(),
                [&](const SubmenuEntry& s) { return s.page_id == clean_page; });
            if (!page_exists) {
                return VISE_ERR_NOT_FOUND;
            }
        }

        const vise_menu_ext_handle_t handle = next_handle_++;
        ItemEntry item{};
        item.handle = handle;
        item.page_id = clean_page;
        item.command_id = clean_cmd.empty() ? clean_label : clean_cmd;
        item.kind = ExtItemKind::Toggle;
        item.label = clean_label;
        item.description = clean_desc;
        item.toggle_state = initial_value;
        item.source = source;
        item.on_toggle = std::move(callback);
        items_.push_back(std::move(item));
        *out_handle = handle;
        return VISE_OK;
    }

    vise_status_t unregister_item(vise_menu_ext_handle_t handle) {
        if (handle == 0u) {
            return VISE_ERR_INVALID_ARG;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::find_if(items_.begin(), items_.end(),
                               [&](const ItemEntry& i) { return i.handle == handle; });
        if (it == items_.end()) {
            return VISE_ERR_NOT_FOUND;
        }
        items_.erase(it);
        return VISE_OK;
    }

    vise_status_t set_toggle_state(vise_menu_ext_handle_t handle, bool enabled) {
        if (handle == 0u) {
            return VISE_ERR_INVALID_ARG;
        }
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::find_if(items_.begin(), items_.end(),
                               [&](const ItemEntry& i) { return i.handle == handle; });
        if (it == items_.end() || it->kind != ExtItemKind::Toggle) {
            return VISE_ERR_NOT_FOUND;
        }
        it->toggle_state = enabled;
        return VISE_OK;
    }

    // Invokes an action item outside the registry lock so callbacks can safely
    // re-enter the registry without deadlocking.
    bool invoke_action(vise_menu_ext_handle_t handle) {
        std::function<void()> cb;
        bool is_luau = false;
        std::string menu_id;
        std::string item_id;
        std::filesystem::path cmd_path;
        uint64_t seq = 0u;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            auto it = std::find_if(items_.begin(), items_.end(),
                                   [&](const ItemEntry& i) { return i.handle == handle; });
            if (it == items_.end() || it->kind != ExtItemKind::Action) {
                return false;
            }
            cb = it->on_action;
            is_luau = (it->source == ExtSource::LuauJson);
            if (is_luau) {
                menu_id = it->page_id;
                item_id = it->command_id;
                cmd_path = cmd_json_path_;
                seq = ++cmd_seq_;
            }
        }
        if (is_luau && !cmd_path.empty()) {
            (void)write_luau_command(cmd_path, seq, menu_id, item_id, "action", false);
        }
        if (cb) {
            try {
                cb();
            } catch (...) {
            }
        }
        return true;
    }

    // Updates toggle state under lock and invokes the callback outside the lock.
    bool invoke_toggle(vise_menu_ext_handle_t handle, bool enabled) {
        std::function<void(bool)> cb;
        bool is_luau = false;
        std::string menu_id;
        std::string item_id;
        std::filesystem::path cmd_path;
        uint64_t seq = 0u;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            auto it = std::find_if(items_.begin(), items_.end(),
                                   [&](const ItemEntry& i) { return i.handle == handle; });
            if (it == items_.end() || it->kind != ExtItemKind::Toggle) {
                return false;
            }
            it->toggle_state = enabled;
            cb = it->on_toggle;
            is_luau = (it->source == ExtSource::LuauJson);
            if (is_luau) {
                menu_id = it->page_id;
                item_id = it->command_id;
                cmd_path = cmd_json_path_;
                seq = ++cmd_seq_;
            }
        }
        if (is_luau && !cmd_path.empty()) {
            (void)write_luau_command(cmd_path, seq, menu_id, item_id, "toggle", enabled);
        }
        if (cb) {
            try {
                cb(enabled);
            } catch (...) {
            }
        }
        return true;
    }

    [[nodiscard]] std::vector<ExtSubmenuSnapshot> snapshot_submenus() const {
        std::lock_guard<std::mutex> lk(mutex_);
        std::vector<ExtSubmenuSnapshot> out;
        out.reserve(submenus_.size());
        for (const auto& sub : submenus_) {
            std::size_t cnt = 0u;
            for (const auto& item : items_) {
                if (item.page_id == sub.page_id) {
                    ++cnt;
                }
            }
            out.push_back(ExtSubmenuSnapshot{
                sub.handle,
                sub.page_id,
                sub.title,
                sub.description,
                sub.source,
                cnt,
            });
        }
        return out;
    }

    [[nodiscard]] std::optional<ExtSubmenuSnapshot> find_submenu(std::string_view page_id) const {
        std::lock_guard<std::mutex> lk(mutex_);
        for (const auto& sub : submenus_) {
            if (sub.page_id == page_id) {
                std::size_t cnt = 0u;
                for (const auto& item : items_) {
                    if (item.page_id == sub.page_id) {
                        ++cnt;
                    }
                }
                return ExtSubmenuSnapshot{
                    sub.handle,
                    sub.page_id,
                    sub.title,
                    sub.description,
                    sub.source,
                    cnt,
                };
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::vector<ExtItemSnapshot> snapshot_items(std::string_view page_id) const {
        std::lock_guard<std::mutex> lk(mutex_);
        std::vector<ExtItemSnapshot> out;
        for (const auto& item : items_) {
            if (item.page_id == page_id) {
                out.push_back(ExtItemSnapshot{
                    item.handle,
                    item.page_id,
                    item.command_id,
                    item.kind,
                    item.label,
                    item.description,
                    item.toggle_state,
                    item.source,
                });
            }
        }
        return out;
    }

    [[nodiscard]] std::size_t submenu_count() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return submenus_.size();
    }

    [[nodiscard]] std::size_t item_count() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return items_.size();
    }

    [[nodiscard]] bool has_any_entries() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return !submenus_.empty() || !items_.empty();
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mutex_);
        submenus_.clear();
        items_.clear();
        has_json_fingerprint_ = false;
        last_json_mtime_ = {};
        last_json_size_ = 0u;
    }

    // Polls `%LOCALAPPDATA%\VISE\custom_menu.json` (or configured test path) and
    // refreshes LuauJson submenus/items without disturbing NativePlugin entries.
    bool sync_json_bridge(bool force = false) {
        std::filesystem::path menu_path;
        std::filesystem::file_time_type prev_mtime{};
        std::uintmax_t prev_size = 0u;
        bool had_fp = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            menu_path = menu_json_path_;
            prev_mtime = last_json_mtime_;
            prev_size = last_json_size_;
            had_fp = has_json_fingerprint_;
        }

        if (!menu_settings_detail::is_safe_settings_path(menu_path)) {
            return false;
        }

        std::error_code ec;
        if (!std::filesystem::exists(menu_path, ec) || ec) {
            if (had_fp || force) {
                std::lock_guard<std::mutex> lk(mutex_);
                remove_luau_entries_locked();
                has_json_fingerprint_ = false;
                last_json_mtime_ = {};
                last_json_size_ = 0u;
            }
            return false;
        }

        const auto fsize = std::filesystem::file_size(menu_path, ec);
        if (ec || fsize == 0u || fsize > kMaxCustomMenuJsonBytes) {
            return false;
        }
        const auto mtime = std::filesystem::last_write_time(menu_path, ec);
        if (ec) {
            return false;
        }
        if (!force && had_fp && mtime == prev_mtime && fsize == prev_size) {
            return false;
        }

        std::ifstream ifs(menu_path, std::ios::binary);
        if (!ifs) {
            return false;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string raw = ss.str();

        std::vector<ParsedJsonMenu> parsed_menus;
        if (!parse_custom_menu_json(raw, parsed_menus)) {
            return false;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        // Preserve existing toggle states for matching (page_id, command_id) keys.
        std::unordered_map<std::string, bool> prev_toggles;
        for (const auto& item : items_) {
            if (item.source == ExtSource::LuauJson && item.kind == ExtItemKind::Toggle) {
                prev_toggles[item.page_id + "|" + item.command_id] = item.toggle_state;
            }
        }

        remove_luau_entries_locked();

        for (const auto& pm : parsed_menus) {
            if (submenus_.size() >= kMaxExtSubmenus) {
                break;
            }
            const bool id_collision = std::any_of(
                submenus_.begin(), submenus_.end(),
                [&](const SubmenuEntry& s) { return s.page_id == pm.id; });
            if (id_collision) {
                continue;
            }

            SubmenuEntry sub{};
            sub.handle = next_handle_++;
            sub.page_id = pm.id;
            sub.title = pm.title;
            sub.description = pm.description.empty()
                ? "Custom submenu loaded from custom_menu.json (.luau bridge)."
                : pm.description;
            sub.source = ExtSource::LuauJson;
            submenus_.push_back(std::move(sub));

            for (const auto& pi : pm.items) {
                if (items_.size() >= kMaxExtItems) {
                    break;
                }
                ItemEntry item{};
                item.handle = next_handle_++;
                item.page_id = pm.id;
                item.command_id = pi.id;
                item.kind = pi.kind;
                item.label = pi.label;
                item.description = pi.description;
                item.source = ExtSource::LuauJson;
                if (pi.kind == ExtItemKind::Toggle) {
                    const auto prev_it = prev_toggles.find(pm.id + "|" + pi.id);
                    item.toggle_state = (prev_it != prev_toggles.end()) ? prev_it->second : pi.initial_value;
                }
                items_.push_back(std::move(item));
            }
        }

        last_json_mtime_ = mtime;
        last_json_size_ = fsize;
        has_json_fingerprint_ = true;
        return true;
    }

    struct ParsedJsonItem {
        std::string id;
        std::string label;
        std::string description;
        ExtItemKind kind = ExtItemKind::Action;
        bool initial_value = false;
    };

    struct ParsedJsonMenu {
        std::string id;
        std::string title;
        std::string description;
        std::vector<ParsedJsonItem> items;
    };

    [[nodiscard]] static bool parse_custom_menu_json(std::string_view raw,
                                                     std::vector<ParsedJsonMenu>& out_menus) {
        out_menus.clear();
        std::size_t start = 0u;
        while (start < raw.size() && std::isspace(static_cast<unsigned char>(raw[start]))) {
            ++start;
        }
        std::size_t end = raw.size();
        while (end > start && std::isspace(static_cast<unsigned char>(raw[end - 1u]))) {
            --end;
        }
        if (end <= start || raw[start] != '{' || raw[end - 1u] != '}') {
            return false;
        }
        const std::string_view root = raw.substr(start, end - start);
        if (menu_settings_detail::find_matching_delim(root, 0u, '{', '}') != root.size() - 1u) {
            return false;
        }

        std::string_view menus_arr;
        if (!menu_settings_detail::find_json_array(root, "menus", menus_arr)) {
            return false;
        }

        std::size_t pos = 1u;
        const std::size_t arr_end = menus_arr.size() - 1u;
        while (pos < arr_end && out_menus.size() < kMaxExtSubmenus) {
            while (pos < arr_end && menus_arr[pos] != '{') {
                ++pos;
            }
            if (pos >= arr_end) {
                break;
            }
            const std::size_t close = menu_settings_detail::find_matching_delim(menus_arr, pos, '{', '}');
            if (close == std::string_view::npos || close >= arr_end) {
                return false;
            }
            const std::string_view mobj = menus_arr.substr(pos, close - pos + 1u);
            pos = close + 1u;

            std::string raw_id;
            std::string raw_title;
            std::string raw_desc;
            if (!menu_settings_detail::find_json_string(mobj, "id", raw_id) ||
                !menu_settings_detail::find_json_string(mobj, "title", raw_title)) {
                continue;
            }
            (void)menu_settings_detail::find_json_string(mobj, "description", raw_desc);

            ParsedJsonMenu menu{};
            menu.id = plugin_menu_detail::sanitize_ext_id(raw_id);
            menu.title = plugin_menu_detail::sanitize_ext_text(raw_title, 80u);
            menu.description = plugin_menu_detail::sanitize_ext_text(raw_desc, 240u);
            if (menu.id.empty() || menu.title.empty()) {
                continue;
            }

            std::string_view items_arr;
            if (menu_settings_detail::find_json_array(mobj, "items", items_arr)) {
                std::size_t ipos = 1u;
                const std::size_t iend = items_arr.size() - 1u;
                while (ipos < iend && menu.items.size() < kMaxExtItems) {
                    while (ipos < iend && items_arr[ipos] != '{') {
                        ++ipos;
                    }
                    if (ipos >= iend) {
                        break;
                    }
                    const std::size_t iclose =
                        menu_settings_detail::find_matching_delim(items_arr, ipos, '{', '}');
                    if (iclose == std::string_view::npos || iclose >= iend) {
                        break;
                    }
                    const std::string_view iobj = items_arr.substr(ipos, iclose - ipos + 1u);
                    ipos = iclose + 1u;

                    std::string item_label;
                    if (!menu_settings_detail::find_json_string(iobj, "label", item_label)) {
                        continue;
                    }
                    std::string item_id;
                    std::string item_desc;
                    std::string item_type;
                    (void)menu_settings_detail::find_json_string(iobj, "id", item_id);
                    (void)menu_settings_detail::find_json_string(iobj, "description", item_desc);
                    (void)menu_settings_detail::find_json_string(iobj, "type", item_type);

                    ParsedJsonItem item{};
                    item.label = plugin_menu_detail::sanitize_ext_text(item_label, 80u);
                    if (item.label.empty()) {
                        continue;
                    }
                    item.id = plugin_menu_detail::sanitize_ext_id(item_id);
                    if (item.id.empty()) {
                        item.id = plugin_menu_detail::sanitize_ext_id(item.label);
                    }
                    item.description = plugin_menu_detail::sanitize_ext_text(item_desc, 240u);
                    if (item_type == "toggle") {
                        item.kind = ExtItemKind::Toggle;
                        bool bval = false;
                        if (menu_settings_detail::find_json_bool(iobj, "value", bval)) {
                            item.initial_value = bval;
                        }
                    } else {
                        item.kind = ExtItemKind::Action;
                    }
                    menu.items.push_back(std::move(item));
                }
            }

            out_menus.push_back(std::move(menu));
        }
        return true;
    }

private:
    struct SubmenuEntry {
        vise_menu_ext_handle_t handle = 0u;
        std::string page_id;
        std::string title;
        std::string description;
        ExtSource source = ExtSource::NativePlugin;
    };

    struct ItemEntry {
        vise_menu_ext_handle_t handle = 0u;
        std::string page_id;
        std::string command_id;
        ExtItemKind kind = ExtItemKind::Action;
        std::string label;
        std::string description;
        bool toggle_state = false;
        ExtSource source = ExtSource::NativePlugin;
        std::function<void()> on_action;
        std::function<void(bool)> on_toggle;
    };

    void remove_luau_entries_locked() {
        submenus_.erase(
            std::remove_if(submenus_.begin(), submenus_.end(),
                           [](const SubmenuEntry& s) { return s.source == ExtSource::LuauJson; }),
            submenus_.end());
        items_.erase(
            std::remove_if(items_.begin(), items_.end(),
                           [](const ItemEntry& i) { return i.source == ExtSource::LuauJson; }),
            items_.end());
    }

    static bool write_luau_command(const std::filesystem::path& cmd_path,
                                   uint64_t seq,
                                   std::string_view menu_id,
                                   std::string_view item_id,
                                   std::string_view type_str,
                                   bool value) {
        std::ostringstream os;
        os << "{\n"
           << "  \"seq\": " << seq << ",\n"
           << "  \"menu_id\": \"" << menu_settings_detail::escape_json(menu_id) << "\",\n"
           << "  \"item_id\": \"" << menu_settings_detail::escape_json(item_id) << "\",\n"
           << "  \"type\": \"" << menu_settings_detail::escape_json(type_str) << "\",\n"
           << "  \"value\": " << (value ? "true" : "false") << "\n"
           << "}\n";
        return menu_settings_detail::atomic_write_text_file(cmd_path, os.str());
    }

    mutable std::mutex mutex_;
    vise_menu_ext_handle_t next_handle_ = 1u;
    std::vector<SubmenuEntry> submenus_;
    std::vector<ItemEntry> items_;

    std::filesystem::path menu_json_path_;
    std::filesystem::path cmd_json_path_;
    std::filesystem::file_time_type last_json_mtime_{};
    std::uintmax_t last_json_size_ = 0u;
    bool has_json_fingerprint_ = false;
    uint64_t cmd_seq_ = 0u;
};

[[nodiscard]] inline PluginMenuRegistry& global_plugin_menu_registry() noexcept {
    static PluginMenuRegistry instance;
    return instance;
}

namespace plugin_menu_abi_trampolines {

inline vise_status_t VISE_CALL ext_register_submenu(const char* page_id,
                                                    const char* title,
                                                    const char* description,
                                                    vise_menu_ext_handle_t* out_handle) {
    if (!page_id || !title || !out_handle) {
        return VISE_ERR_INVALID_ARG;
    }
    return global_plugin_menu_registry().register_submenu(
        page_id, title, description ? description : "", out_handle, ExtSource::NativePlugin);
}

inline vise_status_t VISE_CALL ext_unregister_submenu(vise_menu_ext_handle_t handle) {
    return global_plugin_menu_registry().unregister_submenu(handle);
}

inline vise_status_t VISE_CALL ext_register_action(const char* page_id,
                                                   const char* label,
                                                   const char* description,
                                                   vise_menu_action_fn fn,
                                                   void* user,
                                                   vise_menu_ext_handle_t* out_handle) {
    if (!label || !fn || !out_handle) {
        return VISE_ERR_INVALID_ARG;
    }
    return global_plugin_menu_registry().register_action(
        page_id ? page_id : "",
        label,
        description ? description : "",
        [fn, user]() { fn(user); },
        out_handle,
        ExtSource::NativePlugin);
}

inline vise_status_t VISE_CALL ext_register_toggle(const char* page_id,
                                                   const char* label,
                                                   const char* description,
                                                   int32_t initial_value,
                                                   vise_menu_toggle_fn fn,
                                                   void* user,
                                                   vise_menu_ext_handle_t* out_handle) {
    if (!label || !fn || !out_handle) {
        return VISE_ERR_INVALID_ARG;
    }
    return global_plugin_menu_registry().register_toggle(
        page_id ? page_id : "",
        label,
        description ? description : "",
        initial_value != 0,
        [fn, user](bool enabled) { fn(user, enabled ? 1 : 0); },
        out_handle,
        ExtSource::NativePlugin);
}

inline vise_status_t VISE_CALL ext_unregister_item(vise_menu_ext_handle_t handle) {
    return global_plugin_menu_registry().unregister_item(handle);
}

inline vise_status_t VISE_CALL ext_set_toggle_state(vise_menu_ext_handle_t handle,
                                                   int32_t enabled) {
    return global_plugin_menu_registry().set_toggle_state(handle, enabled != 0);
}

} // namespace plugin_menu_abi_trampolines

[[nodiscard]] inline const vise_menu_ext_v1* global_plugin_menu_ext_v1() noexcept {
    static const vise_menu_ext_v1 kTable = {
        sizeof(vise_menu_ext_v1),
        VISE_MENU_EXT_ABI_MAJOR,
        VISE_MENU_EXT_ABI_MINOR,
        &plugin_menu_abi_trampolines::ext_register_submenu,
        &plugin_menu_abi_trampolines::ext_unregister_submenu,
        &plugin_menu_abi_trampolines::ext_register_action,
        &plugin_menu_abi_trampolines::ext_register_toggle,
        &plugin_menu_abi_trampolines::ext_unregister_item,
        &plugin_menu_abi_trampolines::ext_set_toggle_state,
    };
    return &kTable;
}

} // namespace vise_menu
