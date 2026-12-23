# AMD FidelityFX SDK v1.1.4 (FSR 3.1.4 upscaler + frame interpolation + optical flow, Vulkan backend),
# vendored subset for the OpenMW Vulkan renderer. See PATCHES.md for provenance and every local change.
#
# Target: openmw_ffx (STATIC, PIC). Consumers include e.g.
#   <FidelityFX/host/ffx_fsr3upscaler.h>, <FidelityFX/host/ffx_frameinterpolation.h>,
#   <FidelityFX/host/ffx_opticalflow.h>, <FidelityFX/host/backends/vk/ffx_vk.h>
#
# The Vulkan shader permutation headers are generated at build time with glslangValidator and
# tools/ffx_gen_permutations.py (replaces AMD's Windows-only FidelityFX_SC.exe).

find_package(Vulkan REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(FFX_GLSLANG_VALIDATOR NAMES glslangValidator)
if(NOT FFX_GLSLANG_VALIDATOR)
    message(FATAL_ERROR "FidelityFX FSR needs glslangValidator to compile its shaders (or set OPENMW_BUILD_FSR=OFF)")
endif()
set(FFX_SHADER_JOBS 1 CACHE STRING "glslangValidator processes per FidelityFX shader-generation command (the build tool's -j runs several commands in parallel)")
mark_as_advanced(FFX_SHADER_JOBS)

set(FFX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
set(FFX_GPU_DIR "${FFX_SDK_DIR}/include/FidelityFX/gpu")
set(FFX_VK_SHADER_DIR "${FFX_SDK_DIR}/src/backends/vk/shaders")
set(FFX_SHADER_OUT "${CMAKE_CURRENT_BINARY_DIR}/shaders")
set(FFX_GENERATOR "${CMAKE_CURRENT_SOURCE_DIR}/tools/ffx_gen_permutations.py")

# Any GPU header may be included by any pass; regenerate when one changes.
file(GLOB FFX_GPU_HEADERS "${FFX_GPU_DIR}/*.h" "${FFX_GPU_DIR}/*/*.h")

set(FFX_SHADER_HEADERS)

# ffx_generate_pass(<shader.glsl> <compile|alias> <generator args...>)
#   compile: build real FFX_HALF=1 permutations; alias: 16-bit tables alias the FFX_HALF=0 ones (only for
#   passes whose blob accessor never selects the 16-bit table).
function(ffx_generate_pass shader fp16)
    get_filename_component(name "${shader}" NAME_WE)
    set(outputs
        "${FFX_SHADER_OUT}/${name}_permutations.h"
        "${FFX_SHADER_OUT}/${name}_wave64_permutations.h"
        "${FFX_SHADER_OUT}/${name}_16bit_permutations.h"
        "${FFX_SHADER_OUT}/${name}_wave64_16bit_permutations.h")
    add_custom_command(
        OUTPUT ${outputs}
        COMMAND "${Python3_EXECUTABLE}" "${FFX_GENERATOR}"
            --glslang "${FFX_GLSLANG_VALIDATOR}" --shader "${shader}" --name "${name}" --output "${FFX_SHADER_OUT}"
            --target-env vulkan1.2 --fp16 ${fp16} --jobs ${FFX_SHADER_JOBS}
            -D FFX_GPU=1 -D FFX_GLSL=1 ${ARGN}
        DEPENDS "${shader}" "${FFX_GENERATOR}" ${FFX_GPU_HEADERS}
        COMMENT "FidelityFX: generating ${name} Vulkan shader permutations"
        VERBATIM)
    set(FFX_SHADER_HEADERS ${FFX_SHADER_HEADERS} ${outputs} PARENT_SCOPE)
endfunction()

# FSR 3.1 upscaler (arguments from sdk/include/FidelityFX/gpu/fsr3upscaler/CMakeCompileFSR3UpscalerShaders.txt).
# The LUT Lanczos permutations (REPROJECT_USE_LANCZOS_TYPE=1) are aliased to the analytic ones: glslang
# miscompiles them (see PATCHES.md); ffx_fsr3upscaler.cpp never requests them either.
set(FFX_FSR3UPSCALER_ARGS
    -D FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
    -D FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
    --perm FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0,1
    --perm FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=0,1
    --perm FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=0,1
    --perm FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0,1
    --perm FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=0,1
    --perm FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=0,1
    --alias FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=1:0
    -I "${FFX_GPU_DIR}" -I "${FFX_GPU_DIR}/fsr3upscaler")
# Passes whose 16-bit table ffx_fsr3upscaler_shaderblobs.cpp can select (RCAS only on Xbox).
set(FFX_FSR3UPSCALER_FP16_PASSES accumulate_pass autogen_reactive_pass prepare_reactivity_pass shading_change_pass)
foreach(pass accumulate_pass autogen_reactive_pass debug_view_pass luma_instability_pass luma_pyramid_pass
        prepare_inputs_pass prepare_reactivity_pass rcas_pass shading_change_pass shading_change_pyramid_pass)
    if(pass IN_LIST FFX_FSR3UPSCALER_FP16_PASSES)
        set(fp16 compile)
    else()
        set(fp16 alias)
    endif()
    ffx_generate_pass("${FFX_VK_SHADER_DIR}/fsr3upscaler/ffx_fsr3upscaler_${pass}.glsl" ${fp16} ${FFX_FSR3UPSCALER_ARGS})
endforeach()

# Frame interpolation (CMakeCompileFrameinterpolationShaders.txt). Its blob accessor never selects 16-bit tables.
set(FFX_FRAMEINTERPOLATION_ARGS
    -D FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1
    -D FFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0
    -D FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2
    --perm FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=0,1
    --perm FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS=0,1
    --perm FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=0,1
    -I "${FFX_GPU_DIR}" -I "${FFX_GPU_DIR}/frameinterpolation")
foreach(pass compute_game_vector_field_inpainting_pyramid_pass compute_inpainting_pyramid_pass debug_view_pass
        disocclusion_mask_pass game_motion_vector_field_pass inpainting_pass optical_flow_vector_field_pass pass
        reconstruct_and_dilate_pass reconstruct_previous_depth_pass setup_pass)
    ffx_generate_pass("${FFX_VK_SHADER_DIR}/frameinterpolation/ffx_frameinterpolation_${pass}.glsl" alias ${FFX_FRAMEINTERPOLATION_ARGS})
endforeach()

# Optical flow (CMakeCompileOpticalflowShaders.txt). Its blob accessor never selects 16-bit tables.
set(FFX_OPTICALFLOW_ARGS
    --perm FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0,1
    -I "${FFX_GPU_DIR}" -I "${FFX_GPU_DIR}/opticalflow")
foreach(pass prepare_luma_pass compute_luminance_pyramid_pass generate_scd_histogram_pass compute_scd_divergence_pass
        compute_optical_flow_advanced_pass_v5 filter_optical_flow_pass_v5 scale_optical_flow_advanced_pass_v5)
    ffx_generate_pass("${FFX_VK_SHADER_DIR}/opticalflow/ffx_opticalflow_${pass}.glsl" alias ${FFX_OPTICALFLOW_ARGS})
endforeach()

add_custom_target(openmw_ffx_shaders DEPENDS ${FFX_SHADER_HEADERS})

add_library(openmw_ffx STATIC
    "${FFX_SDK_DIR}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
    "${FFX_SDK_DIR}/src/components/frameinterpolation/ffx_frameinterpolation.cpp"
    "${FFX_SDK_DIR}/src/components/opticalflow/ffx_opticalflow.cpp"
    "${FFX_SDK_DIR}/src/backends/vk/ffx_vk.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/ffx_shader_blobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_assert.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_breadcrumbs_list.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_message.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_object_management.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/omw/ffx_vk_no_swapchain.cpp"
    ${FFX_SHADER_HEADERS})
add_dependencies(openmw_ffx openmw_ffx_shaders)
set_source_files_properties(${FFX_SHADER_HEADERS} PROPERTIES GENERATED TRUE HEADER_FILE_ONLY TRUE)

set_target_properties(openmw_ffx PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    CXX_CLANG_TIDY "")

target_include_directories(openmw_ffx
    PUBLIC "${FFX_SDK_DIR}/include"
    PRIVATE
        "${FFX_SDK_DIR}/src/shared"
        "${FFX_SDK_DIR}/src/backends/shared"
        "${FFX_SDK_DIR}/src/components"
        "${FFX_SHADER_OUT}")
target_compile_definitions(openmw_ffx PRIVATE FFX_FSR3UPSCALER FFX_FI FFX_OF)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
    target_compile_definitions(openmw_ffx PUBLIC FFX_GCC)
    # AMD's sources are not warning-clean under GCC/Clang; keep the OpenMW build log readable.
    target_compile_options(openmw_ffx PRIVATE -include "${CMAKE_CURRENT_SOURCE_DIR}/omw/ffx_linux_compat.h" -w)
endif()
if(TARGET Vulkan::Headers)
    target_link_libraries(openmw_ffx PUBLIC Vulkan::Headers)
else()
    target_include_directories(openmw_ffx PUBLIC ${Vulkan_INCLUDE_DIRS})
endif()
# The backend calls vkGetPhysicalDevice*/vkEnumerateDeviceExtensionProperties/vkCreateBuffer directly.
target_link_libraries(openmw_ffx PUBLIC Vulkan::Vulkan)
