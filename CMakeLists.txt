# SPDX-FileCopyrightText: 2026 the DFM firmware contributors
# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" PROJECT_VER LIMIT_COUNT 1)
configure_file(main/version.h.in "${CMAKE_BINARY_DIR}/generated/dfm_version.h" @ONLY)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(airscape_dfm)
# D1: Cap cJSON recursion depth globally (including the json component) to prevent
# stack exhaustion on the 8 KiB HTTP management task.
idf_build_set_property(COMPILE_OPTIONS "-DCJSON_NESTING_LIMIT=8" APPEND)
