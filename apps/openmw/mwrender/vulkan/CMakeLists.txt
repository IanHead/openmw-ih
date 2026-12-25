find_package(Vulkan 1.1 REQUIRED)
find_package(Threads REQUIRED)
find_program(OPENMW_GLSLANG_VALIDATOR NAMES glslangValidator)
if(NOT OPENMW_GLSLANG_VALIDATOR)
    message(FATAL_ERROR "The Vulkan renderer requires glslangValidator to compile its shaders")
endif()

# Load this module explicitly; linking it to openmw-lib would make the Vulkan
# loader mandatory even when the user chooses OpenGL.
add_library(openmw-renderer-vulkan MODULE
    backend.cpp backend.hpp
    skinning.inl
    check.hpp pipelineworker.hpp
    clusteredlighting.cpp clusteredlighting.hpp
    instanceculling.cpp instanceculling.hpp
    memory.cpp memory.hpp
    module.cpp
)
target_include_directories(openmw-renderer-vulkan PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(openmw-renderer-vulkan PRIVATE openmw-render-core Vulkan::Vulkan SDL2::SDL2 Threads::Threads)
set_target_properties(openmw-renderer-vulkan PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)

set(vulkan_shader_outputs)
if(APPLE)
    set(vulkan_resource_root "${APP_BUNDLE_DIR}/Contents/Resources")
else()
    set(vulkan_resource_root "${OPENMW_RESOURCES_ROOT}")
endif()
# Scene shaders: basic/pbr variants, each also built with descriptor indexing
# (-DBINDLESS=1, Vulkan 1.2 / SPIR-V 1.5) for the optional bindless fast path.
# Hardware-instanced (groundcover) surfaces add vertex-stage variants
# (-DINSTANCED=1) that share the fragment shaders above.
foreach(shader basic.vert basic.frag pbr.vert pbr.frag
        basic_bindless.vert basic_bindless.frag pbr_bindless.vert pbr_bindless.frag
        basic_instanced.vert pbr_instanced.vert basic_bindless_instanced.vert pbr_bindless_instanced.vert)
    string(REGEX MATCH "(vert|frag)$" stage "${shader}")
    set(source "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/basic.${stage}")
    set(shader_defines)
    set(shader_target vulkan1.1)
    if(shader MATCHES "^pbr")
        list(APPEND shader_defines -DNATIVE_PBR=1)
    endif()
    if(shader MATCHES "_bindless[._]")
        list(APPEND shader_defines -DBINDLESS=1)
        set(shader_target vulkan1.2)
    endif()
    if(shader MATCHES "_instanced\\.")
        list(APPEND shader_defines -DINSTANCED=1)
    endif()
    set(output "${vulkan_resource_root}/resources/shaders/vulkan/${shader}.spv")
    add_custom_command(OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${vulkan_resource_root}/resources/shaders/vulkan"
        COMMAND "${OPENMW_GLSLANG_VALIDATOR}" --target-env ${shader_target} -V ${shader_defines} "${source}" -o "${output}"
        DEPENDS "${source}" "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/heightfog.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/sceneinstance.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/clusteredlights.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/pbr.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/pbrwareya.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/pointshadows.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/framestate.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/distantland.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/mist.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/caustics.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/waterwaves.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/glowflare.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/ashplume.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/lightrays.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/bloom.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/fireandsmoke.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/spell.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/enchant.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/enchantsurface.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/ambientocclusion.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/pbrenvironment.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/srgb.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/waterssr.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/rainripples.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/rain.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/raincover.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/wetsurface.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/physicalsky.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/skyclouds.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/skyrays.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/vaiofog.glsl"
        VERBATIM
    )
    list(APPEND vulkan_shader_outputs "${output}")
endforeach()
# Compute passes: FSR input preparation, GPU occlusion depth reduction, skinning,
# clustered light binning, ambient occlusion and the physical sky's tables.
foreach(compute fsrprepare occlusiondepth skinning clusterlights ambientocclusion ambientocclusionfilter
        skytransmittance skyview skyrays distantland ripples cullinstances cullcasters)
    set(compute_output "${vulkan_resource_root}/resources/shaders/vulkan/${compute}.comp.spv")
    add_custom_command(OUTPUT "${compute_output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${vulkan_resource_root}/resources/shaders/vulkan"
        COMMAND "${OPENMW_GLSLANG_VALIDATOR}" --target-env vulkan1.1 -V
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/${compute}.comp" -o "${compute_output}"
        DEPENDS "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/${compute}.comp"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/skyatmosphere.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/framestate.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/physicalsky.glsl"
            "${CMAKE_SOURCE_DIR}/files/shaders/vulkan/skyrays.glsl"
        VERBATIM
    )
    list(APPEND vulkan_shader_outputs "${compute_output}")
endforeach()

# AMD FidelityFX FSR 3.1 (extern/fidelityfx), optional.
if(TARGET openmw_ffx)
    target_link_libraries(openmw-renderer-vulkan PRIVATE openmw_ffx)
    target_compile_definitions(openmw-renderer-vulkan PRIVATE OPENMW_VULKAN_FSR=1)
endif()

add_custom_target(openmw-vulkan-shaders DEPENDS ${vulkan_shader_outputs})
add_dependencies(openmw-renderer-vulkan openmw-vulkan-shaders)

# SDL's module loader uses an exact executable-relative path. Put the module
# beside the executable for both local installs and installed AppImages.
install(TARGETS openmw-renderer-vulkan
    LIBRARY DESTINATION "${CMAKE_INSTALL_BINDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
