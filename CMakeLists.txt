cmake_minimum_required(VERSION 3.25)
project(dark_forces_coop VERSION 0.7.0 LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM|arm|aarch")
    message(FATAL_ERROR "dark-forces-coop requires Windows x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)
set(BUILD_SHARED_LIBS OFF)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
FetchContent_Declare(minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG v1.3.4
    GIT_SHALLOW TRUE)
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.8
    GIT_SHALLOW TRUE)
FetchContent_Declare(stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 6b5799bae8a1fe3792691ef4b72ae26434c3e799)
FetchContent_MakeAvailable(minhook imgui stb)

add_library(imgui STATIC
    "${imgui_SOURCE_DIR}/imgui.cpp"
    "${imgui_SOURCE_DIR}/imgui_draw.cpp"
    "${imgui_SOURCE_DIR}/imgui_tables.cpp"
    "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp")
target_include_directories(imgui SYSTEM PUBLIC "${imgui_SOURCE_DIR}" "${imgui_SOURCE_DIR}/backends")
target_link_libraries(imgui PRIVATE d3d11 d3dcompiler dwmapi imm32)
# The overlay takes the controller from the game's SDL instead.
target_compile_definitions(imgui PRIVATE IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)

function(df_target target)
    target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    if(MSVC)
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/utf-8;/EHsc>")
    else()
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic>")
    endif()
endfunction()

function(df_binary target)
    df_target(${target})
    set_target_properties(${target} PROPERTIES PREFIX "")
    if(MINGW)
        target_link_options(${target} PRIVATE -static -static-libstdc++ -static-libgcc)
    endif()
endfunction()

add_library(df_coop_core STATIC
    src/common/character_library.cpp
    src/common/config.cpp
    src/common/localization.cpp
    src/common/logger.cpp
    src/common/map_library.cpp
    src/common/pattern_scanner.cpp
    src/net/map_transfer.cpp
    src/net/protocol.cpp
    src/net/session.cpp
    src/net/udp_transport.cpp
    src/game/coop_manager.cpp
    src/game/interpolation.cpp)
target_include_directories(df_coop_core PUBLIC "${PROJECT_SOURCE_DIR}/src")
# Sent in every packet header, so only players on the same release find and join each other.
math(EXPR DF_VERSION_CODE
    "${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}")
target_compile_definitions(df_coop_core PUBLIC DF_VERSION_CODE=${DF_VERSION_CODE})
target_link_libraries(df_coop_core PUBLIC ws2_32)
df_target(df_coop_core)

include(cmake/DxgiThunks.cmake)
add_library(dxgi SHARED src/proxy/dxgi_proxy.cpp src/proxy/dxgi.def "${DF_DXGI_THUNKS}")
set_target_properties(dxgi PROPERTIES ARCHIVE_OUTPUT_NAME df_dxgi_proxy)
target_include_directories(dxgi PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
df_binary(dxgi)

add_library(df_coop SHARED src/dll/main.cpp src/game/engine_bridge.cpp src/ui/overlay.cpp src/ui/game_assets.cpp)
target_include_directories(df_coop SYSTEM PRIVATE "${stb_SOURCE_DIR}")
if(MSVC)
    set(df_system_dxgi dxgi.lib)
else()
    set(df_system_dxgi -ldxgi)
endif()
target_link_libraries(df_coop PRIVATE df_coop_core minhook imgui d3d11 "${df_system_dxgi}" ws2_32)
df_binary(df_coop)

add_executable(coop_bot src/bot/main.cpp)
target_link_libraries(coop_bot PRIVATE df_coop_core ws2_32)
df_binary(coop_bot)
if(MINGW)
    target_link_options(coop_bot PRIVATE -municode)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    enable_testing()
    add_subdirectory(tests)
endif()
