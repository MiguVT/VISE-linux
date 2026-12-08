#include "overlay_dx12.hpp"

#include "input_nav.hpp"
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
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace vise_menu {

namespace {

using Clock = std::chrono::steady_clock;

constexpr DWORD kSndAsync = 0x0001u;
constexpr DWORD kSndNoDefault = 0x0002u;
constexpr DWORD kSndMemory = 0x0004u;

bool key_down(int vk) noexcept {
    return vk > 0 && vk < 256 && (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// XInput, resolved at runtime: the VISE proxy's raw-state export preferred so
// the menu still sees buttons the trainer suppresses for the game.
struct XInputGamepadRaw {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
struct XInputStateRaw {
    DWORD dwPacketNumber;
    XInputGamepadRaw Gamepad;
};
static_assert(sizeof(XInputStateRaw) == 16);

using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputStateRaw*);
using XInputSetSuppressMaskFn = void(WINAPI*)(std::uint16_t);

class XInputPad {
public:
    XInputPad() {
        static constexpr const wchar_t* kDlls[] = {
            L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll",
        };
        for (const wchar_t* dll : kDlls) {
            module_ = LoadLibraryW(dll);
            if (module_ == nullptr) {
                continue;
            }
            get_state_ = reinterpret_cast<XInputGetStateFn>(
                GetProcAddress(module_, "vise_xinput_get_raw_state"));
            raw_available_ = get_state_ != nullptr;
            if (get_state_ == nullptr) {
                get_state_ = reinterpret_cast<XInputGetStateFn>(
                    GetProcAddress(module_, "XInputGetState"));
            }
            set_suppress_mask_ = reinterpret_cast<XInputSetSuppressMaskFn>(
                GetProcAddress(module_, "vise_xinput_set_suppress_mask"));
            set_state_ = reinterpret_cast<XInputSetStateFn>(
                GetProcAddress(module_, "XInputSetState"));
            if (get_state_ != nullptr) {
                break;
            }
            FreeLibrary(module_);
            module_ = nullptr;
        }
    }
    ~XInputPad() {
        if (module_ != nullptr) {
            FreeLibrary(module_);
        }
    }
    XInputPad(const XInputPad&) = delete;
    XInputPad& operator=(const XInputPad&) = delete;

    void vibrate(std::uint16_t left, std::uint16_t right) const {
        if (set_state_ == nullptr || !has_slot_) {
            return;
        }
        struct Vibration { WORD left; WORD right; } vib{left, right};
        set_state_(active_slot_, &vib);
    }

    // Hides the given buttons from the game's XInputGetState (the VISE proxy
    // keeps them visible to poll() through its raw-state export).
    void set_suppress_mask(std::uint16_t mask) const {
        // Only when the raw reader exists: otherwise the mask would hide the
        // buttons from the menu too.
        if (set_suppress_mask_ != nullptr && raw_available_) {
            set_suppress_mask_(mask);
        }
    }

    // Buttons of the first slot that answers, 0 when there is no pad.
    WORD poll() const {
        if (get_state_ == nullptr) {
            return 0;
        }
        for (DWORD slot = 0; slot < 4u; ++slot) {
            XInputStateRaw state{};
            if (get_state_(slot, &state) == ERROR_SUCCESS) {
                active_slot_ = slot;
                has_slot_ = true;
                return state.Gamepad.wButtons;
            }
        }
        return 0;
    }

private:
    HMODULE module_ = nullptr;
    XInputGetStateFn get_state_ = nullptr;
    XInputSetSuppressMaskFn set_suppress_mask_ = nullptr;
    using XInputSetStateFn = DWORD(WINAPI*)(DWORD, void*);
    XInputSetStateFn set_state_ = nullptr;
    mutable DWORD active_slot_ = 0;
    mutable bool has_slot_ = false;
    bool raw_available_ = false;
};


// In-memory IAT guard on the host runner's USER32.dll!GetAsyncKeyState import:
// runners that poll keyboard state directly (rather than through window
// messages) still see the menu's keys as up while it is open. Only the host
// executable's slot is patched, never our own.
using HostGetAsyncKeyStateFn = SHORT(WINAPI*)(int);
std::atomic<bool> g_host_menu_open{false};
std::atomic<bool> g_host_filter_active{false};
std::atomic<HostGetAsyncKeyStateFn> g_host_original{nullptr};

SHORT WINAPI hooked_host_get_async_key_state(int vkey) {
    if (vkey >= 0 && g_host_menu_open.load(std::memory_order_acquire) &&
        should_suppress_game_vk(static_cast<std::uint32_t>(vkey), true,
                                g_host_filter_active.load(std::memory_order_acquire))) {
        return 0;
    }
    const auto original = g_host_original.load(std::memory_order_acquire);
    return original ? original(vkey) : 0;
}

class HostKeyIatGuard {
public:
    HostKeyIatGuard() { install(); }
    ~HostKeyIatGuard() { uninstall(); }

    void update(bool menu_open, bool filter_active) noexcept {
        g_host_menu_open.store(menu_open, std::memory_order_release);
        g_host_filter_active.store(filter_active, std::memory_order_release);
    }

    void uninstall() noexcept {
        g_host_menu_open.store(false, std::memory_order_release);
        g_host_filter_active.store(false, std::memory_order_release);
        if (slot_ == nullptr) {
            return;
        }
        const auto original = g_host_original.load(std::memory_order_acquire);
        if (original != nullptr) {
            DWORD old_prot = 0;
            if (VirtualProtect(slot_, sizeof(void*), PAGE_READWRITE, &old_prot)) {
                if (*slot_ == reinterpret_cast<void*>(&hooked_host_get_async_key_state)) {
                    *slot_ = reinterpret_cast<void*>(original);
                }
                DWORD ignored = 0;
                VirtualProtect(slot_, sizeof(void*), old_prot, &ignored);
            }
        }
        slot_ = nullptr;
    }

private:
    void install() noexcept {
        HMODULE host = GetModuleHandleW(nullptr);
        if (host == nullptr) {
            return;
        }
        auto* base = reinterpret_cast<std::uint8_t*>(host);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return;
        }
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return;
        }
        const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imports.VirtualAddress == 0u || imports.Size == 0u) {
            return;
        }
        auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
        for (; desc->Name != 0u; ++desc) {
            const char* dll = reinterpret_cast<const char*>(base + desc->Name);
            if (dll == nullptr || _stricmp(dll, "user32.dll") != 0) {
                continue;
            }
            const DWORD thunk_rva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
            auto* original_thunk = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + thunk_rva);
            auto* iat_thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
            for (; original_thunk->u1.AddressOfData != 0u; ++original_thunk, ++iat_thunk) {
                if (IMAGE_SNAP_BY_ORDINAL(original_thunk->u1.Ordinal)) {
                    continue;
                }
                const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + original_thunk->u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(name->Name), "GetAsyncKeyState") != 0) {
                    continue;
                }
                auto** slot = reinterpret_cast<void**>(&iat_thunk->u1.Function);
                auto original_fn = reinterpret_cast<HostGetAsyncKeyStateFn>(*slot);
                if (original_fn == nullptr || original_fn == &hooked_host_get_async_key_state) {
                    return;
                }
                g_host_original.store(original_fn, std::memory_order_release);
                DWORD old_prot = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) {
                    *slot = reinterpret_cast<void*>(&hooked_host_get_async_key_state);
                    DWORD ignored = 0;
                    VirtualProtect(slot, sizeof(void*), old_prot, &ignored);
                    slot_ = slot;
                }
                return;
            }
        }
    }

    void** slot_ = nullptr;
};

// Tiny synthesized UI clicks, as the D3D11 overlay plays them.
class MenuSoundPlayer {
public:
    using PlaySoundWFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);

    MenuSoundPlayer() {
        winmm_ = LoadLibraryW(L"winmm.dll");
        if (winmm_ != nullptr) {
            play_sound_ = reinterpret_cast<PlaySoundWFn>(GetProcAddress(winmm_, "PlaySoundW"));
        }
        if (play_sound_ != nullptr) {
            wav_open_ = build_tone_wav(520.0f, 780.0f, 42, 0.13f);
            wav_close_ = build_tone_wav(660.0f, 440.0f, 38, 0.12f);
            wav_nav_ = build_tone_wav(880.0f, 880.0f, 14, 0.09f);
            wav_select_ = build_tone_wav(1040.0f, 1180.0f, 24, 0.13f);
            wav_back_ = build_tone_wav(480.0f, 400.0f, 22, 0.11f);
            wav_toggle_on_ = build_tone_wav(740.0f, 990.0f, 26, 0.12f);
            wav_toggle_off_ = build_tone_wav(720.0f, 500.0f, 26, 0.11f);
            wav_slider_ = build_tone_wav(940.0f, 940.0f, 11, 0.08f);
            wav_favorite_ = build_tone_wav(920.0f, 1340.0f, 44, 0.14f);
        }
    }
    ~MenuSoundPlayer() {
        if (play_sound_ != nullptr) {
            (void)play_sound_(nullptr, nullptr, 0u);
        }
        if (winmm_ != nullptr) {
            FreeLibrary(winmm_);
        }
    }
    MenuSoundPlayer(const MenuSoundPlayer&) = delete;
    MenuSoundPlayer& operator=(const MenuSoundPlayer&) = delete;

    void play(MenuSoundEvent ev) const noexcept {
        if (play_sound_ == nullptr) {
            return;
        }
        const std::vector<std::uint8_t>* buffer = nullptr;
        switch (ev) {
            case MenuSoundEvent::Open: buffer = &wav_open_; break;
            case MenuSoundEvent::Close: buffer = &wav_close_; break;
            case MenuSoundEvent::Navigate: buffer = &wav_nav_; break;
            case MenuSoundEvent::Select: buffer = &wav_select_; break;
            case MenuSoundEvent::Back: buffer = &wav_back_; break;
            case MenuSoundEvent::ToggleOn: buffer = &wav_toggle_on_; break;
            case MenuSoundEvent::ToggleOff: buffer = &wav_toggle_off_; break;
            case MenuSoundEvent::SliderStep: buffer = &wav_slider_; break;
            case MenuSoundEvent::Favorite: buffer = &wav_favorite_; break;
            default: return;
        }
        if (buffer != nullptr && !buffer->empty()) {
            (void)play_sound_(reinterpret_cast<LPCWSTR>(buffer->data()), nullptr,
                              kSndMemory | kSndAsync | kSndNoDefault);
        }
    }

private:
    static std::vector<std::uint8_t> build_tone_wav(float freq_start, float freq_end,
                                                    int duration_ms, float gain) {
        constexpr std::uint32_t kSampleRate = 22050u;
        constexpr float kTwoPi = 6.28318530717958647692f;
        const std::uint32_t samples = std::max<std::uint32_t>(
            64u, static_cast<std::uint32_t>((kSampleRate * static_cast<std::uint32_t>(duration_ms)) / 1000u));
        const std::uint32_t data_bytes = samples * sizeof(std::int16_t);
        const std::uint32_t riff_size = 36u + data_bytes;

        std::vector<std::uint8_t> out(44u + data_bytes, 0u);
        auto write_u16 = [&](size_t off, std::uint16_t v) {
            std::memcpy(out.data() + off, &v, sizeof(v));
        };
        auto write_u32 = [&](size_t off, std::uint32_t v) {
            std::memcpy(out.data() + off, &v, sizeof(v));
        };

        std::memcpy(out.data() + 0u, "RIFF", 4u);
        write_u32(4u, riff_size);
        std::memcpy(out.data() + 8u, "WAVEfmt ", 8u);
        write_u32(16u, 16u);
        write_u16(20u, 1u);
        write_u16(22u, 1u);
        write_u32(24u, kSampleRate);
        write_u32(28u, kSampleRate * 2u);
        write_u16(32u, 2u);
        write_u16(34u, 16u);
        std::memcpy(out.data() + 36u, "data", 4u);
        write_u32(40u, data_bytes);

        float phase = 0.0f;
        for (std::uint32_t i = 0u; i < samples; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(samples);
            const float freq = freq_start + (freq_end - freq_start) * t;
            phase += (kTwoPi * freq) / static_cast<float>(kSampleRate);
            const float attack = std::min(1.0f, t * 18.0f);
            const float decay = std::exp(-4.5f * t);
            const float sample_f = std::sin(phase) * gain * attack * decay;
            const int sample_i = std::clamp(static_cast<int>(std::lround(sample_f * 32767.0f)), -32767, 32767);
            const auto sample_s16 = static_cast<std::int16_t>(sample_i);
            std::memcpy(out.data() + 44u + static_cast<size_t>(i) * 2u, &sample_s16, sizeof(sample_s16));
        }
        return out;
    }

    HMODULE winmm_ = nullptr;
    PlaySoundWFn play_sound_ = nullptr;
    std::vector<std::uint8_t> wav_open_;
    std::vector<std::uint8_t> wav_close_;
    std::vector<std::uint8_t> wav_nav_;
    std::vector<std::uint8_t> wav_select_;
    std::vector<std::uint8_t> wav_back_;
    std::vector<std::uint8_t> wav_toggle_on_;
    std::vector<std::uint8_t> wav_toggle_off_;
    std::vector<std::uint8_t> wav_slider_;
    std::vector<std::uint8_t> wav_favorite_;
};

MenuSoundPlayer& menu_sound() {
    static MenuSoundPlayer player;
    return player;
}

bool g_last_input_was_gamepad = false;
XInputPad* g_pad = nullptr;
std::uint32_t g_pulse_until_ms = 0;
std::uint16_t g_pulse_left = 0;
std::uint16_t g_pulse_right = 0;

// Printable character for a virtual key, as the D3D11 overlay's filter does.
char filter_char_for(int vk, bool shift) noexcept {
    if (vk >= 'A' && vk <= 'Z') {
        return shift ? static_cast<char>(vk) : static_cast<char>(vk + ('a' - 'A'));
    }
    if (vk >= '0' && vk <= '9' && !shift) {
        return static_cast<char>(vk);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9 && !shift) {
        return static_cast<char>('0' + (vk - VK_NUMPAD0));
    }
    switch (vk) {
        case VK_SPACE: return ' ';
        case VK_OEM_MINUS: return shift ? '_' : '-';
        case VK_OEM_PERIOD: return shift ? '>' : '.';
        case VK_OEM_COMMA: return shift ? '<' : ',';
        case VK_OEM_1: return shift ? ':' : ';';
        case VK_OEM_2: return shift ? '?' : '/';
        case VK_OEM_7: return shift ? '"' : '\'';
        case VK_OEM_4: return shift ? '{' : '[';
        case VK_OEM_6: return shift ? '}' : ']';
        case VK_OEM_5: return shift ? '|' : '\\';
        default: return '\0';
    }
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
    RepeatKey page_up;
    RepeatKey page_down;
    RepeatKey home;
    RepeatKey end;
    RepeatKey pad_up;
    RepeatKey pad_down;
    RepeatKey pad_left;
    RepeatKey pad_right;

    void reset() noexcept {
        up.reset(); down.reset(); left.reset(); right.reset();
        select.reset(); back.reset(); secondary.reset();
        page_up.reset(); page_down.reset(); home.reset(); end.reset();
        pad_up.reset(); pad_down.reset(); pad_left.reset(); pad_right.reset();
    }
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

    ui_->set_feedback_callback([](MenuSoundEvent ev) {
        menu_sound().play(ev);
        if (!g_last_input_was_gamepad) {
            return;
        }
        // Same haptic language as the D3D11 overlay.
        std::uint16_t left = 0;
        std::uint16_t right = 0;
        int duration_ms = 0;
        switch (ev) {
            case MenuSoundEvent::Navigate:
            case MenuSoundEvent::SliderStep:
                right = 5200;
                duration_ms = 22;
                break;
            case MenuSoundEvent::Select:
            case MenuSoundEvent::ToggleOn:
            case MenuSoundEvent::Favorite:
                left = 4200;
                right = 11800;
                duration_ms = 36;
                break;
            case MenuSoundEvent::ToggleOff:
            case MenuSoundEvent::Back:
                right = 7600;
                duration_ms = 26;
                break;
            case MenuSoundEvent::Open:
            case MenuSoundEvent::Close:
                left = 5000;
                right = 9000;
                duration_ms = 32;
                break;
            default:
                return;
        }
        g_pulse_left = left;
        g_pulse_right = right;
        g_pulse_until_ms = GetTickCount() + static_cast<std::uint32_t>(duration_ms);
    });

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

    // Optional, off by default: a key that hides the overlay's status window.
    // "VISE_STATUS_TOGGLE_VK" takes a VK name (e.g. HOME) or a number.
    if (const char* key = std::getenv("VISE_STATUS_TOGGLE_VK")) {
        UINT vk = 0u;
        if (_stricmp(key, "HOME") == 0) {
            vk = VK_HOME;
        } else if (_stricmp(key, "END") == 0) {
            vk = VK_END;
        } else if (_stricmp(key, "INSERT") == 0) {
            vk = VK_INSERT;
        } else {
            vk = static_cast<UINT>(std::strtoul(key, nullptr, 10));
        }
        overlay_->set_status_toggle_key(vk);
        // A configured key means the status window starts hidden; the key shows it.
        overlay_->set_status_visible(false);
    }
    overlay_->set_visible(true);

    running_.store(true, std::memory_order_release);
    return true;
}

void OverlayDx12::stop() {
    if (g_pad != nullptr) {
        g_pad->set_suppress_mask(0u);
        g_pad->vibrate(0, 0);
        g_pad = nullptr;
    }
    g_pulse_until_ms = 0u;
    if (overlay_) {
        overlay_->set_input_swallow(false);
        overlay_->set_text_input_active(false);
    }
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
            const auto body = overlay_->load_font("LiberationSans-Regular.ttf", 17.0f, density);
            const auto bold = overlay_->load_font("LiberationSans-Bold.ttf", 17.0f, density);
            const auto title = overlay_->load_font("LiberationSans-Bold.ttf", 30.0f, density);
            if (body != 0u) {
                font_body_ = body;
            }
            if (bold != 0u) {
                font_bold_ = bold;
            }
            if (title != 0u) {
                font_title_ = title;
            }
            // Only remember a density that fully registered, so a failure retries.
            if (body != 0u && bold != 0u && title != 0u) {
                font_density_ = density;
            }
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
    const bool menu_open = ui_->is_open();
    overlay_->set_input_swallow(menu_open);
    overlay_->set_cursor_visible(menu_open);
    overlay_->set_text_input_active(menu_open && ui_->is_filter_active());
    static HostKeyIatGuard host_keys;
    host_keys.update(menu_open, menu_open && ui_->is_filter_active());
    const int toggle_vk = cfg.toggle_vk > 0 ? cfg.toggle_vk : VK_F4;
    if (keys.toggle.poll(key_down(toggle_vk) || key_down(VK_INSERT), now_ms, 0)) {
        ui_->toggle_open();
    }

    if (ui_->is_open() && !ui_->is_filter_active()) {
        if (keys.up.poll(key_down(VK_UP) || key_down('W'), now_ms, 140)) {
            g_last_input_was_gamepad = false;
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
        if (keys.secondary.poll(key_down(VK_TAB) || key_down(VK_F7), now_ms, 0)) {
            ui_->nav_secondary();
        }
        if (keys.page_up.poll(key_down(VK_PRIOR), now_ms, 140)) {
            ui_->nav_page_up();
        }
        if (keys.page_down.poll(key_down(VK_NEXT), now_ms, 140)) {
            ui_->nav_page_down();
        }
        if (keys.home.poll(key_down(VK_HOME), now_ms, 0)) {
            ui_->nav_home();
        }
        if (keys.end.poll(key_down(VK_END), now_ms, 0)) {
            ui_->nav_end();
        }
    } else {
        keys.reset();
    }

    // Search: '/' or Ctrl+F opens the filter, typed characters go to the menu,
    // Escape/Enter closes it. The game never sees the typed characters.
    static bool key_was_down[256]{};
    auto pressed_once = [&](int vk) {
        const bool down = key_down(vk);
        const bool edge = down && !key_was_down[vk & 0xFF];
        key_was_down[vk & 0xFF] = down;
        return edge;
    };
    const bool shift = key_down(VK_SHIFT);
    const bool ctrl = key_down(VK_CONTROL) || key_down(VK_LCONTROL) || key_down(VK_RCONTROL);
    if (ui_->is_filter_active()) {
        for (int vk = 0x30; vk <= 0x5A; ++vk) {
            if (pressed_once(vk)) {
                const char ch = filter_char_for(vk, shift);
                if (ch != '\0') {
                    ui_->filter_push_char(ch);
                }
            }
        }
        for (int vk : {VK_SPACE, VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_COMMA, VK_OEM_1,
                       VK_OEM_2, VK_OEM_7, VK_OEM_4, VK_OEM_6, VK_OEM_5}) {
            if (pressed_once(vk)) {
                const char ch = filter_char_for(vk, shift);
                if (ch != '\0') {
                    ui_->filter_push_char(ch);
                }
            }
        }
        for (int vk = VK_NUMPAD0; vk <= VK_NUMPAD9; ++vk) {
            if (pressed_once(vk)) {
                const char ch = filter_char_for(vk, shift);
                if (ch != '\0') {
                    ui_->filter_push_char(ch);
                }
            }
        }
        if (pressed_once(VK_BACK)) {
            ui_->filter_backspace();
        }
        if (pressed_once(VK_RETURN)) {
            // Submits a text prompt, or picks the highlighted row of a filter.
            ui_->nav_select();
        }
        if (pressed_once(VK_ESCAPE)) {
            ui_->end_filter(true);
        }
    } else if (ui_->is_open()) {
        const bool slash = pressed_once(VK_OEM_2) && !shift && !ctrl;
        const bool ctrl_f = ctrl && pressed_once('F');
        if ((slash || ctrl_f) && ui_->is_page_searchable()) {
            ui_->begin_filter();
        }
    }

    // Gamepad: RB + D-pad Left / RB + A / LB + D-pad Left (MenuSettings' combo)
    // opens it, as the README says; D-pad navigates, A selects, B backs, Y is
    // the secondary action.
    static XInputPad pad;
    g_pad = &pad;
    static WORD pad_previous = 0;
    static WORD pad_mask = 0;
    pad_mask = cfg.gamepad_enabled ? pad.poll() : 0;
    auto pad_pressed = [&](WORD button) {
        return (pad_mask & button) != 0u && (pad_previous & button) == 0u;
    };
    constexpr WORD kDpadUp = 0x0001u;
    constexpr WORD kDpadDown = 0x0002u;
    constexpr WORD kDpadLeft = 0x0004u;
    constexpr WORD kDpadRight = 0x0008u;
    constexpr WORD kLb = 0x0100u;
    constexpr WORD kRb = 0x0200u;
    constexpr WORD kA = 0x1000u;
    constexpr WORD kB = 0x2000u;
    constexpr WORD kY = 0x8000u;

    bool pad_open = false;
    if (cfg.gamepad_combo == 1) {
        pad_open = (pad_mask & kRb) != 0u && pad_pressed(kA);
    } else if (cfg.gamepad_combo == 2) {
        pad_open = (pad_mask & kLb) != 0u && pad_pressed(kDpadLeft);
    } else {
        pad_open = (pad_mask & kRb) != 0u && pad_pressed(kDpadLeft);
    }
    if (pad_open) {
        g_last_input_was_gamepad = true;
        ui_->toggle_open();
    } else if (ui_->is_open()) {
        if (keys.pad_up.poll((pad_mask & kDpadUp) != 0u, now_ms, 160)) {
            g_last_input_was_gamepad = true;
            ui_->nav_up();
        }
        if (keys.pad_down.poll((pad_mask & kDpadDown) != 0u, now_ms, 160)) {
            g_last_input_was_gamepad = true;
            ui_->nav_down();
        }
        if (keys.pad_left.poll((pad_mask & kDpadLeft) != 0u, now_ms, 160)) {
            ui_->nav_left();
        }
        if (keys.pad_right.poll((pad_mask & kDpadRight) != 0u, now_ms, 160)) {
            ui_->nav_right();
        }
        if (pad_pressed(kA)) {
            g_last_input_was_gamepad = true;
            ui_->nav_select();
        }
        if (pad_pressed(kB)) {
            g_last_input_was_gamepad = true;
            ui_->nav_back();
        }
        if (pad_pressed(kY)) {
            g_last_input_was_gamepad = true;
            ui_->nav_secondary();
        }
    }
    // Keep the game from also acting on the menu's buttons.
    // Same set the D3D11 overlay hides: d-pad, A, B, X.
    static constexpr WORD kMenuButtons = 0x000Fu | 0x1000u | 0x2000u | 0x4000u;
    pad.set_suppress_mask(menu_open ? kMenuButtons : 0u);
    if (g_pulse_until_ms != 0u) {
        const std::uint32_t tick = GetTickCount();
        if (tick < g_pulse_until_ms) {
            pad.vibrate(g_pulse_left, g_pulse_right);
        } else {
            pad.vibrate(0, 0);
            g_pulse_until_ms = 0;
        }
    }
    pad_previous = pad_mask;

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
