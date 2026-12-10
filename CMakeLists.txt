cmake_minimum_required(VERSION 3.20)

# This game has its own repository. An explicit request to build it must not
# report a successful engine-only configure when that checkout is absent.
option(AETHER_BUILD_EVERVALE_REBOOT "Build the Evervale reboot game" OFF)
set(_aether_evervale_entry "${CMAKE_CURRENT_SOURCE_DIR}/games/EVERVALE-REBOOT/CMakeLists.txt")
if(AETHER_BUILD_EVERVALE_REBOOT AND (NOT EXISTS "${_aether_evervale_entry}" OR IS_DIRECTORY "${_aether_evervale_entry}"))
    message(FATAL_ERROR "AETHER_BUILD_EVERVALE_REBOOT=ON requires the Evervale source checkout.
"
                        "Place it at games/EVERVALE-REBOOT/CMakeLists.txt, or set "
                        "AETHER_BUILD_EVERVALE_REBOOT=OFF for an engine-only build.")
endif()

project(Aether VERSION 0.30.0 LANGUAGES CXX)

# The engine version is written by hand in two places -- the project() line above and
# engine/include/aether/core/version.h (which has both the integer parts and the string) -- and a
# release needs them to agree. Nothing catches a bump that updates one and forgets the other, so
# check at configure time rather than discovering it in a packaged build.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/engine/include/aether/core/version.h" _aether_version_header)
foreach(_aether_part "Major:${PROJECT_VERSION_MAJOR}" "Minor:${PROJECT_VERSION_MINOR}" "Patch:${PROJECT_VERSION_PATCH}")
    string(REPLACE ":" ";" _aether_pair "${_aether_part}")
    list(GET _aether_pair 0 _aether_name)
    list(GET _aether_pair 1 _aether_value)
    if (NOT _aether_version_header MATCHES "kEngineVersion${_aether_name} = ${_aether_value};")
        message(FATAL_ERROR
            "engine/include/aether/core/version.h declares a different ${_aether_name} from project(Aether VERSION "
            "${PROJECT_VERSION}). Update both, or the packaged build and the engine will disagree about the version.")
    endif()
endforeach()
if (NOT _aether_version_header MATCHES "kEngineVersion = \"${PROJECT_VERSION}\"")
    message(FATAL_ERROR
        "engine/include/aether/core/version.h says kEngineVersion is not \"${PROJECT_VERSION}\". Update both.")
endif()
unset(_aether_version_header)
unset(_aether_part)
unset(_aether_pair)
unset(_aether_name)
unset(_aether_value)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# CMake 4 refuses projects declaring compatibility with CMake < 3.5, as some
# fetched dependencies (recastnavigation) still do; let them configure.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "Oldest CMake policy version dependencies may ask for")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "Build type" FORCE)
endif()

option(AETHER_BUILD_TESTS "Build Aether unit tests" ON)
option(AETHER_BUILD_MCP "Build the MCP (Model Context Protocol) editor server" ON)
option(AETHER_BUILD_ANDROID_APP "Build the Android native runtime shim" OFF)
option(AETHER_BUILD_IOS_APP "Build the iOS native runtime shell" OFF)

# Keep AETHER_ASSERT active in Release and RelWithDebInfo. Both define NDEBUG, which turns the assertion
# into a no-op, so a configuration that relies on assertions traps in one build and silently continues in
# another -- exactly how a test passed here and died in CI with "Illegal instruction" and no test name.
# The Clang RelWithDebInfo lane sets this ON so that difference is exercised instead of discovered; that lane
# is disabled with the other non-Windows lanes (#954), so configure with it locally to reproduce what CI saw.
option(AETHER_ENABLE_ASSERTIONS "Keep AETHER_ASSERT active in Release and RelWithDebInfo" OFF)
if(AETHER_ENABLE_ASSERTIONS)
    if(MSVC)
        add_compile_options(/UNDEBUG)
    else()
        add_compile_options(-UNDEBUG)
    endif()
    message(STATUS "Aether: assertions are enabled in this configuration")
endif()

if(AETHER_BUILD_IOS_APP)
    if(NOT APPLE OR NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        message(FATAL_ERROR "AETHER_BUILD_IOS_APP requires an Apple iOS toolchain")
    endif()
    enable_language(OBJCXX)
endif()

# Phase 37 step 6: -Werror for the engine and the gameplay kits, off by default (the four gameplay libraries build clean with GCC under it; it waits on a Clang and MSVC pass, and the Clang lane is disabled since #954, so check that locally).
option(AETHER_WARNINGS_AS_ERRORS "Treat warnings as errors in the engine and the gameplay kits" OFF)
function(aether_warnings_as_errors target)
    if(AETHER_WARNINGS_AS_ERRORS)
        if(MSVC)
            target_compile_options(${target} PRIVATE /WX)
        else()
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()


if(MSVC)
    add_compile_options(/W4 /permissive- /arch:AVX2 /Zc:__cplusplus)
    # Over-aligned types (16-byte math types) in std::stable_sort's temporary
    # buffers instantiate aligned_storage with an extended alignment; opt in
    # to the conforming behaviour rather than MSVC's old static_assert.
    add_compile_definitions(_ENABLE_EXTENDED_ALIGNED_STORAGE)
    # M8.10: Release binaries with a CodeView record and a matching .pdb (the game symbols archive,
    # tools/ship/aether_ship.py --platform windows-x64). /OPT:REF,ICF keep Release's linker defaults.
    option(AETHER_MSVC_RELEASE_PDB "Emit .pdb files for MSVC Release builds" OFF)
    if(AETHER_MSVC_RELEASE_PDB)
        add_compile_options($<$<CONFIG:Release>:/Zi>)
        add_link_options($<$<CONFIG:Release>:/DEBUG:FULL> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
    endif()
else()
    add_compile_options(-Wall -Wextra)
endif()

# x86 builds target AVX2/FMA. ARM builds (Apple Silicon, Android) take the
# same SSE intrinsics through sse2neon, which maps them to NEON.
set(_aether_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    set(_aether_arch "${CMAKE_OSX_ARCHITECTURES}")
endif()
if(_aether_arch MATCHES "^(arm64|aarch64|ARM64)")
    include(FetchContent)
    FetchContent_Declare(sse2neon
        GIT_REPOSITORY https://github.com/DLTcollab/sse2neon.git
        GIT_TAG v1.9.1
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(sse2neon)
    include_directories(SYSTEM ${sse2neon_SOURCE_DIR})
elseif(NOT MSVC)
    add_compile_options(-mavx2 -mfma)
endif()

option(AETHER_BUILD_SANDBOX "Build the Aether sandbox app" ON)
option(AETHER_BUILD_PHYSICS "Build the Jolt-backed physics module" ON)
option(AETHER_BUILD_EDITOR "Build the Dear ImGui editor app" ON)
option(AETHER_BUILD_EDITOR_UI "Build the portable editor UI library (ImGui + reflection, no graphics backend; tested headless on every platform)" ON)
option(AETHER_BUILD_VULKAN "Build the Vulkan RHI backend" ON)
option(AETHER_BUILD_SCRIPTING "Build the Luau scripting module" ON)
# Phase 24: windows on Linux and macOS through GLFW (Windows uses Win32).
# Needs the X11 development headers on Linux (libx11-dev, libxrandr-dev,
# libxinerama-dev, libxcursor-dev, libxi-dev).
option(AETHER_BUILD_WINDOWING "Build the GLFW window backend on Linux and macOS" ON)
option(AETHER_GLFW_WAYLAND "Also build GLFW's Wayland backend (needs the Wayland development packages)" OFF)

include(FetchContent)

# Single-header stb_image (nothings/stb) for the asset pipeline's image
# decoding (PNG/JPG/BMP -> RGBA8). No build system of its own — just the
# header, wrapped by engine/src/assets/stb_image_impl.cpp to provide the
# implementation once.
FetchContent_Declare(
    stb
    GIT_REPOSITORY https://github.com/nothings/stb.git
    GIT_TAG 2c980bb59875b0d32144a71867fbdebb2f77cd20
    GIT_SHALLOW FALSE
)
FetchContent_MakeAvailable(stb)

# nlohmann/json for the glTF loader's .gltf JSON parsing — a real,
# well-tested parser (spec-correct string escaping/unicode/number handling)
# rather than a hand-rolled one just for this.
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(NLOHMANN_JSON_TARGET_NAME nlohmann_json CACHE STRING "nlohmann_json target name" FORCE)
FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.12.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(nlohmann_json)
add_library(aether-json-dependency INTERFACE)
target_link_libraries(aether-json-dependency INTERFACE nlohmann_json::nlohmann_json)
add_library(Aether::Json ALIAS aether-json-dependency)

# Phase 25: compression for .apak archives - LZ4 (fast) and zstd (small).
# Both are BSD-licensed and built static with no command-line tools.
set(LZ4_BUILD_CLI OFF CACHE BOOL "" FORCE)
set(LZ4_BUILD_LEGACY_LZ4C OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    lz4
    GIT_REPOSITORY https://github.com/lz4/lz4.git
    GIT_TAG v1.10.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR build/cmake
)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    zstd
    GIT_REPOSITORY https://github.com/facebook/zstd.git
    GIT_TAG v1.5.7
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR build/cmake
)
# Phase 25: block-compressed textures (BC1-BC5 through rgbcx, BC7 through
# bc7enc, with their decoders) - Rich Geldreich's bc7enc_rdo, MIT. Only the
# library sources are built (its own CMakeLists builds command-line tools).
FetchContent_Declare(
    bc7enc
    GIT_REPOSITORY https://github.com/richgel999/bc7enc_rdo.git
    GIT_TAG b9438627eef73a1157e84201b6fa6eb2ffd6d9f0
    SOURCE_SUBDIR do-not-build
)
FetchContent_MakeAvailable(bc7enc)
# Mobile textures: ASTC through ARM's astc-encoder (Apache-2.0), built without SIMD (the scalar path) so one binary runs on any CPU the cooker
# runs on. Only the library is built.
FetchContent_Declare(
    astcenc
    GIT_REPOSITORY https://github.com/ARM-software/astc-encoder.git
    GIT_TAG 5.4.0
    GIT_SHALLOW TRUE
)
set(ASTCENC_CLI OFF CACHE BOOL "" FORCE)
set(ASTCENC_UNITTEST OFF CACHE BOOL "" FORCE)
set(ASTCENC_SHAREDLIB OFF CACHE BOOL "" FORCE)
set(ASTCENC_ISA_NONE ON CACHE BOOL "" FORCE)
set(ASTCENC_UNIVERSAL_BUILD OFF CACHE BOOL "" FORCE) # macOS: one architecture (the universal build refuses ISA_NONE)
set(ASTCENC_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(astcenc)
add_library(aether_bcenc STATIC
    ${bc7enc_SOURCE_DIR}/bc7enc.cpp
    ${bc7enc_SOURCE_DIR}/bc7decomp.cpp
    ${bc7enc_SOURCE_DIR}/rgbcx.cpp
)
target_link_libraries(aether_bcenc PUBLIC
    "$<BUILD_INTERFACE:astcenc-none-static>"
    "$<INSTALL_INTERFACE:Aether::astcenc>"
)
target_include_directories(aether_bcenc SYSTEM PRIVATE ${astcenc_SOURCE_DIR}/Source)
target_include_directories(aether_bcenc SYSTEM PRIVATE ${bc7enc_SOURCE_DIR})
if(MSVC)
    target_compile_options(aether_bcenc PRIVATE /w)
else()
    target_compile_options(aether_bcenc PRIVATE -w)
endif()

# Phase 39 step 5 / Phase 42 step 4: meshlets and LODs for the cooker - Arseny Kapoulkine's meshoptimizer,
# MIT. Only the library sources are built (its own CMakeLists has demos and gltfpack), and only the cooker
# links it.
FetchContent_Declare(
    meshoptimizer
    GIT_REPOSITORY https://github.com/zeux/meshoptimizer.git
    GIT_TAG v0.22
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR do-not-build
)
FetchContent_MakeAvailable(meshoptimizer)
file(GLOB _meshopt_sources ${meshoptimizer_SOURCE_DIR}/src/*.cpp)
add_library(aether_meshopt STATIC ${_meshopt_sources})
target_include_directories(aether_meshopt SYSTEM PRIVATE ${meshoptimizer_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(aether_meshopt PRIVATE /w)
else()
    target_compile_options(aether_meshopt PRIVATE -w)
endif()

set(_aether_shared_libs ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(lz4 zstd)
set(BUILD_SHARED_LIBS ${_aether_shared_libs})

if(AETHER_BUILD_PHYSICS)
    # Jolt defaults to the static MSVC runtime (/MT) on MSVC; our own targets
    # use the default dynamic runtime (/MD), and linking a /MT static lib
    # into a /MD executable is a hard CRT conflict (duplicate symbols). Force
    # Jolt onto the dynamic runtime to match before it configures.
    set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE)
    # Jolt's GPU compute (hair, soft bodies on the GPU) isn't used; with the
    # Vulkan SDK half-installed (loader and headers but no glslc/dxc, as on
    # Linux CI) it would still try to compile its shaders.
    set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
    # Keep Aether's own warning policy, but do not let Jolt turn compiler
    # diagnostics into errors. GCC 14 diagnoses Float3's pointer-indexing
    # implementation as an out-of-bounds access while compiling Jolt 5.6.0
    # at -O3, which otherwise blocks every physics-enabled Release build.
    set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
    # Jolt builds without C++ RTTI by default, but JoltJobSystemAdapter derives
    # from JPH::JobSystemWithBarrier in our own (RTTI-enabled) code, so its
    # vtable references Jolt's typeinfo. MSVC tolerates the mismatch; GCC and
    # Clang fail to link ("undefined reference to typeinfo for
    # JPH::JobSystemWithBarrier"). Build Jolt with RTTI to match.
    set(CPP_RTTI_ENABLED ON CACHE BOOL "" FORCE)

    FetchContent_Declare(
        JoltPhysics
        GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
        GIT_TAG v5.6.0
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR Build
    )
    FetchContent_MakeAvailable(JoltPhysics)
endif()

if(AETHER_BUILD_EDITOR OR AETHER_BUILD_EDITOR_UI)
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG v1.92.9-docking
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(imgui)

    # Dear ImGui doesn't ship a CMakeLists.txt (it's meant to be dropped into
    # the consumer's build), so we define the libraries ourselves. imgui_core
    # is platform-independent (no window or graphics backend): the portable
    # editor UI library and its headless tests use it on every platform.
    add_library(imgui_core STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_demo.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp
    )
    target_include_directories(imgui_core PUBLIC ${imgui_SOURCE_DIR})
endif()

if(AETHER_BUILD_EDITOR AND WIN32)
    # The Win32 + DX12 backends, matching this project's window/graphics layer.
    add_library(imgui STATIC
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp
    )
    target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR}/backends)
    target_link_libraries(imgui PUBLIC imgui_core d3d12 dxgi)
    add_library(ImGui::ImGui ALIAS imgui)
endif()

if(AETHER_BUILD_VULKAN AND WIN32)
    FetchContent_Declare(
        VulkanHeaders
        GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
        GIT_TAG v1.4.309
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(VulkanHeaders)

    # Prefer a real Vulkan SDK if one is installed (VULKAN_SDK env var or the
    # usual install locations). If not, this machine's GPU driver still
    # ships the loader DLL (C:\Windows\System32\vulkan-1.dll) — generate an
    # import library from it directly rather than requiring the ~1GB SDK
    # download just to get a .lib file. Either way we only need the headers
    # (fetched above) and something to link against; the loader itself
    # resolves ICD/layers at runtime regardless of how we linked it.
    find_package(Vulkan QUIET)
    if(Vulkan_FOUND)
        set(AETHER_VULKAN_INCLUDE_DIRS ${Vulkan_INCLUDE_DIRS})
        set(AETHER_VULKAN_LIBRARY ${Vulkan_LIBRARY})
        message(STATUS "Vulkan: using installed SDK (${Vulkan_LIBRARY})")
    else()
        set(_aether_vulkan_dll "C:/Windows/System32/vulkan-1.dll")
        find_program(AETHER_DUMPBIN_EXE dumpbin)
        find_program(AETHER_LIB_EXE lib)
        if(EXISTS ${_aether_vulkan_dll} AND AETHER_DUMPBIN_EXE AND AETHER_LIB_EXE)
            set(_aether_vulkan_lib_dir "${CMAKE_BINARY_DIR}/vulkan_lib")
            execute_process(
                COMMAND powershell -ExecutionPolicy Bypass -File
                        "${CMAKE_SOURCE_DIR}/tools/generate_vulkan_import_lib.ps1"
                        -DllPath ${_aether_vulkan_dll}
                        -OutputDir ${_aether_vulkan_lib_dir}
                        -DumpbinPath ${AETHER_DUMPBIN_EXE}
                        -LibPath ${AETHER_LIB_EXE}
                RESULT_VARIABLE _aether_vulkan_gen_result
            )
            if(_aether_vulkan_gen_result EQUAL 0 AND EXISTS "${_aether_vulkan_lib_dir}/vulkan-1.lib")
                set(AETHER_VULKAN_INCLUDE_DIRS "${vulkanheaders_SOURCE_DIR}/include")
                set(AETHER_VULKAN_LIBRARY "${_aether_vulkan_lib_dir}/vulkan-1.lib")
                message(STATUS "Vulkan: no SDK found; generated an import lib from the driver's loader DLL")
            else()
                message(WARNING "Vulkan: failed to generate import lib from ${_aether_vulkan_dll}; Vulkan backend disabled")
                set(AETHER_BUILD_VULKAN OFF)
            endif()
        else()
            message(WARNING "Vulkan: no SDK and no system vulkan-1.dll/dumpbin/lib found; Vulkan backend disabled")
            set(AETHER_BUILD_VULKAN OFF)
        endif()
    endif()
elseif(AETHER_BUILD_VULKAN AND ANDROID)
    # Android: the NDK sysroot carries vulkan/vulkan.h and libvulkan.so (API 24+). There is no system glslang, so
    # it is built from source here (HLSL front end and SPIR-V back end only, no spirv-opt or tools).
    find_library(AETHER_VULKAN_LIBRARY vulkan)
    if(AETHER_VULKAN_LIBRARY)
        set(AETHER_VULKAN_INCLUDE_DIRS "")
        set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
        set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
        set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
        set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
        set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
        set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
        set(ENABLE_PCH OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(glslang GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git GIT_TAG 14.3.0
                             GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(glslang)
        # The engine includes <glslang/SPIRV/GlslangToSpv.h>, the installed layout; in the source tree SPIRV/ sits at
        # the top, so give it that name under a build-tree include root.
        set(AETHER_GLSLANG_SHIM_INCLUDE "${CMAKE_BINARY_DIR}/glslang_include")
        file(MAKE_DIRECTORY "${AETHER_GLSLANG_SHIM_INCLUDE}/glslang")
        file(CREATE_LINK "${glslang_SOURCE_DIR}/SPIRV" "${AETHER_GLSLANG_SHIM_INCLUDE}/glslang/SPIRV" SYMBOLIC)
        set(AETHER_GLSLANG_LIBRARIES glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits)
        message(STATUS "Vulkan: Android NDK loader (${AETHER_VULKAN_LIBRARY}), shaders through glslang 14.3.0 (built)")
    else()
        message(STATUS "Vulkan: backend off (the NDK has no libvulkan for this API level)")
        set(AETHER_BUILD_VULKAN OFF)
    endif()
elseif(AETHER_BUILD_VULKAN)
    # Linux and macOS: the system Vulkan loader and headers (libvulkan-dev),
    # and glslang (glslang-dev) to compile HLSL to SPIR-V. Without either,
    # the Vulkan backend is left out and everything else builds as before.
    find_package(Vulkan QUIET)
    find_package(glslang CONFIG QUIET)
    if(Vulkan_FOUND AND glslang_FOUND)
        set(AETHER_VULKAN_INCLUDE_DIRS ${Vulkan_INCLUDE_DIRS})
        set(AETHER_VULKAN_LIBRARY ${Vulkan_LIBRARY})
        set(AETHER_GLSLANG_LIBRARIES glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits)
        message(STATUS "Vulkan: ${Vulkan_LIBRARY}, shaders through glslang ${glslang_VERSION}")
    else()
        message(STATUS "Vulkan: backend off (needs the Vulkan loader and headers, and glslang)")
        set(AETHER_BUILD_VULKAN OFF)
    endif()
else()
    set(AETHER_BUILD_VULKAN OFF)
endif()

add_subdirectory(engine)

if(ANDROID AND AETHER_BUILD_ANDROID_APP)
    add_library(aether_android SHARED platforms/android/app/src/main/cpp/native_entry.cpp
                samples/frozen_api_game/lantern_run.cpp samples/frozen_api_game/smoke.cpp)
    target_include_directories(aether_android PRIVATE samples/frozen_api_game)
    # aether_game is the player runtime (mount paks, run the scene, SceneRenderer); the app uses it in scene mode.
    target_link_libraries(aether_android PRIVATE Aether::Engine aether_game log android)
    target_compile_features(aether_android PRIVATE cxx_std_20)
endif()

if(APPLE AND CMAKE_SYSTEM_NAME STREQUAL "iOS" AND AETHER_BUILD_IOS_APP)
    find_library(AETHER_UIKIT_FRAMEWORK UIKit REQUIRED)
    target_compile_definitions(aether_engine PUBLIC AETHER_PLATFORM_IOS)
    add_executable(aether_ios MACOSX_BUNDLE platforms/ios/src/main.mm
                   samples/frozen_api_game/lantern_run.cpp samples/frozen_api_game/smoke.cpp)
    target_include_directories(aether_ios PRIVATE samples/frozen_api_game)
    target_link_libraries(aether_ios PRIVATE Aether::Engine "${AETHER_UIKIT_FRAMEWORK}")
    target_compile_features(aether_ios PRIVATE cxx_std_20)
    set_target_properties(aether_ios PROPERTIES
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/platforms/ios/Info.plist"
        OUTPUT_NAME "AetherEngine"
        OBJCXX_STANDARD 20
        OBJCXX_STANDARD_REQUIRED YES
        XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "com.aether.engine"
    )
endif()
# Platform plugins (platforms/README.md): directories listed here are built
# and linked into the tests, the functional runner and the editor shell.
set(AETHER_PLATFORM_PLUGINS "" CACHE STRING "Platform plugin directories (;-separated)")
include(cmake/AetherPlatform.cmake)
include(cmake/AetherModules.cmake)
aether_add_platform_plugins()
# Blueprints (Phase 12): graph model, compiler and VM; engine-only, no fetches.
add_subdirectory(blueprint)
# Physics (optional Jolt-backed module). Declare it before templates so their
# optional CharacterMovement integration can resolve Aether::Physics.
if(AETHER_BUILD_PHYSICS)
    add_subdirectory(physics)
endif()
# Phase 26 step 2: project templates (they place Blueprints).
add_subdirectory(templates)
# The renderer's CPU side (Phase 14); engine-only, no fetches.
add_subdirectory(renderer)
# Animation (Phase 16); engine-only, no fetches.
add_subdirectory(animation)
# dr_flac (public domain / MIT-0, mackron/dr_libs) for FLAC decoding in the
# audio library; stb_vorbis (from the stb fetch above) handles Ogg Vorbis.
# Header-only, compiled once in audio/src/decoders.cpp.
FetchContent_Declare(
    dr_libs
    GIT_REPOSITORY https://github.com/mackron/dr_libs.git
    GIT_TAG dfe8377631000664666519fdb83da193fd8037f4
    GIT_SHALLOW FALSE
    # Headers only: a subdirectory without a CMakeLists.txt keeps its own
    # build (tests, sample programs) out of ours.
    SOURCE_SUBDIR headers_only
)
FetchContent_MakeAvailable(dr_libs)
# miniaudio (public domain / MIT-0, mackron/miniaudio) for the audio output
# device (Phase 17 step 5). Header only, compiled once in
# audio/src/miniaudio_impl.cpp; it loads the platform's audio API at run time.
FetchContent_Declare(
    miniaudio
    GIT_REPOSITORY https://github.com/mackron/miniaudio.git
    GIT_TAG 0.11.25
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR headers_only
)
FetchContent_MakeAvailable(miniaudio)
# Audio (Phase 17): the mixer, 3D, decoders, streaming, sound cues,
# components and the output device.
add_subdirectory(audio)
# Runtime game UI (Phase 18): widgets, layout, input and a draw list; engine-only.
add_subdirectory(ui)
# Particle systems (Phase 19): emitters, modules and the simulation; engine-only.
add_subdirectory(vfx)
# Terrain (Phase 21): heightmap-based terrain with chunked meshes and LOD.
add_subdirectory(terrain)
add_subdirectory(streaming)
add_subdirectory(sprite2d)
add_subdirectory(sequencer)
# Save games (Phase 28): save slots, versioned and atomic; engine-only.
add_subdirectory(save)

# Localization (Phase 29): LocText, string tables and message formatting; engine-only.
add_subdirectory(loc)

# Gameplay ability system and RPG toolkit (Phase 30): tags, attributes, effects, abilities; engine-only.
add_subdirectory(gameplay)
option(AETHER_BUILD_BENCH "Build the benchmark harness" ON)
if(AETHER_BUILD_BENCH)
    add_subdirectory(bench)
endif()

# The module dependency check (Phase 37 step 2): `cmake --build <dir> --target check_module_graph`.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(check_module_graph
        COMMAND ${CMAKE_COMMAND} --graphviz=${CMAKE_BINARY_DIR}/module_graph.dot ${CMAKE_BINARY_DIR}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_module_graph.py --dot ${CMAKE_BINARY_DIR}/module_graph.dot
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Checking the module dependency graph"
        VERBATIM)
endif()

# Genre kits (Phase 30 step 7): optional libraries on the gameplay module.
option(AETHER_KIT_INVENTORY "Build the inventory and items genre kit" ON)
if(AETHER_KIT_INVENTORY)
    add_subdirectory(inventory)
endif()
option(AETHER_KIT_INTERACTION "Build the interaction genre kit" ON)
if(AETHER_KIT_INTERACTION)
    add_subdirectory(interaction)
endif()
option(AETHER_KIT_QUESTS "Build the quests genre kit" ON)
if(AETHER_KIT_QUESTS)
    add_subdirectory(quests)
endif()
# Physics volumes: wind, gravity wells, whirlpools, water, and an explosion (needs the physics module).
option(AETHER_KIT_FORCEFIELDS "Build the force-fields (physics volumes) genre kit" ON)
if(AETHER_KIT_FORCEFIELDS AND TARGET Aether::Physics)
    add_subdirectory(forcefields)
endif()
# Breakable things: a Destructible shatters into physics pieces on a hard hit or enough damage (needs the physics module).
option(AETHER_KIT_DESTRUCTION "Build the destruction (breakable things) genre kit" ON)
if(AETHER_KIT_DESTRUCTION AND TARGET Aether::Physics)
    add_subdirectory(destruction)
endif()
# Wheeled vehicles: a Vehicle component gives a dynamic body four wheels on springs, an engine and brakes (needs the physics module).
option(AETHER_KIT_VEHICLES "Build the vehicles (wheeled vehicle) genre kit" ON)
if(AETHER_KIT_VEHICLES AND TARGET Aether::Physics)
    add_subdirectory(vehicles)
endif()
# Ropes and chains: a Rope component becomes a chain of jointed bodies (needs the physics module).
option(AETHER_KIT_ROPES "Build the ropes (rope and chain) genre kit" ON)
if(AETHER_KIT_ROPES AND TARGET Aether::Physics)
    add_subdirectory(ropes)
endif()
# Water and boats: floaters on waves, and boats with a propeller and a rudder (needs the physics module).
option(AETHER_KIT_WATER "Build the water (buoyancy and boats) genre kit" ON)
if(AETHER_KIT_WATER AND TARGET Aether::Physics)
    add_subdirectory(water)
endif()
# Respawn points: the last one reached is kept in the save bag.
option(AETHER_KIT_CHECKPOINTS "Build the checkpoints genre kit" ON)
if(AETHER_KIT_CHECKPOINTS AND TARGET Aether::Save)
    add_subdirectory(checkpoints)
endif()
# Prefabs that appear around an entity on a timer.
option(AETHER_KIT_SPAWNER "Build the spawner genre kit" ON)
if(AETHER_KIT_SPAWNER)
    add_subdirectory(spawner)
endif()
# Goals: achievements with progress kept in the save bag.
option(AETHER_KIT_ACHIEVEMENTS "Build the achievements (goals) genre kit" ON)
if(AETHER_KIT_ACHIEVEMENTS AND TARGET Aether::Save)
    add_subdirectory(achievements)
endif()
# The world clock: hour, day and phase of the day.
option(AETHER_KIT_TIMEOFDAY "Build the time-of-day (world clock) genre kit" ON)
if(AETHER_KIT_TIMEOFDAY)
    add_subdirectory(timeofday)
endif()
# The weather as numbers (clouds, rain, snow, fog, wind, lightning, wet ground), blending by hand or by itself.
option(AETHER_KIT_WEATHER "Build the weather genre kit" ON)
if(AETHER_KIT_WEATHER)
    add_subdirectory(weather)
endif()
# Fire: a Flammable catches, burns on its fuel, spreads to what is near and is put out by wetness (flames use the VFX and Renderer components).
option(AETHER_KIT_FIRE "Build the fire (burning and spreading) genre kit" ON)
if(AETHER_KIT_FIRE AND TARGET Aether::VFX AND TARGET Aether::Renderer)
    add_subdirectory(fire)
endif()
# Conversations: dialogue nodes and choices, run per listening entity.
option(AETHER_KIT_DIALOGUE "Build the dialogue (conversations) genre kit" ON)
if(AETHER_KIT_DIALOGUE)
    add_subdirectory(dialogue)
endif()
# Loot tables: weighted drops given to an inventory (needs the inventory kit).
option(AETHER_KIT_LOOT "Build the loot-tables genre kit" ON)
if(AETHER_KIT_LOOT AND TARGET Aether::Inventory)
    add_subdirectory(loot)
endif()
# Recipes: crafting on the inventory kit (needs it).
option(AETHER_KIT_CRAFTING "Build the crafting (recipes) genre kit" ON)
if(AETHER_KIT_CRAFTING AND TARGET Aether::Inventory)
    add_subdirectory(crafting)
endif()
add_subdirectory(net)
if(TARGET Aether::Physics)
    # Physics over the network: the glue between the two (they share a layer, so neither may depend on the other).
    add_subdirectory(physics_net)
endif()

# Recast/Detour (zlib, recastnavigation/recastnavigation) for navigation
# meshes, pathfinding and crowds (Phase 20). Only the libraries.
set(RECASTNAVIGATION_DEMO OFF CACHE BOOL "" FORCE)
set(RECASTNAVIGATION_TESTS OFF CACHE BOOL "" FORCE)
set(RECASTNAVIGATION_EXAMPLES OFF CACHE BOOL "" FORCE)
set(RECASTNAVIGATION_DT_VIRTUAL_QUERYFILTER ON CACHE BOOL "" FORCE) # nav: per-area exclusion
FetchContent_Declare(
    recastnavigation
    GIT_REPOSITORY https://github.com/recastnavigation/recastnavigation.git
    GIT_TAG v1.6.0
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(recastnavigation)
# AI and navigation (Phase 20): navmeshes, agents, behaviour trees, perception.
add_subdirectory(nav)
if(TARGET aether_bench)
    # The navigation benchmarks; nav is added after bench/, so the benchmark executable picks them up here.
    target_sources(aether_bench PRIVATE bench/src/bench_nav.cpp)
    target_link_libraries(aether_bench PRIVATE Aether::Nav)
endif()
add_subdirectory(ai)

if(AETHER_BUILD_SCRIPTING)
    # Luau (MIT, luau-lang/luau): the scripting VM and compiler (Phase 11).
    # Only the libraries; not its command-line tools or tests.
    set(LUAU_BUILD_CLI OFF CACHE BOOL "" FORCE)
    set(LUAU_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LUAU_BUILD_WEB OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        luau
        GIT_REPOSITORY https://github.com/luau-lang/luau.git
        GIT_TAG 0.740
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(luau)
    # Third-party code: don't hold it to our warning flags.
    foreach(luau_target Luau.Common Luau.Ast Luau.Compiler Luau.VM Luau.Bytecode)
        if(TARGET ${luau_target})
            if(MSVC)
                target_compile_options(${luau_target} PRIVATE /w)
            else()
                target_compile_options(${luau_target} PRIVATE -w)
            endif()
        endif()
    endforeach()
    # Only the VM and compiler are used; keep the rest (type checker, code
    # generator, ...) out of the default build.
    foreach(luau_target Luau.Analysis Luau.CodeGen Luau.Config Luau.Require Luau.RequireNavigator Luau.CLI.lib Luau.EqSat Luau.Inliner)
        if(TARGET ${luau_target})
            set_target_properties(${luau_target} PROPERTIES EXCLUDE_FROM_ALL ON)
        endif()
    endforeach()
    add_subdirectory(scripting)
endif()

if(AETHER_BUILD_EDITOR_UI OR AETHER_BUILD_MCP)
    add_subdirectory(editor/src/core)
endif()

if(AETHER_BUILD_EDITOR_UI)
    add_subdirectory(editor/src/ui)
endif()

if(AETHER_BUILD_MCP)
    add_subdirectory(mcp)
endif()

add_subdirectory(samples/coin_run)
add_subdirectory(samples/gem_hop)
add_subdirectory(samples/forest_valley)
add_subdirectory(samples/beacon_run)
add_subdirectory(samples/frozen_api_game)
add_subdirectory(samples/abyss_protocol)

# Phase 24 step 5: the portable editor shell - the editor's panels in a
# GLFW (or Win32) window, or offscreen, drawn through the Vulkan RHI.
if(AETHER_BUILD_EDITOR_UI AND AETHER_BUILD_VULKAN)
    # The editor is the Vulkan shell in editor/shell; the old ImGui/D3D12 shell was removed, so this is the only
# editor target now.
add_subdirectory(editor/shell)
endif()

# Phase 26 step 1: the engine's own plugins (their modules).
add_subdirectory(plugins)

# Phase 25 step 4: the player (the game without the editor).
add_subdirectory(player)

# Tests write scratch files under the system temp. Point AETHER_TEST_TEMP_DIR
# (for example E:/aether-test-temp) at another drive to keep them off a small
# system disk; the empty default is the system temp, which is what CI uses.
set(AETHER_TEST_TEMP_DIR "" CACHE PATH "Scratch directory for tests (empty: the system temp)")
function(aether_test_scratch_dir test_name)
    if(NOT AETHER_TEST_TEMP_DIR)
        return()
    endif()
    file(MAKE_DIRECTORY ${AETHER_TEST_TEMP_DIR})
    get_test_property(${test_name} ENVIRONMENT_MODIFICATION existing)
    if(existing STREQUAL "NOTFOUND")
        set(existing "")
    endif()
    list(APPEND existing
        "TMP=set:${AETHER_TEST_TEMP_DIR}" "TEMP=set:${AETHER_TEST_TEMP_DIR}" "TMPDIR=set:${AETHER_TEST_TEMP_DIR}")
    set_tests_properties(${test_name} PROPERTIES ENVIRONMENT_MODIFICATION ${existing})
endfunction()

if(AETHER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
    if(NOT EXISTS "${_aether_evervale_entry}")
        add_test(NAME evervale_checkout_preflight COMMAND "${CMAKE_COMMAND}"
            "-DAETHER_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DAETHER_CHECK_DIR=${CMAKE_CURRENT_BINARY_DIR}/evervale-checkout-preflight"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/ci/test_evervale_checkout_preflight.cmake")
        set_tests_properties(evervale_checkout_preflight PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP: this workspace now has the Evervale checkout")
    endif()
endif()

# Phase 23: the functional test runner (headless, any platform).
add_subdirectory(tools/functional)
if(TARGET aether_ai AND TARGET aether_nav)
    add_subdirectory(tools/alloc_audit)
endif()
if(TARGET aether_streaming AND TARGET aether_net)
    add_subdirectory(tools/soak)
endif()
add_subdirectory(tools/fuzz)
# Phase 25: the .apak archive tool and the cooker.
add_subdirectory(tools/pak)
# Phase 46 step 3: the .apkg plugin package CLI (package / inspect / install).
add_subdirectory(tools/plugin)
add_subdirectory(tools/cook)
add_subdirectory(tools/package)
# A project from a template without the editor (docs/manual/01-getting-started.md).
add_subdirectory(tools/new)
add_subdirectory(tools/sprite_grid)
add_subdirectory(tools/server)
add_subdirectory(tools/docgen)
add_subdirectory(tools/loc)
if(AETHER_BUILD_TESTS AND Python3_Interpreter_FOUND AND NOT ANDROID AND NOT IOS)
    add_test(NAME jump_proof_tools
        COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/tools/ci/test_jump_proof_compare.py)
    set_tests_properties(jump_proof_tools PROPERTIES TIMEOUT 30)
    add_test(NAME jump_envelope_tools
        COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/tools/ci/test_jump_envelope.py)
    set_tests_properties(jump_envelope_tools PROPERTIES TIMEOUT 90 SKIP_RETURN_CODE 77)
    add_test(NAME jump_envelope_map_tools
        COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/tools/ci/test_jump_envelope_map.py)
    set_tests_properties(jump_envelope_map_tools PROPERTIES TIMEOUT 30)
    add_test(NAME gpu_evidence_capture_tools
        COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/tools/ci/test_capture_gpu_evidence.py)
    set_tests_properties(gpu_evidence_capture_tools PROPERTIES TIMEOUT 30)
    add_test(NAME sprite_grid_package
        COMMAND ${CMAKE_COMMAND} -E env --unset=AETHER_PAK_KEY
        ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/ci/test_sprite_grid.py
        $<TARGET_FILE:aether_new> $<TARGET_FILE:aether_sprite_grid>
        $<TARGET_FILE:aether_package> $<TARGET_FILE:aether_pak>)
    set_tests_properties(sprite_grid_package PROPERTIES TIMEOUT 150)
endif()
if(AETHER_BUILD_TESTS AND Python3_Interpreter_FOUND AND NOT WIN32 AND NOT ANDROID AND NOT IOS AND NOT AETHER_BUILD_WINDOWING)
    set(headless_templates blank)
    if(AETHER_BUILD_SCRIPTING)
        list(APPEND headless_templates platformer_2d first_person top_down vehicle)
        if(AETHER_BUILD_PHYSICS)
            list(APPEND headless_templates third_person)
        endif()
    endif()
    foreach(template IN LISTS headless_templates)
        set(test_name "packaged_project_headless_${template}")
        set(smoke_args)
        if(template STREQUAL "blank" AND TARGET aether_package_runner_smoke)
            list(APPEND smoke_args --editor-runner $<TARGET_FILE:aether_package_runner_smoke>)
        elseif(template STREQUAL "platformer_2d")
            # Exercise the timing gate against real Shipping players, not just the stand-in CLI tests.
            list(APPEND smoke_args --jump-envelope)
        endif()
        add_test(NAME ${test_name}
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/ci/test_packaged_project.py
            --template ${template} ${smoke_args}
            --headless-build-tools $<TARGET_FILE:aether_new> $<TARGET_FILE:aether_loc_tool>
            $<TARGET_FILE:aether_package> $<TARGET_FILE:aether_cook> $<TARGET_FILE:aether_pak> $<TARGET_FILE:aether_player>)
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 180)
    endforeach()
    # Exercise real checkpoint and inventory saves across cooked player restarts, without graphics.
    if(TARGET Aether::Physics AND TARGET Aether::Scripting AND TARGET Aether::Checkpoints
       AND TARGET Aether::Crafting AND TARGET Aether::Achievements)
        add_test(NAME ashen_frontier_headless_progression
            COMMAND ${CMAKE_COMMAND} -E env --unset=AETHER_PAK_KEY
            "ASHEN_SMOKE_COOK=$<TARGET_FILE:aether_cook>" "ASHEN_SMOKE_PLAYER=$<TARGET_FILE:aether_player>"
            PYTHONDONTWRITEBYTECODE=1 ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/games/ASHEN-FRONTIER/tools/smoke_test.py --headless-progression)
        set_tests_properties(ashen_frontier_headless_progression PROPERTIES TIMEOUT 180)
    endif()
endif()
if(WIN32)
    add_subdirectory(tools/symbolicate)
endif()

if(AETHER_BUILD_SANDBOX)
    add_subdirectory(sandbox)
endif()

if(AETHER_BUILD_PHYSICS AND AETHER_BUILD_EDITOR AND WIN32)
    endif()

if(WIN32)
    add_subdirectory(rhi_demo)
    add_subdirectory(pbr_demo)
    add_subdirectory(gltf_demo)
endif()

# Phase 26 step 1: the executables that host plugins get every module this
# build has (each registers itself; the project's plugins decide which start).
foreach(host aether_player aether_editor_shell aether_tests)
    if(TARGET ${host})
        aether_link_modules(${host})
    endif()
endforeach()

# Phase 46 step 1: installable SDK target exports and package config.
include(cmake/AetherPackage.cmake)

aether_install_target(aether-json-dependency Json
    BUILD_INCLUDES "${nlohmann_json_SOURCE_DIR}/include"
    INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}")
install(DIRECTORY "${nlohmann_json_SOURCE_DIR}/include/nlohmann" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
get_target_property(AETHER_LZ4_OUTPUT_NAME lz4_static OUTPUT_NAME)
if(NOT AETHER_LZ4_OUTPUT_NAME)
    set(AETHER_LZ4_OUTPUT_NAME lz4_static)
endif()
set(AETHER_LZ4_INSTALL_FILENAME "${CMAKE_STATIC_LIBRARY_PREFIX}${AETHER_LZ4_OUTPUT_NAME}${CMAKE_STATIC_LIBRARY_SUFFIX}")
install(FILES "$<TARGET_FILE:lz4_static>" DESTINATION "${CMAKE_INSTALL_LIBDIR}" RENAME "${AETHER_LZ4_INSTALL_FILENAME}")
install(FILES
    "${lz4_SOURCE_DIR}/lib/lz4.h"
    "${lz4_SOURCE_DIR}/lib/lz4frame.h"
    "${lz4_SOURCE_DIR}/lib/lz4hc.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
aether_install_target(aether_engine Engine
    BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/engine/include;${AETHER_VULKAN_INCLUDE_DIRS}"
    INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}"
    HEADERS "${PROJECT_SOURCE_DIR}/engine/include")
aether_install_target(aether_blueprint Blueprint BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/blueprint/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/blueprint/include")
aether_install_target(aether_physics Physics BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/physics/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/physics/include")
aether_install_target(aether_templates Templates BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/templates/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/templates/include")
aether_install_target(aether_renderer Renderer BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/renderer/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/renderer/include")
aether_install_target(aether_animation Animation BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/animation/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/animation/include")
aether_install_target(aether_audio Audio BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/audio/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/audio/include")
aether_install_target(aether_ui UI BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/ui/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/ui/include")
aether_install_target(aether_vfx VFX BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/vfx/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/vfx/include")
aether_install_target(aether_terrain Terrain BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/terrain/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/terrain/include")
aether_install_target(aether_streaming Streaming BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/streaming/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/streaming/include")
aether_install_target(aether_sprite2d Sprite2D BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/sprite2d/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/sprite2d/include")
aether_install_target(aether_sequencer Sequencer BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/sequencer/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/sequencer/include")
aether_install_target(aether_save Save BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/save/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/save/include")
aether_install_target(aether_loc Loc BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/loc/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/loc/include")
aether_install_target(aether_gameplay Gameplay BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/gameplay/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/gameplay/include")
aether_install_target(aether_bench_lib Bench BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/bench/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/bench/include")
aether_install_target(aether_inventory Inventory BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/inventory/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/inventory/include")
aether_install_target(aether_interaction Interaction BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/interaction/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/interaction/include")
aether_install_target(aether_quests Quests BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/quests/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/quests/include")
aether_install_target(aether_forcefields ForceFields BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/forcefields/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/forcefields/include")
aether_install_target(aether_destruction Destruction BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/destruction/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/destruction/include")
aether_install_target(aether_vehicles Vehicles BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/vehicles/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/vehicles/include")
aether_install_target(aether_ropes Ropes BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/ropes/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/ropes/include")
aether_install_target(aether_water Water BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/water/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/water/include")
aether_install_target(aether_weather Weather BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/weather/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/weather/include")
aether_install_target(aether_fire Fire BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/fire/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/fire/include")
aether_install_target(aether_checkpoints Checkpoints BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/checkpoints/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/checkpoints/include")
aether_install_target(aether_spawner Spawner BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/spawner/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/spawner/include")
aether_install_target(aether_achievements Achievements BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/achievements/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/achievements/include")
aether_install_target(aether_timeofday TimeOfDay BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/timeofday/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/timeofday/include")
aether_install_target(aether_dialogue Dialogue BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/dialogue/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/dialogue/include")
aether_install_target(aether_loot Loot BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/loot/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/loot/include")
aether_install_target(aether_crafting Crafting BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/crafting/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/crafting/include")
aether_install_target(aether_net Net BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/net/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/net/include")
aether_install_target(aether_nav Nav BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/nav/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/nav/include")
aether_install_target(aether_ai AI BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/ai/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/ai/include")
aether_install_target(aether_scripting Scripting BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/scripting/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/scripting/include")
aether_install_target(aether_editor_core EditorCore BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/editor/src" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/editor/src")
aether_install_target(aether_editor_ui EditorUI BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/editor/src;${imgui_SOURCE_DIR}" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${imgui_SOURCE_DIR}")
aether_install_target(aether_editor_vulkan EditorVulkan BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/editor/src;${imgui_SOURCE_DIR}/backends" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR};${CMAKE_INSTALL_INCLUDEDIR}/backends" HEADERS "${imgui_SOURCE_DIR}/backends")
aether_install_target(aether_mcp MCP BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/mcp" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/mcp")
aether_install_target(aether_game Game BUILD_INCLUDES "${PROJECT_SOURCE_DIR}/player/include" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${PROJECT_SOURCE_DIR}/player/include")
aether_install_target(aether_bcenc bcenc BUILD_INCLUDES "${astcenc_SOURCE_DIR}/Source;${bc7enc_SOURCE_DIR}")
aether_install_target(aether_meshopt meshopt BUILD_INCLUDES "${meshoptimizer_SOURCE_DIR}/src")
aether_install_target(imgui_core imgui_core BUILD_INCLUDES "${imgui_SOURCE_DIR}" INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}" HEADERS "${imgui_SOURCE_DIR}")
if(TARGET glfw)
    FetchContent_GetProperties(glfw SOURCE_DIR AETHER_GLFW_SOURCE_DIR)
    aether_install_target(glfw glfw
        BUILD_INCLUDES "${AETHER_GLFW_SOURCE_DIR}/include"
        INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}"
        HEADERS "${AETHER_GLFW_SOURCE_DIR}/include")
endif()
aether_install_target(astcenc-none-static astcenc BUILD_INCLUDES "${astcenc_SOURCE_DIR}/Source")

if(TARGET Luau.Common)
    foreach(_luau_target IN ITEMS Common Ast Bytecode Compiler VM)
        aether_install_target(Luau.${_luau_target} Luau.${_luau_target}
            BUILD_INCLUDES "${luau_SOURCE_DIR}/${_luau_target}/include"
            INSTALL_INCLUDES "${CMAKE_INSTALL_INCLUDEDIR}"
            HEADERS "${luau_SOURCE_DIR}/${_luau_target}/include")
    endforeach()
endif()

set(AETHER_PACKAGE_USE_VULKAN ${AETHER_BUILD_VULKAN})
set(AETHER_PACKAGE_USE_GLSLANG OFF)
if(AETHER_BUILD_VULKAN AND NOT WIN32 AND NOT ANDROID)
    set(AETHER_PACKAGE_USE_GLSLANG ON)
endif()
set(AETHER_PACKAGE_USE_RECAST OFF)
if(TARGET RecastNavigation::Recast)
    set(AETHER_PACKAGE_USE_RECAST ON)
endif()
set(AETHER_PACKAGE_USE_JOLT OFF)
if(TARGET Jolt::Jolt)
    set(AETHER_PACKAGE_USE_JOLT ON)
endif()
set(AETHER_PACKAGE_USE_TRACY ${AETHER_TRACY})
set(AETHER_PACKAGE_LZ4_FILENAME "${AETHER_LZ4_INSTALL_FILENAME}")
aether_generate_package_config()

# Applications and tools, installed alongside the SDK so an installed tree can author and run a game rather than only link
# against the engine. Each is guarded by its target so a lean configuration that leaves one out still installs.
set(_aether_install_apps
    aether_editor_shell aether_player aether_package aether_cook aether_pak aether_new
    aether_plugin aether_loc_tool aether_sprite_grid aether_symbolicate aether_server)
foreach(_aether_app IN LISTS _aether_install_apps)
    if(TARGET ${_aether_app})
        install(TARGETS ${_aether_app} RUNTIME DESTINATION bin BUNDLE DESTINATION bin COMPONENT Applications)
    endif()
endforeach()
unset(_aether_install_apps)
unset(_aether_app)

# The editor shell and the player load dxcompiler.dll at runtime; every executable in this tree gets it copied beside it
# by a POST_BUILD step. An installed tree needs it too -- without it the Vulkan editor exits with STATUS_DLL_NOT_FOUND
# before opening a window. AETHER_DXCOMPILER_DLL is the cache variable the engine resolves (GitHub release first, then the
# Windows SDK), so the install follows whatever the build actually used.
if(AETHER_DXCOMPILER_DLL)
    install(FILES "${AETHER_DXCOMPILER_DLL}" DESTINATION bin COMPONENT Applications RENAME dxcompiler.dll)
endif()
if(AETHER_DXIL_DLL)
    install(FILES "${AETHER_DXIL_DLL}" DESTINATION bin COMPONENT Applications RENAME dxil.dll)
endif()

# The editor and player read templates and starters from the installed assets, not just the source tree.
if(EXISTS "${PROJECT_SOURCE_DIR}/assets")
    install(DIRECTORY "${PROJECT_SOURCE_DIR}/assets" DESTINATION . COMPONENT Applications)
endif()

# The pull-request gate (.github/workflows/ci.yml) runs only these: the unit and functional binaries, the frozen
# API sample and the fuzz-corpus replays. Building this target instead of "all" skips the player, tools, benches,
# demos and games, which the post-merge lanes still build.
set(_aether_pr_gate_deps aether_tests aether_functional frozen_api_game)
get_property(_aether_replays GLOBAL PROPERTY AETHER_REPLAY_TARGETS)
list(APPEND _aether_pr_gate_deps ${_aether_replays})
list(FILTER _aether_pr_gate_deps INCLUDE REGEX ".")
foreach(_t IN LISTS _aether_pr_gate_deps)
    if(NOT TARGET ${_t})
        list(REMOVE_ITEM _aether_pr_gate_deps ${_t})
    endif()
endforeach()
add_custom_target(aether_pr_gate DEPENDS ${_aether_pr_gate_deps})

# Kept opt-in so engine-only builds do not pick up game content. Evervale is
# a standalone game module and owns its own targets, tests and content copy.
if(AETHER_BUILD_EVERVALE_REBOOT)
    add_subdirectory(games/EVERVALE-REBOOT)
endif()

# A complete painted 2D game with native and WebAssembly builds. The opt-in
# keeps SDL and its art out of ordinary engine builds. See the game README
# for the lean standalone build that compiles the Aether modules it uses.
option(AETHER_BUILD_LANTERNWAKE "Build the Lanternwake game" OFF)
if(AETHER_BUILD_LANTERNWAKE)
    add_subdirectory(games/LANTERNWAKE)
endif()
