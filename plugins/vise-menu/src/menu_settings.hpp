#pragma once

#include "input_nav.hpp"
#include "leonida_landmarks.hpp"
#include "menu_ui.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vise_menu {

inline constexpr std::size_t kMaxCustomBookmarks = 64u;
inline constexpr std::uintmax_t kMaxSettingsFileBytes = 512u * 1024u;
inline constexpr std::wstring_view kSettingsFileName = L"vise-menu-settings.json";

inline constexpr std::array<int, 4> kAllowedToggleKeyVks = {
    0x73, // VK_F4
    0x2D, // VK_INSERT
    0x74, // VK_F5
    0x24, // VK_HOME
};

struct QuickHotkeyChoice {
    int vk = 0;
    const char* label = "Off";
};

// Opt-in quick hotkey choices (default 0 = Off so zero collisions with Kerosene F5/F6/F7/F8/F11 or vise-mnk F2).
inline constexpr std::array<QuickHotkeyChoice, 19> kQuickHotkeyChoices = {{
    {0,    "Off"},
    {0x74, "F5"},
    {0x75, "F6"},
    {0x76, "F7"},
    {0x77, "F8"},
    {0x78, "F9"},
    {0x79, "F10"},
    {0x7A, "F11"},
    {0x7B, "F12"},
    {0x60, "Num 0"},
    {0x61, "Num 1"},
    {0x62, "Num 2"},
    {0x63, "Num 3"},
    {0x64, "Num 4"},
    {0x65, "Num 5"},
    {0x66, "Num 6"},
    {0x67, "Num 7"},
    {0x68, "Num 8"},
    {0x69, "Num 9"},
}};

[[nodiscard]] inline bool is_valid_quick_hotkey_vk(int vk) noexcept {
    for (const auto& c : kQuickHotkeyChoices) {
        if (c.vk == vk) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline int sanitize_quick_hotkey_vk(int vk) noexcept {
    return is_valid_quick_hotkey_vk(vk) ? vk : 0;
}

[[nodiscard]] inline int quick_hotkey_vk_to_index(int vk) noexcept {
    for (std::size_t i = 0u; i < kQuickHotkeyChoices.size(); ++i) {
        if (kQuickHotkeyChoices[i].vk == vk) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

[[nodiscard]] inline const char* quick_hotkey_vk_label(int vk) noexcept {
    for (const auto& c : kQuickHotkeyChoices) {
        if (c.vk == vk) {
            return c.label;
        }
    }
    return "Off";
}

struct CustomBookmark {
    std::string name;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float heading_rad = 0.0f;
};

struct TrainerPreferences {
    bool speedometer_enabled = false;
    bool speed_use_mph = false; // false = KM/H, true = MPH
    float fast_run_mult = 1.0f;
    bool super_jump = false;
    float boost_speed = 70.0f;
    int longarm_carry_limit = 2;
    float noclip_speed = 35.0f;
    float freecam_speed = 30.0f;
    bool save_toggles = true;
    bool godmode = false;
    bool never_wanted = false;
    bool infinite_ammo = false;
    bool vehicle_godmode = false;
    bool seatbelt = false;
    int noclip_hotkey_vk = 0;      // 0 = Off (opt-in)
    int freecam_hotkey_vk = 0;     // 0 = Off (opt-in)
    int waypoint_tp_hotkey_vk = 0; // 0 = Off (opt-in)
    int heal_hotkey_vk = 0;        // 0 = Off (opt-in)
    int firstperson_hotkey_vk = 0; // 0 = Off (opt-in)

    [[nodiscard]] int speedometer_mode() const noexcept {
        if (!speedometer_enabled) {
            return 0;
        }
        return speed_use_mph ? 2 : 1;
    }

    void set_speedometer_mode(int mode) noexcept {
        if (mode == 1) {
            speedometer_enabled = true;
            speed_use_mph = false;
        } else if (mode == 2) {
            speedometer_enabled = true;
            speed_use_mph = true;
        } else {
            speedometer_enabled = false;
        }
    }
};

struct MenuProfileData {
    MenuSettings ui{};
    TrainerPreferences prefs{};
    std::vector<CustomBookmark> bookmarks;
};

[[nodiscard]] inline MenuSettings sanitize_menu_settings(MenuSettings s) noexcept {
    const MenuSettings defaults{};
    s.theme = std::clamp(s.theme, 0, static_cast<int>(ThemeId::Count) - 1);
    s.width = std::isfinite(s.width) ? std::clamp(s.width, 0.18f, 0.30f) : defaults.width;
    s.ui_scale = sanitize_ui_scale(s.ui_scale);
    s.menu_opacity = sanitize_menu_opacity(s.menu_opacity);
    s.pos_x = std::isfinite(s.pos_x) ? std::clamp(s.pos_x, 0.01f, 0.75f) : defaults.pos_x;
    s.pos_y = std::isfinite(s.pos_y) ? std::clamp(s.pos_y, 0.01f, 0.40f) : defaults.pos_y;
    const bool valid_vk =
        std::find(kAllowedToggleKeyVks.begin(), kAllowedToggleKeyVks.end(), s.toggle_vk) !=
        kAllowedToggleKeyVks.end();
    if (!valid_vk) {
        s.toggle_vk = defaults.toggle_vk;
    }
    s.gamepad_combo = std::clamp(s.gamepad_combo, 0, static_cast<int>(GamepadCombo::Count) - 1);
    return s;
}

[[nodiscard]] inline TrainerPreferences sanitize_trainer_prefs(TrainerPreferences p) noexcept {
    p.fast_run_mult = std::isfinite(p.fast_run_mult)
        ? std::clamp(p.fast_run_mult, 1.0f, 3.0f)
        : 1.0f;
    p.boost_speed = std::isfinite(p.boost_speed)
        ? std::clamp(p.boost_speed, 30.0f, 150.0f)
        : 70.0f;
    p.longarm_carry_limit = std::clamp(p.longarm_carry_limit, 2, 50);
    p.noclip_speed = std::isfinite(p.noclip_speed)
        ? std::clamp(p.noclip_speed, 5.0f, 150.0f)
        : 35.0f;
    p.freecam_speed = std::isfinite(p.freecam_speed)
        ? std::clamp(p.freecam_speed, 5.0f, 150.0f)
        : 30.0f;
    p.noclip_hotkey_vk = sanitize_quick_hotkey_vk(p.noclip_hotkey_vk);
    p.freecam_hotkey_vk = sanitize_quick_hotkey_vk(p.freecam_hotkey_vk);
    p.waypoint_tp_hotkey_vk = sanitize_quick_hotkey_vk(p.waypoint_tp_hotkey_vk);
    p.heal_hotkey_vk = sanitize_quick_hotkey_vk(p.heal_hotkey_vk);
    p.firstperson_hotkey_vk = sanitize_quick_hotkey_vk(p.firstperson_hotkey_vk);
    return p;
}

namespace menu_settings_detail {

[[nodiscard]] inline std::string sanitize_bookmark_name(std::string_view raw) {
    std::string out;
    out.reserve(std::min<std::size_t>(raw.size(), 80u));
    for (char c : raw) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) {
            continue;
        }
        out.push_back(c);
        if (out.size() >= 80u) {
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

[[nodiscard]] inline std::string escape_json(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) >= 0x20u) {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

[[nodiscard]] inline bool parse_quoted_string(std::string_view text, std::size_t& pos, std::string& out) {
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    ++pos;
    std::string result;
    while (pos < text.size()) {
        const char c = text[pos++];
        if (c == '\\') {
            if (pos >= text.size()) {
                return false;
            }
            const char esc = text[pos++];
            switch (esc) {
                case 'n':  result.push_back('\n'); break;
                case 'r':  result.push_back('\r'); break;
                case 't':  result.push_back('\t'); break;
                case '"':  result.push_back('"');  break;
                case '\\': result.push_back('\\'); break;
                case '/':  result.push_back('/');  break;
                default:   result.push_back(esc);  break;
            }
        } else if (c == '"') {
            out = std::move(result);
            return true;
        } else {
            result.push_back(c);
        }
    }
    return false;
}

// Finds the matching closing delimiter ('}' or ']') for text[open_pos], respecting JSON strings & nesting.
[[nodiscard]] inline std::size_t find_matching_delim(std::string_view text,
                                                     std::size_t open_pos,
                                                     char open_ch,
                                                     char close_ch) noexcept {
    if (open_pos >= text.size() || text[open_pos] != open_ch) {
        return std::string_view::npos;
    }
    int depth = 0;
    bool in_string = false;
    for (std::size_t i = open_pos; i < text.size(); ++i) {
        const char c = text[i];
        if (in_string) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                in_string = false;
            }
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == open_ch) {
            ++depth;
        } else if (c == close_ch) {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::string_view::npos;
}

// Locates the value start index immediately after `"<key>" :` at depth 1 inside a JSON object slice.
[[nodiscard]] inline std::size_t find_member_value_pos(std::string_view obj, std::string_view key) noexcept {
    if (obj.size() < 2u || obj.front() != '{' || obj.back() != '}') {
        return std::string_view::npos;
    }
    std::size_t pos = 1u;
    const std::size_t end = obj.size() - 1u;

    auto skip_ws = [&]() noexcept {
        while (pos < end && std::isspace(static_cast<unsigned char>(obj[pos]))) {
            ++pos;
        }
    };

    while (pos < end) {
        skip_ws();
        if (pos < end && obj[pos] == ',') {
            ++pos;
            skip_ws();
        }
        if (pos >= end || obj[pos] != '"') {
            return std::string_view::npos;
        }
        std::string found_key;
        if (!parse_quoted_string(obj, pos, found_key)) {
            return std::string_view::npos;
        }
        skip_ws();
        if (pos >= end || obj[pos] != ':') {
            return std::string_view::npos;
        }
        ++pos;
        skip_ws();
        if (pos >= end) {
            return std::string_view::npos;
        }
        if (found_key == key) {
            return pos;
        }
        // Skip this member's value so nested keys with the same name never collide.
        const char vc = obj[pos];
        if (vc == '"') {
            std::string ignored;
            if (!parse_quoted_string(obj, pos, ignored)) {
                return std::string_view::npos;
            }
        } else if (vc == '{') {
            const std::size_t close = find_matching_delim(obj, pos, '{', '}');
            if (close == std::string_view::npos) {
                return std::string_view::npos;
            }
            pos = close + 1u;
        } else if (vc == '[') {
            const std::size_t close = find_matching_delim(obj, pos, '[', ']');
            if (close == std::string_view::npos) {
                return std::string_view::npos;
            }
            pos = close + 1u;
        } else {
            while (pos < end && obj[pos] != ',' && obj[pos] != '}' &&
                   !std::isspace(static_cast<unsigned char>(obj[pos]))) {
                ++pos;
            }
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] inline bool find_json_object(std::string_view parent,
                                           std::string_view key,
                                           std::string_view& out_obj) noexcept {
    const std::size_t vpos = find_member_value_pos(parent, key);
    if (vpos == std::string_view::npos || parent[vpos] != '{') {
        return false;
    }
    const std::size_t close = find_matching_delim(parent, vpos, '{', '}');
    if (close == std::string_view::npos) {
        return false;
    }
    out_obj = parent.substr(vpos, close - vpos + 1u);
    return true;
}

[[nodiscard]] inline bool find_json_array(std::string_view parent,
                                          std::string_view key,
                                          std::string_view& out_arr) noexcept {
    const std::size_t vpos = find_member_value_pos(parent, key);
    if (vpos == std::string_view::npos || parent[vpos] != '[') {
        return false;
    }
    const std::size_t close = find_matching_delim(parent, vpos, '[', ']');
    if (close == std::string_view::npos) {
        return false;
    }
    out_arr = parent.substr(vpos, close - vpos + 1u);
    return true;
}

[[nodiscard]] inline bool find_json_string(std::string_view obj,
                                           std::string_view key,
                                           std::string& out) {
    std::size_t vpos = find_member_value_pos(obj, key);
    if (vpos == std::string_view::npos) {
        return false;
    }
    return parse_quoted_string(obj, vpos, out);
}

[[nodiscard]] inline bool find_json_number(std::string_view obj,
                                           std::string_view key,
                                           double& out) {
    const std::size_t vpos = find_member_value_pos(obj, key);
    if (vpos == std::string_view::npos) {
        return false;
    }
    const std::string tail(obj.substr(vpos));
    char* end_ptr = nullptr;
    const double val = std::strtod(tail.c_str(), &end_ptr);
    if (end_ptr == tail.c_str() || !std::isfinite(val)) {
        return false;
    }
    out = val;
    return true;
}

[[nodiscard]] inline bool try_double_to_int(double v, int& out) noexcept {
    if (!std::isfinite(v) ||
        v < static_cast<double>(std::numeric_limits<int>::min()) ||
        v > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

[[nodiscard]] inline bool try_double_to_u32(double v, std::uint32_t& out) noexcept {
    if (!std::isfinite(v) ||
        v < 0.0 ||
        v > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

[[nodiscard]] inline bool try_double_to_float(double v, float& out) noexcept {
    if (!std::isfinite(v) ||
        v < static_cast<double>(std::numeric_limits<float>::lowest()) ||
        v > static_cast<double>(std::numeric_limits<float>::max())) {
        return false;
    }
    const float f = static_cast<float>(v);
    if (!std::isfinite(f)) {
        return false;
    }
    out = f;
    return true;
}

[[nodiscard]] inline bool find_json_bool(std::string_view obj,
                                         std::string_view key,
                                         bool& out) {
    const std::size_t vpos = find_member_value_pos(obj, key);
    if (vpos == std::string_view::npos) {
        return false;
    }
    if (obj.substr(vpos, 4u) == "true") {
        out = true;
        return true;
    }
    if (obj.substr(vpos, 5u) == "false") {
        out = false;
        return true;
    }
    double num = 0.0;
    if (find_json_number(obj, key, num)) {
        out = (num != 0.0);
        return true;
    }
    return false;
}

#ifdef _WIN32
inline void module_anchor_symbol() noexcept {}

[[nodiscard]] inline std::filesystem::path query_module_file_path(HMODULE mod) {
    std::wstring buf(512u, L'\0');
    for (;;) {
        const DWORD copied = ::GetModuleFileNameW(mod, buf.data(), static_cast<DWORD>(buf.size()));
        if (copied == 0u) {
            return {};
        }
        if (copied < buf.size() - 1u) {
            buf.resize(copied);
            return std::filesystem::path(std::move(buf));
        }
        if (buf.size() >= 32768u) {
            return {};
        }
        buf.resize(buf.size() * 2u);
    }
}
#endif

[[nodiscard]] inline bool is_safe_settings_path(const std::filesystem::path& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const auto fname = path.filename();
    if (fname.empty() || fname == L"." || fname == L"..") {
        return false;
    }
    // Reject explicit parent-traversal segments in the provided path.
    for (const auto& part : path) {
        if (part == L"..") {
            return false;
        }
    }
    std::error_code ec;
    if (path.has_parent_path()) {
        const auto parent = path.parent_path();
        const auto pst = std::filesystem::symlink_status(parent, ec);
        if (!ec && pst.type() != std::filesystem::file_type::not_found) {
            if (std::filesystem::is_symlink(pst) || !std::filesystem::is_directory(pst)) {
                return false;
            }
        }
    }
    ec.clear();
    const auto fst = std::filesystem::symlink_status(path, ec);
    if (!ec && fst.type() != std::filesystem::file_type::not_found) {
        if (std::filesystem::is_symlink(fst) || !std::filesystem::is_regular_file(fst)) {
            return false;
        }
    }
    return true;
}

// Writes `content` atomically by writing `<target>.tmp` and renaming over `<target>`.
// Ensures game crashes mid-write never corrupt saved settings or bookmarks.
[[nodiscard]] inline bool atomic_write_text_file(const std::filesystem::path& target,
                                                 std::string_view content) {
    if (!is_safe_settings_path(target)) {
        return false;
    }

    std::error_code ec;
    if (target.has_parent_path()) {
        const auto parent = target.parent_path();
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
        const auto pst = std::filesystem::symlink_status(parent, ec);
        if (ec || std::filesystem::is_symlink(pst) || !std::filesystem::is_directory(pst)) {
            return false;
        }
    }

    std::filesystem::path tmp = target;
    tmp += L".tmp";

    ec.clear();
    const auto tst = std::filesystem::symlink_status(tmp, ec);
    if (!ec && tst.type() != std::filesystem::file_type::not_found) {
        if (std::filesystem::is_symlink(tst) || std::filesystem::is_directory(tst)) {
            return false;
        }
    }

    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return false;
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }

#ifdef _WIN32
    if (::MoveFileExW(tmp.c_str(), target.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#else
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}

} // namespace menu_settings_detail

// Resolves `vise-menu-settings.json` next to `vise-menu.asi` (module_file_path),
// falling back to `<fallback_dir>/vise-menu-settings.json`.
[[nodiscard]] inline std::filesystem::path resolve_settings_path_from_paths(
    const std::filesystem::path& module_file_path,
    const std::filesystem::path& fallback_dir) {
    if (!module_file_path.empty()) {
        const auto mod_dir = module_file_path.parent_path();
        if (!mod_dir.empty()) {
            return mod_dir / kSettingsFileName;
        }
    }
    if (!fallback_dir.empty()) {
        return fallback_dir / kSettingsFileName;
    }
    return {};
}

[[nodiscard]] inline std::filesystem::path resolve_default_settings_path() {
    std::filesystem::path fallback_dir;
#ifdef _WIN32
    wchar_t* local_app_data = nullptr;
    std::size_t len = 0u;
    if (((local_app_data = _wgetenv(L"LOCALAPPDATA")) != nullptr && local_app_data[0] != L'\0')) {
        fallback_dir = std::filesystem::path(local_app_data) / L"VISE";
    } else {
        std::error_code ec;
        fallback_dir = std::filesystem::temp_directory_path(ec) / L"VISE";
    }

    HMODULE self_mod = nullptr;
    std::filesystem::path module_path;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&menu_settings_detail::module_anchor_symbol),
            &self_mod) != 0 &&
        self_mod != nullptr) {
        module_path = menu_settings_detail::query_module_file_path(self_mod);
    }
    return resolve_settings_path_from_paths(module_path, fallback_dir);
#else
    std::error_code ec;
    fallback_dir = std::filesystem::current_path(ec);
    return resolve_settings_path_from_paths({}, fallback_dir);
#endif
}

// Persistent, dependency-free JSON profile store for VISE Menu settings, favorite
// tuning sliders, and up to 64 custom Leonida teleport bookmarks.
class MenuSettingsStore {
public:
    static constexpr std::size_t kMaxBookmarks = kMaxCustomBookmarks;

    MenuSettingsStore() : file_path_(resolve_default_settings_path()) {}

    explicit MenuSettingsStore(std::filesystem::path file_path)
        : file_path_(std::move(file_path)) {}

    void set_path(std::filesystem::path file_path) {
        file_path_ = std::move(file_path);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return file_path_;
    }

    [[nodiscard]] const MenuProfileData& data() const noexcept {
        return data_;
    }

    void set_data(MenuProfileData profile) {
        profile.ui = sanitize_menu_settings(profile.ui);
        profile.prefs = sanitize_trainer_prefs(profile.prefs);
        std::vector<CustomBookmark> clean_bms;
        clean_bms.reserve(std::min<std::size_t>(profile.bookmarks.size(), kMaxBookmarks));
        for (auto& bm : profile.bookmarks) {
            if (clean_bms.size() >= kMaxBookmarks) {
                break;
            }
            if (!std::isfinite(bm.x) || !std::isfinite(bm.y) || !std::isfinite(bm.z)) {
                continue;
            }
            bm.heading_rad = std::isfinite(bm.heading_rad) ? bm.heading_rad : 0.0f;
            bm.name = menu_settings_detail::sanitize_bookmark_name(bm.name);
            if (bm.name.empty()) {
                bm.name = std::string(classify_leonida_region(bm.x, bm.y)) + " #" +
                          std::to_string(clean_bms.size() + 1u);
            }
            clean_bms.push_back(std::move(bm));
        }
        profile.bookmarks = std::move(clean_bms);
        data_ = std::move(profile);
    }

    void reset_settings_to_defaults(bool keep_bookmarks = true) {
        data_.ui = MenuSettings{};
        data_.prefs = TrainerPreferences{};
        if (!keep_bookmarks) {
            data_.bookmarks.clear();
        }
    }

    // Generates a unique auto-name using the Leonida region and sequential index,
    // e.g. "Vice City #1", "Port Gellhorn #2".
    [[nodiscard]] std::string make_auto_bookmark_name(float x, float y) const {
        const std::string region(classify_leonida_region(x, y));
        std::size_t idx = data_.bookmarks.size() + 1u;
        for (std::size_t attempt = 0u; attempt < kMaxBookmarks + 16u; ++attempt) {
            const std::string candidate = region + " #" + std::to_string(idx);
            const bool exists = std::any_of(
                data_.bookmarks.begin(), data_.bookmarks.end(),
                [&](const CustomBookmark& b) { return b.name == candidate; });
            if (!exists) {
                return candidate;
            }
            ++idx;
        }
        return region + " #" + std::to_string(idx);
    }

    // Appends a custom teleport bookmark (up to kMaxBookmarks = 64).
    // Returns the stored bookmark, or std::nullopt if coordinates are non-finite or cap is reached.
    [[nodiscard]] std::optional<CustomBookmark> add_bookmark(float x,
                                                             float y,
                                                             float z,
                                                             float heading_rad,
                                                             std::string name = {}) {
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
            return std::nullopt;
        }
        if (data_.bookmarks.size() >= kMaxBookmarks) {
            return std::nullopt;
        }
        CustomBookmark bm{};
        bm.x = x;
        bm.y = y;
        bm.z = z;
        bm.heading_rad = std::isfinite(heading_rad) ? heading_rad : 0.0f;
        bm.name = menu_settings_detail::sanitize_bookmark_name(name);
        if (bm.name.empty()) {
            bm.name = make_auto_bookmark_name(x, y);
        }
        data_.bookmarks.push_back(bm);
        return bm;
    }

    bool delete_bookmark(std::size_t index, std::string* out_removed_name = nullptr) {
        if (index >= data_.bookmarks.size()) {
            return false;
        }
        if (out_removed_name != nullptr) {
            *out_removed_name = data_.bookmarks[index].name;
        }
        data_.bookmarks.erase(data_.bookmarks.begin() + static_cast<std::ptrdiff_t>(index));
        return true;
    }

    bool delete_last_bookmark(std::string* out_removed_name = nullptr) {
        if (data_.bookmarks.empty()) {
            return false;
        }
        return delete_bookmark(data_.bookmarks.size() - 1u, out_removed_name);
    }

    void clear_bookmarks() noexcept {
        data_.bookmarks.clear();
    }

    [[nodiscard]] const std::vector<CustomBookmark>& bookmarks() const noexcept {
        return data_.bookmarks;
    }

    [[nodiscard]] std::string serialize_json() const {
        const MenuSettings ui = sanitize_menu_settings(data_.ui);
        const TrainerPreferences pr = sanitize_trainer_prefs(data_.prefs);

        char ui_buf[640]{};
        std::snprintf(ui_buf, sizeof(ui_buf),
                      "  \"ui\": {\n"
                      "    \"theme\": %d,\n"
                      "    \"pos_x\": %.4f,\n"
                      "    \"pos_y\": %.4f,\n"
                      "    \"width\": %.4f,\n"
                      "    \"ui_scale\": %.2f,\n"
                      "    \"menu_opacity\": %.2f,\n"
                      "    \"toggle_vk\": %d,\n"
                      "    \"show_telemetry_hud\": %s,\n"
                      "    \"gamepad_enabled\": %s,\n"
                      "    \"gamepad_combo\": %d,\n"
                      "    \"sound_haptics\": %s\n"
                      "  },\n",
                      ui.theme,
                      static_cast<double>(ui.pos_x),
                      static_cast<double>(ui.pos_y),
                      static_cast<double>(ui.width),
                      static_cast<double>(ui.ui_scale),
                      static_cast<double>(ui.menu_opacity),
                      ui.toggle_vk,
                      ui.show_telemetry_hud ? "true" : "false",
                      ui.gamepad_enabled ? "true" : "false",
                      ui.gamepad_combo,
                      ui.sound_haptics ? "true" : "false");

        char tuning_buf[1024]{};
        std::snprintf(tuning_buf, sizeof(tuning_buf),
                      "  \"tuning\": {\n"
                      "    \"speedometer_enabled\": %s,\n"
                      "    \"speed_use_mph\": %s,\n"
                      "    \"fast_run_mult\": %.2f,\n"
                      "    \"super_jump\": %s,\n"
                      "    \"boost_speed\": %.1f,\n"
                      "    \"longarm_carry_limit\": %d,\n"
                      "    \"noclip_speed\": %.1f,\n"
                      "    \"freecam_speed\": %.1f,\n"
                      "    \"save_toggles\": %s,\n"
                      "    \"godmode\": %s,\n"
                      "    \"never_wanted\": %s,\n"
                      "    \"infinite_ammo\": %s,\n"
                      "    \"vehicle_godmode\": %s,\n"
                      "    \"seatbelt\": %s,\n"
                      "    \"noclip_hotkey_vk\": %d,\n"
                      "    \"freecam_hotkey_vk\": %d,\n"
                      "    \"waypoint_tp_hotkey_vk\": %d,\n"
                      "    \"heal_hotkey_vk\": %d,\n"
                      "    \"firstperson_hotkey_vk\": %d\n"
                      "  },\n",
                      pr.speedometer_enabled ? "true" : "false",
                      pr.speed_use_mph ? "true" : "false",
                      static_cast<double>(pr.fast_run_mult),
                      pr.super_jump ? "true" : "false",
                      static_cast<double>(pr.boost_speed),
                      pr.longarm_carry_limit,
                      static_cast<double>(pr.noclip_speed),
                      static_cast<double>(pr.freecam_speed),
                      pr.save_toggles ? "true" : "false",
                      pr.godmode ? "true" : "false",
                      pr.never_wanted ? "true" : "false",
                      pr.infinite_ammo ? "true" : "false",
                      pr.vehicle_godmode ? "true" : "false",
                      pr.seatbelt ? "true" : "false",
                      pr.noclip_hotkey_vk,
                      pr.freecam_hotkey_vk,
                      pr.waypoint_tp_hotkey_vk,
                      pr.heal_hotkey_vk,
                      pr.firstperson_hotkey_vk);

        std::ostringstream os;
        os << "{\n"
           << "  \"version\": 1,\n"
           << ui_buf
           << tuning_buf
           << "  \"bookmarks\": [\n";

        const std::size_t count = std::min<std::size_t>(data_.bookmarks.size(), kMaxBookmarks);
        for (std::size_t i = 0u; i < count; ++i) {
            const auto& bm = data_.bookmarks[i];
            char coord_buf[192]{};
            std::snprintf(coord_buf, sizeof(coord_buf),
                          "\"x\": %.3f, \"y\": %.3f, \"z\": %.3f, \"heading_rad\": %.4f",
                          static_cast<double>(bm.x),
                          static_cast<double>(bm.y),
                          static_cast<double>(bm.z),
                          static_cast<double>(bm.heading_rad));
            os << "    {\"name\": \"" << menu_settings_detail::escape_json(bm.name) << "\", "
               << coord_buf << "}";
            if (i + 1u < count) {
                os << ",";
            }
            os << "\n";
        }
        os << "  ]\n"
           << "}\n";
        return os.str();
    }

    [[nodiscard]] static bool parse_json(std::string_view raw, MenuProfileData& out) {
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
        const std::size_t matching_end = menu_settings_detail::find_matching_delim(root, 0u, '{', '}');
        if (matching_end == std::string_view::npos || matching_end != root.size() - 1u) {
            return false;
        }

        MenuProfileData parsed{};
        bool recognized = false;

        auto parse_ui_fields = [&](std::string_view obj) {
            double num = 0.0;
            bool bval = false;
            if (menu_settings_detail::find_json_number(obj, "theme", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.ui.theme);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "pos_x", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.ui.pos_x);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "pos_y", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.ui.pos_y);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "width", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.ui.width);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "ui_scale", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.ui.ui_scale);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "menu_opacity", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.ui.menu_opacity);
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "toggle_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.ui.toggle_vk);
                recognized = true;
            }
            if (menu_settings_detail::find_json_bool(obj, "show_telemetry_hud", bval)) {
                parsed.ui.show_telemetry_hud = bval;
                recognized = true;
            }
            if (menu_settings_detail::find_json_bool(obj, "gamepad_enabled", bval)) {
                parsed.ui.gamepad_enabled = bval;
                recognized = true;
            }
            if (menu_settings_detail::find_json_number(obj, "gamepad_combo", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.ui.gamepad_combo);
                recognized = true;
            }
            if (menu_settings_detail::find_json_bool(obj, "sound_haptics", bval)) {
                parsed.ui.sound_haptics = bval;
                recognized = true;
            }
        };

        std::string_view ui_obj;
        if (menu_settings_detail::find_json_object(root, "ui", ui_obj)) {
            recognized = true;
            parse_ui_fields(ui_obj);
        } else {
            // Backward compatibility with flat vise-menu.json layout.
            parse_ui_fields(root);
        }

        std::string_view tuning_obj;
        if (menu_settings_detail::find_json_object(root, "tuning", tuning_obj)) {
            recognized = true;
            double num = 0.0;
            bool bval = false;
            if (menu_settings_detail::find_json_bool(tuning_obj, "speedometer_enabled", bval)) {
                parsed.prefs.speedometer_enabled = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "speed_use_mph", bval)) {
                parsed.prefs.speed_use_mph = bval;
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "fast_run_mult", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.prefs.fast_run_mult);
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "super_jump", bval)) {
                parsed.prefs.super_jump = bval;
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "boost_speed", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.prefs.boost_speed);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "longarm_carry_limit", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.longarm_carry_limit);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "noclip_speed", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.prefs.noclip_speed);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "freecam_speed", num)) {
                (void)menu_settings_detail::try_double_to_float(num, parsed.prefs.freecam_speed);
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "save_toggles", bval)) {
                parsed.prefs.save_toggles = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "godmode", bval)) {
                parsed.prefs.godmode = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "never_wanted", bval)) {
                parsed.prefs.never_wanted = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "infinite_ammo", bval)) {
                parsed.prefs.infinite_ammo = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "vehicle_godmode", bval)) {
                parsed.prefs.vehicle_godmode = bval;
            }
            if (menu_settings_detail::find_json_bool(tuning_obj, "seatbelt", bval)) {
                parsed.prefs.seatbelt = bval;
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "noclip_hotkey_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.noclip_hotkey_vk);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "freecam_hotkey_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.freecam_hotkey_vk);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "waypoint_tp_hotkey_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.waypoint_tp_hotkey_vk);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "heal_hotkey_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.heal_hotkey_vk);
            }
            if (menu_settings_detail::find_json_number(tuning_obj, "firstperson_hotkey_vk", num)) {
                (void)menu_settings_detail::try_double_to_int(num, parsed.prefs.firstperson_hotkey_vk);
            }
        }

        std::string_view bm_arr;
        if (menu_settings_detail::find_json_array(root, "bookmarks", bm_arr)) {
            recognized = true;
            std::size_t pos = 1u;
            const std::size_t arr_end = bm_arr.size() - 1u;
            while (pos < arr_end && parsed.bookmarks.size() < kMaxBookmarks) {
                while (pos < arr_end && bm_arr[pos] != '{') {
                    ++pos;
                }
                if (pos >= arr_end) {
                    break;
                }
                const std::size_t obj_close =
                    menu_settings_detail::find_matching_delim(bm_arr, pos, '{', '}');
                if (obj_close == std::string_view::npos || obj_close >= arr_end) {
                    return false;
                }
                const std::string_view bm_obj = bm_arr.substr(pos, obj_close - pos + 1u);
                pos = obj_close + 1u;

                CustomBookmark bm{};
                double x = 0.0;
                double y = 0.0;
                double z = 0.0;
                double h = 0.0;
                if (!menu_settings_detail::find_json_number(bm_obj, "x", x) ||
                    !menu_settings_detail::find_json_number(bm_obj, "y", y) ||
                    !menu_settings_detail::find_json_number(bm_obj, "z", z) ||
                    !menu_settings_detail::try_double_to_float(x, bm.x) ||
                    !menu_settings_detail::try_double_to_float(y, bm.y) ||
                    !menu_settings_detail::try_double_to_float(z, bm.z)) {
                    continue;
                }
                if (menu_settings_detail::find_json_number(bm_obj, "heading_rad", h) ||
                    menu_settings_detail::find_json_number(bm_obj, "heading", h)) {
                    (void)menu_settings_detail::try_double_to_float(h, bm.heading_rad);
                }
                (void)menu_settings_detail::find_json_string(bm_obj, "name", bm.name);
                bm.name = menu_settings_detail::sanitize_bookmark_name(bm.name);
                if (bm.name.empty()) {
                    bm.name = std::string(classify_leonida_region(bm.x, bm.y)) + " #" +
                              std::to_string(parsed.bookmarks.size() + 1u);
                }
                parsed.bookmarks.push_back(std::move(bm));
            }
        }

        if (!recognized) {
            return false;
        }

        parsed.ui = sanitize_menu_settings(parsed.ui);
        parsed.prefs = sanitize_trainer_prefs(parsed.prefs);
        out = std::move(parsed);
        return true;
    }

    // Loads profile from `file_path_`. On missing, corrupt, truncated, oversized, or unsafe file,
    // gracefully falls back to clean defaults and returns false.
    bool load() {
        if (!menu_settings_detail::is_safe_settings_path(file_path_)) {
            data_ = MenuProfileData{};
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::exists(file_path_, ec) || ec) {
            data_ = MenuProfileData{};
            return false;
        }
        const auto sz = std::filesystem::file_size(file_path_, ec);
        if (ec || sz == 0u || sz > kMaxSettingsFileBytes) {
            data_ = MenuProfileData{};
            return false;
        }

        std::ifstream ifs(file_path_, std::ios::binary);
        if (!ifs) {
            data_ = MenuProfileData{};
            return false;
        }
        std::ostringstream ss;
        ss << ifs.rdbuf();
        const std::string content = ss.str();

        MenuProfileData parsed{};
        if (!parse_json(content, parsed)) {
            data_ = MenuProfileData{};
            return false;
        }
        data_ = std::move(parsed);
        return true;
    }

    // Atomically persists the full profile (`<path>.tmp` then rename) to `file_path_`.
    [[nodiscard]] bool save() const {
        return menu_settings_detail::atomic_write_text_file(file_path_, serialize_json());
    }

private:
    std::filesystem::path file_path_;
    MenuProfileData data_{};
};

} // namespace vise_menu
