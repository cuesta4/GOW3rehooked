# SPDX-License-Identifier: GPL-2.0-or-later
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set_directory_properties(PROPERTIES EXCLUDE_FROM_ALL ON SYSTEM ON)
add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE _SCL_SECURE_NO_WARNINGS)
add_subdirectory(fmt)
set(ZYDIS_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(zydis)
add_subdirectory(xbyak)
add_subdirectory(magic_enum)
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(sdl3)
file(GLOB atrac9_sources LibAtrac9/C/src/*.c)
add_library(LibAtrac9 STATIC ${atrac9_sources})
target_include_directories(LibAtrac9 PUBLIC LibAtrac9/C/src)
add_subdirectory(ffmpeg)
add_library(Dear_ImGui STATIC imgui/imgui.cpp imgui/imgui_draw.cpp imgui/imgui_tables.cpp imgui/imgui_widgets.cpp
    imgui/backends/imgui_impl_sdl3.cpp imgui/backends/imgui_impl_vulkan.cpp)
target_include_directories(Dear_ImGui PUBLIC imgui)
target_link_libraries(Dear_ImGui PRIVATE SDL3::SDL3 PUBLIC Vulkan::Vulkan)
target_compile_definitions(Dear_ImGui PUBLIC IMGUI_DEFINE_MATH_OPERATORS)
target_compile_definitions(Dear_ImGui PUBLIC IMGUI_USER_CONFIG="${PROJECT_SOURCE_DIR}/src/ui/imgui_config.h")
add_library(xxhash STATIC xxhash/xxhash.c)
target_include_directories(xxhash PUBLIC xxhash)
file(GLOB zstd_sources zstd/common/*.c zstd/compress/*.c zstd/decompress/*.c zstd/dictBuilder/*.c)
add_library(zstd STATIC ${zstd_sources})
target_include_directories(zstd PUBLIC zstd)
target_compile_definitions(zstd PRIVATE ZSTD_DISABLE_ASM)
if(NOT WIN32)
    # AMD FSR 3.1.4 from the FidelityFX SDK v1.1.4 source: AMD ships no FSR SDK 2.4 library for Linux (gpu/fsr.cpp).
    # Each upscaler pass is compiled for the options ffx_api_fsr3.cpp accepts, in FfxFsr3UpscalerPass order (the
    # second accumulate pass sharpens), and in 16-bit math where the SDK has such a variant (name:16). Unoptimized:
    # the SDK binds resources by the names glslc strips when optimizing, and the driver optimizes anyway.
    set(fsr3 ${CMAKE_CURRENT_SOURCE_DIR}/fidelityfx-fsr3)
    set(fsr3_gpu ${fsr3}/include/FidelityFX/gpu)
    file(GLOB_RECURSE fsr3_gpu_headers ${fsr3_gpu}/*.h)
    set(fsr3_shaders "")
    set(fsr3_rows "")
    set(pass 0)
    foreach(entry prepare_inputs luma_pyramid shading_change_pyramid shading_change:16 prepare_reactivity:16 luma_instability
            accumulate:16 accumulate:16 rcas:16 debug_view autogen_reactive:16)
        string(REPLACE ":16" "" name ${entry})
        set(halves 0)
        if(NOT name STREQUAL entry)
            set(halves 0 1)
        endif()
        set(sharpen 0)
        if(pass EQUAL 7)
            set(sharpen 1)
        endif()
        string(APPEND fsr3_rows "{")
        foreach(half IN LISTS halves)
            set(half_flag "")
            if(half)
                set(half_flag -DFFX_HALF=1)
            endif()
            set(spv ${CMAKE_CURRENT_BINARY_DIR}/fsr3/pass${pass}_${half}.inc)
            set(glsl ${fsr3}/src/backends/vk/shaders/fsr3upscaler/ffx_fsr3upscaler_${name}_pass.glsl)
            add_custom_command(OUTPUT ${spv}
                COMMAND ${Vulkan_GLSLC_EXECUTABLE} -fshader-stage=comp --target-env=vulkan1.2 -mfmt=num
                    -I ${fsr3_gpu} -I ${fsr3_gpu}/fsr3upscaler -DFFX_GLSL=1 -DFFX_GPU=1 ${half_flag}
                    -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
                    -DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
                    -DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2 -DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0
                    -DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=0 -DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1
                    -DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0 -DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0
                    -DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=${sharpen} ${glsl} -o ${spv}
                DEPENDS ${glsl} ${fsr3_gpu_headers} VERBATIM)
            list(APPEND fsr3_spv ${spv})
            string(APPEND fsr3_shaders "constexpr uint32_t kPass${pass}_${half}[]{\n#include \"fsr3/pass${pass}_${half}.inc\"\n};\n")
            string(APPEND fsr3_rows "kPass${pass}_${half},")
        endforeach()
        if(halves STREQUAL "0")
            string(APPEND fsr3_rows "kPass${pass}_0,")  # 16-bit requests get the 32-bit shader, as in the SDK
        endif()
        string(APPEND fsr3_rows "},")
        math(EXPR pass "${pass} + 1")
    endforeach()
    string(APPEND fsr3_shaders "constexpr std::span<const uint32_t> kShaders[][2]{${fsr3_rows}};\n")
    file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/fsr3_shaders.inc CONTENT "@fsr3_shaders@" @ONLY)
    add_library(ffx_fsr3 STATIC ${fsr3}/ffx_api_fsr3.cpp ${fsr3}/shader_blobs.cpp ${fsr3}/src/backends/vk/ffx_vk.cpp
        ${fsr3}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp ${fsr3}/src/shared/ffx_assert.cpp
        ${fsr3}/src/shared/ffx_breadcrumbs_list.cpp ${fsr3}/src/shared/ffx_message.cpp
        ${fsr3}/src/shared/ffx_object_management.cpp ${fsr3_spv})
    target_include_directories(ffx_fsr3 PRIVATE ${fsr3} ${fsr3}/include ${fsr3}/src/shared ${fsr3}/src/backends/shared
        ${CMAKE_CURRENT_BINARY_DIR})
    target_compile_definitions(ffx_fsr3 PRIVATE FFX_GCC)
    target_compile_options(ffx_fsr3 PRIVATE -include ${fsr3}/compat.h -w)
    target_link_libraries(ffx_fsr3 PRIVATE Vulkan::Vulkan)
endif()
add_library(runtime_headers INTERFACE)
target_include_directories(runtime_headers SYSTEM INTERFACE stb)
