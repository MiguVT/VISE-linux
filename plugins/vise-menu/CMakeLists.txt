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

if(NOT TARGET vise::dx12_overlay)
    message(FATAL_ERROR "vise-menu needs the DX12 overlay: configure with -DVISE_BUILD_CORE=ON")
endif()

add_library(vise_menu_asi SHARED
    src/plugin_entry.cpp
    src/menu_ui.cpp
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
    target_link_libraries(vise_menu_ui_tests PRIVATE vise::sdk vise_menu_imgui)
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
        vise_menu_imgui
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
