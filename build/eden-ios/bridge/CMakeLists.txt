# GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
# Madeira's Eden bridge, configured inside Eden's build through
# YUZU_EMBEDDER_DIR (patches/0009) so it is compiled with Eden's own flags and
# definitions. -fno-rtti above all: the bridge derives from Eden classes, and
# its vtables must not ask for typeinfo that Eden's objects never emit.
#
# build/eden-ios/build.sh builds this target, which builds every library it
# links first, then links the bridge object and those archives into
# app/Madeira/libmadeira_eden.a and checks that archive with linkcheck.c.

set(MADEIRA_EMU_INCLUDE_DIR "" CACHE PATH "Directory that holds madeira_emu.h")
if (NOT EXISTS "${MADEIRA_EMU_INCLUDE_DIR}/madeira_emu.h")
    message(FATAL_ERROR "MADEIRA_EMU_INCLUDE_DIR must name the directory with madeira_emu.h")
endif()

# Besides the bridge, what each Eden frontend brings itself: the Vulkan Memory
# Allocator's implementation (eden_frontend.cpp) and the play-time store core
# uses (PlayTime::PlayTimeManager). The latter is the one file the bridge needs
# from src/frontend_common, whose other files are the Qt and Android settings.
add_library(madeira_eden_bridge OBJECT eden_bridge.cpp eden_frontend.cpp
    ${CMAKE_SOURCE_DIR}/src/frontend_common/play_time_manager.cpp)
target_include_directories(madeira_eden_bridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${MADEIRA_EMU_INCLUDE_DIR})
target_link_libraries(madeira_eden_bridge PRIVATE
    common core audio_core video_core hid_core input_common dynarmic)

# The bridge's object files, for build.sh's relocatable link.
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/madeira_eden_bridge_objects.txt"
    CONTENT "$<JOIN:$<TARGET_OBJECTS:madeira_eden_bridge>,\n>\n")
