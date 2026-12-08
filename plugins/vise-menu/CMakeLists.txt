if(VISE_BUILD_HOSTS OR BUILD_TESTING)
    add_executable(vise_menu_portable_tests
        tests/portable_logic_tests.cpp
    )
    target_include_directories(vise_menu_portable_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(vise_menu_portable_tests PRIVATE
        vise::sdk
    )
    target_compile_features(vise_menu_portable_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(vise_menu_portable_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_menu_portable_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(
        NAME vise.offline.menu_portable_unit
        COMMAND vise_menu_portable_tests
    )
endif()

if(NOT WIN32 OR NOT VISE_BUILD_MENU_PLUGIN)
    return()
endif()

if(NOT VISE_ENABLE_IMGUI_OVERLAY)
    message(FATAL_ERROR "vise-menu needs Dear ImGui: configure with -DVISE_ENABLE_IMGUI_OVERLAY=ON")
endif()
if(NOT TARGET vise::dx12_overlay)
    message(FATAL_ERROR "vise-menu needs the DX12 overlay: configure with -DVISE_BUILD_CORE=ON")
endif()

# The D3D11 backend still serves Windows runners; reuse the core's Dear ImGui
# (linked through vise::dx12_overlay) so both overlays share one instance.
include(FetchContent)
FetchContent_GetProperties(vise_imgui)
if(NOT vise_imgui_POPULATED)
    FetchContent_Declare(vise_imgui
        URL "https://github.com/ocornut/imgui/archive/refs/tags/v1.91.6.zip"
        URL_HASH SHA256=549963a124817c03514ceb9d3f49d4a5a4c10bdc747fdc62d3797b9b2030135f
        DOWNLOAD_EXTRACT_TIMESTAMP FALSE
        SOURCE_SUBDIR vise-populate-only
    )
    FetchContent_MakeAvailable(vise_imgui)
endif()

add_library(vise_menu_dx11_backend STATIC
    "${vise_imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
)
target_include_directories(vise_menu_dx11_backend SYSTEM PUBLIC
    "${vise_imgui_SOURCE_DIR}"
    "${vise_imgui_SOURCE_DIR}/backends"
)
target_compile_definitions(vise_menu_dx11_backend PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
target_link_libraries(vise_menu_dx11_backend PUBLIC d3d11 dxgi)
target_compile_features(vise_menu_dx11_backend PUBLIC cxx_std_11)
set_target_properties(vise_menu_dx11_backend PROPERTIES COMPILE_WARNING_AS_ERROR OFF)
if(MSVC)
    target_compile_options(vise_menu_dx11_backend PRIVATE /W0 /utf-8)
else()
    target_compile_options(vise_menu_dx11_backend PRIVATE -w)
endif()

add_library(vise_menu_asi SHARED
    src/plugin_entry.cpp
    src/menu_ui.cpp
    src/menu_overlay.cpp
    src/overlay_d3d11.cpp
    src/overlay_dx12.cpp
    src/scarlett_runtime.cpp
    src/trainer.cpp
)

set_target_properties(vise_menu_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "vise-menu"
    SUFFIX ".asi"
)

target_compile_definitions(vise_menu_asi PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(vise_menu_asi PRIVATE
    vise::sdk
    vise::dx12_overlay
    vise_menu_dx11_backend
    d3d11
    d3d12
    dxgi
    dwmapi
    user32
    gdi32
    d3dcompiler
)

target_compile_features(vise_menu_asi PRIVATE cxx_std_20)

if(MSVC)
    target_compile_options(vise_menu_asi PRIVATE /W4 /permissive- /utf-8 /bigobj)
else()
    target_compile_options(vise_menu_asi PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(VISE_BUILD_HOSTS AND TARGET vise_offline_core)
    add_executable(vise_menu_offline_smoke tests/offline_smoke.cpp)
    target_link_libraries(vise_menu_offline_smoke PRIVATE vise::offline_core)
    target_compile_features(vise_menu_offline_smoke PRIVATE cxx_std_20)
    add_dependencies(vise_menu_offline_smoke vise_menu_asi)
    if(MSVC)
        target_compile_options(vise_menu_offline_smoke PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_menu_offline_smoke PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(
        NAME vise.offline.menu_plugin_smoke
        COMMAND vise_menu_offline_smoke $<TARGET_FILE:vise_menu_asi>
    )

    add_executable(vise_menu_ui_tests
        tests/menu_ui_tests.cpp
        src/menu_ui.cpp
        src/scarlett_runtime.cpp
        src/trainer.cpp
    )
    target_compile_definitions(vise_menu_ui_tests PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    target_link_libraries(vise_menu_ui_tests PRIVATE vise::sdk vise::dx12_overlay vise_menu_dx11_backend)
    target_compile_features(vise_menu_ui_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(vise_menu_ui_tests PRIVATE /W4 /permissive- /utf-8 /bigobj)
    else()
        target_compile_options(vise_menu_ui_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(
        NAME vise.offline.menu_ui_unit
        COMMAND vise_menu_ui_tests
    )

    add_executable(vise_menu_render_preview
        tests/render_preview.cpp
        src/menu_ui.cpp
    )
    set_target_properties(vise_menu_render_preview PROPERTIES
        OUTPUT_NAME "render_preview"
    )
    target_compile_definitions(vise_menu_render_preview PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
    )
    target_link_libraries(vise_menu_render_preview PRIVATE
        vise::dx12_overlay
        vise_menu_dx11_backend
        d3d11
        dxgi
        ole32
        windowscodecs
    )
    target_compile_features(vise_menu_render_preview PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(vise_menu_render_preview PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(vise_menu_render_preview PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
