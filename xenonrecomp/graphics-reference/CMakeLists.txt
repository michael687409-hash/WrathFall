cmake_minimum_required(VERSION 3.25)
project(WrathFallShaderProbe LANGUAGES CXX)

set(xenia "${CMAKE_CURRENT_SOURCE_DIR}/xenia")
set(src "${xenia}/src/xenia")
set(glslang "${xenia}/third_party/glslang")
set(fmt "${xenia}/third_party/fmt")
set(base_files
  clock_win clock_x64 clock console_win cvar debugging_win filesystem_win
  filesystem filesystem_wildcard logging memory_win memory mutex ring_buffer
  string_buffer string system_win threading_win threading threading_timer_queue utf8
)
list(TRANSFORM base_files PREPEND "${src}/base/")
list(TRANSFORM base_files APPEND ".cc")
add_executable(wrathfall_xenos_probe
  shader_probe.cpp
  ${base_files}
  ${src}/gpu/gpu_flags.cc
  ${src}/gpu/draw_util.cc
  ${src}/gpu/registers.cc
  ${src}/gpu/texture_info_formats.cc
  ${src}/gpu/texture_util.cc
  ${src}/gpu/trace_writer.cc
  ${src}/gpu/xenos.cc
  ${src}/ui/graphics_util.cc
  ${src}/gpu/shader.cc
  ${src}/gpu/shader_translator.cc
  ${src}/gpu/shader_translator_disasm.cc
  ${src}/gpu/spirv_builder.cc
  ${src}/gpu/spirv_shader.cc
  ${src}/gpu/spirv_shader_translator.cc
  ${src}/gpu/spirv_shader_translator_alu.cc
  ${src}/gpu/spirv_shader_translator_fetch.cc
  ${src}/gpu/spirv_shader_translator_memexport.cc
  ${src}/gpu/spirv_shader_translator_rb.cc
  ${src}/gpu/ucode.cc
  ${glslang}/SPIRV/Logger.cpp
  ${glslang}/SPIRV/InReadableOrder.cpp
  ${glslang}/SPIRV/SpvBuilder.cpp
  ${glslang}/SPIRV/SpvPostProcess.cpp
  ${fmt}/src/format.cc
  ${fmt}/src/os.cc
  ${xenia}/third_party/snappy/snappy.cc
  ${xenia}/third_party/snappy/snappy-sinksource.cc
  ${xenia}/third_party/snappy/snappy-stubs-internal.cc
)
target_compile_features(wrathfall_xenos_probe PRIVATE cxx_std_20)
target_compile_definitions(wrathfall_xenos_probe PRIVATE
  _UNICODE UNICODE _CRT_SECURE_NO_WARNINGS XE_BUILD_SHIP=1)
target_compile_options(wrathfall_xenos_probe PRIVATE /Gy /Od /arch:AVX /Zc:char8_t-)
target_link_options(wrathfall_xenos_probe PRIVATE /OPT:REF)
target_include_directories(wrathfall_xenos_probe PRIVATE
  "${xenia}" "${xenia}/src" "${xenia}/third_party" "${fmt}/include"
  "${xenia}/third_party/Vulkan-Headers/include")
set_source_files_properties("${glslang}/SPIRV/SpvPostProcess.cpp"
  PROPERTIES INCLUDE_DIRECTORIES "${glslang}")
target_link_libraries(wrathfall_xenos_probe PRIVATE dbghelp shell32 shlwapi winmm)

add_executable(wrathfall_vulkan_pipeline_probe vulkan_pipeline_probe.cpp)
target_compile_features(wrathfall_vulkan_pipeline_probe PRIVATE cxx_std_20)
target_compile_definitions(wrathfall_vulkan_pipeline_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX VK_NO_PROTOTYPES)
target_include_directories(wrathfall_vulkan_pipeline_probe PRIVATE "${xenia}/third_party/Vulkan-Headers/include")
