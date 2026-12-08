#include "overlay_d3d11.hpp"

#include "input_nav.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_2.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

namespace vise_menu {

namespace {

constexpr wchar_t kOverlayClassName[] = L"ViseMenuTransparentOverlayClass";
constexpr std::int64_t kMinGameWindowWidth = 160;
constexpr std::int64_t kMinGameWindowHeight = 120;
constexpr DWORD kSndAsync     = 0x0001u;
constexpr DWORD kSndNoDefault = 0x0002u;
constexpr DWORD kSndMemory    = 0x0004u;

std::mutex g_overlay_lifecycle_mutex;

using Clock = std::chrono::steady_clock;

// Clean-room documented Windows XInput ABI layouts (zero static import).
struct XInputGamepadRaw {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
static_assert(sizeof(XInputGamepadRaw) == 12);

struct XInputStateRaw {
    DWORD dwPacketNumber;
    XInputGamepadRaw Gamepad;
};
static_assert(sizeof(XInputStateRaw) == 16);

struct XInputVibrationRaw {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};
static_assert(sizeof(XInputVibrationRaw) == 4);

class XInputDynamic {
public:
    using GetStateFn = DWORD(WINAPI*)(DWORD, XInputStateRaw*);
    using SetStateFn = DWORD(WINAPI*)(DWORD, XInputVibrationRaw*);
    using SetSuppressMaskFn = void(WINAPI*)(std::uint16_t);

    XInputDynamic() {
        static constexpr const wchar_t* kDlls[] = {
            L"xinput1_4.dll",
            L"xinput9_1_0.dll",
            L"xinput1_3.dll",
        };
        for (const wchar_t* dll : kDlls) {
            mod_ = LoadLibraryW(dll);
            if (!mod_) {
                continue;
            }
            // Prefer VISE proxy's unmasked raw state reader when available so masking
            // menu-navigation buttons from the game never blocks vise-menu itself.
            get_state_ = reinterpret_cast<GetStateFn>(GetProcAddress(mod_, "vise_xinput_get_raw_state"));
            if (!get_state_) {
                get_state_ = reinterpret_cast<GetStateFn>(GetProcAddress(mod_, "XInputGetState"));
            }
            set_state_ = reinterpret_cast<SetStateFn>(GetProcAddress(mod_, "XInputSetState"));
            set_suppress_mask_ = reinterpret_cast<SetSuppressMaskFn>(
                GetProcAddress(mod_, "vise_xinput_set_suppress_mask"));
            if (get_state_) {
                break;
            }
            FreeLibrary(mod_);
            mod_ = nullptr;
            get_state_ = nullptr;
            set_state_ = nullptr;
            set_suppress_mask_ = nullptr;
        }
    }

    ~XInputDynamic() {
        set_suppress_mask(0u);
        stop_vibration();
        if (mod_) {
            FreeLibrary(mod_);
            mod_ = nullptr;
        }
    }

    void set_suppress_mask(std::uint16_t mask) noexcept {
        if (set_suppress_mask_ && mask != last_suppress_mask_) {
            set_suppress_mask_(mask);
            last_suppress_mask_ = mask;
        }
    }

    XInputDynamic(const XInputDynamic&) = delete;
    XInputDynamic& operator=(const XInputDynamic&) = delete;

    [[nodiscard]] bool available() const noexcept {
        return get_state_ != nullptr;
    }

    [[nodiscard]] bool poll_buttons(std::int64_t now_ms, std::uint16_t& out_buttons) noexcept {
        out_buttons = 0u;
        if (get_state_ != nullptr) {
            XInputStateRaw st{};
            if (active_slot_ < 4u) {
                if (get_state_(active_slot_, &st) == ERROR_SUCCESS) {
                    out_buttons = st.Gamepad.wButtons;
                    return true;
                }
                active_slot_ = 4u;
                last_scan_ms_ = 0;
            }

            if (now_ms - last_scan_ms_ >= 500) {
                last_scan_ms_ = now_ms;
                for (DWORD slot = 0u; slot < 4u; ++slot) {
                    if (get_state_(slot, &st) == ERROR_SUCCESS) {
                        active_slot_ = slot;
                        out_buttons = st.Gamepad.wButtons;
                        return true;
                    }
                }
            }
        }
        // No XInput answer (missing XInput, or no Xbox slot): borrow a pad the runner
        // already opened through its own SDL3.dll. Never SDL_OpenGamepad.
        return poll_sdl3(now_ms, out_buttons);
    }

    [[nodiscard]] bool poll_sdl3(std::int64_t now_ms, std::uint16_t& out_buttons) noexcept {
        (void)now_ms;
        using GetPadsFn = std::uint32_t*(__cdecl*)(int*);
        using FromIdFn = void*(__cdecl*)(std::uint32_t);
        using ButtonFn = bool(__cdecl*)(void*, int);
        using FreeFn = void(__cdecl*)(void*);
        using LockFn = void(__cdecl*)();
        using IsVirtFn = bool(__cdecl*)(std::uint32_t);

        struct SdlApi {
            HMODULE mod = nullptr;
            GetPadsFn get_pads = nullptr;
            FromIdFn from_id = nullptr;
            ButtonFn button = nullptr;
            FreeFn sdl_free = nullptr;
            LockFn lock_js = nullptr;
            LockFn unlock_js = nullptr;
            IsVirtFn is_virt = nullptr;
        };
        static SdlApi api{};

        const HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
        if (sdl == nullptr) {
            api = {};
            return false;
        }
        if (api.mod != sdl) {
            api = {};
            api.mod = sdl;
            api.get_pads = reinterpret_cast<GetPadsFn>(GetProcAddress(sdl, "SDL_GetGamepads"));
            api.from_id = reinterpret_cast<FromIdFn>(GetProcAddress(sdl, "SDL_GetGamepadFromID"));
            api.button = reinterpret_cast<ButtonFn>(GetProcAddress(sdl, "SDL_GetGamepadButton"));
            api.sdl_free = reinterpret_cast<FreeFn>(GetProcAddress(sdl, "SDL_free"));
            api.lock_js = reinterpret_cast<LockFn>(GetProcAddress(sdl, "SDL_LockJoysticks"));
            api.unlock_js = reinterpret_cast<LockFn>(GetProcAddress(sdl, "SDL_UnlockJoysticks"));
            api.is_virt = reinterpret_cast<IsVirtFn>(GetProcAddress(sdl, "SDL_IsJoystickVirtual"));
        }
        if (api.get_pads == nullptr || api.from_id == nullptr || api.button == nullptr ||
            api.sdl_free == nullptr) {
            return false;
        }

        // Joystick lock is optional. Take it only when both ends resolve, and drop it
        // with RAII before this function returns. SDL mutexes are recursive, so the
        // SDL calls below may lock again. Do not call out of SDL while it is held.
        struct JoyLock {
            LockFn unlock = nullptr;
            bool held = false;
            JoyLock() = default;
            JoyLock(const JoyLock&) = delete;
            JoyLock& operator=(const JoyLock&) = delete;
            ~JoyLock() {
                if (held && unlock != nullptr) {
                    unlock();
                }
            }
        };
        struct IdsGuard {
            FreeFn free_fn = nullptr;
            void* ids = nullptr;
            IdsGuard() = default;
            IdsGuard(const IdsGuard&) = delete;
            IdsGuard& operator=(const IdsGuard&) = delete;
            ~IdsGuard() {
                if (free_fn != nullptr && ids != nullptr) {
                    free_fn(ids);
                }
            }
        };

        JoyLock joy_lock;
        if (api.lock_js != nullptr && api.unlock_js != nullptr) {
            api.lock_js();
            joy_lock.unlock = api.unlock_js;
            joy_lock.held = true;
        }

        int count = 0;
        std::uint32_t* ids = api.get_pads(&count);
        IdsGuard ids_guard;
        ids_guard.free_fn = api.sdl_free;
        ids_guard.ids = ids;
        if (ids == nullptr || count <= 0) {
            return false;
        }

        // SDL_GamepadButton -> XInput button bit. Snapshot while the joystick lock is held
        // and the SDL_Gamepad* from this tick is still live. Never cache that pointer.
        static constexpr struct { int sdl; std::uint16_t xi; } kMap[] = {
            {0, 0x1000u}, {1, 0x2000u}, {2, 0x4000u}, {3, 0x8000u},
            {4, 0x0020u}, {6, 0x0010u}, {9, 0x0100u}, {10, 0x0200u},
            {11, 0x0001u}, {12, 0x0002u}, {13, 0x0004u}, {14, 0x0008u},
        };

        std::uint16_t bits = 0u;
        bool found = false;
        for (int i = 0; i < count; ++i) {
            const std::uint32_t id = ids[i];
            if (api.is_virt != nullptr && api.is_virt(id)) {
                continue;
            }
            void* pad = api.from_id(id);
            if (pad == nullptr) {
                continue;
            }
            for (const auto& mapped : kMap) {
                if (api.button(pad, mapped.sdl)) {
                    bits = static_cast<std::uint16_t>(bits | mapped.xi);
                }
            }
            found = true;
            break;
        }
        if (!found) {
            return false;
        }
        out_buttons = bits;
        return true;
    }

    void trigger_pulse(WORD left_motor, WORD right_motor, std::int64_t now_ms, std::int64_t duration_ms) noexcept {
        if (!set_state_ || active_slot_ >= 4u) {
            return;
        }
        XInputVibrationRaw vib{left_motor, right_motor};
        if (set_state_(active_slot_, &vib) == ERROR_SUCCESS) {
            vibrating_ = true;
            vib_slot_ = active_slot_;
            vib_until_ms_ = now_ms + duration_ms;
        }
    }

    void tick_haptics(std::int64_t now_ms) noexcept {
        if (vibrating_ && now_ms >= vib_until_ms_) {
            stop_vibration();
        }
    }

    void stop_vibration() noexcept {
        if (vibrating_ && set_state_ && vib_slot_ < 4u) {
            XInputVibrationRaw zero{0u, 0u};
            (void)set_state_(vib_slot_, &zero);
        }
        vibrating_ = false;
        vib_slot_ = 4u;
        vib_until_ms_ = 0;
    }

private:
    HMODULE mod_ = nullptr;
    GetStateFn get_state_ = nullptr;
    SetStateFn set_state_ = nullptr;
    SetSuppressMaskFn set_suppress_mask_ = nullptr;
    std::uint16_t last_suppress_mask_ = 0u;
    DWORD active_slot_ = 4u;
    std::int64_t last_scan_ms_ = -1000;
    bool vibrating_ = false;
    DWORD vib_slot_ = 4u;
    std::int64_t vib_until_ms_ = 0;
};

// In-memory IAT guard on the host runner's USER32.dll!GetAsyncKeyState import.
// Runners such as LARPSLOP / VIctory poll GetAsyncKeyState directly for keyboard-to-gamepad
// translation; patching only the host executable's IAT slot suppresses menu navigation keys
// while vise-menu is open without touching WndProc, mouse cursor handling, or vise-menu's own IAT.
using GetAsyncKeyStateFn = SHORT(WINAPI*)(int);
std::atomic<bool> g_iat_menu_open{false};
std::atomic<bool> g_iat_filter_active{false};
std::atomic<GetAsyncKeyStateFn> g_orig_get_async_key_state{nullptr};

SHORT WINAPI hooked_host_get_async_key_state(int vkey) {
    if (vkey >= 0 && g_iat_menu_open.load(std::memory_order_acquire)) {
        const bool filter = g_iat_filter_active.load(std::memory_order_acquire);
        if (should_suppress_game_vk(static_cast<std::uint32_t>(vkey), true, filter)) {
            return 0;
        }
    }
    const auto orig = g_orig_get_async_key_state.load(std::memory_order_acquire);
    return orig ? orig(vkey) : 0;
}

class HostKeyIatGuard {
public:
    HostKeyIatGuard() {
        install();
    }
    ~HostKeyIatGuard() {
        uninstall();
    }

    void update(bool menu_open, bool filter_active) noexcept {
        g_iat_menu_open.store(menu_open, std::memory_order_release);
        g_iat_filter_active.store(filter_active, std::memory_order_release);
    }

    void uninstall() noexcept {
        g_iat_menu_open.store(false, std::memory_order_release);
        g_iat_filter_active.store(false, std::memory_order_release);
        if (!iat_slot_) {
            return;
        }
        const auto orig = g_orig_get_async_key_state.load(std::memory_order_acquire);
        if (orig) {
            DWORD old_prot = 0;
            if (VirtualProtect(iat_slot_, sizeof(void*), PAGE_READWRITE, &old_prot)) {
                if (*iat_slot_ == reinterpret_cast<void*>(&hooked_host_get_async_key_state)) {
                    *iat_slot_ = reinterpret_cast<void*>(orig);
                }
                DWORD dummy = 0;
                VirtualProtect(iat_slot_, sizeof(void*), old_prot, &dummy);
            }
        }
        iat_slot_ = nullptr;
    }

private:
    void install() noexcept {
        HMODULE host_mod = GetModuleHandleW(nullptr);
        if (!host_mod) {
            return;
        }
        auto* base = reinterpret_cast<std::uint8_t*>(host_mod);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return;
        }
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return;
        }
        const auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (imp_dir.VirtualAddress == 0 || imp_dir.Size == 0) {
            return;
        }
        auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imp_dir.VirtualAddress);
        for (; desc->Name != 0; ++desc) {
            const char* dll_name = reinterpret_cast<const char*>(base + desc->Name);
            if (!dll_name || _stricmp(dll_name, "user32.dll") != 0) {
                continue;
            }
            const DWORD orig_rva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
            auto* orig_thunk = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + orig_rva);
            auto* iat_thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
            for (; orig_thunk->u1.AddressOfData != 0; ++orig_thunk, ++iat_thunk) {
                if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) {
                    continue;
                }
                auto* imp_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + orig_thunk->u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(imp_name->Name), "GetAsyncKeyState") != 0) {
                    continue;
                }
                void** slot = reinterpret_cast<void**>(&iat_thunk->u1.Function);
                auto orig_fn = reinterpret_cast<GetAsyncKeyStateFn>(*slot);
                if (!orig_fn || orig_fn == &hooked_host_get_async_key_state) {
                    return;
                }
                g_orig_get_async_key_state.store(orig_fn, std::memory_order_release);
                DWORD old_prot = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot)) {
                    *slot = reinterpret_cast<void*>(&hooked_host_get_async_key_state);
                    DWORD dummy = 0;
                    VirtualProtect(slot, sizeof(void*), old_prot, &dummy);
                    iat_slot_ = slot;
                }
                return;
            }
        }
    }

    void** iat_slot_ = nullptr;
};

// Synthesizes tiny in-memory 16-bit PCM WAV UI feedback clicks played asynchronously
// via dynamically loaded winmm.dll::PlaySoundW (zero static link, zero blocking).
class MenuSoundPlayer {
public:
    using PlaySoundWFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);

    MenuSoundPlayer() {
        winmm_ = LoadLibraryW(L"winmm.dll");
        if (winmm_) {
            play_sound_ = reinterpret_cast<PlaySoundWFn>(GetProcAddress(winmm_, "PlaySoundW"));
        }
        if (play_sound_) {
            wav_open_       = build_tone_wav(520.0f, 780.0f, 42, 0.13f);
            wav_close_      = build_tone_wav(660.0f, 440.0f, 38, 0.12f);
            wav_nav_        = build_tone_wav(880.0f, 880.0f, 14, 0.09f);
            wav_select_     = build_tone_wav(1040.0f, 1180.0f, 24, 0.13f);
            wav_back_       = build_tone_wav(480.0f, 400.0f, 22, 0.11f);
            wav_toggle_on_  = build_tone_wav(740.0f, 990.0f, 26, 0.12f);
            wav_toggle_off_ = build_tone_wav(720.0f, 500.0f, 26, 0.11f);
            wav_slider_     = build_tone_wav(940.0f, 940.0f, 11, 0.08f);
            wav_favorite_   = build_tone_wav(920.0f, 1340.0f, 44, 0.14f);
        }
    }

    ~MenuSoundPlayer() {
        if (play_sound_) {
            (void)play_sound_(nullptr, nullptr, 0u);
        }
        if (winmm_) {
            FreeLibrary(winmm_);
            winmm_ = nullptr;
        }
    }

    MenuSoundPlayer(const MenuSoundPlayer&) = delete;
    MenuSoundPlayer& operator=(const MenuSoundPlayer&) = delete;

    void play(MenuSoundEvent ev) const noexcept {
        if (!play_sound_) {
            return;
        }
        const std::vector<std::uint8_t>* buf = nullptr;
        switch (ev) {
            case MenuSoundEvent::Open:       buf = &wav_open_; break;
            case MenuSoundEvent::Close:      buf = &wav_close_; break;
            case MenuSoundEvent::Navigate:   buf = &wav_nav_; break;
            case MenuSoundEvent::Select:     buf = &wav_select_; break;
            case MenuSoundEvent::Back:       buf = &wav_back_; break;
            case MenuSoundEvent::ToggleOn:   buf = &wav_toggle_on_; break;
            case MenuSoundEvent::ToggleOff:  buf = &wav_toggle_off_; break;
            case MenuSoundEvent::SliderStep: buf = &wav_slider_; break;
            case MenuSoundEvent::Favorite:   buf = &wav_favorite_; break;
            default:                         return;
        }
        if (buf && !buf->empty()) {
            (void)play_sound_(reinterpret_cast<LPCWSTR>(buf->data()), nullptr,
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
        write_u16(20u, 1u); // PCM
        write_u16(22u, 1u); // Mono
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

bool is_process_foreground() noexcept {
    const HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }
    DWORD fg_pid = 0;
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid != 0u && fg_pid == GetCurrentProcessId();
}

bool is_device_lost_hr(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

void log_overlay_fault(const char* stage, const char* detail, DWORD seh_code = 0u) noexcept {
    char buf[256]{};
    if (seh_code != 0u) {
        std::snprintf(buf, sizeof(buf),
                      "[vise-menu] overlay fault in %s (SEH 0x%08lX): %s\n",
                      stage ? stage : "unknown",
                      static_cast<unsigned long>(seh_code),
                      detail ? detail : "");
    } else {
        std::snprintf(buf, sizeof(buf),
                      "[vise-menu] overlay exception in %s: %s\n",
                      stage ? stage : "unknown",
                      detail ? detail : "unknown");
    }
    OutputDebugStringA(buf);
}

// Plain non-unwinding SEH trampoline compatible with MSVC /EHsc /W4 /WX.
bool invoke_seh_guarded(void (*fn)(void*) noexcept, void* ctx, DWORD& out_seh_code) noexcept {
    out_seh_code = 0u;
#ifdef _MSC_VER
    __try {
        fn(ctx);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_seh_code = GetExceptionCode();
        return false;
    }
#else
    fn(ctx);
    return true;
#endif
}

template <typename Fn>
bool run_guarded_phase(const char* stage, Fn&& fn) noexcept {
    struct State {
        Fn* fn_ptr;
        bool cpp_failed = false;
        char err_msg[160]{};
    };
    State st{&fn};
    auto trampoline = [](void* raw) noexcept {
        auto* s = static_cast<State*>(raw);
        try {
            (*s->fn_ptr)();
        } catch (const std::exception& e) {
            s->cpp_failed = true;
            std::snprintf(s->err_msg, sizeof(s->err_msg), "%s", e.what() ? e.what() : "std::exception");
        } catch (...) {
            s->cpp_failed = true;
            std::snprintf(s->err_msg, sizeof(s->err_msg), "unknown C++ exception");
        }
    };
    DWORD seh_code = 0u;
    if (!invoke_seh_guarded(trampoline, &st, seh_code)) {
        log_overlay_fault(stage, "hardware/SEH exception caught; recovering", seh_code);
        return false;
    }
    if (st.cpp_failed) {
        log_overlay_fault(stage, st.err_msg, 0u);
        return false;
    }
    return true;
}

template <typename Fn>
void run_noexcept_action(const char* stage, Fn&& fn) noexcept {
    try {
        fn();
    } catch (const std::exception& e) {
        log_overlay_fault(stage, e.what(), 0u);
    } catch (...) {
        log_overlay_fault(stage, "unknown exception", 0u);
    }
}

struct InputPoller {
    RepeatButtonState toggle{};
    RepeatButtonState up{};
    RepeatButtonState down{};
    RepeatButtonState page_up{};
    RepeatButtonState page_down{};
    RepeatButtonState home{};
    RepeatButtonState end{};
    RepeatButtonState left{};
    RepeatButtonState right{};
    RepeatButtonState select{};
    RepeatButtonState back{};
    RepeatButtonState secondary{};
    RepeatButtonState filter_activate{};
    RepeatButtonState filter_esc{};
    RepeatButtonState filter_bs{};
    std::array<RepeatButtonState, 256> filter_keys{};
    GamepadNavPoller gamepad{};
    bool last_input_was_gamepad = false;

    void reset_all() noexcept {
        toggle.reset();
        reset_kbd_nav();
        gamepad.reset_all();
    }

    void reset_filter_keys() noexcept {
        filter_bs.reset();
        for (auto& k : filter_keys) {
            k.reset();
        }
    }

    void reset_kbd_nav() noexcept {
        up.reset();
        down.reset();
        page_up.reset();
        page_down.reset();
        home.reset();
        end.reset();
        left.reset();
        right.reset();
        select.reset();
        back.reset();
        secondary.reset();
        filter_activate.reset();
        filter_esc.reset();
        reset_filter_keys();
    }

    static bool vk_down(int vk) noexcept {
        if (vk <= 0 || vk > 255) {
            return false;
        }
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

    static char vk_to_filter_char(int vk, bool shift) noexcept {
        if (vk >= 'A' && vk <= 'Z') {
            return shift ? static_cast<char>(vk) : static_cast<char>(vk + ('a' - 'A'));
        }
        if (vk >= '0' && vk <= '9' && !shift) {
            return static_cast<char>(vk);
        }
        if (vk == VK_SPACE) return ' ';
        if (vk == VK_OEM_MINUS) return shift ? '_' : '-';
        if (vk == VK_OEM_PERIOD && !shift) return '.';
        if (vk == VK_OEM_7 && !shift) return '\'';
        return '\0';
    }

    void tick(MenuUi* ui,
              XInputDynamic& xinput,
              std::int64_t now_ms) {
        if (!ui) {
            return;
        }

        xinput.tick_haptics(now_ms);

        if (!is_process_foreground()) {
            reset_all();
            xinput.stop_vibration();
            return;
        }

        const MenuSettings cfg = ui->settings();
        const int toggle_vk = cfg.toggle_vk > 0 ? cfg.toggle_vk : VK_F4;
        const bool toggle_pressed = vk_down(toggle_vk) || vk_down(VK_INSERT);
        if (toggle.poll(toggle_pressed, now_ms, false)) {
            last_input_was_gamepad = false;
            ui->toggle_open();
        }

        // XInput when a slot answers; otherwise the SDL3 pad the runner already opened.
        if (cfg.gamepad_enabled) {
            std::uint16_t pad_buttons = 0u;
            if (xinput.poll_buttons(now_ms, pad_buttons)) {
                const GamepadNavActions pad = gamepad.poll(
                    pad_buttons, ui->is_open(), cfg.gamepad_enabled, cfg.gamepad_combo, now_ms);
                if (pad.any()) {
                    last_input_was_gamepad = true;
                }
                if (pad.toggle) {
                    ui->toggle_open();
                } else if (ui->is_open()) {
                    if (pad.up)        run_noexcept_action("pad.up", [&]() { ui->nav_up(); });
                    if (pad.down)      run_noexcept_action("pad.down", [&]() { ui->nav_down(); });
                    if (pad.left)      run_noexcept_action("pad.left", [&]() { ui->nav_left(); });
                    if (pad.right)     run_noexcept_action("pad.right", [&]() { ui->nav_right(); });
                    if (pad.select)    run_noexcept_action("pad.select", [&]() { ui->nav_select(); });
                    if (pad.back)      run_noexcept_action("pad.back", [&]() { ui->nav_back(); });
                    if (pad.secondary) run_noexcept_action("pad.secondary", [&]() { ui->nav_secondary(); });
                }
            } else {
                gamepad.reset_all();
            }
        } else {
            gamepad.reset_all();
        }

        if (!ui->is_open()) {
            reset_kbd_nav();
            return;
        }

        // Activate interactive catalog search via '/' or Ctrl+F on searchable pages.
        const bool shift_held = vk_down(VK_SHIFT);
        const bool ctrl_held = vk_down(VK_CONTROL);
        const bool slash_chord = (vk_down(VK_OEM_2) && !shift_held && !ctrl_held) || vk_down(VK_DIVIDE);
        const bool ctrl_f_chord = ctrl_held && vk_down('F');
        const bool activate_down = slash_chord || ctrl_f_chord;
        if (filter_activate.poll(activate_down, now_ms, false)) {
            if (ui->is_page_searchable() && !ui->is_filter_active()) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.begin_filter", [&]() { ui->begin_filter(); });
                reset_filter_keys();
                // Pre-arm 'F' if Ctrl+F was used so 'f' isn't typed immediately.
                if (ctrl_f_chord) {
                    filter_keys[static_cast<std::size_t>('F')].was_down = true;
                }
                return;
            }
        }

        // Escape clears an active filter or non-empty filter query without closing the menu.
        if (filter_esc.poll(vk_down(VK_ESCAPE), now_ms, false)) {
            if (ui->is_filter_active() || !ui->filter_text().empty()) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.clear_filter", [&]() { ui->clear_filter(); });
                reset_filter_keys();
                return;
            }
        }

        if (ui->is_filter_active()) {
            if (up.poll(vk_down(VK_UP), now_ms, true)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_up", [&]() { ui->nav_up(); });
            }
            if (down.poll(vk_down(VK_DOWN), now_ms, true)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_down", [&]() { ui->nav_down(); });
            }
            if (page_up.poll(vk_down(VK_PRIOR), now_ms, true)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_page_up", [&]() { ui->nav_page_up(); });
            }
            if (page_down.poll(vk_down(VK_NEXT), now_ms, true)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_page_down", [&]() { ui->nav_page_down(); });
            }
            if (select.poll(vk_down(VK_RETURN), now_ms, false)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_select", [&]() { ui->nav_select(); });
            }
            if (filter_bs.poll(vk_down(VK_BACK), now_ms, true)) {
                last_input_was_gamepad = false;
                run_noexcept_action("kbd.filter_bs", [&]() { ui->filter_backspace(); });
            }
            if (!ctrl_held) {
                static constexpr int kPrintableVks[] = {
                    'A','B','C','D','E','F','G','H','I','J','K','L','M',
                    'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
                    '0','1','2','3','4','5','6','7','8','9',
                    VK_SPACE, VK_OEM_MINUS, VK_OEM_PERIOD, VK_OEM_7,
                };
                for (int vk : kPrintableVks) {
                    if (filter_keys[static_cast<std::size_t>(vk)].poll(vk_down(vk), now_ms, true)) {
                        const char ch = vk_to_filter_char(vk, shift_held);
                        if (ch != '\0') {
                            last_input_was_gamepad = false;
                            run_noexcept_action("kbd.filter_char", [&]() { ui->filter_push_char(ch); });
                        }
                    }
                }
            }
            return;
        }

        reset_filter_keys();

        if (up.poll(vk_down(VK_UP) || vk_down(VK_NUMPAD8), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.up", [&]() { ui->nav_up(); });
        }
        if (down.poll(vk_down(VK_DOWN) || vk_down(VK_NUMPAD2), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.down", [&]() { ui->nav_down(); });
        }
        if (page_up.poll(vk_down(VK_PRIOR), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.page_up", [&]() { ui->nav_page_up(); });
        }
        if (page_down.poll(vk_down(VK_NEXT), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.page_down", [&]() { ui->nav_page_down(); });
        }
        if (home.poll(vk_down(VK_HOME), now_ms, false)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.home", [&]() { ui->nav_home(); });
        }
        if (end.poll(vk_down(VK_END), now_ms, false)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.end", [&]() { ui->nav_end(); });
        }
        if (left.poll(vk_down(VK_LEFT) || vk_down(VK_NUMPAD4), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.left", [&]() { ui->nav_left(); });
        }
        if (right.poll(vk_down(VK_RIGHT) || vk_down(VK_NUMPAD6), now_ms, true)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.right", [&]() { ui->nav_right(); });
        }
        if (select.poll(vk_down(VK_RETURN) || vk_down(VK_NUMPAD5), now_ms, false)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.select", [&]() { ui->nav_select(); });
        }
        if (back.poll(vk_down(VK_BACK) || vk_down(VK_NUMPAD0), now_ms, false)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.back", [&]() { ui->nav_back(); });
        }
        if (secondary.poll(vk_down(VK_F7) || vk_down(VK_MULTIPLY), now_ms, false)) {
            last_input_was_gamepad = false;
            run_noexcept_action("kbd.secondary", [&]() { ui->nav_secondary(); });
        }
    }
};

struct EnumGameWindowCtx {
    DWORD pid = 0;
    HWND overlay_hwnd = nullptr;
    HWND best_unowned = nullptr;
    std::int64_t best_unowned_area = 0;
    HWND best_any = nullptr;
    std::int64_t best_any_area = 0;
};

BOOL CALLBACK enum_game_windows_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumGameWindowCtx*>(lparam);
    if (!ctx || hwnd == ctx->overlay_hwnd) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0u || pid != ctx->pid) {
        return TRUE;
    }

    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0) {
        return TRUE;
    }

    // Reject tool, layered, transparent, or non-activating helper/overlay windows
    // (e.g. ReVIctory/Vesper helper windows or other in-process overlays).
    const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    constexpr LONG_PTR kExcludedExStyles =
        WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT |
        WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP;
    if ((ex_style & kExcludedExStyles) != 0) {
        return TRUE;
    }

    // Ignore DWM-cloaked windows that still report IsWindowVisible() == TRUE.
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0u) {
        return TRUE;
    }

    wchar_t class_name[128]{};
    if (GetClassNameW(hwnd, class_name, static_cast<int>(sizeof(class_name) / sizeof(class_name[0]))) > 0) {
        if (std::wcscmp(class_name, kOverlayClassName) == 0) {
            return TRUE;
        }
    }

    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) {
        return TRUE;
    }
    const std::int64_t w = static_cast<std::int64_t>(rc.right - rc.left);
    const std::int64_t h = static_cast<std::int64_t>(rc.bottom - rc.top);
    if (w < kMinGameWindowWidth || h < kMinGameWindowHeight ||
        w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        return TRUE;
    }
    const std::int64_t area = w * h;

    if (area > ctx->best_any_area) {
        ctx->best_any = hwnd;
        ctx->best_any_area = area;
    }
    if (GetWindow(hwnd, GW_OWNER) == nullptr && area > ctx->best_unowned_area) {
        ctx->best_unowned = hwnd;
        ctx->best_unowned_area = area;
    }
    return TRUE;
}

HWND find_game_window(HWND overlay_hwnd) noexcept {
    EnumGameWindowCtx ctx{};
    ctx.pid = GetCurrentProcessId();
    ctx.overlay_hwnd = overlay_hwnd;
    EnumWindows(enum_game_windows_proc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best_unowned ? ctx.best_unowned : ctx.best_any;
}

bool is_running_under_wine() noexcept {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

// Enables Per-Monitor DPI Awareness strictly on the overlay thread (never mutates
// the game process's global DPI mode) so GetClientRect/ClientToScreen/SetWindowPos
// operate in physical pixels on high-DPI and mixed-DPI multi-monitor setups.
void enable_thread_per_monitor_dpi_awareness() noexcept {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) {
        return;
    }
    using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto set_ctx = reinterpret_cast<SetThreadDpiAwarenessContextFn>(
        GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
    if (!set_ctx) {
        return;
    }
    if (set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) == nullptr) {
        (void)set_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
    }
}

bool get_client_screen_rect(HWND hwnd, RECT& out_rect) noexcept {
    RECT client{};
    if (GetClientRect(hwnd, &client)) {
        POINT tl{client.left, client.top};
        POINT br{client.right, client.bottom};
        if (ClientToScreen(hwnd, &tl) && ClientToScreen(hwnd, &br) &&
            br.x > tl.x && br.y > tl.y) {
            out_rect.left = tl.x;
            out_rect.top = tl.y;
            out_rect.right = br.x;
            out_rect.bottom = br.y;
            return true;
        }
    }
    // Fallback for borderless Wine/Proton or Gamescope surfaces where ClientToScreen
    // may return degenerate extents.
    RECT win_rc{};
    if (GetWindowRect(hwnd, &win_rc) &&
        win_rc.right > win_rc.left && win_rc.bottom > win_rc.top) {
        out_rect = win_rc;
        return true;
    }
    return false;
}

void clamp_rect_to_target_monitor(HWND target_hwnd, const RECT& target_rect, RECT& io_rect) noexcept {
    RECT bounds = target_rect;
    if (HMONITOR mon = MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            bounds.left = std::max(bounds.left, mi.rcMonitor.left);
            bounds.top = std::max(bounds.top, mi.rcMonitor.top);
            bounds.right = std::min(bounds.right, mi.rcMonitor.right);
            bounds.bottom = std::min(bounds.bottom, mi.rcMonitor.bottom);
        }
    }
    if (bounds.right <= bounds.left + 16 || bounds.bottom <= bounds.top + 16) {
        bounds = target_rect;
    }
    const LONG w = std::max<LONG>(16, std::min<LONG>(io_rect.right - io_rect.left, bounds.right - bounds.left));
    const LONG h = std::max<LONG>(16, std::min<LONG>(io_rect.bottom - io_rect.top, bounds.bottom - bounds.top));
    io_rect.left = std::clamp(io_rect.left, bounds.left, std::max(bounds.left, bounds.right - w));
    io_rect.top = std::clamp(io_rect.top, bounds.top, std::max(bounds.top, bounds.bottom - h));
    io_rect.right = io_rect.left + w;
    io_rect.bottom = io_rect.top + h;
}

// Verifies and enforces mandatory click-through extended window styles so mouse
// input to the game window is NEVER intercepted.
void ensure_click_through_styles(HWND hwnd, bool use_noredirection_bitmap) noexcept {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    constexpr LONG_PTR kRequiredExStyles =
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    const LONG_PTR cur = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((cur & kRequiredExStyles) != kRequiredExStyles) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, cur | kRequiredExStyles);
        const BYTE alpha = use_noredirection_bitmap ? 255u : 244u;
        (void)SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
    }
}

bool file_exists_ansi(const char* path) noexcept {
    if (!path || path[0] == '\0') {
        return false;
    }
    const DWORD attrs = GetFileAttributesA(path);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

ImFont* load_first_font(ImGuiIO& io, const char* const* candidates, std::size_t count, float size_px) {
    static constexpr ImWchar kOverlayGlyphRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin-1 Supplement
        0x2010, 0x2027, // General Punctuation (en-dash, em-dash, quotes, bullet, ellipsis)
        0,
    };

    ImFontConfig cfg{};
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;

    for (std::size_t i = 0; i < count; ++i) {
        if (file_exists_ansi(candidates[i])) {
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(candidates[i], size_px, &cfg, kOverlayGlyphRanges)) {
                return f;
            }
        }
    }
    return nullptr;
}

LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_DPICHANGED:
            // Overlay geometry tracks the game window's physical client rect directly.
            return 0;
        case WM_CLOSE:
            // Hide immediately so no frame ever lingers, and defer DestroyWindow
            // until after D3D11/ImGui shutdown in thread_main().
            ShowWindow(hwnd, SW_HIDE);
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            // Only terminate the overlay loop on unexpected/external destruction;
            // internal HWND recreation during fallback/recovery marks GWLP_USERDATA = 1.
            if (GetWindowLongPtrW(hwnd, GWLP_USERDATA) == 0) {
                PostQuitMessage(0);
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

enum class RenderMode {
    None,
    DirectComposition,
    HwndFallback,
};

using DCompositionCreateDeviceFn = HRESULT(STDAPICALLTYPE*)(IDXGIDevice*, REFIID, void**);

HWND create_overlay_window(HINSTANCE hinst,
                           bool use_noredirection_bitmap,
                           int x, int y, int w, int h) noexcept {
    // WS_EX_LAYERED | WS_EX_TRANSPARENT is mandatory on Windows 10/11 for cross-thread
    // top-level mouse click-through; WS_EX_TRANSPARENT alone still intercepts mouse input
    // from other threads (breaking native mouse capture such as CNF-Larp).
    DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
                     WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    if (use_noredirection_bitmap) {
        ex_style |= WS_EX_NOREDIRECTIONBITMAP;
    }

    HWND hwnd = CreateWindowExW(
        ex_style,
        kOverlayClassName,
        L"VISE Menu Overlay",
        WS_POPUP,
        x, y, std::max(w, 16), std::max(h, 16),
        nullptr,
        nullptr,
        hinst,
        nullptr);
    if (!hwnd) {
        return nullptr;
    }

    // Ensure the layered window alpha multiplier is active (255 lets DirectComposition's
    // per-pixel premultiplied alpha control blending; 244 gives subtle translucency in
    // HWND-swapchain fallback mode on Wine/DXVK).
    const BYTE alpha = use_noredirection_bitmap ? 255u : 244u;
    (void)SetLayeredWindowAttributes(hwnd, 0, alpha, LWA_ALPHA);
    return hwnd;
}

struct D3D11State {
    RenderMode mode = RenderMode::None;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain1* swap_chain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    HMODULE dcomp_mod = nullptr;
    IDCompositionDevice* dcomp_device = nullptr;
    IDCompositionTarget* dcomp_target = nullptr;
    IDCompositionVisual* dcomp_visual = nullptr;
    UINT width = 0;
    UINT height = 0;

    bool create(HINSTANCE hinst,
                HWND& io_hwnd,
                std::atomic<std::uintptr_t>& overlay_hwnd_atom,
                int init_x, int init_y,
                UINT init_w, UINT init_h) {
        release();
        if (init_w == 0 || init_h == 0 ||
            init_w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            init_h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
            return false;
        }

        const D3D_FEATURE_LEVEL feature_levels[] = {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL created_level{};

        constexpr UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            create_flags,
            feature_levels,
            static_cast<UINT>(sizeof(feature_levels) / sizeof(feature_levels[0])),
            D3D11_SDK_VERSION,
            &device,
            &created_level,
            &context);

        if (FAILED(hr)) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                create_flags,
                feature_levels,
                static_cast<UINT>(sizeof(feature_levels) / sizeof(feature_levels[0])),
                D3D11_SDK_VERSION,
                &device,
                &created_level,
                &context);
        }

        if (FAILED(hr) || !device || !context) {
            release();
            return false;
        }

        IDXGIDevice* dxgi_device = nullptr;
        IDXGIAdapter* dxgi_adapter = nullptr;
        IDXGIFactory2* dxgi_factory = nullptr;

        hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
        if (SUCCEEDED(hr) && dxgi_device) {
            hr = dxgi_device->GetAdapter(&dxgi_adapter);
        }
        if (SUCCEEDED(hr) && dxgi_adapter) {
            hr = dxgi_adapter->GetParent(IID_PPV_ARGS(&dxgi_factory));
        }

        auto destroy_hwnd = [&]() {
            if (io_hwnd) {
                overlay_hwnd_atom.store(0, std::memory_order_release);
                if (IsWindow(io_hwnd)) {
                    SetWindowLongPtrW(io_hwnd, GWLP_USERDATA, 1);
                    DestroyWindow(io_hwnd);
                }
                io_hwnd = nullptr;
            }
        };

        auto release_dcomp_only = [&]() {
            if (dcomp_visual) {
                dcomp_visual->Release();
                dcomp_visual = nullptr;
            }
            if (dcomp_target) {
                dcomp_target->Release();
                dcomp_target = nullptr;
            }
            if (dcomp_device) {
                dcomp_device->Release();
                dcomp_device = nullptr;
            }
            if (dcomp_mod) {
                FreeLibrary(dcomp_mod);
                dcomp_mod = nullptr;
            }
            if (swap_chain) {
                swap_chain->Release();
                swap_chain = nullptr;
            }
        };

        // Path 1: Native Windows DirectComposition (per-pixel premultiplied alpha).
        // Skipped under Wine/Proton where dcomp.dll stubs can yield opaque frames;
        // Wine/DXVK goes directly to the compact click-through HwndFallback path.
        bool created_swapchain = false;
        const bool wine_runtime = is_running_under_wine();
        if (!wine_runtime && SUCCEEDED(hr) && dxgi_factory && dxgi_device) {
            dcomp_mod = LoadLibraryW(L"dcomp.dll");
            auto dcomp_create = dcomp_mod
                ? reinterpret_cast<DCompositionCreateDeviceFn>(
                      GetProcAddress(dcomp_mod, "DCompositionCreateDevice"))
                : nullptr;

            if (dcomp_create) {
                if (!io_hwnd || (GetWindowLongPtrW(io_hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) == 0) {
                    destroy_hwnd();
                    io_hwnd = create_overlay_window(
                        hinst, true, init_x, init_y, static_cast<int>(init_w), static_cast<int>(init_h));
                    overlay_hwnd_atom.store(reinterpret_cast<std::uintptr_t>(io_hwnd), std::memory_order_release);
                }

                if (io_hwnd) {
                    DXGI_SWAP_CHAIN_DESC1 sd{};
                    sd.Width = init_w;
                    sd.Height = init_h;
                    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    sd.Stereo = FALSE;
                    sd.SampleDesc.Count = 1;
                    sd.SampleDesc.Quality = 0;
                    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sd.BufferCount = 2;
                    sd.Scaling = DXGI_SCALING_STRETCH;
                    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                    sd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
                    sd.Flags = 0;

                    HRESULT dc_hr = dxgi_factory->CreateSwapChainForComposition(
                        device, &sd, nullptr, &swap_chain);
                    if (SUCCEEDED(dc_hr) && swap_chain) {
                        dc_hr = dcomp_create(dxgi_device, IID_PPV_ARGS(&dcomp_device));
                    }
                    if (SUCCEEDED(dc_hr) && dcomp_device) {
                        dc_hr = dcomp_device->CreateTargetForHwnd(io_hwnd, TRUE, &dcomp_target);
                    }
                    if (SUCCEEDED(dc_hr) && dcomp_device) {
                        dc_hr = dcomp_device->CreateVisual(&dcomp_visual);
                    }
                    if (SUCCEEDED(dc_hr) && dcomp_visual && dcomp_target) {
                        dc_hr = dcomp_visual->SetContent(swap_chain);
                        if (SUCCEEDED(dc_hr)) {
                            dc_hr = dcomp_target->SetRoot(dcomp_visual);
                        }
                        if (SUCCEEDED(dc_hr)) {
                            dc_hr = dcomp_device->Commit();
                        }
                    }

                    if (SUCCEEDED(dc_hr) && swap_chain && dcomp_device && dcomp_target && dcomp_visual) {
                        mode = RenderMode::DirectComposition;
                        created_swapchain = true;
                    } else {
                        release_dcomp_only();
                    }
                }
            } else {
                release_dcomp_only();
            }
        }

        // Path 2: Standard HWND swapchain fallback for Wine / DXVK where
        // CreateSwapChainForComposition is unimplemented.
        if (!created_swapchain && SUCCEEDED(hr) && dxgi_factory) {
            if (!io_hwnd || (GetWindowLongPtrW(io_hwnd, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0) {
                destroy_hwnd();
                io_hwnd = create_overlay_window(
                    hinst, false, init_x, init_y, static_cast<int>(init_w), static_cast<int>(init_h));
                overlay_hwnd_atom.store(reinterpret_cast<std::uintptr_t>(io_hwnd), std::memory_order_release);
            }

            if (io_hwnd) {
                const DXGI_SWAP_EFFECT effects[] = {
                    DXGI_SWAP_EFFECT_DISCARD,
                    DXGI_SWAP_EFFECT_FLIP_DISCARD,
                };
                for (DXGI_SWAP_EFFECT eff : effects) {
                    DXGI_SWAP_CHAIN_DESC1 sd{};
                    sd.Width = init_w;
                    sd.Height = init_h;
                    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    sd.Stereo = FALSE;
                    sd.SampleDesc.Count = 1;
                    sd.SampleDesc.Quality = 0;
                    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sd.BufferCount = (eff == DXGI_SWAP_EFFECT_FLIP_DISCARD) ? 2u : 1u;
                    sd.Scaling = DXGI_SCALING_STRETCH;
                    sd.SwapEffect = eff;
                    sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
                    sd.Flags = 0;

                    const HRESULT hw_hr = dxgi_factory->CreateSwapChainForHwnd(
                        device, io_hwnd, &sd, nullptr, nullptr, &swap_chain);
                    if (SUCCEEDED(hw_hr) && swap_chain) {
                        (void)dxgi_factory->MakeWindowAssociation(io_hwnd, DXGI_MWA_NO_ALT_ENTER);
                        mode = RenderMode::HwndFallback;
                        created_swapchain = true;
                        break;
                    }
                    if (swap_chain) {
                        swap_chain->Release();
                        swap_chain = nullptr;
                    }
                }
            }
        }

        if (dxgi_factory) {
            dxgi_factory->Release();
        }
        if (dxgi_adapter) {
            dxgi_adapter->Release();
        }
        if (dxgi_device) {
            dxgi_device->Release();
        }

        if (!created_swapchain || !swap_chain || !io_hwnd) {
            release();
            return false;
        }

        width = init_w;
        height = init_h;
        if (!create_rtv()) {
            release();
            return false;
        }
        return true;
    }

    bool create_rtv() {
        release_rtv();
        if (!swap_chain || !device) {
            return false;
        }
        ID3D11Texture2D* back_buffer = nullptr;
        const HRESULT hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer));
        if (FAILED(hr) || !back_buffer) {
            return false;
        }
        const HRESULT rtv_hr = device->CreateRenderTargetView(back_buffer, nullptr, &rtv);
        back_buffer->Release();
        return SUCCEEDED(rtv_hr) && rtv != nullptr;
    }

    void release_rtv() noexcept {
        if (rtv) {
            rtv->Release();
            rtv = nullptr;
        }
    }

    bool resize(UINT new_w, UINT new_h, bool& out_device_lost) {
        out_device_lost = false;
        if (!swap_chain || !context || !device || new_w == 0 || new_h == 0 ||
            new_w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            new_h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
            return false;
        }
        if (new_w == width && new_h == height && rtv != nullptr) {
            return true;
        }
        context->OMSetRenderTargets(0, nullptr, nullptr);
        release_rtv();
        const HRESULT hr = swap_chain->ResizeBuffers(0, new_w, new_h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        if (FAILED(hr)) {
            out_device_lost = is_device_lost_hr(hr) ||
                              is_device_lost_hr(device->GetDeviceRemovedReason());
            return false;
        }
        width = new_w;
        height = new_h;
        if (!create_rtv()) {
            out_device_lost = is_device_lost_hr(device->GetDeviceRemovedReason());
            return false;
        }
        if (dcomp_device) {
            (void)dcomp_device->Commit();
        }
        return true;
    }

    void release() noexcept {
        if (context) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }
        release_rtv();
        if (dcomp_visual) {
            dcomp_visual->Release();
            dcomp_visual = nullptr;
        }
        if (dcomp_target) {
            dcomp_target->Release();
            dcomp_target = nullptr;
        }
        if (dcomp_device) {
            dcomp_device->Release();
            dcomp_device = nullptr;
        }
        if (dcomp_mod) {
            FreeLibrary(dcomp_mod);
            dcomp_mod = nullptr;
        }
        if (swap_chain) {
            swap_chain->Release();
            swap_chain = nullptr;
        }
        if (context) {
            context->Release();
            context = nullptr;
        }
        if (device) {
            device->Release();
            device = nullptr;
        }
        mode = RenderMode::None;
        width = 0;
        height = 0;
    }
};

} // namespace

OverlayD3D11::OverlayD3D11() = default;

OverlayD3D11::~OverlayD3D11() {
    stop();
}

bool OverlayD3D11::start(MenuUi* ui,
                         std::function<HudState()> hud_provider,
                         std::function<void()> on_quick_waypoint) {
    if (!ui) {
        return false;
    }

    std::lock_guard<std::mutex> lk(g_overlay_lifecycle_mutex);
    if (running_.load(std::memory_order_acquire)) {
        return false;
    }

    // Reap any previously finished worker thread before spawning a new one.
    if (worker_.joinable()) {
        worker_.join();
    }

    ui_ = ui;
    hud_provider_ = std::move(hud_provider);
    on_quick_waypoint_ = std::move(on_quick_waypoint);
    stop_requested_.store(false, std::memory_order_release);
    overlay_hwnd_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    try {
        worker_ = std::thread([this]() {
            thread_main();
        });
    } catch (...) {
        running_.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void OverlayD3D11::stop() {
    std::lock_guard<std::mutex> lk(g_overlay_lifecycle_mutex);
    stop_requested_.store(true, std::memory_order_release);

    const HWND hwnd = reinterpret_cast<HWND>(overlay_hwnd_.load(std::memory_order_acquire));
    if (hwnd && IsWindow(hwnd)) {
        // Non-blocking async hide ensures a topmost overlay HWND never lingers on screen
        // even if shutdown races with a busy frame.
        ShowWindowAsync(hwnd, SW_HIDE);
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }

    if (worker_.joinable()) {
        if (worker_.get_id() == std::this_thread::get_id()) {
            worker_.detach();
        } else {
            worker_.join();
        }
    }

    overlay_hwnd_.store(0, std::memory_order_release);
    running_.store(false, std::memory_order_release);
}

void OverlayD3D11::thread_main() {
    if (stop_requested_.load(std::memory_order_acquire)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    enable_thread_per_monitor_dpi_awareness();
    HINSTANCE hinst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = overlay_wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = kOverlayClassName;

    const bool registered_class = (RegisterClassExW(&wc) != 0);
    if (!registered_class && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        running_.store(false, std::memory_order_release);
        return;
    }

    HWND hwnd = nullptr;
    D3D11State d3d{};
    ImGuiContext* ctx = nullptr;
    ImFont* body_font = nullptr;
    ImFont* bold_font = nullptr;
    ImFont* title_font = nullptr;
    bool imgui_win32_inited = false;
    bool imgui_dx11_inited = false;

    auto ensure_imgui_context = [&]() -> bool {
        if (ctx) {
            return true;
        }
        IMGUI_CHECKVERSION();
        ctx = ImGui::CreateContext();
        if (!ctx) {
            return false;
        }
        ImGui::SetCurrentContext(ctx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

        // Load crisp Windows system fonts (never CJK fallback fonts).
        static constexpr const char* kBodyFonts[] = {
            "C:\\Windows\\Fonts\\segoeui.ttf",
            "C:\\Windows\\Fonts\\arial.ttf",
        };
        static constexpr const char* kBoldFonts[] = {
            "C:\\Windows\\Fonts\\segoeuib.ttf",
            "C:\\Windows\\Fonts\\arialbd.ttf",
        };
        static constexpr const char* kTitleFonts[] = {
            "C:\\Windows\\Fonts\\georgiaz.ttf",
            "C:\\Windows\\Fonts\\georgiab.ttf",
            "C:\\Windows\\Fonts\\timesbi.ttf",
        };

        body_font = load_first_font(io, kBodyFonts, 2, 17.0f);
        bold_font = load_first_font(io, kBoldFonts, 2, 17.0f);
        title_font = load_first_font(io, kTitleFonts, 3, 30.0f);
        if (!body_font) {
            body_font = io.Fonts->AddFontDefault();
        }
        if (!bold_font) {
            bold_font = body_font;
        }
        if (!title_font) {
            title_font = bold_font;
        }
        return true;
    };

    auto shutdown_d3d_backends = [&]() {
        if (imgui_dx11_inited) {
            ImGui_ImplDX11_Shutdown();
            imgui_dx11_inited = false;
        }
        if (imgui_win32_inited) {
            ImGui_ImplWin32_Shutdown();
            imgui_win32_inited = false;
        }
        d3d.release();
    };

    auto init_graphics = [&](int init_x, int init_y, UINT init_w, UINT init_h) -> bool {
        shutdown_d3d_backends();
        if (!ensure_imgui_context()) {
            return false;
        }
        if (!d3d.create(hinst, hwnd, overlay_hwnd_, init_x, init_y, init_w, init_h) || !hwnd) {
            return false;
        }
        imgui_win32_inited = ImGui_ImplWin32_Init(hwnd);
        if (!imgui_win32_inited) {
            shutdown_d3d_backends();
            return false;
        }
        imgui_dx11_inited = ImGui_ImplDX11_Init(d3d.device, d3d.context);
        if (!imgui_dx11_inited) {
            shutdown_d3d_backends();
            return false;
        }
        return true;
    };

    InputPoller input{};
    XInputDynamic xinput{};
    MenuSoundPlayer sound{};
    std::int64_t current_now_ms = 0;

    ui_->set_feedback_callback([&](MenuSoundEvent ev) {
        sound.play(ev);
        if (!input.last_input_was_gamepad) {
            return;
        }
        switch (ev) {
            case MenuSoundEvent::Navigate:
            case MenuSoundEvent::SliderStep:
                xinput.trigger_pulse(0u, 5200u, current_now_ms, 22);
                break;
            case MenuSoundEvent::Select:
            case MenuSoundEvent::ToggleOn:
            case MenuSoundEvent::Favorite:
                xinput.trigger_pulse(4200u, 11800u, current_now_ms, 36);
                break;
            case MenuSoundEvent::ToggleOff:
            case MenuSoundEvent::Back:
                xinput.trigger_pulse(0u, 7600u, current_now_ms, 26);
                break;
            case MenuSoundEvent::Open:
            case MenuSoundEvent::Close:
                xinput.trigger_pulse(5000u, 9000u, current_now_ms, 32);
                break;
            default:
                break;
        }
    });

    HWND target_hwnd = nullptr;
    HostKeyIatGuard host_key_guard{};
    RECT last_overlay_rect{0, 0, 0, 0};
    bool overlay_visible = false;
    bool graphics_ready = false;
    bool seen_target_ready = false;
    int consecutive_render_faults = 0;
    const auto start_time = Clock::now();
    auto first_target_ready_time = start_time;
    auto last_frame_time = start_time;
    auto last_window_scan = Clock::time_point{};
    auto next_device_retry = Clock::time_point{};

    // Unconditional RAII teardown guard: guarantees that on ANY exit path (normal stop,
    // C++ exception, or early return) the overlay HWND is hidden and destroyed, input
    // suppression is cleared, and D3D11/ImGui resources are released cleanly.
    struct ThreadCleanupGuard {
        OverlayD3D11* self;
        MenuUi* ui;
        HostKeyIatGuard* key_guard;
        XInputDynamic* xinput;
        HWND* hwnd_ptr;
        ImGuiContext** ctx_ptr;
        HINSTANCE hinst;
        bool registered_class;
        std::function<void()> shutdown_d3d;

        ~ThreadCleanupGuard() {
            if (ui) {
                try { ui->set_feedback_callback({}); } catch (...) {}
            }
            if (key_guard) {
                key_guard->uninstall();
            }
            if (xinput) {
                xinput->set_suppress_mask(0u);
                xinput->stop_vibration();
            }
            if (hwnd_ptr && *hwnd_ptr && IsWindow(*hwnd_ptr)) {
                ShowWindow(*hwnd_ptr, SW_HIDE);
            }
            if (shutdown_d3d) {
                run_guarded_phase("cleanup.d3d", [&]() { shutdown_d3d(); });
            }
            if (ctx_ptr && *ctx_ptr) {
                run_guarded_phase("cleanup.imgui_ctx", [&]() {
                    ImGui::DestroyContext(*ctx_ptr);
                });
                *ctx_ptr = nullptr;
            }
            if (self) {
                self->overlay_hwnd_.store(0, std::memory_order_release);
            }
            if (hwnd_ptr && *hwnd_ptr) {
                if (IsWindow(*hwnd_ptr)) {
                    ShowWindow(*hwnd_ptr, SW_HIDE);
                    DestroyWindow(*hwnd_ptr);
                }
                *hwnd_ptr = nullptr;
            }
            if (registered_class) {
                UnregisterClassW(kOverlayClassName, hinst);
            }
            if (self) {
                self->running_.store(false, std::memory_order_release);
            }
        }
    } cleanup_guard{
        this,
        ui_,
        &host_key_guard,
        &xinput,
        &hwnd,
        &ctx,
        hinst,
        registered_class,
        shutdown_d3d_backends,
    };

    try {
    bool quit = false;
    while (!quit && !stop_requested_.load(std::memory_order_acquire)) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit || stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        const auto now = Clock::now();
        current_now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_time).count();
        const float dt_sec = std::chrono::duration<float>(now - last_frame_time).count();
        last_frame_time = now;

        // Track the game process's primary visible non-overlay window.
        if (!target_hwnd || !IsWindow(target_hwnd) || !IsWindowVisible(target_hwnd) ||
            IsIconic(target_hwnd) || (now - last_window_scan) > std::chrono::milliseconds(500)) {
            target_hwnd = find_game_window(hwnd);
            last_window_scan = now;
        }

        RECT target_rect{};
        const bool target_ready = target_hwnd && IsWindow(target_hwnd) &&
                                  IsWindowVisible(target_hwnd) && !IsIconic(target_hwnd) &&
                                  is_process_foreground() &&
                                  get_client_screen_rect(target_hwnd, target_rect);

        if (!target_ready) {
            if (overlay_visible && hwnd) {
                ShowWindow(hwnd, SW_HIDE);
                overlay_visible = false;
            }
            input.reset_all();
            host_key_guard.update(false, false);
            xinput.set_suppress_mask(0u);
            xinput.stop_vibration();
            Sleep(16);
            continue;
        }

        if (!seen_target_ready) {
            seen_target_ready = true;
            first_target_ready_time = now;
        }

        const int target_x = target_rect.left;
        const int target_y = target_rect.top;
        const std::int64_t raw_w = static_cast<std::int64_t>(target_rect.right) - target_rect.left;
        const std::int64_t raw_h = static_cast<std::int64_t>(target_rect.bottom) - target_rect.top;
        if (raw_w <= 0 || raw_h <= 0 ||
            raw_w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            raw_h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
            if (overlay_visible && hwnd) {
                ShowWindow(hwnd, SW_HIDE);
                overlay_visible = false;
            }
            input.reset_all();
            host_key_guard.update(false, false);
            xinput.set_suppress_mask(0u);
            xinput.stop_vibration();
            Sleep(16);
            continue;
        }

        const UINT target_w = static_cast<UINT>(raw_w);
        const UINT target_h = static_cast<UINT>(raw_h);

        // Poll keyboard/gamepad input and drain queued toasts/settings BEFORE touching
        // any overlay HWND or D3D11 device so idle gameplay stays completely untouched.
        // Guarded against C++ and SEH faults so F4 / Backspace / gamepad toggle stay alive.
        HudState hud{};
        (void)run_guarded_phase("frame.input", [&]() {
            input.tick(ui_, xinput, current_now_ms);
        });
        const bool menu_open_now = ui_->is_open();
        host_key_guard.update(menu_open_now, menu_open_now && ui_->is_filter_active());
        xinput.set_suppress_mask(menu_open_now ? kXInputMenuSuppressMask : 0u);
        if (hud_provider_) {
            (void)run_guarded_phase("frame.hud_provider", [&]() {
                hud = hud_provider_();
            });
        }

        const bool any_content = ui_->has_visible_content(hud);
        const bool should_show = graphics_ready
            ? ((d3d.mode == RenderMode::HwndFallback) ? ui_->is_open() : any_content)
            : (ui_->is_open() ||
               (any_content && (now - first_target_ready_time) >= std::chrono::milliseconds(1500)));

        if (!should_show) {
            if (overlay_visible && hwnd) {
                ShowWindow(hwnd, SW_HIDE);
                overlay_visible = false;
            }
            Sleep(16);
            continue;
        }

        // Lazy-initialize D3D11 + ImGui only after the game window is live and the user
        // actually opens the menu or enables visible HUD content (avoids early-boot DXGI
        // deadlocks under Wine/DXVK and keeps zero overlay HWND during idle gameplay).
        if (!graphics_ready) {
            if (now < next_device_retry) {
                Sleep(16);
                continue;
            }
            bool init_ok = false;
            (void)run_guarded_phase("frame.init_graphics", [&]() {
                init_ok = init_graphics(target_x, target_y, target_w, target_h);
            });
            if (init_ok) {
                graphics_ready = true;
                last_overlay_rect = RECT{0, 0, 0, 0};
                if (d3d.mode == RenderMode::HwndFallback && !ui_->is_open()) {
                    // In HWND-fallback mode (Wine/DXVK), only render while the menu is open.
                    Sleep(16);
                    continue;
                }
            } else {
                if (hwnd && IsWindow(hwnd)) {
                    ShowWindow(hwnd, SW_HIDE);
                    overlay_visible = false;
                }
                next_device_retry = now + std::chrono::milliseconds(500);
                Sleep(16);
                continue;
            }
        }

        // Compute desired overlay HWND rectangle:
        // - DirectComposition (Windows): full game client area with per-pixel alpha.
        // - HwndFallback (Wine / DXVK): compact popup tightly framing the menu panel so
        //   the rest of the game viewport remains completely unobstructed.
        RECT desired_rect = target_rect;
        MenuPanelBounds panel_bounds{};
        if (d3d.mode == RenderMode::HwndFallback) {
            panel_bounds = ui_->menu_panel_bounds(static_cast<float>(target_w), static_cast<float>(target_h));
            const int px = static_cast<int>(std::floor(panel_bounds.x));
            const int py = static_cast<int>(std::floor(panel_bounds.y));
            const int pw = std::clamp(
                static_cast<int>(std::ceil(panel_bounds.width)),
                16, static_cast<int>(target_w));
            const int ph = std::clamp(
                static_cast<int>(std::ceil(panel_bounds.height)),
                16, static_cast<int>(target_h));
            desired_rect.left = target_x + px;
            desired_rect.top = target_y + py;
            desired_rect.right = desired_rect.left + pw;
            desired_rect.bottom = desired_rect.top + ph;
            clamp_rect_to_target_monitor(target_hwnd, target_rect, desired_rect);
        }

        const UINT desired_w = static_cast<UINT>(std::max<LONG>(16, desired_rect.right - desired_rect.left));
        const UINT desired_h = static_cast<UINT>(std::max<LONG>(16, desired_rect.bottom - desired_rect.top));

        const bool rect_changed = (desired_rect.left != last_overlay_rect.left) ||
                                  (desired_rect.top != last_overlay_rect.top) ||
                                  (desired_rect.right != last_overlay_rect.right) ||
                                  (desired_rect.bottom != last_overlay_rect.bottom);

        if (rect_changed || !overlay_visible) {
            ensure_click_through_styles(hwnd, d3d.mode == RenderMode::DirectComposition);
            SetWindowPos(
                hwnd,
                HWND_TOPMOST,
                desired_rect.left,
                desired_rect.top,
                static_cast<int>(desired_w),
                static_cast<int>(desired_h),
                SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
            if (!overlay_visible) {
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                overlay_visible = true;
            }
            last_overlay_rect = desired_rect;
        }

        if (desired_w != d3d.width || desired_h != d3d.height || d3d.rtv == nullptr) {
            bool resize_device_lost = false;
            bool resize_ok = false;
            const bool resize_no_fault = run_guarded_phase("frame.resize", [&]() {
                resize_ok = d3d.resize(desired_w, desired_h, resize_device_lost);
            });
            if (!resize_no_fault || !resize_ok) {
                if (!resize_no_fault || resize_device_lost) {
                    run_guarded_phase("frame.resize_reset", [&]() { shutdown_d3d_backends(); });
                    graphics_ready = false;
                    if (overlay_visible && hwnd) {
                        ShowWindow(hwnd, SW_HIDE);
                        overlay_visible = false;
                    }
                    next_device_retry = now + std::chrono::milliseconds(150);
                }
                Sleep(16);
                continue;
            }
        }

        RECT ov_client{};
        if (!hwnd || !GetClientRect(hwnd, &ov_client) ||
            ov_client.right <= ov_client.left || ov_client.bottom <= ov_client.top ||
            d3d.rtv == nullptr || d3d.context == nullptr || d3d.swap_chain == nullptr) {
            Sleep(16);
            continue;
        }

        bool in_imgui_frame = false;
        ImDrawData* draw_data = nullptr;
        const bool ui_render_ok = run_guarded_phase("frame.ui_render", [&]() {
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            if (d3d.mode == RenderMode::HwndFallback) {
                // Render menu using full game dimensions so MenuUi layout math is identical,
                // then crop/project onto the compact HWND swapchain via DisplayPos/DisplaySize.
                ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(target_w), static_cast<float>(target_h));
            }
            ImGui::NewFrame();
            in_imgui_frame = true;

            ImDrawList* dl = ImGui::GetBackgroundDrawList();
            ui_->render(
                dl,
                static_cast<float>(target_w),
                static_cast<float>(target_h),
                title_font,
                body_font,
                bold_font,
                hud,
                dt_sec);

            ImGui::Render();
            in_imgui_frame = false;
            draw_data = ImGui::GetDrawData();
            if (d3d.mode == RenderMode::HwndFallback && draw_data) {
                draw_data->DisplayPos = ImVec2(panel_bounds.x, panel_bounds.y);
                draw_data->DisplaySize = ImVec2(static_cast<float>(d3d.width), static_cast<float>(d3d.height));
            }
        });

        if (!ui_render_ok) {
            if (in_imgui_frame) {
                (void)run_guarded_phase("frame.imgui_endframe_recover", [&]() {
                    ImGui::EndFrame();
                });
            }
            ++consecutive_render_faults;
            if (consecutive_render_faults >= 3) {
                // Repeated faults on the active page: reset back to root and close so
                // a broken page can never trap the overlay on screen.
                run_noexcept_action("frame.recover_reset_root", [&]() {
                    ui_->reset_to_root();
                    ui_->set_open(false);
                    ui_->push_toast("Overlay recovered from render error (press F4 to reopen)");
                });
                if (overlay_visible && hwnd) {
                    ShowWindow(hwnd, SW_HIDE);
                    overlay_visible = false;
                }
                consecutive_render_faults = 0;
            }
            Sleep(16);
            continue;
        }
        consecutive_render_faults = 0;

        HRESULT present_hr = S_OK;
        const bool present_ok = run_guarded_phase("frame.d3d_present", [&]() {
            const float bg_rgba[4] = {
                d3d.mode == RenderMode::HwndFallback ? 0.045f : 0.0f,
                d3d.mode == RenderMode::HwndFallback ? 0.065f : 0.0f,
                d3d.mode == RenderMode::HwndFallback ? 0.105f : 0.0f,
                d3d.mode == RenderMode::HwndFallback ? 1.0f : 0.0f,
            };
            d3d.context->OMSetRenderTargets(1, &d3d.rtv, nullptr);
            D3D11_VIEWPORT vp{};
            vp.TopLeftX = 0.0f;
            vp.TopLeftY = 0.0f;
            vp.Width = static_cast<float>(d3d.width);
            vp.Height = static_cast<float>(d3d.height);
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;
            d3d.context->RSSetViewports(1, &vp);
            d3d.context->ClearRenderTargetView(d3d.rtv, bg_rgba);
            if (draw_data) {
                ImGui_ImplDX11_RenderDrawData(draw_data);
            }
            present_hr = d3d.swap_chain->Present(1, 0);
        });

        if (!present_ok || is_device_lost_hr(present_hr)) {
            run_guarded_phase("frame.present_reset", [&]() { shutdown_d3d_backends(); });
            graphics_ready = false;
            if (overlay_visible && hwnd) {
                ShowWindow(hwnd, SW_HIDE);
                overlay_visible = false;
            }
            next_device_retry = Clock::now() + std::chrono::milliseconds(present_ok ? 150 : 250);
        } else if (present_hr == DXGI_STATUS_OCCLUDED) {
            Sleep(16);
        }
    }
    } catch (const std::exception& e) {
        log_overlay_fault("thread_main", e.what(), 0u);
    } catch (...) {
        log_overlay_fault("thread_main", "unhandled C++ exception", 0u);
    }
}

} // namespace vise_menu
