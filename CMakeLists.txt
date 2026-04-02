cmake_minimum_required(VERSION 3.19)

# ── Version ───────────────────────────────────────────────────────────────────
# Primary source: git tag matching v<major>.<minor>.<patch>
#   on a tagged commit  → "1.2.3"
#   N commits past tag  → "1.2.3.N"  (4th component = distance)
#   dirty working tree  → "1.2.3.N-dirty"  (stored in _project_version_full only)
# Fallback: VERSION file (for source archives / builds without .git)
find_package(Git QUIET)
set(_project_version "")

if(Git_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --match "v[0-9]*.[0-9]*.[0-9]*" --long --dirty
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE   _git_describe
        ERROR_QUIET
        RESULT_VARIABLE   _git_result
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    # Expected format: v1.2.3-N-gHASH[-dirty]
    if(_git_result EQUAL 0 AND _git_describe MATCHES "^v?([0-9]+\\.[0-9]+\\.[0-9]+)-([0-9]+)-g([0-9a-f]+)(.*)")
        set(_ver   "${CMAKE_MATCH_1}")  # 1.2.3
        set(_dist  "${CMAKE_MATCH_2}")  # commits since tag
        set(_hash  "${CMAKE_MATCH_3}")  # short hash
        set(_dirty "${CMAKE_MATCH_4}")  # "" or "-dirty"

        # project(VERSION) requires numeric X.Y.Z[.W] — append distance when > 0
        if(_dist GREATER 0)
            set(_project_version "${_ver}.${_dist}")
        else()
            set(_project_version "${_ver}")
        endif()

        set(_project_version_full "${_project_version}+${_hash}${_dirty}")
        message(STATUS "Version from git: ${_project_version_full}")
    endif()
endif()

if(NOT _project_version)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" _raw_version)
    string(STRIP "${_raw_version}" _raw_version)
    string(REGEX REPLACE "-.*$" "" _raw_version "${_raw_version}")
    set(_project_version      "${_raw_version}")
    set(_project_version_full "${_raw_version}")
    set(_hash "unknown")
    message(STATUS "Version from VERSION file: ${_project_version}")
endif()

string(TIMESTAMP _build_date UTC "%Y-%m-%d")

# ── Project ───────────────────────────────────────────────────────────────────
project(timeServer
    VERSION     ${_project_version}
    DESCRIPTION "DCF77 + ublox NEO-M8T NTP time server"
    LANGUAGES   CXX C
)

# ── Author (customisable: cmake -DTIMESERVER_AUTHOR="Name <email>" ..) ────────
set(TIMESERVER_AUTHOR "https://github.com/wecand0" CACHE STRING "Author string shown in --version output")

# ── Project ───────────────────────────────────────────────────────────────────  (continued)
# Generate version header from template — available to all targets as
# #include "generated/version.h"
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/version.h
    @ONLY
)

# ── Build type default (only when not set by the user / preset / IDE) ─────────
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    message(STATUS "CMAKE_BUILD_TYPE not set — defaulting to Release")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
        Debug Release RelWithDebInfo MinSizeRel)
endif()

# ── Global settings ───────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD          20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS        OFF)   # -std=c++20, not -std=gnu++20
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # for clangd / IDE tooling

# ── Interface target: shared compiler warnings ────────────────────────────────
# Attach to every executable instead of touching global CMAKE_CXX_FLAGS.
add_library(timeserver_warnings INTERFACE)
target_compile_options(timeserver_warnings INTERFACE
    $<$<CXX_COMPILER_ID:GNU,Clang>:
        -Wall -Wextra -Wpedantic
        -Wshadow -Wconversion -Wsign-conversion
    >
)

# ── Dependencies ──────────────────────────────────────────────────────────────
find_package(PkgConfig REQUIRED)
pkg_check_modules(GPIOD REQUIRED IMPORTED_TARGET libgpiod>=2.0)

# These cache vars must be set before find_package so that a vcpkg / FetchContent
# build of spdlog respects them.
set(SPDLOG_BUILD_EXAMPLES OFF CACHE BOOL "")
set(SPDLOG_BUILD_TESTS    OFF CACHE BOOL "")
set(SPDLOG_BUILD_BENCH    OFF CACHE BOOL "")
find_package(spdlog  CONFIG REQUIRED)

find_package(CLI11   CONFIG REQUIRED)
find_package(httplib CONFIG REQUIRED)
find_package(Threads         REQUIRED)
find_package(ZLIB            REQUIRED)

# ── Helper: release-only compile/link options ─────────────────────────────────
# Using generator expressions keeps the build correct for multi-config generators
# (Ninja Multi-Config, Xcode, VS) where CMAKE_BUILD_TYPE is not set at generate time.
set(_release_compile_opts $<$<CONFIG:Release>:-O2 -g0>)
set(_release_link_opts    $<$<AND:$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang>>:-s>)

# ── Target: dcf77_decoder ─────────────────────────────────────────────────────
add_executable(dcf77_decoder src/dcf77_decoder.cpp)

target_include_directories(dcf77_decoder PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options    (dcf77_decoder PRIVATE ${_release_compile_opts})
target_link_options       (dcf77_decoder PRIVATE ${_release_link_opts})
target_link_libraries     (dcf77_decoder PRIVATE
    PkgConfig::GPIOD
    spdlog::spdlog
    CLI11::CLI11
    timeserver_warnings
)

# ── HTML asset embedding ──────────────────────────────────────────────────────
# Runs cmake -P at build time; rebuilt automatically when the HTML sources change.
set(_html_assets_h "${CMAKE_CURRENT_BINARY_DIR}/generated/html_assets.h")

add_custom_command(
    OUTPUT  "${_html_assets_h}"
    COMMAND ${CMAKE_COMMAND}
        -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DOUT_FILE=${_html_assets_h}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/web/index_head.html
        ${CMAKE_CURRENT_SOURCE_DIR}/web/index_tail.html
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake
    COMMENT  "Embedding HTML assets → generated/html_assets.h"
    VERBATIM
)

# Named target so the asset can be regenerated without a full build:
#   cmake --build build --target html_assets
add_custom_target(html_assets DEPENDS "${_html_assets_h}")

# ── Target: dcf77_web ─────────────────────────────────────────────────────────
# List the generated header as a source so CMake tracks the dependency edge
# automatically (no explicit add_dependencies needed).
add_executable(dcf77_web src/dcf77_web.cpp "${_html_assets_h}")

target_compile_definitions(dcf77_web PRIVATE CPPHTTPLIB_ZLIB_SUPPORT)
target_include_directories(dcf77_web PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options    (dcf77_web PRIVATE ${_release_compile_opts})
target_link_options       (dcf77_web PRIVATE ${_release_link_opts})
target_link_libraries     (dcf77_web PRIVATE
    httplib::httplib
    spdlog::spdlog
    Threads::Threads
    ZLIB::ZLIB
    CLI11::CLI11
    timeserver_warnings
)

# ── Install ───────────────────────────────────────────────────────────────────
include(GNUInstallDirs)
install(TARGETS dcf77_decoder dcf77_web
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)