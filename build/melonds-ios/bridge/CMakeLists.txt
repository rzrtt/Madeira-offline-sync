# SPDX-License-Identifier: GPL-3.0-or-later
# melonDS's core (no Qt frontend, no OpenGL, no GDB stub) and Madeira's bridge.
# Configured by build/melonds-ios/build.sh with:
#   MELONDS_SOURCE_DIR       the pinned melonDS tree, patches applied
#   MADEIRA_EMU_INCLUDE      the folder of madeira_emu.h (app/Madeira/Emulators)
#   MADEIRA_MELONDS_SOURCE   version text for madeira_emu_core.version
#   MADEIRA_MELONDS_JIT      ON to build melonDS's ARM64 JIT, ARM64 only
#                            (patches/README.md, 0003)
# build.sh links the three archives (bridge, core, teakra) into libmelonds.a.
cmake_minimum_required(VERSION 3.16)

# melonDS's own release flags (-O3); this must be set before project().
set(CMAKE_USER_MAKE_RULES_OVERRIDE "${MELONDS_SOURCE_DIR}/cmake/DefaultBuildFlags.cmake")
project(madeira_melonds C CXX)

option(MADEIRA_MELONDS_JIT "Build melonDS's ARM64 JIT, wired to the host's JIT pool" OFF)

set(BUILD_QT_SDL OFF CACHE BOOL "" FORCE)
set(ENABLE_OGLRENDERER OFF CACHE BOOL "" FORCE)
set(ENABLE_GDBSTUB OFF CACHE BOOL "" FORCE)
set(ENABLE_JIT ${MADEIRA_MELONDS_JIT} CACHE BOOL "" FORCE)
set(ENABLE_JIT_PROFILING OFF CACHE BOOL "" FORCE)
# A static library that Xcode links later: no LTO bitcode inside it.
set(ENABLE_LTO_RELEASE OFF CACHE BOOL "" FORCE)
set(ENABLE_LTO OFF CACHE BOOL "" FORCE)
set(USE_CCACHE OFF CACHE BOOL "" FORCE)
set(USE_VCPKG OFF CACHE BOOL "" FORCE)

# Host test builds with GCC: "unique" symbols (static data of templates and
# inline functions) cannot be made local by objcopy; weak ones can.
if (CMAKE_CXX_COMPILER_ID STREQUAL GNU)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fno-gnu-unique>)
endif()

add_subdirectory("${MELONDS_SOURCE_DIR}" melonDS EXCLUDE_FROM_ALL)

add_library(madeira_melonds STATIC madeira_melonds.cpp)
set_target_properties(madeira_melonds PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_include_directories(madeira_melonds PRIVATE "${MADEIRA_EMU_INCLUDE}")
# core's public definitions (JIT_ENABLED) and options (-fwrapv) come with it;
# the ones melonDS sets on its source folder (ARCHITECTURE_*) are copied, so
# the bridge sees melonDS's classes with the same layout as the core does.
target_link_libraries(madeira_melonds PRIVATE core)
get_directory_property(MELONDS_DEFINITIONS DIRECTORY "${MELONDS_SOURCE_DIR}" COMPILE_DEFINITIONS)
target_compile_definitions(madeira_melonds PRIVATE ${MELONDS_DEFINITIONS}
    "MADEIRA_MELONDS_SOURCE=\"${MADEIRA_MELONDS_SOURCE}\"")
if (MADEIRA_MELONDS_JIT)
    get_target_property(CORE_DEFINITIONS core INTERFACE_COMPILE_DEFINITIONS)
    if (NOT "JIT_ENABLED" IN_LIST CORE_DEFINITIONS OR NOT "ARCHITECTURE_ARM64=1" IN_LIST MELONDS_DEFINITIONS)
        message(FATAL_ERROR "the JIT is wired to the host's JIT pool for ARM64 only")
    endif()
    # patches/0003-jit-app-code-memory.patch: code memory from the host only.
    # PUBLIC, so the bridge sees JITArgs with the same layout as the core.
    target_compile_definitions(core PUBLIC MADEIRA_HOST_JIT)
    target_compile_definitions(madeira_melonds PRIVATE MADEIRA_MELONDS_JIT)
endif()
