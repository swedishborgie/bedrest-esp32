# Top-level CMakeLists for bedrest-esp32 (ESP-IDF project).
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Embed git version/commit into the firmware for /status reporting.
execute_process(
    COMMAND git describe --tags --always --dirty
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE BEDREST_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT BEDREST_VERSION)
    set(BEDREST_VERSION "dev")
endif()
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE BEDREST_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT BEDREST_COMMIT)
    set(BEDREST_COMMIT "unknown")
endif()

add_compile_definitions(
    BEDREST_FIRMWARE_VERSION="${BEDREST_VERSION}"
    BEDREST_GIT_COMMIT="${BEDREST_COMMIT}")

project(bedrest-esp32)