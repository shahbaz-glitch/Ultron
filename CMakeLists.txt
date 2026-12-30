cmake_minimum_required(VERSION 3.22...3.31)

project(Ultron LANGUAGES C CXX)

if(NOT ANDROID)
    message(FATAL_ERROR "Ultron targets Android only.")
endif()

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 20 CACHE STRING "" FORCE)
set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE BOOL "" FORCE)
set(CMAKE_CXX_EXTENSIONS OFF CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ============================================================
# 1. Auto-Discover Core & Action C++20 Modules
# ============================================================

set(CORE_DIR "${CMAKE_CURRENT_LIST_DIR}/core")
set(ACTION_DIR "${CMAKE_CURRENT_LIST_DIR}/action")

set(CORE_SOURCES "")
if(EXISTS "${CORE_DIR}")
    file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS "${CORE_DIR}/*.cpp")
    list(SORT CORE_SOURCES)
endif()
list(LENGTH CORE_SOURCES CORE_COUNT)

set(ACTION_SOURCES "")
if(EXISTS "${ACTION_DIR}")
    file(GLOB_RECURSE ACTION_SOURCES CONFIGURE_DEPENDS "${ACTION_DIR}/*.cpp")
    list(SORT ACTION_SOURCES)
endif()
list(LENGTH ACTION_SOURCES ACTION_COUNT)

# ============================================================
# 2. SDL3 (Shared)
# ============================================================

set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/SDL" SDL3 EXCLUDE_FROM_ALL)

# ============================================================
# 3. RmlUi + FreeType + LunaSVG (Prebuilt Cache or Source Fallback)
# ============================================================

set(UI_PREBUILT_DIR "" CACHE PATH "Optional prebuilt FreeType + LunaSVG + RmlUi prefix")
set(RMLUI_BACKENDS_DIR "${CMAKE_CURRENT_LIST_DIR}/RmlUi/Backends" CACHE PATH "RmlUi Backends folder")

if(UI_PREBUILT_DIR AND EXISTS "${UI_PREBUILT_DIR}/lib/cmake/RmlUi/RmlUiConfig.cmake")
    set(UI_BUILD_MODE "prebuilt-cache")
    list(APPEND CMAKE_FIND_ROOT_PATH "${UI_PREBUILT_DIR}")
    list(PREPEND CMAKE_PREFIX_PATH "${UI_PREBUILT_DIR}")

    set(plutovg_DIR "${UI_PREBUILT_DIR}/lib/cmake/plutovg" CACHE PATH "" FORCE)
    set(lunasvg_DIR "${UI_PREBUILT_DIR}/lib/cmake/lunasvg" CACHE PATH "" FORCE)
    set(RmlUi_DIR "${UI_PREBUILT_DIR}/lib/cmake/RmlUi" CACHE PATH "" FORCE)

    find_package(Freetype REQUIRED)
    find_package(plutovg CONFIG REQUIRED)
    find_package(lunasvg CONFIG REQUIRED)
    find_package(RmlUi CONFIG REQUIRED)

    if(EXISTS "${UI_PREBUILT_DIR}/Backends/RmlUi_Platform_SDL.cpp")
        set(RMLUI_BACKENDS_DIR "${UI_PREBUILT_DIR}/Backends")
    endif()
else()
    set(UI_BUILD_MODE "source")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

    set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
    set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)

    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/freetype" freetype EXCLUDE_FROM_ALL)
    if(NOT TARGET Freetype::Freetype)
        add_library(Freetype::Freetype ALIAS freetype)
    endif()

    set(LUNASVG_BUILD_DIR "${CMAKE_CURRENT_LIST_DIR}/RmlUi/Dependencies/lunasvg/build")
    set(plutovg_DIR "${LUNASVG_BUILD_DIR}/plutovg" CACHE PATH "" FORCE)
    set(lunasvg_DIR "${LUNASVG_BUILD_DIR}" CACHE PATH "" FORCE)

    find_package(plutovg CONFIG REQUIRED)
    find_package(lunasvg CONFIG REQUIRED)

    set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
    set(RMLUI_FONT_ENGINE "freetype" CACHE STRING "" FORCE)
    set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
    set(RMLUI_LUA_BINDINGS OFF CACHE BOOL "" FORCE)
    set(RMLUI_LOTTIE_PLUGIN OFF CACHE BOOL "" FORCE)
    set(RMLUI_TRACY_PROFILING OFF CACHE BOOL "" FORCE)
    set(RMLUI_COMPILER_OPTIONS OFF CACHE BOOL "" FORCE)
    set(RMLUI_SVG_PLUGIN ON CACHE BOOL "" FORCE)

    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/RmlUi" RmlUi EXCLUDE_FROM_ALL)
endif()

if(NOT EXISTS "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp")
    message(FATAL_ERROR "RmlUi SDL backend missing: ${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp")
endif()
if(NOT EXISTS "${RMLUI_BACKENDS_DIR}/RmlUi_Renderer_GL3.cpp")
    message(FATAL_ERROR "RmlUi GL3 backend missing: ${RMLUI_BACKENDS_DIR}/RmlUi_Renderer_GL3.cpp")
endif()
if(NOT EXISTS "${RMLUI_BACKENDS_DIR}/RmlUi_Include_GL3.h")
    message(FATAL_ERROR "RmlUi GL3 header missing: ${RMLUI_BACKENDS_DIR}/RmlUi_Include_GL3.h")
endif()

# ============================================================
# 4. Unified Native Library (libmain.so)
# ============================================================

add_library(
    main
    SHARED
    main.cpp
    "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp"
    "${RMLUI_BACKENDS_DIR}/RmlUi_Renderer_GL3.cpp"
    ${CORE_SOURCES}
    ${ACTION_SOURCES}
)

target_include_directories(
    main
    PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}"
)

target_include_directories(
    main
    SYSTEM PRIVATE
    "${RMLUI_BACKENDS_DIR}"
)

if(EXISTS "${CORE_DIR}")
    target_include_directories(main PRIVATE "${CORE_DIR}")
endif()

if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/third_party")
    target_include_directories(main SYSTEM PRIVATE "${CMAKE_CURRENT_LIST_DIR}/third_party")
endif()

target_compile_definitions(
    main
    PRIVATE
    RMLUI_SDL_VERSION_MAJOR=3
    "RMLUI_GL3_CUSTOM_LOADER=<GLES3/gl3.h>"
)

# Keep build output focused on Ultron code (silence third-party backend file warnings)
set_source_files_properties(
    "${RMLUI_BACKENDS_DIR}/RmlUi_Platform_SDL.cpp"
    "${RMLUI_BACKENDS_DIR}/RmlUi_Renderer_GL3.cpp"
    PROPERTIES COMPILE_OPTIONS "-w"
)

# Production optimization + clean warnings + dead-code & symbol stripping
target_compile_options(
    main
    PRIVATE
    $<$<CONFIG:Release>:-O2>
    -Wall
    -Wextra
    -Wformat-security
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -ffunction-sections
    -fdata-sections
    -fvisibility=hidden
    -fvisibility-inlines-hidden
)

# Android 15/16+ 16KB ELF page alignment, dead-code GC, and hidden static archive symbols
target_link_options(
    main
    PRIVATE
    "-Wl,-z,max-page-size=16384"
    "-Wl,--gc-sections"
    "-Wl,--exclude-libs,ALL"
)

target_link_libraries(
    main
    PRIVATE
    RmlUi::RmlUi
    SDL3::SDL3-shared
    GLESv3
    Threads::Threads
    android
    log
    ${CMAKE_DL_LIBS}
)

if(TARGET RmlUi::Debugger)
    target_link_libraries(main PRIVATE RmlUi::Debugger)
endif()

# ============================================================
# 5. Summary
# ============================================================

message(STATUS "========================================")
message(STATUS "Ultron Unified Build | C++20 | ${ANDROID_ABI}")
message(STATUS "Renderer   : RmlUi GL3 (OpenGL ES 3.0)")
message(STATUS "UI Stack   : RmlUi + FreeType + LunaSVG (${UI_BUILD_MODE})")
message(STATUS "Sources    : ${CORE_COUNT} core, ${ACTION_COUNT} action")
message(STATUS "========================================")
