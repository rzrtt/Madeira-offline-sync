# GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
# Madeira's bridge to Azahar, added to Azahar's src/CMakeLists.txt by
# patches/0001 when MADEIRA_BRIDGE_DIR is set (build/azahar-ios/build.sh), so that
# it is compiled with the same definitions as the core libraries it includes.
#
# madeira_azahar_bridge: the bridge objects.
# madeira_azahar_linkcheck: a dylib of the bridge and every core library that
#   exports only madeira_emu_azahar. Building it builds all the libraries, and its
#   link fails on any symbol that nothing provides. build.sh reads the archives
#   from its link line for the single-object prelink.

set(MADEIRA_EMU_INCLUDE_DIR "" CACHE PATH "Folder of madeira_emu.h")
set(MADEIRA_AZAHAR_VERSION "unknown" CACHE STRING "Version string of the pinned Azahar source")
option(MADEIRA_AZAHAR_SOFTWARE_VIDEO "Software renderer and video_frame instead of Vulkan" OFF)

if (NOT EXISTS "${MADEIRA_EMU_INCLUDE_DIR}/madeira_emu.h")
    message(FATAL_ERROR "madeira_emu.h not found in MADEIRA_EMU_INCLUDE_DIR (${MADEIRA_EMU_INCLUDE_DIR})")
endif()

add_library(madeira_azahar_bridge OBJECT
    azahar_bridge.cpp
    azahar_bridge_util.h
)
target_include_directories(madeira_azahar_bridge PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${MADEIRA_EMU_INCLUDE_DIR}"
)
if (MADEIRA_AZAHAR_SOFTWARE_VIDEO)
    set(MADEIRA_AZAHAR_SOFTWARE_VIDEO_VALUE 1)
else()
    set(MADEIRA_AZAHAR_SOFTWARE_VIDEO_VALUE 0)
endif()
target_compile_definitions(madeira_azahar_bridge PRIVATE
    MADEIRA_AZAHAR_VERSION="${MADEIRA_AZAHAR_VERSION}"
    MADEIRA_AZAHAR_SOFTWARE_VIDEO=${MADEIRA_AZAHAR_SOFTWARE_VIDEO_VALUE}
)
target_link_libraries(madeira_azahar_bridge PRIVATE
    citra_common citra_core video_core audio_core fmt
)
if (TARGET merry::oaknut)
    target_link_libraries(madeira_azahar_bridge PRIVATE merry::oaknut)
endif()

add_library(madeira_azahar_linkcheck SHARED $<TARGET_OBJECTS:madeira_azahar_bridge>)
target_link_libraries(madeira_azahar_linkcheck PRIVATE
    citra_common citra_core video_core audio_core fmt Threads::Threads
)
if (APPLE)
    # The frameworks the app's link adds (build.sh writes them to out/LINKFLAGS).
    target_link_libraries(madeira_azahar_linkcheck PRIVATE
        "-framework Foundation" "-framework CoreFoundation"
    )
    target_link_options(madeira_azahar_linkcheck PRIVATE
        "LINKER:-exported_symbol,_madeira_emu_azahar"
        "LINKER:-undefined,error"
    )
else()
    # Lets a Linux build of the same tree check the bridge's link (docs/emulators/azahar.md).
    target_link_options(madeira_azahar_linkcheck PRIVATE "LINKER:--no-undefined")
endif()
