# Top-level CMakeLists for bedrest-esp32 (ESP-IDF project).
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Embed git version/commit into the firmware for /status reporting.
# Preferred source is $BEDREST_VERSION: CI builds inside a container where
# .git is excluded from the context, so `git describe` cannot run there and
# the workflow passes the tag-derived version via Dockerfile.ci ARG/ENV.
if(DEFINED ENV{BEDREST_VERSION} AND NOT "$ENV{BEDREST_VERSION}" STREQUAL "")
    set(BEDREST_VERSION "$ENV{BEDREST_VERSION}")
else()
    execute_process(
        COMMAND git describe --tags --always --dirty
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE BEDREST_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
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

# Stamp a version into the ESP-IDF app image header (esp_app_desc_t), which
# esp_ota_get_app_description() / bedrest_ota_current_version() read back for
# OTA comparisons. Without this the image carries the default "1" and every
# release would look newer.
#
# `git describe` output like "v0.2.0-2-g6ace185" or "...-dirty" is not valid
# semver, so extract just the leading X.Y.Z base tag: a build taken shortly
# after v0.2.0 then compares *equal* to release v0.2.0 and is only offered an
# update when a newer tag exists. Untagged repos fall back to the IDF default.
set(BEDREST_IMAGE_VERSION "")
if(BEDREST_VERSION MATCHES "^v?([0-9]+\.[0-9]+\.[0-9]+)")
    set(BEDREST_IMAGE_VERSION "${CMAKE_MATCH_1}")
elseif(BEDREST_VERSION MATCHES "^0\.0\.0-(dev|ci)\.")
    # Untagged CI builds: stamp a sentinel that sorts below every real
    # release, so an OTA device never mistakes a dev build for newer.
    set(BEDREST_IMAGE_VERSION "0.0.0")
endif()

if(BEDREST_IMAGE_VERSION)
    project(bedrest-esp32 VERSION ${BEDREST_IMAGE_VERSION})
else()
    project(bedrest-esp32)
endif()