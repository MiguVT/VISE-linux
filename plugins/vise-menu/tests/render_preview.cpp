#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <objbase.h>
#include <wincodec.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>

#include "../src/menu_ui.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr UINT kWidth = 1280;
constexpr UINT kHeight = 720;
constexpr int kThemeCount = static_cast<int>(vise_menu::ThemeId::Count);

constexpr const char* kThemeNames[kThemeCount] = {
    "Classic Blue",
    "Vice Dusk",
    "Crimson",
    "Emerald",
    "Midnight",
};

#pragma pack(push, 1)
struct BmpFileHeader {
    std::uint16_t type = 0x4D42; // "BM"
    std::uint32_t size = 0;
    std::uint16_t reserved1 = 0;
    std::uint16_t reserved2 = 0;
    std::uint32_t off_bits = 54;
};

struct BmpInfoHeader {
    std::uint32_t size = 40;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint16_t planes = 1;
    std::uint16_t bit_count = 32;
    std::uint32_t compression = 0;
    std::uint32_t size_image = 0;
    std::int32_t x_pels_per_meter = 2835;
    std::int32_t y_pels_per_meter = 2835;
    std::uint32_t clr_used = 0;
    std::uint32_t clr_important = 0;
};
#pragma pack(pop)

bool file_exists(const char* path) noexcept {
    const DWORD attrs = GetFileAttributesA(path);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

bool ends_with_icase(std::string_view str, std::string_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    const std::size_t off = str.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        const auto a = static_cast<unsigned char>(str[off + i]);
        const auto b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

bool parse_theme_arg(const char* raw, int& out_theme) noexcept {
    if (!raw || raw[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    const long val = std::strtol(raw, &end, 10);
    if (end != raw && *end == '\0') {
        if (val >= 0 && val < kThemeCount) {
            out_theme = static_cast<int>(val);
            return true;
        }
        return false;
    }
    return false;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), needed);
    return out;
}

ImFont* load_font(ImGuiIO& io, const char* const* paths, std::size_t count, float px) {
    ImFontConfig cfg{};
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = true;
    for (std::size_t i = 0; i < count; ++i) {
        if (file_exists(paths[i])) {
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(paths[i], px, &cfg)) {
                return f;
            }
        }
    }
    return nullptr;
}

bool write_bmp_bgra(const std::string& path, UINT w, UINT h,
                    const std::uint8_t* src, UINT row_pitch) {
    const std::uint32_t row_bytes = w * 4;
    const std::uint32_t img_bytes = row_bytes * h;

    BmpFileHeader fh{};
    fh.size = static_cast<std::uint32_t>(sizeof(BmpFileHeader) + sizeof(BmpInfoHeader) + img_bytes);
    fh.off_bits = static_cast<std::uint32_t>(sizeof(BmpFileHeader) + sizeof(BmpInfoHeader));

    BmpInfoHeader ih{};
    ih.width = static_cast<std::int32_t>(w);
    ih.height = -static_cast<std::int32_t>(h); // Top-down BMP
    ih.size_image = img_bytes;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    for (UINT y = 0; y < h; ++y) {
        out.write(reinterpret_cast<const char*>(src + y * row_pitch), static_cast<std::streamsize>(row_bytes));
    }
    return out.good();
}

bool write_png_bgra(const std::string& path, UINT w, UINT h,
                    const std::uint8_t* src, UINT row_pitch) {
    const std::wstring wpath = utf8_to_wide(path);
    if (wpath.empty()) {
        return false;
    }

    const UINT stride = w * 3;
    std::vector<std::uint8_t> bgr(static_cast<std::size_t>(stride) * h);
    for (UINT y = 0; y < h; ++y) {
        const std::uint8_t* srow = src + y * row_pitch;
        std::uint8_t* drow = bgr.data() + static_cast<std::size_t>(y) * stride;
        for (UINT x = 0; x < w; ++x) {
            drow[x * 3 + 0] = srow[x * 4 + 0]; // B
            drow[x * 3 + 1] = srow[x * 4 + 1]; // G
            drow[x * 3 + 2] = srow[x * 4 + 2]; // R
        }
    }

    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_owned = (co_hr == S_OK || co_hr == S_FALSE);

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* encoder = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;

    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = factory->CreateStream(&stream);
    }
    if (SUCCEEDED(hr)) {
        hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
    }
    if (SUCCEEDED(hr)) {
        hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->CreateNewFrame(&frame, nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Initialize(nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = frame->SetSize(w, h);
    }
    if (SUCCEEDED(hr)) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        hr = frame->SetPixelFormat(&fmt);
        if (SUCCEEDED(hr) && !IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) {
            hr = E_FAIL;
        }
    }
    if (SUCCEEDED(hr)) {
        hr = frame->WritePixels(h, stride, static_cast<UINT>(bgr.size()), bgr.data());
    }
    if (SUCCEEDED(hr)) {
        hr = frame->Commit();
    }
    if (SUCCEEDED(hr)) {
        hr = encoder->Commit();
    }

    if (frame) frame->Release();
    if (encoder) encoder->Release();
    if (stream) stream->Release();
    if (factory) factory->Release();
    if (com_owned) {
        CoUninitialize();
    }

    return SUCCEEDED(hr);
}

vise_menu::MenuPage build_sample_page(const std::string& menu_id, int theme_index) {
    vise_menu::MenuPage page{};
    page.id = menu_id;
    page.subtitle = "Main Menu";

    auto add_sub = [&](const char* label, const char* target, const char* desc) {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::Submenu;
        r.label = label;
        r.target_menu = target;
        r.description = desc;
        page.rows.push_back(std::move(r));
    };

    add_sub("Self Menu", "self", "Invincibility, noclip flight, super jump, movement speed, and player health.");
    add_sub("Vehicle Menu", "vehicle", "Spawn verified GTA VI vehicles, repair, speed boost, and handling options.");
    add_sub("Weapon Menu", "weapon", "Give verified weapons, infinite ammo, explosive rounds, and impact mods.");
    add_sub("Teleport Menu", "teleport", "Warp safely to map waypoint, saved locations, or directional offsets.");
    add_sub("World & Time", "world", "Override weather presets, freeze clock, time scale, and area cleanup.");

    {
        vise_menu::MenuRow hdr{};
        hdr.kind = vise_menu::RowKind::SectionHeader;
        hdr.label = "Quick Toggles";
        page.rows.push_back(std::move(hdr));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::Toggle;
        r.label = "God Mode";
        r.bool_val = true;
        r.description = "Prevents all incoming damage, explosions, fire, and fatal fall impacts.";
        page.rows.push_back(std::move(r));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::Toggle;
        r.label = "Never Wanted";
        r.bool_val = false;
        r.description = "Clears active police pursuit and locks maximum wanted level to zero.";
        page.rows.push_back(std::move(r));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::FloatSlider;
        r.label = "Fast Run Speed";
        r.float_val = 1.6f;
        r.float_min = 1.0f;
        r.float_max = 3.0f;
        r.float_step = 0.1f;
        r.float_fmt = "%.1fx";
        r.description = "Overrides on-foot sprint velocity multiplier cleanly every script tick.";
        page.rows.push_back(std::move(r));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::IntSlider;
        r.label = "Boost Speed";
        r.int_val = 95;
        r.int_min = 30;
        r.int_max = 150;
        r.int_step = 5;
        r.right_text = "95 m/s";
        r.description = "Target forward speed applied when firing vehicle boost.";
        page.rows.push_back(std::move(r));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::Choice;
        r.label = "Menu Theme";
        r.choices = {"Classic Blue", "Vice Dusk", "Crimson", "Emerald", "Midnight"};
        r.choice_index = theme_index;
        r.description = "Select header banner gradient and accent color palette.";
        page.rows.push_back(std::move(r));
    }
    {
        vise_menu::MenuRow r{};
        r.kind = vise_menu::RowKind::Action;
        r.label = "Teleport to Waypoint";
        r.right_text = "F6";
        r.description = "Sweeps safe ground elevation at your active map waypoint and teleports there.";
        page.rows.push_back(std::move(r));
    }

    return page;
}

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--theme <0..4>] [--out <path.png|path.bmp>]\n"
                 "Themes: 0=Classic Blue, 1=Vice Dusk, 2=Crimson, 3=Emerald, 4=Midnight\n",
                 argv0 ? argv0 : "render_preview");
}

} // namespace

int main(int argc, char** argv) {
    std::string out_path = "F:\\temp\\vise_menu_preview.png";
    int theme_index = static_cast<int>(vise_menu::ThemeId::ClassicBlue);

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        }
        if (arg == "--out") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for --out\n");
                print_usage(argv[0]);
                return 1;
            }
            out_path = argv[++i];
        } else if (arg.rfind("--out=", 0) == 0) {
            out_path = std::string(arg.substr(6));
            if (out_path.empty()) {
                std::fprintf(stderr, "Empty value for --out=\n");
                print_usage(argv[0]);
                return 1;
            }
        } else if (arg == "--theme") {
            if (i + 1 >= argc || !parse_theme_arg(argv[i + 1], theme_index)) {
                std::fprintf(stderr, "Invalid --theme value (expected 0..%d)\n", kThemeCount - 1);
                print_usage(argv[0]);
                return 1;
            }
            ++i;
        } else if (arg.rfind("--theme=", 0) == 0) {
            const std::string val(arg.substr(8));
            if (!parse_theme_arg(val.c_str(), theme_index)) {
                std::fprintf(stderr, "Invalid --theme value '%s' (expected 0..%d)\n",
                             val.c_str(), kThemeCount - 1);
                print_usage(argv[0]);
                return 1;
            }
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    D3D_FEATURE_LEVEL fl{};
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_WARP,
        nullptr,
        0,
        levels,
        2,
        D3D11_SDK_VERSION,
        &device,
        &fl,
        &context);
    if (FAILED(hr) || !device || !context) {
        std::fprintf(stderr, "D3D11CreateDevice(WARP) failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 1;
    }

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = kWidth;
    rt_desc.Height = kHeight;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ID3D11Texture2D* rt_tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    hr = device->CreateTexture2D(&rt_desc, nullptr, &rt_tex);
    if (SUCCEEDED(hr)) {
        hr = device->CreateRenderTargetView(rt_tex, nullptr, &rtv);
    }

    D3D11_TEXTURE2D_DESC st_desc = rt_desc;
    st_desc.Usage = D3D11_USAGE_STAGING;
    st_desc.BindFlags = 0;
    st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging_tex = nullptr;
    if (SUCCEEDED(hr)) {
        hr = device->CreateTexture2D(&st_desc, nullptr, &staging_tex);
    }

    if (FAILED(hr) || !rt_tex || !rtv || !staging_tex) {
        std::fprintf(stderr, "Failed to allocate offscreen textures: 0x%08X\n", static_cast<unsigned>(hr));
        return 2;
    }

    IMGUI_CHECKVERSION();
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(static_cast<float>(kWidth), static_cast<float>(kHeight));
    io.DeltaTime = 1.0f / 60.0f;

    static constexpr const char* kBodyFonts[] = {"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf"};
    static constexpr const char* kBoldFonts[] = {"C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\arialbd.ttf"};
    static constexpr const char* kTitleFonts[] = {
        "C:\\Windows\\Fonts\\georgiaz.ttf",
        "C:\\Windows\\Fonts\\georgiab.ttf",
        "C:\\Windows\\Fonts\\timesbi.ttf",
    };

    ImFont* body_font = load_font(io, kBodyFonts, 2, 17.0f);
    ImFont* bold_font = load_font(io, kBoldFonts, 2, 17.0f);
    ImFont* title_font = load_font(io, kTitleFonts, 3, 30.0f);
    if (!body_font) {
        body_font = io.Fonts->AddFontDefault();
    }
    if (!bold_font) {
        bold_font = body_font;
    }
    if (!title_font) {
        title_font = bold_font;
    }

    ImGui_ImplDX11_Init(device, context);

    vise_menu::MenuUi ui{};
    vise_menu::MenuSettings settings = ui.settings();
    settings.theme = theme_index;
    settings.show_telemetry_hud = true;
    ui.set_settings(settings);
    ui.set_page_builder([theme_index](const std::string& id) {
        return build_sample_page(id, theme_index);
    });
    ui.set_open(true);
    // Navigate down onto "God Mode" so the preview showcases inverted ON badge + description box.
    for (int step = 0; step < 5; ++step) {
        ui.nav_down();
    }
    ui.push_toast(
        std::string("VISE Menu Loaded  |  Theme: ") + kThemeNames[theme_index],
        3.0);

    vise_menu::HudState hud{};
    hud.show_speedometer = true;
    hud.use_mph = false;
    hud.in_vehicle = true;
    hud.speed_kmh = 186.0f;
    hud.player_x = -2275.6f;
    hud.player_y = -5709.0f;
    hud.player_z = 4.3f;
    hud.clock_hour = (theme_index == static_cast<int>(vise_menu::ThemeId::ViceDusk)) ? 19 : 14;
    hud.clock_min = (theme_index == static_cast<int>(vise_menu::ThemeId::ViceDusk)) ? 45 : 20;
    hud.wanted_level = (theme_index == static_cast<int>(vise_menu::ThemeId::ViceDusk)) ? 6 : 3;
    hud.fps = 60.0f;
    hud.protagonist_name = (theme_index == static_cast<int>(vise_menu::ThemeId::ViceDusk)) ? "Lucia" : "Jason";
    hud.natives_ready = true;

    const float clear_col[4] = {0.06f, 0.08f, 0.13f, 1.0f};
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(kWidth);
    vp.Height = static_cast<float>(kHeight);
    vp.MaxDepth = 1.0f;

    for (int frame = 0; frame < 3; ++frame) {
        ImGui_ImplDX11_NewFrame();
        io.DisplaySize = ImVec2(static_cast<float>(kWidth), static_cast<float>(kHeight));
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();

        ImDrawList* dl = ImGui::GetBackgroundDrawList();
        // Subtle twilight city-sky backdrop so translucent glass panels and drop shadows are clearly visible.
        dl->AddRectFilledMultiColor(
            ImVec2(0.0f, 0.0f), ImVec2(static_cast<float>(kWidth), static_cast<float>(kHeight)),
            IM_COL32(22, 34, 58, 255), IM_COL32(38, 32, 62, 255),
            IM_COL32(18, 22, 32, 255), IM_COL32(14, 18, 28, 255));

        ui.render(dl, static_cast<float>(kWidth), static_cast<float>(kHeight),
                  title_font, body_font, bold_font, hud, 1.0f / 60.0f);

        ImGui::Render();

        context->OMSetRenderTargets(1, &rtv, nullptr);
        context->RSSetViewports(1, &vp);
        context->ClearRenderTargetView(rtv, clear_col);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }

    context->CopyResource(staging_tex, rt_tex);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging_tex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        std::fprintf(stderr, "Map(staging) failed: 0x%08X\n", static_cast<unsigned>(hr));
        return 3;
    }

    const auto* pixels = static_cast<const std::uint8_t*>(mapped.pData);
    std::uint64_t bright_pixels = 0;
    for (UINT y = 0; y < kHeight; ++y) {
        const auto* row = pixels + y * mapped.RowPitch;
        for (UINT x = 0; x < kWidth; ++x) {
            const std::uint8_t b = row[x * 4 + 0];
            const std::uint8_t g = row[x * 4 + 1];
            const std::uint8_t r = row[x * 4 + 2];
            if (r > 90 || g > 90 || b > 110) {
                ++bright_pixels;
            }
        }
    }

    const bool write_bmp = ends_with_icase(out_path, ".bmp");
    const bool wrote = write_bmp
        ? write_bmp_bgra(out_path, kWidth, kHeight, pixels, mapped.RowPitch)
        : write_png_bgra(out_path, kWidth, kHeight, pixels, mapped.RowPitch);
    context->Unmap(staging_tex, 0);

    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext(ctx);
    staging_tex->Release();
    rtv->Release();
    rt_tex->Release();
    context->Release();
    device->Release();

    if (!wrote) {
        std::fprintf(stderr, "Failed to write %s to %s\n",
                     write_bmp ? "BMP" : "PNG", out_path.c_str());
        return 4;
    }

    std::printf("Wrote %s (theme=%d [%s], %ux%u, bright_pixels=%llu)\n",
                out_path.c_str(), theme_index, kThemeNames[theme_index],
                kWidth, kHeight, static_cast<unsigned long long>(bright_pixels));
    return (bright_pixels > 5000) ? 0 : 5;
}
