cmake_minimum_required(VERSION 3.19 FATAL_ERROR)

file(READ VERSION TIME_SERVER_VERSION LIMIT_COUNT 1)
string(REPLACE "\n" "" TIME_SERVER_VERSION "${TIME_SERVER_VERSION}")
string(REGEX REPLACE "-.*$" "" TIME_SERVER_VERSION "${TIME_SERVER_VERSION}")

get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME} VERSION ${TIME_SERVER_VERSION} LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_BUILD_TYPE Release)
set(CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE} -O2 -g0")
set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -O2 -g0 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion")

set(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} -s")

find_package(PkgConfig REQUIRED)
pkg_check_modules(GPIOD REQUIRED IMPORTED_TARGET libgpiod>=2.0)

find_package(spdlog CONFIG REQUIRED)
set(SPDLOG_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_BENCH    OFF CACHE BOOL "" FORCE)


add_executable(dcf77_decoder src/dcf77_decoder.cpp)
target_link_libraries(dcf77_decoder PRIVATE PkgConfig::GPIOD spdlog::spdlog)

# Web UI monitor
find_package(httplib CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

# Embed HTML assets into a generated header at build time.
# Rebuilds automatically when web/index_head.html or web/index_tail.html change.
set(HTML_ASSETS_H ${CMAKE_CURRENT_BINARY_DIR}/generated/html_assets.h)
add_custom_command(
    OUTPUT ${HTML_ASSETS_H}
    COMMAND ${CMAKE_COMMAND}
        -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}
        -DOUT_FILE=${HTML_ASSETS_H}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake
    DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/web/index_head.html
        ${CMAKE_CURRENT_SOURCE_DIR}/web/index_tail.html
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_html.cmake
    COMMENT "Embedding HTML assets into generated/html_assets.h"
    VERBATIM
)

add_executable(dcf77_web src/dcf77_web.cpp ${HTML_ASSETS_H})
target_compile_definitions(dcf77_web PRIVATE CPPHTTPLIB_ZLIB_SUPPORT)
target_link_libraries(dcf77_web PRIVATE httplib::httplib spdlog::spdlog Threads::Threads ZLIB::ZLIB)
target_include_directories(dcf77_web PRIVATE ${CMAKE_CURRENT_BINARY_DIR})