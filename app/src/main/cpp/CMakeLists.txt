cmake_minimum_required(VERSION 3.22.1)
project(niobe_engine LANGUAGES CXX)

find_program(GLSLC_EXECUTABLE NAMES glslc HINTS
    "${CMAKE_ANDROID_NDK}/shader-tools/linux-x86_64"
    "${ANDROID_NDK}/shader-tools/linux-x86_64"
    "${ANDROID_NDK}/shader-tools/darwin-x86_64"
    "${ANDROID_NDK}/shader-tools/windows-x86_64"
    "$ENV{ANDROID_NDK_HOME}/shader-tools/linux-x86_64"
    REQUIRED)

set(SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")

set(VERT_SRC "${SHADER_DIR}/niobe_display.vert")
set(FRAG_SRC "${SHADER_DIR}/niobe_display.frag")
set(PYR_SRC "${SHADER_DIR}/niobe_luma_pyramid.comp")
set(CUT_SRC "${SHADER_DIR}/niobe_scenecut.comp")
set(FLOW_SRC "${SHADER_DIR}/niobe_optical_flow.comp")
set(SYNTH_SRC "${SHADER_DIR}/niobe_synthesize.comp")

set(VERT_SPV "${GEN_DIR}/niobe_display.vert.spv")
set(FRAG_SPV "${GEN_DIR}/niobe_display.frag.spv")
set(PYR_SPV "${GEN_DIR}/niobe_luma_pyramid.comp.spv")
set(CUT_SPV "${GEN_DIR}/niobe_scenecut.comp.spv")
set(FLOW_SPV "${GEN_DIR}/niobe_optical_flow.comp.spv")
set(SYNTH_SPV "${GEN_DIR}/niobe_synthesize.comp.spv")
set(SPV_HEADER "${GEN_DIR}/niobe_shaders_spv.h")

add_custom_command(OUTPUT "${VERT_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${VERT_SRC}" -o "${VERT_SPV}" DEPENDS "${VERT_SRC}")
add_custom_command(OUTPUT "${FRAG_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${FRAG_SRC}" -o "${FRAG_SPV}" DEPENDS "${FRAG_SRC}")
add_custom_command(OUTPUT "${PYR_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${PYR_SRC}" -o "${PYR_SPV}" DEPENDS "${PYR_SRC}")
add_custom_command(OUTPUT "${CUT_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${CUT_SRC}" -o "${CUT_SPV}" DEPENDS "${CUT_SRC}")
add_custom_command(OUTPUT "${FLOW_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${FLOW_SRC}" -o "${FLOW_SPV}" DEPENDS "${FLOW_SRC}")
add_custom_command(OUTPUT "${SYNTH_SPV}" COMMAND "${GLSLC_EXECUTABLE}" -O --target-env=vulkan1.1 "${SYNTH_SRC}" -o "${SYNTH_SPV}" DEPENDS "${SYNTH_SRC}")

add_custom_command(OUTPUT "${SPV_HEADER}" COMMAND "${CMAKE_COMMAND}"
    "-DVERT_SPV=${VERT_SPV}" "-DFRAG_SPV=${FRAG_SPV}" "-DPYR_SPV=${PYR_SPV}"
    "-DCUT_SPV=${CUT_SPV}" "-DFLOW_SPV=${FLOW_SPV}" "-DSYNTH_SPV=${SYNTH_SPV}"
    "-DOUT_HEADER=${SPV_HEADER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_spv.cmake"
    DEPENDS "${VERT_SPV}" "${FRAG_SPV}" "${PYR_SPV}" "${CUT_SPV}" "${FLOW_SPV}" "${SYNTH_SPV}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_spv.cmake")

add_library(niobe_engine SHARED niobe_vulkan_engine.cpp jni_bridge.cpp "${SPV_HEADER}")
target_include_directories(niobe_engine PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${GEN_DIR}")
target_compile_definitions(niobe_engine PRIVATE VK_USE_PLATFORM_ANDROID_KHR=1)
target_link_libraries(niobe_engine vulkan android log)
