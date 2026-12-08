#include <vise/dx12_imgui_overlay.hpp>

#ifdef _WIN32

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
#  include <imgui.h>
#  include <imgui_impl_dx12.h>
#  include <imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <objbase.h>
#include <wincodec.h>

namespace vise::core {
namespace {

using Microsoft::WRL::ComPtr;

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
IWICImagingFactory* wic_factory() noexcept
{
    static IWICImagingFactory* factory = nullptr;
    static std::once_flag once;
    std::call_once(once, []() noexcept {
        // RPC_E_CHANGED_MODE (COM already initialized as STA) is harmless here.
        (void)CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IWICImagingFactory* created = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                       CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&created))))
            factory = created;
    });
    return factory;
}

// Lua hands us UTF-8 bytes; the native narrow encoding may differ (e.g. on a
// non-UTF-8 Windows code page), so convert explicitly instead of relying on
// std::filesystem's narrow constructor.
std::filesystem::path utf8_path(std::string_view utf8)
{
    std::u8string u8;
    u8.reserve(utf8.size());
    for (char ch : utf8)
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
    return std::filesystem::path(u8);
}
#endif

constexpr UINT kTempWidth = 64u;
constexpr UINT kTempHeight = 64u;
constexpr UINT kTempBufferCount = 2u;

using SwapChainPresentFn = HRESULT(WINAPI*)(IDXGISwapChain* swap_chain,
                                            UINT sync_interval,
                                            UINT flags);
using SwapChainResizeBuffersFn = HRESULT(WINAPI*)(IDXGISwapChain* swap_chain,
                                                  UINT buffer_count,
                                                  UINT width,
                                                  UINT height,
                                                  DXGI_FORMAT new_format,
                                                  UINT swap_chain_flags);
using QueueExecuteCommandListsFn = void(WINAPI*)(ID3D12CommandQueue* queue,
                                                 UINT num_command_lists,
                                                 ID3D12CommandList* const* command_lists);

struct SrwExclusiveLock {
    explicit SrwExclusiveLock(SRWLOCK& lock) noexcept
        : lock_(lock)
    {
        AcquireSRWLockExclusive(&lock_);
    }

    ~SrwExclusiveLock() noexcept
    {
        ReleaseSRWLockExclusive(&lock_);
    }

    SrwExclusiveLock(const SrwExclusiveLock&) = delete;
    SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;

private:
    SRWLOCK& lock_;
};

struct CriticalSectionGuard {
    explicit CriticalSectionGuard(CRITICAL_SECTION& cs) noexcept
        : cs_(cs)
    {
        EnterCriticalSection(&cs_);
    }

    ~CriticalSectionGuard() noexcept
    {
        LeaveCriticalSection(&cs_);
    }

    CriticalSectionGuard(const CriticalSectionGuard&) = delete;
    CriticalSectionGuard& operator=(const CriticalSectionGuard&) = delete;

private:
    CRITICAL_SECTION& cs_;
};

struct ScopedInternalGuard {
    explicit ScopedInternalGuard(bool& flag) noexcept
        : flag_(flag), previous_(flag)
    {
        flag_ = true;
    }

    ~ScopedInternalGuard() noexcept
    {
        flag_ = previous_;
    }

    ScopedInternalGuard(const ScopedInternalGuard&) = delete;
    ScopedInternalGuard& operator=(const ScopedInternalGuard&) = delete;

private:
    bool& flag_;
    bool previous_;
};

SRWLOCK g_overlay_hook_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_overlay_detour_cv = CONDITION_VARIABLE_INIT;
Dx12ImGuiOverlay* g_active_overlay = nullptr;
SwapChainPresentFn g_orig_present = nullptr;
SwapChainResizeBuffersFn g_orig_resize_buffers = nullptr;
QueueExecuteCommandListsFn g_orig_execute_lists = nullptr;
uint32_t g_overlay_active_detours = 0u;
DWORD g_overlay_detour_tid = 0u;

SRWLOCK g_wndproc_lock = SRWLOCK_INIT;
Dx12ImGuiOverlay* g_wndproc_overlay = nullptr;
WNDPROC g_orig_wndproc = nullptr;

std::atomic<uint64_t> g_temp_class_seq{0u};
thread_local bool g_in_overlay_internal = false;

HRESULT last_win32_hr() noexcept
{
    const DWORD error = GetLastError();
    return (error != 0u) ? HRESULT_FROM_WIN32(error) : E_FAIL;
}

HMODULE pin_module_for_address(const void* address) noexcept
{
    if (address == nullptr)
        return nullptr;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(address),
                            &module)) {
        return nullptr;
    }
    return module;
}

HINSTANCE current_module_instance() noexcept
{
    HMODULE module = nullptr;
    const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    if (GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(&g_temp_class_seq), &module) &&
        module != nullptr) {
        return module;
    }
    return GetModuleHandleW(nullptr);
}

LRESULT CALLBACK temp_window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return DefWindowProcW(hwnd, msg, wp, lp);
}

struct ScopedTempWindow {
    HINSTANCE instance = nullptr;
    HWND hwnd = nullptr;
    wchar_t class_name[96]{};
    bool registered = false;

    ScopedTempWindow() noexcept = default;
    ScopedTempWindow(const ScopedTempWindow&) = delete;
    ScopedTempWindow& operator=(const ScopedTempWindow&) = delete;

    ~ScopedTempWindow() noexcept
    {
        if (hwnd != nullptr) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        if (registered) {
            UnregisterClassW(class_name, instance);
            registered = false;
        }
    }

    HRESULT create() noexcept
    {
        instance = current_module_instance();
        const uint64_t seq = g_temp_class_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        std::swprintf(class_name,
                      sizeof(class_name) / sizeof(class_name[0]),
                      L"ViseDx12ImGuiTemp_%lu_%lu_%llu",
                      static_cast<unsigned long>(GetCurrentProcessId()),
                      static_cast<unsigned long>(GetCurrentThreadId()),
                      static_cast<unsigned long long>(seq));

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = temp_window_proc;
        wc.hInstance = instance;
        wc.lpszClassName = class_name;

        if (RegisterClassExW(&wc) == 0u)
            return last_win32_hr();
        registered = true;

        hwnd = CreateWindowExW(
            0u,
            class_name,
            L"VISE DX12 Temp",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            static_cast<int>(kTempWidth),
            static_cast<int>(kTempHeight),
            nullptr,
            nullptr,
            instance,
            nullptr);
        if (hwnd == nullptr)
            return last_win32_hr();

        return S_OK;
    }
};

struct ScopedTempDx12 {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> command_queue;
    ComPtr<IDXGISwapChain1> swap_chain1;
    ComPtr<IDXGISwapChain3> swap_chain;

    ScopedTempDx12() noexcept = default;
    ScopedTempDx12(const ScopedTempDx12&) = delete;
    ScopedTempDx12& operator=(const ScopedTempDx12&) = delete;

    ~ScopedTempDx12() noexcept
    {
        swap_chain.Reset();
        swap_chain1.Reset();
        command_queue.Reset();
        device.Reset();
        adapter.Reset();
        factory.Reset();
    }

    HRESULT create_warp() noexcept
    {
        ComPtr<IDXGIAdapter1> warp;
        HRESULT hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
        if (FAILED(hr))
            return hr;
        ComPtr<ID3D12Device> dev;
        hr = D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
        if (FAILED(hr))
            return hr;
        adapter = warp;
        device = dev;
        return S_OK;
    }

    HRESULT create_hardware() noexcept
    {
        HRESULT last_hr = DXGI_ERROR_NOT_FOUND;
        for (UINT index = 0u;; ++index) {
            ComPtr<IDXGIAdapter1> cand;
            const HRESULT enum_hr = factory->EnumAdapters1(index, &cand);
            if (enum_hr == DXGI_ERROR_NOT_FOUND)
                break;
            if (FAILED(enum_hr))
                return enum_hr;

            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(cand->GetDesc1(&desc)))
                continue;
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u)
                continue;

            ComPtr<ID3D12Device> dev;
            const HRESULT create_hr = D3D12CreateDevice(
                cand.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
            if (SUCCEEDED(create_hr)) {
                adapter = cand;
                device = dev;
                return S_OK;
            }
            last_hr = create_hr;
        }
        return last_hr;
    }

    HRESULT initialize(HWND hwnd, bool prefer_warp) noexcept
    {
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr))
            return hr;

        if (prefer_warp) {
            hr = create_warp();
            if (FAILED(hr))
                hr = create_hardware();
        } else {
            hr = create_hardware();
            if (FAILED(hr))
                hr = create_warp();
        }
        if (FAILED(hr))
            return hr;

        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qdesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        qdesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qdesc.NodeMask = 0u;
        hr = device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&command_queue));
        if (FAILED(hr))
            return hr;

        if (hwnd != nullptr) {
            DXGI_SWAP_CHAIN_DESC1 sdesc{};
            sdesc.Width = kTempWidth;
            sdesc.Height = kTempHeight;
            sdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sdesc.Stereo = FALSE;
            sdesc.SampleDesc.Count = 1u;
            sdesc.SampleDesc.Quality = 0u;
            sdesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sdesc.BufferCount = kTempBufferCount;
            sdesc.Scaling = DXGI_SCALING_STRETCH;
            sdesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sdesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
            sdesc.Flags = 0u;

            hr = factory->CreateSwapChainForHwnd(
                command_queue.Get(), hwnd, &sdesc, nullptr, nullptr, &swap_chain1);
            if (FAILED(hr))
                return hr;

            (void)factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
            hr = swap_chain1.As(&swap_chain);
            if (FAILED(hr))
                return hr;
        }

        return S_OK;
    }
};

bool is_mouse_message(UINT msg) noexcept
{
    return (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
           msg == WM_MOUSEHOVER ||
           msg == WM_MOUSELEAVE ||
           msg == WM_SETCURSOR;
}

bool is_keyboard_message(UINT msg) noexcept
{
    return msg == WM_KEYDOWN ||
           msg == WM_KEYUP ||
           msg == WM_SYSKEYDOWN ||
           msg == WM_SYSKEYUP ||
           msg == WM_CHAR ||
           msg == WM_SYSCHAR ||
           msg == WM_UNICHAR;
}

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY

void apply_vise_dark_theme() noexcept
{
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = 6.0f;
    style.ChildRounding = 4.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.ScrollbarRounding = 4.0f;
    style.GrabRounding = 3.0f;
    style.TabRounding = 4.0f;
    style.WindowBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(8.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text]                 = ImVec4(0.93f, 0.95f, 0.98f, 1.00f);
    colors[ImGuiCol_TextDisabled]         = ImVec4(0.52f, 0.56f, 0.64f, 1.00f);
    colors[ImGuiCol_WindowBg]             = ImVec4(0.08f, 0.09f, 0.12f, 0.94f);
    colors[ImGuiCol_ChildBg]              = ImVec4(0.10f, 0.12f, 0.16f, 0.88f);
    colors[ImGuiCol_PopupBg]              = ImVec4(0.09f, 0.10f, 0.14f, 0.96f);
    colors[ImGuiCol_Border]               = ImVec4(0.22f, 0.27f, 0.36f, 0.72f);
    colors[ImGuiCol_FrameBg]              = ImVec4(0.14f, 0.17f, 0.23f, 1.00f);
    colors[ImGuiCol_FrameBgHovered]       = ImVec4(0.20f, 0.25f, 0.34f, 1.00f);
    colors[ImGuiCol_FrameBgActive]        = ImVec4(0.24f, 0.32f, 0.45f, 1.00f);
    colors[ImGuiCol_TitleBg]              = ImVec4(0.07f, 0.08f, 0.11f, 1.00f);
    colors[ImGuiCol_TitleBgActive]        = ImVec4(0.11f, 0.15f, 0.22f, 1.00f);
    colors[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.07f, 0.08f, 0.11f, 0.85f);
    colors[ImGuiCol_Header]               = ImVec4(0.18f, 0.29f, 0.46f, 0.75f);
    colors[ImGuiCol_HeaderHovered]        = ImVec4(0.24f, 0.41f, 0.66f, 0.88f);
    colors[ImGuiCol_HeaderActive]         = ImVec4(0.28f, 0.48f, 0.78f, 1.00f);
    colors[ImGuiCol_Button]               = ImVec4(0.18f, 0.28f, 0.44f, 0.90f);
    colors[ImGuiCol_ButtonHovered]        = ImVec4(0.25f, 0.42f, 0.68f, 1.00f);
    colors[ImGuiCol_ButtonActive]         = ImVec4(0.30f, 0.51f, 0.82f, 1.00f);
    colors[ImGuiCol_Tab]                  = ImVec4(0.11f, 0.14f, 0.20f, 0.90f);
    colors[ImGuiCol_TabHovered]           = ImVec4(0.25f, 0.42f, 0.68f, 0.90f);
    colors[ImGuiCol_TabSelected]          = ImVec4(0.20f, 0.35f, 0.58f, 1.00f);
    colors[ImGuiCol_TabDimmed]            = ImVec4(0.09f, 0.11f, 0.16f, 0.85f);
    colors[ImGuiCol_TabDimmedSelected]    = ImVec4(0.15f, 0.24f, 0.38f, 0.95f);
    colors[ImGuiCol_Separator]            = ImVec4(0.22f, 0.27f, 0.36f, 0.65f);
    colors[ImGuiCol_CheckMark]            = ImVec4(0.38f, 0.68f, 1.00f, 1.00f);
    colors[ImGuiCol_SliderGrab]           = ImVec4(0.32f, 0.56f, 0.90f, 1.00f);
    colors[ImGuiCol_SliderGrabActive]     = ImVec4(0.42f, 0.68f, 1.00f, 1.00f);
}

struct CoreTabRenderState {
    vise::offline::Core::UiTabObserver observer = nullptr;
    void* observer_ctx = nullptr;
    uint32_t tab_count = 0u;
};

void observe_core_tab_for_imgui(void* ctx, vise_str_view_t tab_name) noexcept
{
    auto* state = static_cast<CoreTabRenderState*>(ctx);
    if (state == nullptr)
        return;
    ++state->tab_count;
    if (state->observer != nullptr)
        state->observer(state->observer_ctx, tab_name);
    if (tab_name.data != nullptr && tab_name.len > 0u) {
        ImGui::BulletText("%.*s",
                          static_cast<int>(tab_name.len),
                          tab_name.data);
    }
}

thread_local int g_bridge_style_color_depth = 0;

ImGuiCol map_bridge_color_target(uint32_t target) noexcept
{
    switch (target) {
    case 0u: return ImGuiCol_WindowBg;
    case 1u: return ImGuiCol_Text;
    case 2u: return ImGuiCol_Button;
    case 3u: return ImGuiCol_ButtonHovered;
    case 4u: return ImGuiCol_Border;
    case 5u: return ImGuiCol_TitleBgActive;
    default: return ImGuiCol_Text;
    }
}

int VISE_CALL bridge_begin_window(void*, const char* title,
                                  float x, float y, float w, float h,
                                  uint32_t flags)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return 0;
    if (x >= 0.0f && y >= 0.0f)
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_FirstUseEver);
    if (w > 0.0f && h > 0.0f)
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags im_flags = ImGuiWindowFlags_None;
    if ((flags & 0x01u) != 0u) im_flags |= ImGuiWindowFlags_NoTitleBar;
    if ((flags & 0x02u) != 0u) im_flags |= ImGuiWindowFlags_NoResize;
    if ((flags & 0x04u) != 0u) im_flags |= ImGuiWindowFlags_NoMove;
    if ((flags & 0x08u) != 0u) im_flags |= ImGuiWindowFlags_NoBackground;
    if ((flags & 0x10u) != 0u) im_flags |= ImGuiWindowFlags_AlwaysAutoResize;

    return ImGui::Begin(title != nullptr ? title : "VISE", nullptr, im_flags) ? 1 : 0;
}

void VISE_CALL bridge_end_window(void*)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::End();
}

void VISE_CALL bridge_text(void*, const char* text)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::TextUnformatted(text != nullptr ? text : "");
}

int VISE_CALL bridge_button(void*, const char* label)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return 0;
    return ImGui::Button(label != nullptr ? label : "") ? 1 : 0;
}

int VISE_CALL bridge_checkbox(void*, const char* label, int* in_out_checked)
{
    if (ImGui::GetCurrentContext() == nullptr || in_out_checked == nullptr)
        return 0;
    bool value = (*in_out_checked != 0);
    const bool changed = ImGui::Checkbox(label != nullptr ? label : "", &value);
    *in_out_checked = value ? 1 : 0;
    return changed ? 1 : 0;
}

int VISE_CALL bridge_slider_float(void*, const char* label,
                                  float* in_out_val, float min_v, float max_v)
{
    if (ImGui::GetCurrentContext() == nullptr || in_out_val == nullptr)
        return 0;
    return ImGui::SliderFloat(label != nullptr ? label : "", in_out_val, min_v, max_v) ? 1 : 0;
}

int VISE_CALL bridge_slider_int(void*, const char* label,
                                int* in_out_val, int min_v, int max_v)
{
    if (ImGui::GetCurrentContext() == nullptr || in_out_val == nullptr)
        return 0;
    return ImGui::SliderInt(label != nullptr ? label : "", in_out_val, min_v, max_v) ? 1 : 0;
}

void VISE_CALL bridge_separator(void*)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::Separator();
}

void VISE_CALL bridge_same_line(void*)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::SameLine();
}

void VISE_CALL bridge_push_style_color(void*, uint32_t target,
                                       float r, float g, float b, float a)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::PushStyleColor(map_bridge_color_target(target), ImVec4(r, g, b, a));
    ++g_bridge_style_color_depth;
}

void VISE_CALL bridge_pop_style_color(void*, int count)
{
    if (ImGui::GetCurrentContext() == nullptr || count <= 0 || g_bridge_style_color_depth <= 0)
        return;
    const int to_pop = (count < g_bridge_style_color_depth) ? count : g_bridge_style_color_depth;
    ImGui::PopStyleColor(to_pop);
    g_bridge_style_color_depth -= to_pop;
}

void VISE_CALL bridge_draw_rect(void*, float x, float y, float w, float h,
                                float r, float g, float b, float a, float rounding)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (dl == nullptr)
        return;
    const ImU32 color = ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a));
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), color, rounding);
}

void VISE_CALL bridge_draw_text(void*, float x, float y, const char* text,
                                float r, float g, float b, float a)
{
    if (ImGui::GetCurrentContext() == nullptr || text == nullptr)
        return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (dl == nullptr)
        return;
    const ImU32 color = ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a));
    dl->AddText(ImVec2(x, y), color, text);
}

void VISE_CALL bridge_draw_line(void*, float x1, float y1, float x2, float y2,
                                float r, float g, float b, float a, float thickness)
{
    if (ImGui::GetCurrentContext() == nullptr)
        return;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (dl == nullptr)
        return;
    const ImU32 color = ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a));
    dl->AddLine(ImVec2(x1, y1), ImVec2(x2, y2), color, thickness);
}

int VISE_CALL bridge_draw_image(void*, const char* path,
                                float x, float y, float w, float h,
                                float r, float g, float b, float a)
{
    if (path == nullptr || g_active_overlay == nullptr)
        return 0;
    return g_active_overlay->draw_image_texture(path, x, y, w, h, r, g, b, a) ? 1 : 0;
}

uint32_t VISE_CALL bridge_load_font(void*, const char* path, float size_px)
{
    if (path == nullptr || g_active_overlay == nullptr)
        return 0u;
    return g_active_overlay->load_font(path, size_px);
}

int VISE_CALL bridge_push_font(void*, uint32_t font_id)
{
    if (g_active_overlay == nullptr)
        return 0;
    return g_active_overlay->push_font(font_id);
}

void VISE_CALL bridge_pop_font(void*)
{
    if (g_active_overlay != nullptr)
        g_active_overlay->pop_font();
}

void VISE_CALL bridge_measure_text(void*, const char* text, uint32_t font_id,
                                   float* out_w, float* out_h)
{
    if (g_active_overlay == nullptr) {
        if (out_w != nullptr)
            *out_w = 0.0f;
        if (out_h != nullptr)
            *out_h = 0.0f;
        return;
    }
    g_active_overlay->measure_text(text, font_id, out_w, out_h);
}

void VISE_CALL bridge_draw_text_ex(void*, float x, float y, const char* text,
                                   float r, float g, float b, float a, uint32_t font_id)
{
    if (g_active_overlay != nullptr)
        g_active_overlay->draw_text_ex(x, y, text, r, g, b, a, font_id);
}

#else

int VISE_CALL bridge_begin_window(void*, const char*, float, float, float, float, uint32_t) { return 0; }
void VISE_CALL bridge_end_window(void*) {}
void VISE_CALL bridge_text(void*, const char*) {}
int VISE_CALL bridge_button(void*, const char*) { return 0; }
int VISE_CALL bridge_checkbox(void*, const char*, int*) { return 0; }
int VISE_CALL bridge_slider_float(void*, const char*, float*, float, float) { return 0; }
int VISE_CALL bridge_slider_int(void*, const char*, int*, int, int) { return 0; }
void VISE_CALL bridge_separator(void*) {}
void VISE_CALL bridge_same_line(void*) {}
void VISE_CALL bridge_push_style_color(void*, uint32_t, float, float, float, float) {}
void VISE_CALL bridge_pop_style_color(void*, int) {}
void VISE_CALL bridge_draw_rect(void*, float, float, float, float, float, float, float, float, float) {}
void VISE_CALL bridge_draw_text(void*, float, float, const char*, float, float, float, float) {}
void VISE_CALL bridge_draw_line(void*, float, float, float, float, float, float, float, float, float) {}
int VISE_CALL bridge_draw_image(void*, const char*, float, float, float, float,
                                float, float, float, float) { return 0; }
uint32_t VISE_CALL bridge_load_font(void*, const char*, float) { return 0u; }
int VISE_CALL bridge_push_font(void*, uint32_t) { return 0; }
void VISE_CALL bridge_pop_font(void*) {}
void VISE_CALL bridge_measure_text(void*, const char*, uint32_t, float* out_w, float* out_h)
{
    if (out_w != nullptr)
        *out_w = 0.0f;
    if (out_h != nullptr)
        *out_h = 0.0f;
}
void VISE_CALL bridge_draw_text_ex(void*, float, float, const char*, float, float, float, float,
                                   uint32_t) {}

#endif // VISE_HAS_IMGUI_OVERLAY

} // namespace

ViseUiDrawBridge make_imgui_ui_draw_bridge() noexcept
{
    ViseUiDrawBridge bridge{};
    bridge.size = sizeof(ViseUiDrawBridge);
    bridge.ctx = nullptr;
    bridge.begin_window = &bridge_begin_window;
    bridge.end_window = &bridge_end_window;
    bridge.text = &bridge_text;
    bridge.button = &bridge_button;
    bridge.checkbox = &bridge_checkbox;
    bridge.slider_float = &bridge_slider_float;
    bridge.slider_int = &bridge_slider_int;
    bridge.separator = &bridge_separator;
    bridge.same_line = &bridge_same_line;
    bridge.push_style_color = &bridge_push_style_color;
    bridge.pop_style_color = &bridge_pop_style_color;
    bridge.draw_rect = &bridge_draw_rect;
    bridge.draw_text = &bridge_draw_text;
    bridge.draw_line = &bridge_draw_line;
    bridge.draw_image = &bridge_draw_image;
    bridge.load_font = &bridge_load_font;
    bridge.push_font = &bridge_push_font;
    bridge.pop_font = &bridge_pop_font;
    bridge.measure_text = &bridge_measure_text;
    bridge.draw_text_ex = &bridge_draw_text_ex;
    return bridge;
}

Dx12ImGuiOverlay::Dx12ImGuiOverlay() noexcept
{
    InitializeCriticalSection(&imgui_lock_);
}

Dx12ImGuiOverlay::~Dx12ImGuiOverlay() noexcept
{
    uninstall();
    DeleteCriticalSection(&imgui_lock_);
}

void Dx12ImGuiOverlay::release_pinned_modules() noexcept
{
    if (pinned_queue_module_ != nullptr) {
        FreeLibrary(pinned_queue_module_);
        pinned_queue_module_ = nullptr;
    }
    if (pinned_swapchain_module_ != nullptr) {
        FreeLibrary(pinned_swapchain_module_);
        pinned_swapchain_module_ = nullptr;
    }
}

HRESULT Dx12ImGuiOverlay::install(bool prefer_warp) noexcept
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)prefer_warp;
    last_hr_.store(E_NOTIMPL, std::memory_order_relaxed);
    return E_NOTIMPL;
#else
    ScopedInternalGuard internal_guard(g_in_overlay_internal);

    const Dx12VtableDiscovery disc = probe_dx12_vtables(prefer_warp);
    if (FAILED(disc.hr)) {
        last_hr_.store(disc.hr, std::memory_order_relaxed);
        return disc.hr;
    }

    ScopedTempWindow temp_window;
    HRESULT hr = temp_window.create();
    if (FAILED(hr)) {
        last_hr_.store(hr, std::memory_order_relaxed);
        return hr;
    }

    ScopedTempDx12 temp_dx12;
    hr = temp_dx12.initialize(temp_window.hwnd, prefer_warp);
    if (FAILED(hr)) {
        last_hr_.store(hr, std::memory_order_relaxed);
        return hr;
    }

    void** const swap_vtable = *reinterpret_cast<void***>(temp_dx12.swap_chain.Get());
    void** const queue_vtable = *reinterpret_cast<void***>(temp_dx12.command_queue.Get());
    if (swap_vtable == nullptr || queue_vtable == nullptr) {
        last_hr_.store(E_POINTER, std::memory_order_relaxed);
        return E_POINTER;
    }

    if (swap_vtable[present_vtable_slot] != disc.swapchain_present ||
        swap_vtable[resize_buffers_vtable_slot] != disc.swapchain_resize_buffers ||
        queue_vtable[execute_lists_vtable_slot] != disc.command_queue_execute_lists) {
        last_hr_.store(E_UNEXPECTED, std::memory_order_relaxed);
        return E_UNEXPECTED;
    }

    SrwExclusiveLock lock(g_overlay_hook_lock);
    if (installed_.load(std::memory_order_acquire) || g_active_overlay != nullptr) {
        last_hr_.store(E_UNEXPECTED, std::memory_order_relaxed);
        return E_UNEXPECTED;
    }

    pinned_swapchain_module_ = pin_module_for_address(swap_vtable);
    pinned_queue_module_ = pin_module_for_address(queue_vtable);

    void* orig_present = nullptr;
    if (!present_hook_.install(temp_dx12.swap_chain.Get(),
                               present_vtable_slot,
                               reinterpret_cast<void*>(&detour_present),
                               &orig_present)) {
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_present = reinterpret_cast<PresentFn>(orig_present);

    void* orig_resize = nullptr;
    if (!resize_buffers_hook_.install(temp_dx12.swap_chain.Get(),
                                      resize_buffers_vtable_slot,
                                      reinterpret_cast<void*>(&detour_resize_buffers),
                                      &orig_resize)) {
        present_hook_.uninstall();
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_resize_buffers = reinterpret_cast<ResizeBuffersFn>(orig_resize);

    void* orig_exec = nullptr;
    if (!execute_lists_hook_.install(temp_dx12.command_queue.Get(),
                                     execute_lists_vtable_slot,
                                     reinterpret_cast<void*>(&detour_execute_command_lists),
                                     &orig_exec)) {
        resize_buffers_hook_.uninstall();
        present_hook_.uninstall();
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_execute_lists = reinterpret_cast<ExecuteCommandListsFn>(orig_exec);

    target_swap_chain_ = nullptr;
    target_command_queue_ = nullptr;
    observed_queue_.store(nullptr, std::memory_order_release);
    frames_rendered_.store(0u, std::memory_order_relaxed);
    present_calls_.store(0u, std::memory_order_relaxed);
    execute_lists_calls_.store(0u, std::memory_order_relaxed);
    width_.store(0u, std::memory_order_relaxed);
    height_.store(0u, std::memory_order_relaxed);
    reported_buffer_count_.store(0u, std::memory_order_relaxed);
    resize_count_.store(0u, std::memory_order_relaxed);
    last_hr_.store(S_OK, std::memory_order_relaxed);

    g_active_overlay = this;
    installed_.store(true, std::memory_order_release);
    return S_OK;
#endif
}

HRESULT Dx12ImGuiOverlay::install_for(IDXGISwapChain3* swap_chain,
                                      ID3D12CommandQueue* command_queue) noexcept
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)swap_chain;
    (void)command_queue;
    last_hr_.store(E_NOTIMPL, std::memory_order_relaxed);
    return E_NOTIMPL;
#else
    if (swap_chain == nullptr) {
        last_hr_.store(E_INVALIDARG, std::memory_order_relaxed);
        return E_INVALIDARG;
    }

    ScopedInternalGuard internal_guard(g_in_overlay_internal);

    ScopedTempDx12 temp_dx12;
    ID3D12CommandQueue* queue_to_hook = command_queue;
    if (queue_to_hook == nullptr) {
        const HRESULT hr = temp_dx12.initialize(nullptr, /*prefer_warp=*/false);
        if (FAILED(hr)) {
            last_hr_.store(hr, std::memory_order_relaxed);
            return hr;
        }
        queue_to_hook = temp_dx12.command_queue.Get();
    }

    void** const swap_vtable = *reinterpret_cast<void***>(swap_chain);
    void** const queue_vtable = *reinterpret_cast<void***>(queue_to_hook);
    if (swap_vtable == nullptr || queue_vtable == nullptr) {
        last_hr_.store(E_POINTER, std::memory_order_relaxed);
        return E_POINTER;
    }

    SrwExclusiveLock lock(g_overlay_hook_lock);
    if (installed_.load(std::memory_order_acquire) || g_active_overlay != nullptr) {
        last_hr_.store(E_UNEXPECTED, std::memory_order_relaxed);
        return E_UNEXPECTED;
    }

    pinned_swapchain_module_ = pin_module_for_address(swap_vtable);
    pinned_queue_module_ = pin_module_for_address(queue_vtable);

    void* orig_present = nullptr;
    if (!present_hook_.install(swap_chain,
                               present_vtable_slot,
                               reinterpret_cast<void*>(&detour_present),
                               &orig_present)) {
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_present = reinterpret_cast<PresentFn>(orig_present);

    void* orig_resize = nullptr;
    if (!resize_buffers_hook_.install(swap_chain,
                                      resize_buffers_vtable_slot,
                                      reinterpret_cast<void*>(&detour_resize_buffers),
                                      &orig_resize)) {
        present_hook_.uninstall();
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_resize_buffers = reinterpret_cast<ResizeBuffersFn>(orig_resize);

    void* orig_exec = nullptr;
    if (!execute_lists_hook_.install(queue_to_hook,
                                     execute_lists_vtable_slot,
                                     reinterpret_cast<void*>(&detour_execute_command_lists),
                                     &orig_exec)) {
        resize_buffers_hook_.uninstall();
        present_hook_.uninstall();
        release_pinned_modules();
        last_hr_.store(E_FAIL, std::memory_order_relaxed);
        return E_FAIL;
    }
    g_orig_execute_lists = reinterpret_cast<ExecuteCommandListsFn>(orig_exec);

    target_swap_chain_ = swap_chain;
    target_command_queue_ = command_queue;
    observed_queue_.store(command_queue, std::memory_order_release);
    frames_rendered_.store(0u, std::memory_order_relaxed);
    present_calls_.store(0u, std::memory_order_relaxed);
    execute_lists_calls_.store(0u, std::memory_order_relaxed);
    width_.store(0u, std::memory_order_relaxed);
    height_.store(0u, std::memory_order_relaxed);
    reported_buffer_count_.store(0u, std::memory_order_relaxed);
    resize_count_.store(0u, std::memory_order_relaxed);
    last_hr_.store(S_OK, std::memory_order_relaxed);

    g_active_overlay = this;
    installed_.store(true, std::memory_order_release);
    return S_OK;
#endif
}

void Dx12ImGuiOverlay::uninstall() noexcept
{
    {
        SrwExclusiveLock lock(g_overlay_hook_lock);
        if (!installed_.load(std::memory_order_acquire))
            return;

        present_hook_.uninstall();
        resize_buffers_hook_.uninstall();
        execute_lists_hook_.uninstall();

        if (g_active_overlay == this)
            g_active_overlay = nullptr;

        const DWORD current_tid = GetCurrentThreadId();
        while (g_overlay_active_detours > 0u && g_overlay_detour_tid != current_tid) {
            (void)SleepConditionVariableSRW(
                &g_overlay_detour_cv, &g_overlay_hook_lock, INFINITE, 0);
        }

        installed_.store(false, std::memory_order_release);
    }

    unhook_wndproc();
    shutdown_renderer();

    target_swap_chain_ = nullptr;
    target_command_queue_ = nullptr;
    observed_queue_.store(nullptr, std::memory_order_release);

    release_pinned_modules();
}

bool Dx12ImGuiOverlay::installed() const noexcept
{
    return installed_.load(std::memory_order_acquire);
}

void Dx12ImGuiOverlay::set_cursor_visible(bool visible) noexcept
{
    cursor_visible_.store(visible, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_text_input_active(bool active) noexcept
{
    text_input_active_.store(active, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_status_toggle_key(UINT vk) noexcept
{
    status_toggle_vk_.store(vk, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_status_visible(bool visible) noexcept
{
    status_visible_.store(visible, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_input_swallow(bool swallow) noexcept
{
    swallow_keys_.store(swallow, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_visible(bool visible) noexcept
{
    visible_.store(visible, std::memory_order_release);
}

void Dx12ImGuiOverlay::toggle_visible() noexcept
{
    bool expected = visible_.load(std::memory_order_acquire);
    while (!visible_.compare_exchange_weak(
        expected, !expected, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

bool Dx12ImGuiOverlay::visible() const noexcept
{
    return visible_.load(std::memory_order_acquire);
}

void Dx12ImGuiOverlay::set_toggle_keys(UINT primary_vk, UINT secondary_vk) noexcept
{
    primary_toggle_vk_.store(primary_vk, std::memory_order_relaxed);
    secondary_toggle_vk_.store(secondary_vk, std::memory_order_relaxed);
}

void Dx12ImGuiOverlay::set_status(const Dx12OverlayStatus& status)
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    status_ = status;
}

void Dx12ImGuiOverlay::set_status_provider(StatusProvider provider)
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    status_provider_ = std::move(provider);
}

void Dx12ImGuiOverlay::set_render_callback(RenderCallback callback, void* user) noexcept
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    render_callback_ = callback;
    render_callback_user_ = user;
}

void Dx12ImGuiOverlay::set_config(const Config& config) noexcept
{
    prefer_warp_cfg_.store(config.prefer_warp, std::memory_order_relaxed);
    use_default_window_.store(config.use_default_window, std::memory_order_relaxed);
    primary_toggle_vk_.store(VK_INSERT, std::memory_order_relaxed);
    secondary_toggle_vk_.store(config.enable_f2_toggle ? VK_F2 : 0u, std::memory_order_relaxed);
}

Dx12ImGuiOverlay::Config Dx12ImGuiOverlay::config() const noexcept
{
    Config out{};
    out.prefer_warp = prefer_warp_cfg_.load(std::memory_order_relaxed);
    out.enable_f2_toggle = (secondary_toggle_vk_.load(std::memory_order_relaxed) != 0u);
    out.use_default_window = use_default_window_.load(std::memory_order_relaxed);
    return out;
}

void Dx12ImGuiOverlay::set_asset_root(const std::filesystem::path& root)
{
    asset_root_ = root;
}

HRESULT Dx12ImGuiOverlay::install_auto_hook(const Config& config) noexcept
{
    set_config(config);
    return install(config.prefer_warp);
}

HRESULT Dx12ImGuiOverlay::install_auto_hook() noexcept
{
    return install_auto_hook(config());
}

void Dx12ImGuiOverlay::set_render_fn(RenderFn fn)
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    render_fn_ = std::move(fn);
}

void Dx12ImGuiOverlay::set_hud_fn(RenderFn fn)
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    const bool has_fn = static_cast<bool>(fn);
    hud_fn_ = std::move(fn);
    has_hud_fn_.store(has_fn, std::memory_order_release);
}

void Dx12ImGuiOverlay::set_core(vise::offline::Core* core,
                                vise::offline::Core::UiTabObserver observer,
                                void* observer_ctx) noexcept
{
    std::lock_guard<std::mutex> lock(config_mutex_);
    core_ = core;
    core_observer_ = observer;
    core_observer_ctx_ = observer_ctx;
}

Dx12ImGuiStats Dx12ImGuiOverlay::stats() const noexcept
{
    Dx12ImGuiStats out{};
    out.frames_rendered = frames_rendered_.load(std::memory_order_relaxed);
    out.present_calls = present_calls_.load(std::memory_order_relaxed);
    out.execute_lists_calls = execute_lists_calls_.load(std::memory_order_relaxed);
    out.width = width_.load(std::memory_order_relaxed);
    out.height = height_.load(std::memory_order_relaxed);
    out.buffer_count = reported_buffer_count_.load(std::memory_order_relaxed);
    out.resize_count = resize_count_.load(std::memory_order_relaxed);
    out.imgui_initialized = renderer_ready_.load(std::memory_order_acquire);
    out.visible = visible_.load(std::memory_order_acquire);
    out.wndproc_hooked = wndproc_hooked_.load(std::memory_order_acquire);
    out.last_hr = last_hr_.load(std::memory_order_relaxed);
    return out;
}

HWND Dx12ImGuiOverlay::window() const noexcept
{
    return hwnd_;
}

bool Dx12ImGuiOverlay::draw_image_texture(const std::string& relative_path,
                                          float x, float y, float w, float h,
                                          float r, float g, float b, float a)
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)relative_path; (void)x; (void)y; (void)w; (void)h;
    (void)r; (void)g; (void)b; (void)a;
    return false;
#else
    if (relative_path.empty() || asset_root_.empty() || !srv_heap_ || !device_)
        return false;
    if (ImGui::GetCurrentContext() == nullptr)
        return false;

    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(asset_root_, ec);
    if (ec || root.empty())
        return false;
    const std::filesystem::path target =
        std::filesystem::weakly_canonical(root / utf8_path(relative_path), ec);
    if (ec)
        return false;

    const std::filesystem::path rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty() || rel.is_absolute())
        return false;
    for (const auto& part : rel) {
        if (part == std::filesystem::path(L".."))
            return false;
    }

    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" &&
        ext != ".bmp" && ext != ".gif")
        return false;

    const std::u8string key_u8 = target.u8string();
    const std::string key(reinterpret_cast<const char*>(key_u8.data()), key_u8.size());
    auto found = images_.find(key);
    if (found == images_.end()) {
        // Bail before decoding/uploading when the shared heap is full: a failed
        // load is not cached, so this would otherwise repeat every frame.
        bool has_slot = false;
        for (uint32_t i = 0u; i < srv_heap_capacity; ++i) {
            if (!srv_used_mask_.test(i)) {
                has_slot = true;
                break;
            }
        }
        if (!has_slot)
            return false;
        IWICImagingFactory* factory = wic_factory();
        if (factory == nullptr)
            return false;

        ComPtr<IWICBitmapDecoder> decoder;
        HRESULT hr = factory->CreateDecoderFromFilename(
            target.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
        if (FAILED(hr) || !decoder)
            return false;

        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0u, &frame);
        if (FAILED(hr) || !frame)
            return false;

        UINT width = 0u;
        UINT height = 0u;
        hr = frame->GetSize(&width, &height);
        if (FAILED(hr) || width == 0u || height == 0u ||
            width > 4096u || height > 4096u ||
            static_cast<uint64_t>(width) * static_cast<uint64_t>(height) > 16u * 1024u * 1024u)
            return false;

        ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter)
            return false;
        hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
        if (FAILED(hr))
            return false;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        default_heap.CreationNodeMask = 1u;
        default_heap.VisibleNodeMask = 1u;

        ComPtr<ID3D12Resource> resource;
        hr = device_->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resource));
        if (FAILED(hr) || !resource)
            return false;

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT num_rows = 0u;
        UINT64 row_size = 0u;
        UINT64 total_size = 0u;
        device_->GetCopyableFootprints(&desc, 0u, 1u, 0u, &footprint,
                                       &num_rows, &row_size, &total_size);
        if (row_size < static_cast<UINT64>(width) * 4u || num_rows < height ||
            total_size == 0u)
            return false;

        D3D12_RESOURCE_DESC upload_desc{};
        upload_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        upload_desc.Width = total_size;
        upload_desc.Height = 1u;
        upload_desc.DepthOrArraySize = 1u;
        upload_desc.MipLevels = 1u;
        upload_desc.Format = DXGI_FORMAT_UNKNOWN;
        upload_desc.SampleDesc.Count = 1u;
        upload_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        D3D12_HEAP_PROPERTIES upload_heap{};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        upload_heap.CreationNodeMask = 1u;
        upload_heap.VisibleNodeMask = 1u;

        ComPtr<ID3D12Resource> upload;
        hr = device_->CreateCommittedResource(
            &upload_heap, D3D12_HEAP_FLAG_NONE, &upload_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload));
        if (FAILED(hr) || !upload)
            return false;

        void* mapped = nullptr;
        hr = upload->Map(0u, nullptr, &mapped);
        if (FAILED(hr) || mapped == nullptr)
            return false;
        hr = converter->CopyPixels(nullptr, footprint.Footprint.RowPitch,
                                   static_cast<UINT>(footprint.Footprint.RowPitch) * height,
                                   static_cast<BYTE*>(mapped));
        upload->Unmap(0u, nullptr);
        if (FAILED(hr))
            return false;

        ComPtr<ID3D12CommandQueue> copy_queue;
        ComPtr<ID3D12CommandAllocator> copy_allocator;
        ComPtr<ID3D12GraphicsCommandList> copy_list;
        ComPtr<ID3D12Fence> copy_fence;

        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = device_->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&copy_queue));
        if (FAILED(hr) || !copy_queue)
            return false;
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             IID_PPV_ARGS(&copy_allocator));
        if (FAILED(hr) || !copy_allocator)
            return false;
        hr = device_->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        copy_allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&copy_list));
        if (FAILED(hr) || !copy_list)
            return false;

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;
        copy_list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        copy_list->ResourceBarrier(1u, &barrier);

        hr = copy_list->Close();
        if (FAILED(hr))
            return false;

        // Synchronization objects must exist before the work is submitted; a
        // failure here would otherwise release the upload buffer and texture
        // while the GPU still reads them.
        hr = device_->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copy_fence));
        if (FAILED(hr) || !copy_fence)
            return false;
        HANDLE copy_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (copy_event == nullptr)
            return false;

        ID3D12CommandList* lists[] = {copy_list.Get()};
        copy_queue->ExecuteCommandLists(1u, lists);

        // After submission, Signal fails only for a removed/failed device, where
        // releasing the resources is safe.
        hr = copy_queue->Signal(copy_fence.Get(), 1u);
        if (SUCCEEDED(hr) && copy_fence->GetCompletedValue() < 1u) {
            hr = copy_fence->SetEventOnCompletion(1u, copy_event);
            if (SUCCEEDED(hr) && WaitForSingleObject(copy_event, INFINITE) != WAIT_OBJECT_0)
                hr = E_FAIL;
        }
        CloseHandle(copy_event);
        if (FAILED(hr)) {
            // The copy was submitted. A removed device completes the fence with
            // UINT64_MAX; any other incomplete fence must not have its resources
            // released while the GPU still reads them.
            if (copy_fence->GetCompletedValue() < 1u) {
                resource.Detach();
                upload.Detach();
                copy_list.Detach();
                copy_allocator.Detach();
                copy_queue.Detach();
                copy_fence.Detach();
            }
            return false;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        ImGui_ImplDX12_InitInfo info{};
        info.UserData = this;
        alloc_srv_descriptor(&info, &cpu, &gpu);
        if (cpu.ptr == 0u)
            return false;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1u;
        device_->CreateShaderResourceView(resource.Get(), &srv, cpu);

        CachedTexture cached{};
        cached.resource = resource;
        cached.cpu = cpu;
        cached.gpu = gpu;
        cached.width = static_cast<int>(width);
        cached.height = static_cast<int>(height);
        found = images_.emplace(key, std::move(cached)).first;
    }

    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    if (draw_list == nullptr)
        return false;
    draw_list->AddImage(static_cast<ImTextureID>(found->second.gpu.ptr),
                        ImVec2(x, y), ImVec2(x + w, y + h),
                        ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                        ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a)));
    return true;
#endif
}

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
namespace {

constexpr uint64_t kMaxFontFileBytes = 32ull * 1024ull * 1024ull;

float normalize_font_px(float size_px) noexcept
{
    if (!std::isfinite(size_px) || size_px < 6.0f || size_px > 128.0f)
        return 0.0f;
    const float rounded = std::round(size_px * 2.0f) * 0.5f;
    if (!std::isfinite(rounded) || rounded < 6.0f || rounded > 128.0f)
        return 0.0f;
    return rounded;
}

bool font_extension_ok(const std::filesystem::path& target)
{
    const std::u8string ext_u8 = target.extension().u8string();
    std::string ext(reinterpret_cast<const char*>(ext_u8.data()), ext_u8.size());
    for (char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".ttf" || ext == ".otf";
}

bool resolve_font_file(const std::filesystem::path& asset_root,
                       const std::string& relative_path,
                       std::filesystem::path& out_target)
{
    if (relative_path.empty() || asset_root.empty())
        return false;
    std::error_code ec;
    const std::filesystem::path root = std::filesystem::weakly_canonical(asset_root, ec);
    if (ec || root.empty())
        return false;
    const std::filesystem::path target =
        std::filesystem::weakly_canonical(root / utf8_path(relative_path), ec);
    if (ec)
        return false;
    const std::filesystem::path rel = std::filesystem::relative(target, root, ec);
    if (ec || rel.empty() || rel.is_absolute())
        return false;
    for (const auto& part : rel) {
        if (part == std::filesystem::path(L".."))
            return false;
    }
    if (!font_extension_ok(target))
        return false;
    if (!std::filesystem::is_regular_file(target, ec) || ec)
        return false;
    out_target = target;
    return true;
}

} // namespace
#endif

uint32_t Dx12ImGuiOverlay::load_font(const std::string& relative_path, float size_px,
                                     float rasterizer_density)
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)relative_path;
    (void)size_px;
    return 0u;
#else
    const float rounded = normalize_font_px(size_px);
    if (rounded == 0.0f)
        return 0u;
    // >1 rasterises the glyphs at that multiple of size_px without changing
    // layout metrics: crisp text when the draw data is later scaled up.
    float density = rasterizer_density;
    if (!std::isfinite(density) || density < 0.5f)
        density = 1.0f;
    if (density > 4.0f)
        density = 4.0f;
    std::filesystem::path target;
    if (!resolve_font_file(asset_root_, relative_path, target))
        return 0u;
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(target, ec);
    if (ec || file_size == 0u || file_size > kMaxFontFileBytes)
        return 0u;

    const std::u8string key_u8 = target.u8string();
    const std::string key(reinterpret_cast<const char*>(key_u8.data()), key_u8.size());

    std::lock_guard<std::mutex> lock(font_mutex_);
    for (const FontEntry& entry : fonts_) {
        if (entry.canonical_utf8 == key && std::fabs(entry.size_px - rounded) < 0.01f &&
            std::fabs(entry.rasterizer_density - density) < 0.01f)
            return entry.handle;
    }
    if (fonts_.size() >= max_custom_fonts)
        return 0u;
    FontEntry entry{};
    entry.handle = static_cast<uint32_t>(fonts_.size() + 1u);
    entry.canonical_utf8 = key;
    entry.size_px = rounded;
    entry.rasterizer_density = density;
    fonts_.push_back(std::move(entry));
    fonts_dirty_ = true;
    return fonts_.back().handle;
#endif
}

ImFont* Dx12ImGuiOverlay::custom_font(uint32_t font_id)
{
    return reinterpret_cast<ImFont*>(find_custom_font(font_id));
}

void* Dx12ImGuiOverlay::find_custom_font(uint32_t font_id)
{
    if (font_id == 0u)
        return nullptr;
    std::lock_guard<std::mutex> lock(font_mutex_);
    for (const FontEntry& entry : fonts_) {
        if (entry.handle == font_id)
            return entry.font_ptr;
    }
    return nullptr;
}

int Dx12ImGuiOverlay::push_font(uint32_t font_id)
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)font_id;
    return 0;
#else
    if (!imgui_in_frame_ || ImGui::GetCurrentContext() == nullptr)
        return 0;
    ImFont* font = static_cast<ImFont*>(find_custom_font(font_id));
    if (font == nullptr)
        return 0;
    ImGui::PushFont(font);
    return 1;
#endif
}

void Dx12ImGuiOverlay::pop_font()
{
#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    if (!imgui_in_frame_ || ImGui::GetCurrentContext() == nullptr)
        return;
    ImGui::PopFont();
#endif
}

void Dx12ImGuiOverlay::measure_text(const char* text, uint32_t font_id,
                                    float* out_w, float* out_h)
{
    if (out_w != nullptr)
        *out_w = 0.0f;
    if (out_h != nullptr)
        *out_h = 0.0f;
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)text;
    (void)font_id;
#else
    if (!imgui_in_frame_ || text == nullptr || ImGui::GetCurrentContext() == nullptr)
        return;
    ImVec2 size{};
    if (font_id != 0u) {
        ImFont* font = static_cast<ImFont*>(find_custom_font(font_id));
        if (font == nullptr)
            return;
        size = font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.0f, text);
    } else {
        size = ImGui::CalcTextSize(text);
    }
    if (out_w != nullptr)
        *out_w = size.x;
    if (out_h != nullptr)
        *out_h = size.y;
#endif
}

void Dx12ImGuiOverlay::draw_text_ex(float x, float y, const char* text,
                                    float r, float g, float b, float a, uint32_t font_id)
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)x; (void)y; (void)text; (void)r; (void)g; (void)b; (void)a; (void)font_id;
#else
    if (!imgui_in_frame_ || text == nullptr || ImGui::GetCurrentContext() == nullptr)
        return;
    ImDrawList* draw_list = ImGui::GetForegroundDrawList();
    if (draw_list == nullptr)
        return;
    const ImU32 color = ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a));
    if (font_id != 0u) {
        ImFont* font = static_cast<ImFont*>(find_custom_font(font_id));
        if (font != nullptr) {
            draw_list->AddText(font, font->FontSize, ImVec2(x, y), color, text);
            return;
        }
    }
    draw_list->AddText(ImVec2(x, y), color, text);
#endif
}

void Dx12ImGuiOverlay::rebuild_custom_fonts()
{
#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    {
        std::lock_guard<std::mutex> lock(font_mutex_);
        if (!fonts_dirty_ || imgui_ctx_ == nullptr || !imgui_dx12_init_)
            return;
    }

    (void)wait_for_gpu();
    ImGui::SetCurrentContext(imgui_ctx_);
    ImGui_ImplDX12_InvalidateDeviceObjects();

    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
    io.Fonts->AddFontDefault();

    {
        std::lock_guard<std::mutex> lock(font_mutex_);
        for (FontEntry& entry : fonts_) {
            entry.font_ptr = nullptr;
            entry.loaded = false;
            std::ifstream file(std::filesystem::path(
                                   std::u8string(reinterpret_cast<const char8_t*>(
                                                     entry.canonical_utf8.data()),
                                                 entry.canonical_utf8.size())),
                               std::ios::binary);
            if (!file) {
                entry.failed = true;
                continue;
            }
            file.seekg(0, std::ios::end);
            const std::streamoff length = file.tellg();
            file.seekg(0, std::ios::beg);
            if (length <= 0 || static_cast<uint64_t>(length) > kMaxFontFileBytes) {
                entry.failed = true;
                continue;
            }
            const int font_bytes = static_cast<int>(length);
            void* owned = IM_ALLOC(static_cast<std::size_t>(font_bytes));
            if (owned == nullptr) {
                entry.failed = true;
                continue;
            }
            file.read(static_cast<char*>(owned), length);
            if (!file) {
                IM_FREE(owned);
                entry.failed = true;
                continue;
            }
            ImFontConfig font_config{};
            font_config.RasterizerDensity = entry.rasterizer_density;
            ImFont* font =
                io.Fonts->AddFontFromMemoryTTF(owned, font_bytes, entry.size_px, &font_config);
            if (font == nullptr) {
                entry.failed = true;
                continue;
            }
            entry.font_ptr = font;
            entry.loaded = true;
            entry.failed = false;
        }
        io.Fonts->Build();
        for (FontEntry& entry : fonts_) {
            if (entry.font_ptr != nullptr && !static_cast<ImFont*>(entry.font_ptr)->IsLoaded()) {
                entry.font_ptr = nullptr;
                entry.loaded = false;
                entry.failed = true;
            }
        }
        ImGui_ImplDX12_CreateDeviceObjects();
        fonts_dirty_ = false;
    }
#endif
}

bool Dx12ImGuiOverlay::matches_swap_chain(IDXGISwapChain* swap_chain) const noexcept
{
    if (swap_chain == nullptr)
        return false;
    if (swap_chain_ != nullptr)
        return static_cast<IDXGISwapChain*>(swap_chain_.Get()) == swap_chain;
    if (target_swap_chain_ != nullptr)
        return static_cast<IDXGISwapChain*>(target_swap_chain_) == swap_chain;
    return true;
}

void Dx12ImGuiOverlay::alloc_srv_descriptor(ImGui_ImplDX12_InitInfo* info,
                                            D3D12_CPU_DESCRIPTOR_HANDLE* out_cpu,
                                            D3D12_GPU_DESCRIPTOR_HANDLE* out_gpu)
{
    if (out_cpu != nullptr)
        out_cpu->ptr = 0u;
    if (out_gpu != nullptr)
        out_gpu->ptr = 0u;

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    if (info == nullptr || info->UserData == nullptr)
        return;

    auto* self = static_cast<Dx12ImGuiOverlay*>(info->UserData);
    if (!self->srv_heap_)
        return;

    for (uint32_t i = 0u; i < srv_heap_capacity; ++i) {
        if (!self->srv_used_mask_.test(i)) {
            self->srv_used_mask_.set(i);
            if (out_cpu != nullptr) {
                D3D12_CPU_DESCRIPTOR_HANDLE cpu =
                    self->srv_heap_->GetCPUDescriptorHandleForHeapStart();
                cpu.ptr += static_cast<SIZE_T>(i) *
                           static_cast<SIZE_T>(self->srv_descriptor_size_);
                *out_cpu = cpu;
            }
            if (out_gpu != nullptr) {
                D3D12_GPU_DESCRIPTOR_HANDLE gpu =
                    self->srv_heap_->GetGPUDescriptorHandleForHeapStart();
                gpu.ptr += static_cast<UINT64>(i) *
                           static_cast<UINT64>(self->srv_descriptor_size_);
                *out_gpu = gpu;
            }
            return;
        }
    }
#else
    (void)info;
#endif
}

void Dx12ImGuiOverlay::free_srv_descriptor(ImGui_ImplDX12_InitInfo* info,
                                           D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                           D3D12_GPU_DESCRIPTOR_HANDLE gpu)
{
    (void)gpu;
#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    if (info == nullptr || info->UserData == nullptr || cpu.ptr == 0u)
        return;

    auto* self = static_cast<Dx12ImGuiOverlay*>(info->UserData);
    if (!self->srv_heap_ || self->srv_descriptor_size_ == 0u)
        return;

    const SIZE_T base = self->srv_heap_->GetCPUDescriptorHandleForHeapStart().ptr;
    if (cpu.ptr < base)
        return;

    const SIZE_T offset = cpu.ptr - base;
    const SIZE_T index = offset / static_cast<SIZE_T>(self->srv_descriptor_size_);
    if (index < srv_heap_capacity)
        self->srv_used_mask_.reset(index);
#else
    (void)info;
    (void)cpu;
#endif
}

HRESULT Dx12ImGuiOverlay::wait_for_fence_value(UINT64 target_value) noexcept
{
    if (!fence_ || !fence_event_)
        return E_UNEXPECTED;
    if (target_value == 0u)
        return S_OK;

    const UINT64 completed = fence_->GetCompletedValue();
    if (completed == (std::numeric_limits<UINT64>::max)())
        return device_ ? device_->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;

    if (completed < target_value) {
        const HRESULT hr = fence_->SetEventOnCompletion(target_value, fence_event_);
        if (FAILED(hr))
            return hr;
        const DWORD wait_result = WaitForSingleObject(fence_event_, INFINITE);
        if (wait_result != WAIT_OBJECT_0)
            return last_win32_hr();
    }

    return S_OK;
}

HRESULT Dx12ImGuiOverlay::wait_for_gpu() noexcept
{
    if (!command_queue_ || !fence_ || !fence_event_)
        return S_OK;

    const UINT64 target = ++next_fence_value_;
    HRESULT hr = command_queue_->Signal(fence_.Get(), target);
    if (FAILED(hr))
        return hr;

    return wait_for_fence_value(target);
}

HRESULT Dx12ImGuiOverlay::create_render_targets(uint32_t new_buffer_count) noexcept
{
    if (!swap_chain_ || !device_ || new_buffer_count == 0u || new_buffer_count > max_buffers)
        return E_INVALIDARG;

    if (!rtv_heap_ || new_buffer_count != buffer_count_) {
        rtv_heap_.Reset();
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_desc.NumDescriptors = new_buffer_count;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        heap_desc.NodeMask = 0u;
        const HRESULT hr = device_->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap_));
        if (FAILED(hr))
            return hr;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0u; i < new_buffer_count; ++i) {
        if (!buffers_[i].command_allocator) {
            const HRESULT alloc_hr = device_->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(&buffers_[i].command_allocator));
            if (FAILED(alloc_hr)) {
                for (auto& slot : buffers_)
                    slot.render_target.Reset();
                return alloc_hr;
            }
        }

        buffers_[i].render_target.Reset();
        const HRESULT buf_hr = swap_chain_->GetBuffer(i, IID_PPV_ARGS(&buffers_[i].render_target));
        if (FAILED(buf_hr)) {
            for (auto& slot : buffers_)
                slot.render_target.Reset();
            return buf_hr;
        }

        device_->CreateRenderTargetView(buffers_[i].render_target.Get(), nullptr, rtv_handle);
        buffers_[i].rtv_handle = rtv_handle;
        buffers_[i].fence_value = 0u;
        rtv_handle.ptr += static_cast<SIZE_T>(rtv_descriptor_size_);
    }

    for (uint32_t i = new_buffer_count; i < max_buffers; ++i) {
        buffers_[i].render_target.Reset();
        buffers_[i].command_allocator.Reset();
        buffers_[i].rtv_handle.ptr = 0u;
        buffers_[i].fence_value = 0u;
    }

    buffer_count_ = new_buffer_count;
    return S_OK;
}

void Dx12ImGuiOverlay::hook_wndproc(HWND hwnd) noexcept
{
    if (hwnd == nullptr || !IsWindow(hwnd))
        return;

    SrwExclusiveLock lock(g_wndproc_lock);
    if (wndproc_hooked_.load(std::memory_order_acquire))
        return;

    SetLastError(0u);
    const LONG_PTR prev = SetWindowLongPtrW(
        hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&detour_wndproc));
    if (prev == 0 && GetLastError() != 0u)
        return;

    hwnd_ = hwnd;
    original_wndproc_ = reinterpret_cast<WNDPROC>(prev);
    g_orig_wndproc = original_wndproc_;
    g_wndproc_overlay = this;
    wndproc_hooked_.store(true, std::memory_order_release);
}

void Dx12ImGuiOverlay::unhook_wndproc() noexcept
{
    SrwExclusiveLock lock(g_wndproc_lock);
    if (!wndproc_hooked_.load(std::memory_order_acquire))
        return;

    if (hwnd_ != nullptr && original_wndproc_ != nullptr && IsWindow(hwnd_)) {
        const LONG_PTR current = GetWindowLongPtrW(hwnd_, GWLP_WNDPROC);
        if (current == reinterpret_cast<LONG_PTR>(&detour_wndproc)) {
            (void)SetWindowLongPtrW(
                hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original_wndproc_));
        }
    }

    if (g_wndproc_overlay == this) {
        g_wndproc_overlay = nullptr;
        g_orig_wndproc = nullptr;
    }

    original_wndproc_ = nullptr;
    hwnd_ = nullptr;
    wndproc_hooked_.store(false, std::memory_order_release);
}

HRESULT Dx12ImGuiOverlay::initialize_renderer(IDXGISwapChain3* swap_chain,
                                              ID3D12CommandQueue* command_queue) noexcept
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    (void)swap_chain;
    (void)command_queue;
    return E_NOTIMPL;
#else
    if (swap_chain == nullptr || command_queue == nullptr)
        return E_INVALIDARG;

    ComPtr<ID3D12Device> sc_device;
    HRESULT hr = swap_chain->GetDevice(IID_PPV_ARGS(&sc_device));
    if (FAILED(hr))
        return hr;

    ComPtr<ID3D12Device> queue_device;
    hr = command_queue->GetDevice(IID_PPV_ARGS(&queue_device));
    if (FAILED(hr))
        return hr;

    if (sc_device.Get() != queue_device.Get())
        return E_INVALIDARG;

    DXGI_SWAP_CHAIN_DESC sc_desc{};
    hr = swap_chain->GetDesc(&sc_desc);
    if (FAILED(hr))
        return hr;

    DXGI_SWAP_CHAIN_DESC1 desc1{};
    hr = swap_chain->GetDesc1(&desc1);
    if (FAILED(hr))
        return hr;

    if (desc1.BufferCount == 0u || desc1.BufferCount > max_buffers)
        return E_INVALIDARG;

    swap_chain_ = swap_chain;
    command_queue_ = command_queue;
    device_ = sc_device;
    rtv_descriptor_size_ =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srv_descriptor_size_ =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    srv_used_mask_.reset();

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc{};
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.NumDescriptors = srv_heap_capacity;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    srv_desc.NodeMask = 0u;
    hr = device_->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&srv_heap_));
    if (FAILED(hr)) {
        shutdown_renderer();
        return hr;
    }

    hr = create_render_targets(desc1.BufferCount);
    if (FAILED(hr)) {
        shutdown_renderer();
        return hr;
    }

    hr = device_->CreateCommandList(
        0u,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        buffers_[0].command_allocator.Get(),
        nullptr,
        IID_PPV_ARGS(&command_list_));
    if (FAILED(hr)) {
        shutdown_renderer();
        return hr;
    }

    hr = command_list_->Close();
    if (FAILED(hr)) {
        shutdown_renderer();
        return hr;
    }

    hr = device_->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (FAILED(hr)) {
        shutdown_renderer();
        return hr;
    }

    fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fence_event_ == nullptr) {
        hr = last_win32_hr();
        shutdown_renderer();
        return hr;
    }

    {
        CriticalSectionGuard imgui_guard(imgui_lock_);
        IMGUI_CHECKVERSION();
        imgui_ctx_ = ImGui::CreateContext();
        if (imgui_ctx_ == nullptr) {
            shutdown_renderer();
            return E_OUTOFMEMORY;
        }
        ImGui::SetCurrentContext(imgui_ctx_);

        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        // The overlay never needs the OS pointer: it draws its own when a menu is
        // open, and the game owns the cursor otherwise. Without this the backend
        // answers WM_SETCURSOR and the runner's hidden pointer reappears.
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        apply_vise_dark_theme();

        if (!ImGui_ImplWin32_Init(sc_desc.OutputWindow)) {
            shutdown_renderer();
            return E_FAIL;
        }
        imgui_win32_init_ = true;

        ImGui_ImplDX12_InitInfo init_info{};
        init_info.Device = device_.Get();
        init_info.CommandQueue = command_queue_.Get();
        init_info.NumFramesInFlight = static_cast<int>(desc1.BufferCount);
        init_info.RTVFormat = desc1.Format;
        init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
        init_info.UserData = this;
        init_info.SrvDescriptorHeap = srv_heap_.Get();
        init_info.SrvDescriptorAllocFn = &Dx12ImGuiOverlay::alloc_srv_descriptor;
        init_info.SrvDescriptorFreeFn = &Dx12ImGuiOverlay::free_srv_descriptor;

        if (!ImGui_ImplDX12_Init(&init_info)) {
            shutdown_renderer();
            return E_FAIL;
        }
        imgui_dx12_init_ = true;
    }

    rtv_format_ = desc1.Format;
    imgui_frames_in_flight_ = desc1.BufferCount;
    imgui_frame_fences_.fill(0u);
    imgui_render_index_ = 0u;
    next_fence_value_ = 0u;
    buffers_need_recreate_ = false;

    width_.store(desc1.Width, std::memory_order_relaxed);
    height_.store(desc1.Height, std::memory_order_relaxed);
    reported_buffer_count_.store(desc1.BufferCount, std::memory_order_relaxed);
    renderer_ready_.store(true, std::memory_order_release);

    hook_wndproc(sc_desc.OutputWindow);
    return S_OK;
#endif
}

HRESULT Dx12ImGuiOverlay::recreate_render_targets() noexcept
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    return E_NOTIMPL;
#else
    if (!swap_chain_ || !device_)
        return E_UNEXPECTED;

    DXGI_SWAP_CHAIN_DESC1 desc1{};
    HRESULT hr = swap_chain_->GetDesc1(&desc1);
    if (FAILED(hr))
        return hr;

    if (desc1.BufferCount == 0u || desc1.BufferCount > max_buffers)
        return E_INVALIDARG;

    hr = create_render_targets(desc1.BufferCount);
    if (FAILED(hr))
        return hr;

    if (desc1.Format != rtv_format_ || desc1.BufferCount != imgui_frames_in_flight_) {
        CriticalSectionGuard imgui_guard(imgui_lock_);
        ImGui::SetCurrentContext(imgui_ctx_);
        if (imgui_dx12_init_) {
            ImGui_ImplDX12_Shutdown();
            imgui_dx12_init_ = false;
        }

        ImGui_ImplDX12_InitInfo init_info{};
        init_info.Device = device_.Get();
        init_info.CommandQueue = command_queue_.Get();
        init_info.NumFramesInFlight = static_cast<int>(desc1.BufferCount);
        init_info.RTVFormat = desc1.Format;
        init_info.DSVFormat = DXGI_FORMAT_UNKNOWN;
        init_info.UserData = this;
        init_info.SrvDescriptorHeap = srv_heap_.Get();
        init_info.SrvDescriptorAllocFn = &Dx12ImGuiOverlay::alloc_srv_descriptor;
        init_info.SrvDescriptorFreeFn = &Dx12ImGuiOverlay::free_srv_descriptor;

        if (!ImGui_ImplDX12_Init(&init_info))
            return E_FAIL;

        imgui_dx12_init_ = true;
        rtv_format_ = desc1.Format;
        imgui_frames_in_flight_ = desc1.BufferCount;
        imgui_render_index_ = 0u;
    }

    imgui_frame_fences_.fill(0u);
    width_.store(desc1.Width, std::memory_order_relaxed);
    height_.store(desc1.Height, std::memory_order_relaxed);
    reported_buffer_count_.store(desc1.BufferCount, std::memory_order_relaxed);
    buffers_need_recreate_ = false;
    return S_OK;
#endif
}

void Dx12ImGuiOverlay::draw_overlay_ui() noexcept
{
#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    Dx12OverlayStatus status_snapshot{};
    StatusProvider provider;
    RenderCallback c_callback = nullptr;
    void* c_callback_user = nullptr;
    RenderFn cpp_render_fn;
    RenderFn hud_render_fn;
    vise::offline::Core* core = nullptr;
    vise::offline::Core::UiTabObserver core_observer = nullptr;
    void* core_observer_ctx = nullptr;

    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        status_snapshot = status_;
        provider = status_provider_;
        c_callback = render_callback_;
        c_callback_user = render_callback_user_;
        cpp_render_fn = render_fn_;
        hud_render_fn = hud_fn_;
        core = core_;
        core_observer = core_observer_;
        core_observer_ctx = core_observer_ctx_;
    }

    g_bridge_style_color_depth = 0;

    if (hud_render_fn) {
        try {
            hud_render_fn();
        } catch (...) {
        }
        if (g_bridge_style_color_depth > 0) {
            ImGui::PopStyleColor(g_bridge_style_color_depth);
            g_bridge_style_color_depth = 0;
        }
    }

    if (!visible_.load(std::memory_order_acquire))
        return;

    if (!use_default_window_.load(std::memory_order_relaxed)) {
        if (c_callback != nullptr) {
            try {
                c_callback(c_callback_user);
            } catch (...) {
            }
        }
        if (cpp_render_fn) {
            try {
                cpp_render_fn();
            } catch (...) {
            }
        }
        if (g_bridge_style_color_depth > 0) {
            ImGui::PopStyleColor(g_bridge_style_color_depth);
            g_bridge_style_color_depth = 0;
        }
        return;
    }

    if (provider) {
        try {
            status_snapshot = provider();
        } catch (...) {
        }
    }

    ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(560.0f, 340.0f), ImGuiCond_FirstUseEver);

    const bool f2_enabled = (secondary_toggle_vk_.load(std::memory_order_relaxed) != 0u);
    bool open = true;
    const ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoCollapse;
    const bool show_status = status_visible_.load(std::memory_order_acquire);
    if (show_status && ImGui::Begin("VISE Overlay", &open, window_flags)) {
        // Status bar summary.
        ImGui::TextColored(
            ImVec4(0.45f, 0.74f, 1.00f, 1.00f),
            "VISE %s",
            status_snapshot.vise_version.empty() ? "0.1.0" : status_snapshot.vise_version.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Build: %s",
                    status_snapshot.matched_build.empty() ? "unmatched"
                                                          : status_snapshot.matched_build.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Ticks: %llu", static_cast<unsigned long long>(status_snapshot.tick_count));
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Plugins: %u", status_snapshot.active_plugins);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("Natives: %u", status_snapshot.verified_natives);

        ImGui::TextDisabled(
            f2_enabled
                ? "Backbuffer: %ux%u (%u buffers) | Overlay Frames: %llu | Toggle: INSERT / F2"
                : "Backbuffer: %ux%u (%u buffers) | Overlay Frames: %llu | Toggle: INSERT",
            width_.load(std::memory_order_relaxed),
            height_.load(std::memory_order_relaxed),
            reported_buffer_count_.load(std::memory_order_relaxed),
            static_cast<unsigned long long>(frames_rendered_.load(std::memory_order_relaxed)));

        if (ui_scale_ > 1.001f) {
            const ImGuiIO& io = ImGui::GetIO();
            ImGui::TextDisabled("UI: %ux%u layout, scaled x%.2f onto the backbuffer",
                                static_cast<unsigned>(io.DisplaySize.x),
                                static_cast<unsigned>(io.DisplaySize.y),
                                static_cast<double>(ui_scale_));
        }

        ImGui::Separator();

        if (core != nullptr) {
            if (ImGui::CollapsingHeader("Registered UI Tabs", ImGuiTreeNodeFlags_DefaultOpen)) {
                CoreTabRenderState tab_state{core_observer, core_observer_ctx, 0u};
                (void)core->dispatch_ui(&observe_core_tab_for_imgui, &tab_state);
                if (tab_state.tab_count == 0u)
                    ImGui::TextDisabled("No registered plugin UI tabs.");
            }
        }

    }
    if (show_status) {
        ImGui::End();
    }

    // Plugin UI is independent of the status window.
    if (c_callback != nullptr) {
        try {
            c_callback(c_callback_user);
        } catch (...) {
        }
    }
    if (cpp_render_fn) {
        try {
            cpp_render_fn();
        } catch (...) {
        }
    }
    if (g_bridge_style_color_depth > 0) {
        ImGui::PopStyleColor(g_bridge_style_color_depth);
        g_bridge_style_color_depth = 0;
    }

    if (show_status && !open)
        status_visible_.store(false, std::memory_order_release);
#endif
}

HRESULT Dx12ImGuiOverlay::render_imgui_frame() noexcept
{
#if !(defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY)
    return E_NOTIMPL;
#else
    if (!renderer_ready_.load(std::memory_order_acquire) || buffers_need_recreate_)
        return E_UNEXPECTED;

    const UINT back_buffer_index = swap_chain_->GetCurrentBackBufferIndex();
    if (back_buffer_index >= buffer_count_)
        return E_UNEXPECTED;

    FrameSlot& slot = buffers_[back_buffer_index];
    if (!slot.render_target || !slot.command_allocator)
        return E_UNEXPECTED;

    if (slot.fence_value != 0u) {
        const HRESULT wait_hr = wait_for_fence_value(slot.fence_value);
        if (FAILED(wait_hr))
            return wait_hr;
    }

    const uint32_t imgui_slot =
        (imgui_frames_in_flight_ > 0u)
            ? static_cast<uint32_t>(imgui_render_index_ % imgui_frames_in_flight_)
            : 0u;
    if (imgui_frame_fences_[imgui_slot] != 0u) {
        const HRESULT wait_hr = wait_for_fence_value(imgui_frame_fences_[imgui_slot]);
        if (FAILED(wait_hr))
            return wait_hr;
    }

    HRESULT hr = slot.command_allocator->Reset();
    if (FAILED(hr))
        return hr;

    hr = command_list_->Reset(slot.command_allocator.Get(), nullptr);
    if (FAILED(hr))
        return hr;

    ID3D12Resource* back_buffer = slot.render_target.Get();

    D3D12_RESOURCE_BARRIER to_rt{};
    to_rt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_rt.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    to_rt.Transition.pResource = back_buffer;
    to_rt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_rt.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    to_rt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    command_list_->ResourceBarrier(1u, &to_rt);

    command_list_->OMSetRenderTargets(1u, &slot.rtv_handle, FALSE, nullptr);

    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get()};
    command_list_->SetDescriptorHeaps(1u, heaps);

    {
        CriticalSectionGuard imgui_guard(imgui_lock_);
        ImGui::SetCurrentContext(imgui_ctx_);
        rebuild_custom_fonts();

        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();

        ImGuiIO& io = ImGui::GetIO();
        // The status window needs the pointer to be usable; plugin menus that do
        // not use the mouse leave cursor_visible_ off.
        io.MouseDrawCursor = visible_.load(std::memory_order_acquire) &&
                             (status_visible_.load(std::memory_order_acquire) ||
                              cursor_visible_.load(std::memory_order_acquire));
        const uint32_t target_w = width_.load(std::memory_order_relaxed);
        const uint32_t target_h = height_.load(std::memory_order_relaxed);

        // ImGui_ImplWin32_NewFrame leaves io.DisplaySize at the window's client
        // size and feeds the mouse in that space. When the swap chain is larger
        // (larp runs the title at 3840x2160 and presents it to a 1080p window),
        // keep that smaller design space for layout and input, then scale the
        // draw data up onto the real surface below. Overriding DisplaySize with
        // the surface here instead put every window, the HUD and the cursor in
        // the top-left quarter.
        float ui_scale = 1.0f;
        if (target_w > 0u && target_h > 0u && io.DisplaySize.x > 1.0f && io.DisplaySize.y > 1.0f) {
            const float sx = static_cast<float>(target_w) / io.DisplaySize.x;
            const float sy = static_cast<float>(target_h) / io.DisplaySize.y;
            ui_scale = std::min(sx, sy);
            if (!(ui_scale > 0.25f)) {
                ui_scale = 0.25f;
            } else if (ui_scale > 4.0f) {
                ui_scale = 4.0f;
            }
        }
        ui_scale_ = ui_scale;

        ImGui::NewFrame();
        imgui_in_frame_ = true;
        draw_overlay_ui();
        ImGui::Render();
        imgui_in_frame_ = false;

        ImDrawData* draw_data = ImGui::GetDrawData();
        if (draw_data != nullptr && std::fabs(ui_scale - 1.0f) > 0.001f) {
            for (int list = 0; list < draw_data->CmdListsCount; ++list) {
                ImDrawList* cmd_list = draw_data->CmdLists[list];
                for (ImDrawVert& v : cmd_list->VtxBuffer) {
                    v.pos.x *= ui_scale;
                    v.pos.y *= ui_scale;
                }
                for (ImDrawCmd& cmd : cmd_list->CmdBuffer) {
                    cmd.ClipRect.x *= ui_scale;
                    cmd.ClipRect.y *= ui_scale;
                    cmd.ClipRect.z *= ui_scale;
                    cmd.ClipRect.w *= ui_scale;
                }
            }
            draw_data->DisplaySize =
                ImVec2(static_cast<float>(target_w), static_cast<float>(target_h));
            draw_data->DisplayPos = ImVec2(0.0f, 0.0f);
            draw_data->FramebufferScale = ImVec2(1.0f, 1.0f);
        }

        ImGui_ImplDX12_RenderDrawData(draw_data, command_list_.Get());
    }

    D3D12_RESOURCE_BARRIER to_present{};
    to_present.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_present.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    to_present.Transition.pResource = back_buffer;
    to_present.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_present.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_present.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    command_list_->ResourceBarrier(1u, &to_present);

    hr = command_list_->Close();
    if (FAILED(hr))
        return hr;

    ID3D12CommandList* lists[] = {command_list_.Get()};
    command_queue_->ExecuteCommandLists(1u, lists);

    const UINT64 signal_value = ++next_fence_value_;
    hr = command_queue_->Signal(fence_.Get(), signal_value);
    if (FAILED(hr))
        return hr;

    slot.fence_value = signal_value;
    imgui_frame_fences_[imgui_slot] = signal_value;
    ++imgui_render_index_;
    frames_rendered_.fetch_add(1u, std::memory_order_relaxed);
    return S_OK;
#endif
}

void Dx12ImGuiOverlay::shutdown_renderer() noexcept
{
    ScopedInternalGuard internal_guard(g_in_overlay_internal);

    renderer_ready_.store(false, std::memory_order_release);

    if (command_queue_ && fence_ && fence_event_)
        (void)wait_for_gpu();

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    {
        CriticalSectionGuard imgui_guard(imgui_lock_);
        if (imgui_ctx_ != nullptr) {
            ImGui::SetCurrentContext(imgui_ctx_);
            imgui_in_frame_ = false;
            {
                std::lock_guard<std::mutex> lock(font_mutex_);
                for (FontEntry& entry : fonts_) {
                    entry.font_ptr = nullptr;
                    entry.loaded = false;
                }
                if (!fonts_.empty())
                    fonts_dirty_ = true;
            }
            if (imgui_dx12_init_) {
                ImGui_ImplDX12_Shutdown();
                imgui_dx12_init_ = false;
            }
            if (imgui_win32_init_) {
                ImGui_ImplWin32_Shutdown();
                imgui_win32_init_ = false;
            }
            ImGui::DestroyContext(imgui_ctx_);
            imgui_ctx_ = nullptr;
        }
    }
#endif

    if (fence_event_ != nullptr) {
        CloseHandle(fence_event_);
        fence_event_ = nullptr;
    }

    fence_.Reset();
    command_list_.Reset();

    for (auto& slot : buffers_) {
        slot.render_target.Reset();
        slot.command_allocator.Reset();
        slot.rtv_handle.ptr = 0u;
        slot.fence_value = 0u;
    }

    imgui_frame_fences_.fill(0u);
    images_.clear();
    rtv_heap_.Reset();
    srv_heap_.Reset();
    device_.Reset();
    command_queue_.Reset();
    swap_chain_.Reset();

    next_fence_value_ = 0u;
    rtv_descriptor_size_ = 0u;
    srv_descriptor_size_ = 0u;
    srv_used_mask_.reset();
    rtv_format_ = DXGI_FORMAT_UNKNOWN;
    buffer_count_ = 0u;
    imgui_frames_in_flight_ = 0u;
    imgui_render_index_ = 0u;
    buffers_need_recreate_ = false;
}

void Dx12ImGuiOverlay::on_execute_command_lists(ID3D12CommandQueue* queue) noexcept
{
    execute_lists_calls_.fetch_add(1u, std::memory_order_relaxed);
    if (queue == nullptr || renderer_ready_.load(std::memory_order_acquire))
        return;

    if (target_command_queue_ != nullptr && target_command_queue_ != queue)
        return;

    const D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
    if (desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return;

    observed_queue_.store(queue, std::memory_order_release);
}

void Dx12ImGuiOverlay::on_present(IDXGISwapChain* swap_chain) noexcept
{
    ScopedInternalGuard internal_guard(g_in_overlay_internal);
    present_calls_.fetch_add(1u, std::memory_order_relaxed);

    if (!matches_swap_chain(swap_chain))
        return;

    if (!renderer_ready_.load(std::memory_order_acquire)) {
        ID3D12CommandQueue* queue = observed_queue_.load(std::memory_order_acquire);
        if (queue == nullptr)
            return;

        ComPtr<IDXGISwapChain3> sc3;
        const HRESULT qi_hr = swap_chain->QueryInterface(IID_PPV_ARGS(&sc3));
        if (FAILED(qi_hr)) {
            last_hr_.store(qi_hr, std::memory_order_relaxed);
            return;
        }

        const HRESULT init_hr = initialize_renderer(sc3.Get(), queue);
        last_hr_.store(init_hr, std::memory_order_relaxed);
        if (FAILED(init_hr))
            return;
    }

    if (buffers_need_recreate_) {
        const HRESULT recreate_hr = recreate_render_targets();
        last_hr_.store(recreate_hr, std::memory_order_relaxed);
        if (FAILED(recreate_hr))
            return;
    }

    if (visible_.load(std::memory_order_acquire) || has_hud_fn_.load(std::memory_order_acquire)) {
        const HRESULT render_hr = render_imgui_frame();
        last_hr_.store(render_hr, std::memory_order_relaxed);
    }
}

void Dx12ImGuiOverlay::on_before_resize() noexcept
{
    ScopedInternalGuard internal_guard(g_in_overlay_internal);
    if (!renderer_ready_.load(std::memory_order_acquire))
        return;

    (void)wait_for_gpu();

    for (auto& slot : buffers_) {
        slot.render_target.Reset();
        if (slot.command_allocator)
            (void)slot.command_allocator->Reset();
        slot.fence_value = 0u;
    }
    imgui_frame_fences_.fill(0u);
    buffers_need_recreate_ = true;
}

void Dx12ImGuiOverlay::on_after_resize_succeeded() noexcept
{
    if (!renderer_ready_.load(std::memory_order_acquire))
        return;
    resize_count_.fetch_add(1u, std::memory_order_relaxed);
}

LRESULT Dx12ImGuiOverlay::handle_wndproc(HWND hwnd,
                                         UINT message,
                                         WPARAM wparam,
                                         LPARAM lparam)
{
    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        const UINT status_key = status_toggle_vk_.load(std::memory_order_relaxed);
        if (status_key != 0u && static_cast<UINT>(wparam) == status_key) {
            // Auto-repeat keydowns (bit 30 of lparam) are consumed but do not toggle.
            if ((lparam & (static_cast<LPARAM>(1) << 30)) == 0) {
                status_visible_.store(!status_visible_.load(std::memory_order_relaxed),
                                      std::memory_order_release);
            }
            return 1;
        }
    }

    if (swallow_keys_.load(std::memory_order_acquire)) {
        // Only the keys an open menu owns: arrows/WASD, Enter, Space, Tab,
        // Backspace, Escape and the page/home/end keys. Toggle keys, F9/F10 and
        // everything else still reach the game.
        switch (message) {
            case WM_CHAR:
            case WM_SYSCHAR:
            case WM_DEADCHAR:
            case WM_UNICHAR:
                return 1;
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP: {
                const UINT vk = static_cast<UINT>(wparam);
                if (text_input_active_.load(std::memory_order_relaxed) &&
                    ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') ||
                     (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) || vk == VK_SPACE ||
                     (vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_7))) {
                    return 1;
                }
                switch (vk) {
                    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
                    case 'W': case 'A': case 'S': case 'D':
                    case VK_RETURN: case VK_SPACE: case VK_TAB:
                    case VK_BACK: case VK_ESCAPE:
                    case VK_PRIOR: case VK_NEXT: case VK_HOME: case VK_END:
                        return 1;
                    default:
                        break;
                }
                break;
            }
            default:
                break;
        }
    }

    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        const bool is_repeat = (lparam & (static_cast<LPARAM>(1) << 30)) != 0;
        if (!is_repeat) {
            const UINT primary = primary_toggle_vk_.load(std::memory_order_relaxed);
            const UINT secondary = secondary_toggle_vk_.load(std::memory_order_relaxed);
            const UINT vk = static_cast<UINT>(wparam);
            if ((primary != 0u && vk == primary) || (secondary != 0u && vk == secondary)) {
                toggle_visible();
                return 0;
            }
        }
    }

    WNDPROC orig = nullptr;
    {
        SrwExclusiveLock lock(g_wndproc_lock);
        orig = (g_wndproc_overlay == this && original_wndproc_ != nullptr)
                   ? original_wndproc_
                   : g_orig_wndproc;
    }

    if (message == WM_NCDESTROY)
        unhook_wndproc();

#if defined(VISE_HAS_IMGUI_OVERLAY) && VISE_HAS_IMGUI_OVERLAY
    if (message != WM_NCDESTROY &&
        visible_.load(std::memory_order_acquire) &&
        renderer_ready_.load(std::memory_order_acquire)) {
        LRESULT imgui_handled = 0;
        bool capture_mouse = false;
        bool capture_keyboard = false;

        {
            CriticalSectionGuard imgui_guard(imgui_lock_);
            if (imgui_ctx_ != nullptr && imgui_win32_init_) {
                ImGui::SetCurrentContext(imgui_ctx_);
                imgui_handled = ImGui_ImplWin32_WndProcHandler(hwnd, message, wparam, lparam);
                const ImGuiIO& io = ImGui::GetIO();
                capture_mouse = io.WantCaptureMouse;
                capture_keyboard = io.WantCaptureKeyboard;
            }
        }

        if (imgui_handled != 0)
            return 1;
        if (capture_mouse && is_mouse_message(message))
            return 0;
        if (capture_keyboard && is_keyboard_message(message))
            return 0;
    }
#else
    (void)hwnd;
#endif

    if (orig != nullptr)
        return CallWindowProcW(orig, hwnd, message, wparam, lparam);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT CALLBACK Dx12ImGuiOverlay::detour_wndproc(HWND hwnd,
                                                  UINT message,
                                                  WPARAM wparam,
                                                  LPARAM lparam)
{
    Dx12ImGuiOverlay* active = nullptr;
    WNDPROC orig = nullptr;
    {
        SrwExclusiveLock lock(g_wndproc_lock);
        active = g_wndproc_overlay;
        orig = g_orig_wndproc;
    }

    if (active != nullptr && active->hwnd_ == hwnd)
        return active->handle_wndproc(hwnd, message, wparam, lparam);

    if (orig != nullptr)
        return CallWindowProcW(orig, hwnd, message, wparam, lparam);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void WINAPI Dx12ImGuiOverlay::detour_execute_command_lists(
    ID3D12CommandQueue* queue,
    UINT num_command_lists,
    ID3D12CommandList* const* command_lists)
{
    ExecuteCommandListsFn original = nullptr;
    Dx12ImGuiOverlay* active = nullptr;
    bool tracked = false;

    {
        SrwExclusiveLock lock(g_overlay_hook_lock);
        original = g_orig_execute_lists;
        if (!g_in_overlay_internal && g_active_overlay != nullptr) {
            active = g_active_overlay;
            ++g_overlay_active_detours;
            g_overlay_detour_tid = GetCurrentThreadId();
            tracked = true;
        }
    }

    if (tracked) {
        active->on_execute_command_lists(queue);

        SrwExclusiveLock lock(g_overlay_hook_lock);
        if (g_overlay_active_detours > 0u)
            --g_overlay_active_detours;
        if (g_overlay_active_detours == 0u) {
            g_overlay_detour_tid = 0u;
            WakeAllConditionVariable(&g_overlay_detour_cv);
        }
    }

    if (original != nullptr)
        original(queue, num_command_lists, command_lists);
}

HRESULT WINAPI Dx12ImGuiOverlay::detour_present(IDXGISwapChain* swap_chain,
                                                UINT sync_interval,
                                                UINT flags)
{
    PresentFn original = nullptr;
    Dx12ImGuiOverlay* active = nullptr;
    bool tracked = false;

    {
        SrwExclusiveLock lock(g_overlay_hook_lock);
        original = g_orig_present;
        if (!g_in_overlay_internal && g_active_overlay != nullptr) {
            active = g_active_overlay;
            ++g_overlay_active_detours;
            g_overlay_detour_tid = GetCurrentThreadId();
            tracked = true;
        }
    }

    if (tracked) {
        active->on_present(swap_chain);

        SrwExclusiveLock lock(g_overlay_hook_lock);
        if (g_overlay_active_detours > 0u)
            --g_overlay_active_detours;
        if (g_overlay_active_detours == 0u) {
            g_overlay_detour_tid = 0u;
            WakeAllConditionVariable(&g_overlay_detour_cv);
        }
    }

    if (original == nullptr)
        return E_UNEXPECTED;

    return original(swap_chain, sync_interval, flags);
}

HRESULT WINAPI Dx12ImGuiOverlay::detour_resize_buffers(IDXGISwapChain* swap_chain,
                                                       UINT buffer_count,
                                                       UINT width,
                                                       UINT height,
                                                       DXGI_FORMAT new_format,
                                                       UINT swap_chain_flags)
{
    ResizeBuffersFn original = nullptr;
    Dx12ImGuiOverlay* active = nullptr;
    bool tracked = false;

    {
        SrwExclusiveLock lock(g_overlay_hook_lock);
        original = g_orig_resize_buffers;
        if (!g_in_overlay_internal && g_active_overlay != nullptr &&
            g_active_overlay->matches_swap_chain(swap_chain)) {
            active = g_active_overlay;
            ++g_overlay_active_detours;
            g_overlay_detour_tid = GetCurrentThreadId();
            tracked = true;
        }
    }

    if (original == nullptr) {
        if (tracked) {
            SrwExclusiveLock lock(g_overlay_hook_lock);
            if (g_overlay_active_detours > 0u)
                --g_overlay_active_detours;
            if (g_overlay_active_detours == 0u) {
                g_overlay_detour_tid = 0u;
                WakeAllConditionVariable(&g_overlay_detour_cv);
            }
        }
        return E_UNEXPECTED;
    }

    if (!tracked) {
        return original(swap_chain, buffer_count, width, height,
                        new_format, swap_chain_flags);
    }

    active->on_before_resize();
    const HRESULT hr = original(swap_chain, buffer_count, width, height,
                                new_format, swap_chain_flags);
    if (SUCCEEDED(hr))
        active->on_after_resize_succeeded();

    {
        SrwExclusiveLock lock(g_overlay_hook_lock);
        if (g_overlay_active_detours > 0u)
            --g_overlay_active_detours;
        if (g_overlay_active_detours == 0u) {
            g_overlay_detour_tid = 0u;
            WakeAllConditionVariable(&g_overlay_detour_cv);
        }
    }

    return hr;
}

} // namespace vise::core

#endif // _WIN32
