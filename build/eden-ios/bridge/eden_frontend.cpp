// GPL-3.0-or-later WITH the Madeira Converter Exception, version 1.
// (Eden, which this file links against, is GPL-3.0-or-later without it.)
//
// What each Eden frontend compiles itself rather than taking from a core
// library: the Vulkan Memory Allocator's implementation, defined once per
// program, as src/yuzu_cmd/yuzu.cpp and src/android/app/src/main/jni/native.cpp
// do. (The play-time store core asks for is src/frontend_common's own
// play_time_manager.cpp, compiled with the bridge: see CMakeLists.txt.)

#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
