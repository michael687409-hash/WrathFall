#include "xenia/gpu/spirv_shader.h"
#include "xenia/gpu/spirv_shader_translator.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

int wmain(int argc, wchar_t** argv) {
  using namespace xe::gpu;
  try {
    const bool needsVideoUv = argc == 4 && std::wstring_view(argv[3]) == L"--video-uv";
    if (argc != 3 && !needsVideoUv)
      throw std::runtime_error("Usage: shader-probe <input .vs or .ps> <output prefix> [--video-uv]");
    const std::filesystem::path inputPath(argv[1]);
    const std::filesystem::path outputPrefix(argv[2]);
    const bool isVertex = inputPath.extension() == ".vs";
    if (!isVertex && inputPath.extension() != ".ps")
      throw std::runtime_error("Expected a private vertex or pixel microcode capture.");
    std::ifstream input(inputPath, std::ios::binary | std::ios::ate);
    input.exceptions(std::ios::failbit | std::ios::badbit);
    const auto size = input.tellg();
    if (size <= 0 || size % (sizeof(uint32_t) * 3) || size > 256 * 1024)
      throw std::runtime_error("Invalid Xenos program size.");
    input.seekg(0);
    std::vector<uint32_t> words(static_cast<size_t>(size) / sizeof(uint32_t));
    input.read(reinterpret_cast<char*>(words.data()), size);

    SpirvShader shader(isVertex ? xenos::ShaderType::kVertex : xenos::ShaderType::kPixel,
                       0, words.data(), words.size());
    xe::StringBuffer scratch;
    shader.AnalyzeUcode(scratch);
    SpirvShaderTranslator::Features features(true);
    SpirvShaderTranslator translator(features, false, false, false);
    SpirvShaderTranslator::Modification modification(isVertex ? translator.GetDefaultVertexShaderModification(
        xenos::kMaxShaderTempRegisters, Shader::HostVertexShaderType::kVertex) :
        translator.GetDefaultPixelShaderModification(xenos::kMaxShaderTempRegisters));
    if (needsVideoUv) {
      if (isVertex) modification.vertex.interpolator_mask = 1;
      else modification.pixel.interpolator_mask = 1;
    }
    auto* translation = shader.GetOrCreateTranslation(modification.value);
    if (!translator.TranslateAnalyzedShader(*translation) || translation->translated_binary().empty())
      throw std::runtime_error("Xenos translation failed.");
    const auto bytes = translation->translated_binary();
    std::ofstream code(outputPrefix.wstring() + L".spv", std::ios::binary);
    code.exceptions(std::ios::failbit | std::ios::badbit);
    code.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    code.close();
    std::ofstream disassembly(outputPrefix.wstring() + L".xenos.txt");
    disassembly.exceptions(std::ios::failbit | std::ios::badbit);
    disassembly << shader.ucode_disassembly();
    disassembly.close();
    std::cout << "Translated " << words.size() << " Xenos words to " << bytes.size() << " SPIR-V bytes.\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
