#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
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

// Matches vise-luau.asi DirectoryWatch limits and vise-manage.py constraints.
inline constexpr std::size_t kLuauActiveScriptLimit = 8u;
inline constexpr std::size_t kLuauMaxDirEntries     = 64u;
inline constexpr std::uintmax_t kLuauMaxScriptBytes = 64u * 1024u;

struct LuauScriptEntry {
    std::string filename;       // Exact filename, e.g. "storm_director.luau"
    std::string display_name;   // Friendly display label, e.g. "Storm Director"
    bool active = false;        // true = <scripts_dir>/<name>, false = <scripts_dir>/.disabled/<name>
    std::uintmax_t size_bytes = 0u;
    bool oversized = false;     // true if size_bytes > kLuauMaxScriptBytes
};

struct LuauExampleEntry {
    std::string filename;       // Exact filename under <scripts_dir>/examples/
    std::string display_name;   // Friendly display label
    bool already_installed = false; // true if filename already exists in scripts/ or scripts/.disabled/
    bool active_installed = false;  // true if filename already exists in scripts/
    std::uintmax_t size_bytes = 0u;
};

struct LuauScriptSnapshot {
    std::filesystem::path scripts_dir;
    bool scripts_dir_exists = false;
    bool scripts_dir_rejected = false; // true if scripts_dir is a symlink or non-directory
    std::vector<LuauScriptEntry> scripts;   // Alphabetical across active + disabled
    std::vector<LuauExampleEntry> examples; // Alphabetical under examples/
    std::size_t active_count = 0u;
    std::size_t disabled_count = 0u;
};

struct LuauActionResult {
    bool ok = false;
    std::string message;
};

namespace luau_detail {

[[nodiscard]] inline std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

[[nodiscard]] inline bool equals_icase_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool less_icase_ascii(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        const int ca = std::tolower(static_cast<unsigned char>(a[i]));
        const int cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb) {
            return ca < cb;
        }
    }
    if (a.size() != b.size()) {
        return a.size() < b.size();
    }
    return a < b;
}

[[nodiscard]] inline bool is_windows_reserved_stem(std::string_view stem) noexcept {
    static constexpr std::array<std::string_view, 22> kReserved = {{
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9",
    }};
    for (std::string_view r : kReserved) {
        if (equals_icase_ascii(stem, r)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool is_real_directory(const std::filesystem::path& p) noexcept {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec || std::filesystem::is_symlink(st)) {
        return false;
    }
    return std::filesystem::is_directory(st);
}

[[nodiscard]] inline bool is_real_regular_file(const std::filesystem::path& p) noexcept {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec || std::filesystem::is_symlink(st)) {
        return false;
    }
    return std::filesystem::is_regular_file(st);
}

[[nodiscard]] inline bool path_exists_any(const std::filesystem::path& p) noexcept {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec) {
        return false;
    }
    return st.type() != std::filesystem::file_type::not_found;
}

[[nodiscard]] inline bool is_direct_child_within_dir(const std::filesystem::path& base_dir,
                                                     const std::filesystem::path& candidate) noexcept {
    if (!is_real_directory(base_dir)) {
        return false;
    }
    std::error_code ec1;
    std::error_code ec2;
    const auto canon_base = std::filesystem::weakly_canonical(base_dir, ec1);
    const auto canon_cand = std::filesystem::weakly_canonical(candidate, ec2);
    if (ec1 || ec2 || canon_base.empty() || canon_cand.empty()) {
        return false;
    }
    if (canon_cand == canon_base) {
        return false;
    }
    const auto rel = canon_cand.lexically_relative(canon_base);
    if (rel.empty()) {
        return false;
    }
    // Must be a single filename component directly inside base_dir (no subdirs, no "..").
    std::size_t part_count = 0u;
    for (const auto& part : rel) {
        if (part == L".." || part == L"." || part.empty()) {
            return false;
        }
        ++part_count;
    }
    return part_count == 1u;
}

[[nodiscard]] inline std::string path_filename_utf8(const std::filesystem::path& p) {
    const auto u8 = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

[[nodiscard]] inline std::filesystem::path utf8_to_path(std::string_view utf8) {
    return std::filesystem::path(
        std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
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

} // namespace luau_detail

// Strictly validates a single top-level Luau script filename (e.g. "storm_director.luau").
// Rejects path traversal, separators, drive letters, hidden dotfiles, reserved device names,
// control characters, wildcards, and non-.luau extensions.
[[nodiscard]] inline bool is_valid_luau_filename(std::string_view name) noexcept {
    constexpr std::string_view kExt = ".luau";
    if (name.size() <= kExt.size() || name.size() > 128u) {
        return false;
    }
    if (name.front() == '.' || name.front() == ' ' || name.back() == ' ' || name.back() == '.') {
        return false;
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    for (char c : name) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) {
            return false;
        }
        switch (c) {
            case '/':
            case '\\':
            case ':':
            case '*':
            case '?':
            case '"':
            case '<':
            case '>':
            case '|':
                return false;
            default:
                break;
        }
    }
    const std::string_view tail = name.substr(name.size() - kExt.size());
    if (!luau_detail::equals_icase_ascii(tail, kExt)) {
        return false;
    }
    const std::string_view stem = name.substr(0u, name.size() - kExt.size());
    if (stem.empty()) {
        return false;
    }
    // Check both full stem and prefix before first dot against Windows reserved device names.
    const std::size_t first_dot = stem.find('.');
    const std::string_view base_stem = (first_dot == std::string_view::npos)
        ? stem
        : stem.substr(0u, first_dot);
    if (base_stem.empty() ||
        luau_detail::is_windows_reserved_stem(stem) ||
        luau_detail::is_windows_reserved_stem(base_stem)) {
        return false;
    }
    return true;
}

[[nodiscard]] inline std::string format_luau_display_name(std::string_view filename) {
    constexpr std::string_view kExt = ".luau";
    std::string_view stem = filename;
    if (stem.size() > kExt.size() &&
        luau_detail::equals_icase_ascii(stem.substr(stem.size() - kExt.size()), kExt)) {
        stem = stem.substr(0u, stem.size() - kExt.size());
    }
    std::string out;
    out.reserve(stem.size());
    bool cap_next = true;
    for (char c : stem) {
        if (c == '_' || c == '-') {
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
            cap_next = true;
        } else {
            const auto uc = static_cast<unsigned char>(c);
            if (cap_next && std::isalpha(uc)) {
                out.push_back(static_cast<char>(std::toupper(uc)));
                cap_next = false;
            } else {
                out.push_back(c);
                cap_next = (c == ' ');
            }
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out.empty() ? std::string(filename) : out;
}

[[nodiscard]] inline std::string format_script_size(std::uintmax_t bytes) {
    char buf[32]{};
    if (bytes < 1024u) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else {
        const double kb = static_cast<double>(bytes) / 1024.0;
        std::snprintf(buf, sizeof(buf), "%.1f KB", kb);
    }
    return std::string(buf);
}

// Resolves the VISE runner's scripts/ directory relative to the loaded vise-menu.asi
// module path (<asi_dir>/../scripts), falling back to <exe_dir>/scripts.
[[nodiscard]] inline std::filesystem::path resolve_scripts_dir_from_paths(
    const std::filesystem::path& module_file_path,
    const std::filesystem::path& exe_file_path) {
    std::filesystem::path cand_asi;
    if (!module_file_path.empty()) {
        const auto asi_dir = module_file_path.parent_path();
        if (!asi_dir.empty() && asi_dir.has_parent_path()) {
            const auto asi_root = asi_dir.parent_path();
            if (!asi_root.empty() && asi_root != asi_dir) {
                cand_asi = asi_root / L"scripts";
            }
        }
    }

    std::filesystem::path cand_exe;
    if (!exe_file_path.empty()) {
        const auto exe_dir = exe_file_path.parent_path();
        if (!exe_dir.empty()) {
            cand_exe = exe_dir / L"scripts";
        }
    }

    if (!cand_asi.empty() && luau_detail::is_real_directory(cand_asi)) {
        return cand_asi;
    }
    if (!cand_exe.empty() && luau_detail::is_real_directory(cand_exe)) {
        return cand_exe;
    }
    if (!cand_asi.empty()) {
        return cand_asi;
    }
    return cand_exe;
}

[[nodiscard]] inline std::filesystem::path resolve_default_scripts_dir() {
#ifdef _WIN32
    HMODULE self_mod = nullptr;
    std::filesystem::path module_path;
    if (::GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&luau_detail::module_anchor_symbol),
            &self_mod) != 0 &&
        self_mod != nullptr) {
        module_path = luau_detail::query_module_file_path(self_mod);
    }
    const std::filesystem::path exe_path = luau_detail::query_module_file_path(nullptr);
    return resolve_scripts_dir_from_paths(module_path, exe_path);
#else
    return std::filesystem::current_path() / "scripts";
#endif
}

// Standalone, thread-friendly manager for live Luau scripts under a VISE scripts/ folder.
// Operates strictly via filesystem moves/touches/copies so vise-luau.asi's directory watcher
// hot-loads, unloads, or reloads scripts cleanly with zero cross-plugin coupling.
class LuauScriptManager {
public:
    LuauScriptManager() : scripts_dir_(resolve_default_scripts_dir()) {}

    explicit LuauScriptManager(std::filesystem::path scripts_dir)
        : scripts_dir_(std::move(scripts_dir)) {}

    void set_scripts_dir(std::filesystem::path scripts_dir) {
        scripts_dir_ = std::move(scripts_dir);
    }

    [[nodiscard]] const std::filesystem::path& scripts_dir() const noexcept {
        return scripts_dir_;
    }

    [[nodiscard]] LuauScriptSnapshot scan() const {
        LuauScriptSnapshot snap{};
        snap.scripts_dir = scripts_dir_;

        if (scripts_dir_.empty()) {
            return snap;
        }

        std::error_code ec;
        const auto root_st = std::filesystem::symlink_status(scripts_dir_, ec);
        if (ec || root_st.type() == std::filesystem::file_type::not_found) {
            return snap;
        }
        if (std::filesystem::is_symlink(root_st) || !std::filesystem::is_directory(root_st)) {
            snap.scripts_dir_rejected = true;
            return snap;
        }
        snap.scripts_dir_exists = true;

        std::unordered_set<std::string> active_lower;
        std::unordered_set<std::string> all_lower;

        auto scan_folder = [&](const std::filesystem::path& dir, bool is_active) {
            if (!luau_detail::is_real_directory(dir)) {
                return;
            }
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(dir, iter_ec);
            std::filesystem::directory_iterator end;
            std::size_t visited = 0u;
            constexpr std::size_t kVisitCap = kLuauMaxDirEntries * 4u;

            for (; !iter_ec && it != end && visited < kVisitCap; it.increment(iter_ec), ++visited) {
                std::error_code st_ec;
                const auto entry_st = it->symlink_status(st_ec);
                if (st_ec || std::filesystem::is_symlink(entry_st) ||
                    !std::filesystem::is_regular_file(entry_st)) {
                    continue;
                }
                const std::string name = luau_detail::path_filename_utf8(it->path());
                if (!is_valid_luau_filename(name)) {
                    continue;
                }
                if (!luau_detail::is_direct_child_within_dir(dir, it->path())) {
                    continue;
                }

                const std::string lower = luau_detail::to_lower_ascii(name);
                if (!is_active && active_lower.contains(lower)) {
                    // Active copy takes precedence over a stale .disabled duplicate.
                    continue;
                }
                if (!all_lower.insert(lower).second) {
                    continue;
                }
                if (is_active) {
                    active_lower.insert(lower);
                }

                std::error_code sz_ec;
                const auto sz = std::filesystem::file_size(it->path(), sz_ec);
                LuauScriptEntry item{};
                item.filename = name;
                item.display_name = format_luau_display_name(name);
                item.active = is_active;
                item.size_bytes = sz_ec ? 0u : sz;
                item.oversized = !sz_ec && (sz > kLuauMaxScriptBytes);
                snap.scripts.push_back(std::move(item));
                if (is_active) {
                    ++snap.active_count;
                } else {
                    ++snap.disabled_count;
                }
            }
        };

        scan_folder(scripts_dir_, true);
        scan_folder(scripts_dir_ / L".disabled", false);

        std::sort(snap.scripts.begin(), snap.scripts.end(),
                  [](const LuauScriptEntry& a, const LuauScriptEntry& b) {
                      return luau_detail::less_icase_ascii(a.filename, b.filename);
                  });

        // Discover optional bundled examples under <scripts_dir>/examples/*.luau.
        const auto examples_dir = scripts_dir_ / L"examples";
        if (luau_detail::is_real_directory(examples_dir)) {
            std::error_code iter_ec;
            std::filesystem::directory_iterator it(examples_dir, iter_ec);
            std::filesystem::directory_iterator end;
            std::size_t visited = 0u;
            constexpr std::size_t kVisitCap = kLuauMaxDirEntries * 4u;
            std::unordered_set<std::string> seen_examples;

            for (; !iter_ec && it != end && visited < kVisitCap; it.increment(iter_ec), ++visited) {
                std::error_code st_ec;
                const auto entry_st = it->symlink_status(st_ec);
                if (st_ec || std::filesystem::is_symlink(entry_st) ||
                    !std::filesystem::is_regular_file(entry_st)) {
                    continue;
                }
                const std::string name = luau_detail::path_filename_utf8(it->path());
                if (!is_valid_luau_filename(name)) {
                    continue;
                }
                if (!luau_detail::is_direct_child_within_dir(examples_dir, it->path())) {
                    continue;
                }
                const std::string lower = luau_detail::to_lower_ascii(name);
                if (!seen_examples.insert(lower).second) {
                    continue;
                }

                std::error_code sz_ec;
                const auto sz = std::filesystem::file_size(it->path(), sz_ec);
                LuauExampleEntry ex{};
                ex.filename = name;
                ex.display_name = format_luau_display_name(name);
                ex.active_installed = active_lower.contains(lower);
                ex.already_installed = all_lower.contains(lower);
                ex.size_bytes = sz_ec ? 0u : sz;
                snap.examples.push_back(std::move(ex));
            }

            std::sort(snap.examples.begin(), snap.examples.end(),
                      [](const LuauExampleEntry& a, const LuauExampleEntry& b) {
                          return luau_detail::less_icase_ascii(a.filename, b.filename);
                      });
        }

        return snap;
    }

    // Moves <scripts_dir>/.disabled/<filename> -> <scripts_dir>/<filename>.
    [[nodiscard]] LuauActionResult enable_script(std::string_view filename) const {
        if (!is_valid_luau_filename(filename)) {
            return {false, "Rejected unsafe script filename"};
        }
        if (!luau_detail::is_real_directory(scripts_dir_)) {
            return {false, "Scripts directory is unavailable or invalid"};
        }
        const auto disabled_dir = scripts_dir_ / L".disabled";
        if (!luau_detail::is_real_directory(disabled_dir)) {
            return {false, "Disabled scripts folder not found"};
        }

        const auto rel = luau_detail::utf8_to_path(filename);
        const auto src = disabled_dir / rel;
        const auto dst = scripts_dir_ / rel;
        if (!luau_detail::is_direct_child_within_dir(disabled_dir, src) ||
            !luau_detail::is_direct_child_within_dir(scripts_dir_, dst)) {
            return {false, "Rejected script path outside managed folder"};
        }
        if (!luau_detail::is_real_regular_file(src)) {
            return {false, "Disabled script not found: " + std::string(filename)};
        }
        if (luau_detail::path_exists_any(dst)) {
            return {false, "Already active: " + std::string(filename)};
        }

        const auto snap = scan();
        if (snap.active_count >= kLuauActiveScriptLimit) {
            return {false, "Active script limit reached (8/8) - disable one first"};
        }

        std::error_code ec;
        std::filesystem::rename(src, dst, ec);
        if (ec) {
            return {false, "Failed to enable " + std::string(filename)};
        }
        return {true, "Enabled " + std::string(filename)};
    }

    // Moves <scripts_dir>/<filename> -> <scripts_dir>/.disabled/<filename>.
    [[nodiscard]] LuauActionResult disable_script(std::string_view filename) const {
        if (!is_valid_luau_filename(filename)) {
            return {false, "Rejected unsafe script filename"};
        }
        if (!luau_detail::is_real_directory(scripts_dir_)) {
            return {false, "Scripts directory is unavailable or invalid"};
        }

        const auto rel = luau_detail::utf8_to_path(filename);
        const auto src = scripts_dir_ / rel;
        if (!luau_detail::is_direct_child_within_dir(scripts_dir_, src) ||
            !luau_detail::is_real_regular_file(src)) {
            return {false, "Active script not found: " + std::string(filename)};
        }

        const auto disabled_dir = scripts_dir_ / L".disabled";
        std::error_code ec;
        const auto dis_st = std::filesystem::symlink_status(disabled_dir, ec);
        if (ec || dis_st.type() == std::filesystem::file_type::not_found) {
            std::error_code mk_ec;
            if (!std::filesystem::create_directory(disabled_dir, mk_ec) && mk_ec) {
                return {false, "Failed to create scripts/.disabled directory"};
            }
        } else if (std::filesystem::is_symlink(dis_st) || !std::filesystem::is_directory(dis_st)) {
            return {false, "Rejected unsafe scripts/.disabled path"};
        }

        const auto dst = disabled_dir / rel;
        if (!luau_detail::is_direct_child_within_dir(disabled_dir, dst)) {
            return {false, "Rejected script path outside .disabled folder"};
        }
        if (luau_detail::path_exists_any(dst)) {
            return {false, "Disabled copy already exists: " + std::string(filename)};
        }

        std::error_code mv_ec;
        std::filesystem::rename(src, dst, mv_ec);
        if (mv_ec) {
            return {false, "Failed to disable " + std::string(filename)};
        }
        return {true, "Disabled " + std::string(filename)};
    }

    [[nodiscard]] LuauActionResult toggle_script(std::string_view filename, bool enable) const {
        return enable ? enable_script(filename) : disable_script(filename);
    }

    // Touches an active script's last-write timestamp strictly forward to trigger hot-reload.
    [[nodiscard]] LuauActionResult reload_script(std::string_view filename) const {
        if (!is_valid_luau_filename(filename)) {
            return {false, "Rejected unsafe script filename"};
        }
        if (!luau_detail::is_real_directory(scripts_dir_)) {
            return {false, "Scripts directory is unavailable or invalid"};
        }

        const auto target = scripts_dir_ / luau_detail::utf8_to_path(filename);
        if (!luau_detail::is_direct_child_within_dir(scripts_dir_, target) ||
            !luau_detail::is_real_regular_file(target)) {
            return {false, "Active script not found: " + std::string(filename)};
        }

        std::error_code ec;
        const auto prev_time = std::filesystem::last_write_time(target, ec);
        if (ec) {
            return {false, "Failed to read timestamp: " + std::string(filename)};
        }
        const auto now = std::filesystem::file_time_type::clock::now();
        const auto next_time = (now > prev_time) ? now : (prev_time + std::chrono::seconds(1));
        std::filesystem::last_write_time(target, next_time, ec);
        if (ec) {
            return {false, "Failed to touch script: " + std::string(filename)};
        }
        return {true, "Hot-reloaded " + std::string(filename)};
    }

    [[nodiscard]] LuauActionResult reload_all_active() const {
        const auto snap = scan();
        if (!snap.scripts_dir_exists) {
            return {false, "Scripts directory is unavailable"};
        }
        if (snap.active_count == 0u) {
            return {false, "No active Luau scripts to reload"};
        }

        std::size_t reloaded = 0u;
        std::size_t failed = 0u;
        for (const auto& entry : snap.scripts) {
            if (!entry.active) {
                continue;
            }
            if (reload_script(entry.filename).ok) {
                ++reloaded;
            } else {
                ++failed;
            }
        }
        if (failed == 0u) {
            return {true, "Reloaded " + std::to_string(reloaded) + " active Luau script" +
                              (reloaded == 1u ? "" : "s") + " - hot-reload triggered"};
        }
        return {false, "Reloaded " + std::to_string(reloaded) + " script(s), " +
                           std::to_string(failed) + " failed"};
    }

    // Creates a clean starter .luau script directly inside <scripts_dir>/ (e.g. starter_demo.luau)
    // so modders can test hot-reload immediately without leaving the game.
    [[nodiscard]] LuauActionResult create_starter_script() const {
        if (scripts_dir_.empty()) {
            return {false, "Scripts directory is unavailable"};
        }
        std::error_code st_ec;
        const auto root_st = std::filesystem::symlink_status(scripts_dir_, st_ec);
        if (st_ec || root_st.type() == std::filesystem::file_type::not_found) {
            std::error_code mk_ec;
            if (!std::filesystem::create_directories(scripts_dir_, mk_ec) && mk_ec) {
                return {false, "Failed to create scripts directory"};
            }
        } else if (std::filesystem::is_symlink(root_st) || !std::filesystem::is_directory(root_st)) {
            return {false, "Rejected unsafe scripts directory"};
        }

        const auto snap = scan();
        if (snap.active_count >= kLuauActiveScriptLimit) {
            return {false, "Active script limit reached (8/8) - disable one first"};
        }

        std::string chosen_name;
        std::filesystem::path dst;
        for (int idx = 1; idx <= 16; ++idx) {
            const std::string cand = (idx == 1)
                ? std::string("starter_demo.luau")
                : ("starter_demo_" + std::to_string(idx) + ".luau");
            if (!is_valid_luau_filename(cand)) {
                continue;
            }
            const auto rel = luau_detail::utf8_to_path(cand);
            const auto cand_dst = scripts_dir_ / rel;
            const auto cand_dis = scripts_dir_ / L".disabled" / rel;
            if (!luau_detail::is_direct_child_within_dir(scripts_dir_, cand_dst)) {
                continue;
            }
            if (!luau_detail::path_exists_any(cand_dst) && !luau_detail::path_exists_any(cand_dis)) {
                chosen_name = cand;
                dst = cand_dst;
                break;
            }
        }
        if (chosen_name.empty()) {
            return {false, "Starter script slots full (starter_demo..starter_demo_16)"};
        }

        static constexpr const char* kStarterTemplate =
            "-- VISE Luau Starter Script (auto-generated by vise-menu)\n"
            "-- Edit and save this file while in-game to trigger instant hot-reload.\n"
            "\n"
            "local elapsed = 0\n"
            "vise.log_info(\"[starter_demo] Loaded successfully!\")\n"
            "\n"
            "vise.on_tick(function(dt)\n"
            "    elapsed += dt\n"
            "    if elapsed >= 10.0 then\n"
            "        elapsed = 0\n"
            "        vise.log_info(\"[starter_demo] Heartbeat tick active\")\n"
            "    end\n"
            "end)\n";

        std::ofstream out(dst, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return {false, "Failed to write " + chosen_name};
        }
        out << kStarterTemplate;
        out.flush();
        if (!out.good()) {
            return {false, "Failed to flush " + chosen_name};
        }
        return {true, "Created starter script: " + chosen_name};
    }

    // Copies <scripts_dir>/examples/<filename> into <scripts_dir>/<filename> to activate it live.
    [[nodiscard]] LuauActionResult install_example(std::string_view filename,
                                                   bool overwrite = false) const {
        if (!is_valid_luau_filename(filename)) {
            return {false, "Rejected unsafe example filename"};
        }
        if (!luau_detail::is_real_directory(scripts_dir_)) {
            return {false, "Scripts directory is unavailable or invalid"};
        }
        const auto examples_dir = scripts_dir_ / L"examples";
        if (!luau_detail::is_real_directory(examples_dir)) {
            return {false, "Examples folder not found"};
        }

        const auto rel = luau_detail::utf8_to_path(filename);
        const auto src = examples_dir / rel;
        const auto dst = scripts_dir_ / rel;
        if (!luau_detail::is_direct_child_within_dir(examples_dir, src) ||
            !luau_detail::is_direct_child_within_dir(scripts_dir_, dst)) {
            return {false, "Rejected example path outside managed folder"};
        }
        if (!luau_detail::is_real_regular_file(src)) {
            return {false, "Example script not found: " + std::string(filename)};
        }

        std::error_code sz_ec;
        const auto src_size = std::filesystem::file_size(src, sz_ec);
        if (sz_ec || src_size > kLuauMaxScriptBytes) {
            return {false, "Example exceeds 64 KB Luau script limit"};
        }

        std::error_code dst_st_ec;
        const auto dst_st = std::filesystem::symlink_status(dst, dst_st_ec);
        const bool dst_exists = !dst_st_ec && dst_st.type() != std::filesystem::file_type::not_found;
        if (dst_exists) {
            if (std::filesystem::is_symlink(dst_st) || !std::filesystem::is_regular_file(dst_st)) {
                return {false, "Rejected unsafe destination path"};
            }
            if (!overwrite) {
                return {false, "Already active: " + std::string(filename)};
            }
        } else {
            const auto disabled_copy = scripts_dir_ / L".disabled" / rel;
            if (!overwrite && luau_detail::path_exists_any(disabled_copy)) {
                return {false, "Already installed (disabled): " + std::string(filename)};
            }
            const auto snap = scan();
            if (snap.active_count >= kLuauActiveScriptLimit) {
                return {false, "Active script limit reached (8/8) - disable one first"};
            }
        }

        std::error_code cp_ec;
        const auto opts = overwrite
            ? std::filesystem::copy_options::overwrite_existing
            : std::filesystem::copy_options::none;
        if (!std::filesystem::copy_file(src, dst, opts, cp_ec) || cp_ec) {
            return {false, "Failed to install example: " + std::string(filename)};
        }
        return {true, "Installed & activated " + std::string(filename)};
    }

private:
    std::filesystem::path scripts_dir_;
};

} // namespace vise_menu
