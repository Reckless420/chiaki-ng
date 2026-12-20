
cmake_minimum_required(VERSION 3.2)

set(CMAKE_CXX_STANDARD 14)

# --- Frame generation (ZeroFG) -------------------------------------------
# Option CHIAKI_ZEROFG (default ON in this fork): builds the ZeroFG bridge
# and links the ZeroFG engine, so the Settings toggle does something.
# OFF builds stock chiaki-ng (the video-decoder patch is #ifdef'd out
# without the define below). Pass -DCHIAKI_ZEROFG=OFF to build stock
# from this fork.
option(CHIAKI_ZEROFG "Build with ZeroFG frame generation (30 to 60fps)" ON)

if(CHIAKI_ZEROFG)
	# ZeroFG needs C++20 (its CMake declares cxx_std_20 PUBLIC, which
	# propagates to chiaki-jni for its C++ sources). The earlier plan
	# said C++17 — wrong; ZeroFG requires C++20.
	# Vulkan headers: the NDK sysroot ships vulkan/vulkan.h, so use it
	# instead of requiring a Vulkan SDK on the build machine.
	if(NOT DEFINED ZEROFG_VULKAN_HEADERS_DIR)
		if(EXISTS "${CMAKE_SYSROOT}/usr/include/vulkan/vulkan.h")
			set(ZEROFG_VULKAN_HEADERS_DIR "${CMAKE_SYSROOT}/usr/include" CACHE PATH "Directory holding vulkan/vulkan.h (empty: find_package(Vulkan))")
		else()
			message(FATAL_ERROR "CHIAKI_ZEROFG is ON but no Vulkan headers were found. "
				"Set ZEROFG_VULKAN_HEADERS_DIR to a directory holding vulkan/vulkan.h "
				"(the Android NDK sysroot usr/include works), or build with -DCHIAKI_ZEROFG=OFF.")
		endif()
	endif()

	# ZeroFG 1.3, fetched at configure time from the upstream repo
	# (ZeroFGLabs/ZeroFG, tag v1.3.0). The bridge API surface it uses
	# (Interpolator::Create, CreateInfo, Mode::kReallyZero, Backend,
	# Capabilities, Image, Resize, Interpolate) is unchanged from
	# 1.2.2, so no bridge changes were needed for the upgrade.
	# Licence is still dual Apache-2.0 OR GPL-2.0-or-later; this fork
	# relies on the GPL-2.0-or-later option.
	include(FetchContent)
	FetchContent_Declare(zerofg
		GIT_REPOSITORY https://github.com/ZeroFGLabs/ZeroFG.git
		GIT_TAG v1.3.0)
	FetchContent_MakeAvailable(zerofg)

	# The bridge's YUV->RGB compute shader is compiled at build time
	# into yuv2rgb_spirv.h by ZeroFG's own shader compiler script.
	# Needs Python 3 + glslangValidator + spirv-opt (the workflow
	# installs glslang-tools and spirv-tools). The REQUIRED flags make
	# a missing tool fail configure loudly — a missing header must
	# never silently produce a build without frame generation.
	find_package(Python3 COMPONENTS Interpreter REQUIRED)
	find_program(CHIAKI_GLSLANG_VALIDATOR glslangValidator REQUIRED)
	find_program(CHIAKI_SPIRV_OPT spirv-opt REQUIRED)
	set(CHIAKI_YUV2RGB_SPIRV_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/yuv2rgb_spirv.h")
	if(EXISTS "${zerofg_SOURCE_DIR}/tools/compile_vulkan13_shader.py")
		add_custom_command(
			OUTPUT "${CHIAKI_YUV2RGB_SPIRV_HEADER}"
			COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
			COMMAND "${Python3_EXECUTABLE}"
				"${zerofg_SOURCE_DIR}/tools/compile_vulkan13_shader.py"
				"${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp/yuv2rgb.comp"
				"${CHIAKI_YUV2RGB_SPIRV_HEADER}" "chiaki_yuv2rgb_spv"
			DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp/yuv2rgb.comp"
				"${zerofg_SOURCE_DIR}/tools/compile_vulkan13_shader.py"
			COMMENT "Compiling Chiaki YUV->RGB shader (yuv2rgb.comp)"
			VERBATIM)
	else()
		# ZeroFG's shader script moved or was removed upstream: do the
		# same job inline (glslangValidator + spirv-opt + word dump).
		add_custom_command(
			OUTPUT "${CHIAKI_YUV2RGB_SPIRV_HEADER}"
			COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
			COMMAND "${CHIAKI_GLSLANG_VALIDATOR}"
				"${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp/yuv2rgb.comp"
				-V --target-env vulkan1.3 -S comp
				-o "${CMAKE_CURRENT_BINARY_DIR}/generated/yuv2rgb.unoptimized.spv"
			COMMAND "${CHIAKI_SPIRV_OPT}" -O
				"${CMAKE_CURRENT_BINARY_DIR}/generated/yuv2rgb.unoptimized.spv"
				-o "${CMAKE_CURRENT_BINARY_DIR}/generated/yuv2rgb.spv"
			COMMAND "${Python3_EXECUTABLE}" -c
				"import struct,sys;data=open(sys.argv[1],'rb').read();words=struct.unpack('<%dI'%(len(data)//4),data);lines=['    '+', '.join('0x%08Xu'%w for w in words[i:i+6])+',' for i in range(0,len(words),6)];open(sys.argv[2],'w').write('#pragma once\\n#include <cstdint>\\n\\ninline constexpr uint32_t chiaki_yuv2rgb_spv[] = {\\n'+'\\n'.join(lines)+'\\n};\\n')"
				"${CMAKE_CURRENT_BINARY_DIR}/generated/yuv2rgb.spv"
				"${CHIAKI_YUV2RGB_SPIRV_HEADER}"
			DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp/yuv2rgb.comp"
			COMMENT "Compiling Chiaki YUV->RGB shader (yuv2rgb.comp, inline fallback)"
			VERBATIM)
	endif()
endif()

add_library(chiaki-jni SHARED
        src/main/cpp/chiaki-jni.c
        src/main/cpp/log.h
        src/main/cpp/log.c
        src/main/cpp/video-decoder.h
        src/main/cpp/video-decoder.c
        src/main/cpp/audio-decoder.h
        src/main/cpp/audio-decoder.c
        src/main/cpp/audio-output.h
        src/main/cpp/audio-output.cpp
        src/main/cpp/circular-fifo.hpp)
if(CHIAKI_ZEROFG)
	target_sources(chiaki-jni PRIVATE
		src/main/cpp/zerofg_bridge.h
		src/main/cpp/zerofg_bridge.cc
		"${CHIAKI_YUV2RGB_SPIRV_HEADER}")
	target_compile_definitions(chiaki-jni PRIVATE CHIAKI_ZEROFG_ENABLED)
	target_include_directories(chiaki-jni PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
	target_link_libraries(chiaki-jni zerofg::zerofg)
endif()
target_link_libraries(chiaki-jni chiaki-lib)

find_library(ANDROID_LIB_LOG log)
find_library(ANDROID_LIB_MEDIANDK mediandk)
find_library(ANDROID_LIB_ANDROID android)
target_link_libraries(chiaki-jni "${ANDROID_LIB_LOG}" "${ANDROID_LIB_MEDIANDK}" "${ANDROID_LIB_ANDROID}")
if(CHIAKI_ZEROFG)
	find_library(ANDROID_LIB_VULKAN vulkan)
	target_link_libraries(chiaki-jni "${ANDROID_LIB_VULKAN}")
endif()

find_package (oboe REQUIRED CONFIG)
target_link_libraries(chiaki-jni oboe::oboe)