#include "runtime_image.h"

#include "xex.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace wrathfall::xenon {
namespace {
constexpr size_t kTu1Size = 20529152;
constexpr std::array<uint8_t, 32> kTu1Hash{
    0x5C,0x00,0xE0,0x58,0x08,0x49,0xCC,0x46,0x11,0x9E,0x70,0x03,0xA7,0xCA,0xED,0xE8,
    0x61,0xB6,0x63,0xC7,0x0F,0x76,0x7F,0x51,0x88,0xE8,0x4F,0xD4,0xB3,0x1F,0xFB,0xAA};

std::vector<uint8_t> ReadTu1(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in || in.tellg() != kTu1Size) throw std::runtime_error("Use the verified default-tu1.xex from preflight.");
  std::vector<uint8_t> bytes(kTu1Size);
  in.seekg(0);
  if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) throw std::runtime_error("Read TU1 image.");
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
    throw std::runtime_error("Open SHA-256 provider.");
  std::array<uint8_t, 32> digest{};
  const auto status = BCryptHash(algorithm, nullptr, 0, bytes.data(), static_cast<ULONG>(bytes.size()),
      digest.data(), static_cast<ULONG>(digest.size()));
  BCryptCloseAlgorithmProvider(algorithm, 0);
  if (status < 0 || digest != kTu1Hash) throw std::runtime_error("TU1 image differs from the generated code.");
  return bytes;
}
}  // namespace

uint32_t ReadBe32(std::span<const uint8_t> bytes, size_t offset) {
  if (offset > bytes.size() || bytes.size() - offset < 4) throw std::out_of_range("Read guest word.");
  uint32_t word;
  std::memcpy(&word, bytes.data() + offset, sizeof(word));
  return __builtin_bswap32(word);
}

void WriteBe32(std::span<uint8_t> bytes, uint32_t value, size_t offset) {
  if (offset > bytes.size() || bytes.size() - offset < 4) throw std::out_of_range("Write guest word.");
  const auto word = __builtin_bswap32(value);
  std::memcpy(bytes.data() + offset, &word, sizeof(word));
}

Tu1Image::Tu1Image(const std::filesystem::path& path) : xex(ReadTu1(path)), image(Image::ParseImage(xex.data(), xex.size())) {
  if (!image.data) throw std::runtime_error("Load preflight TU1 image.");
  const auto tls = HeaderField(XEX_HEADER_TLS_INFO, 0);
  tls_slots = ReadBe32(xex, tls);
  tls_static_size = ReadBe32(xex, tls + 8);
  stack_size = HeaderField(XEX_HEADER_DEFAULT_STACK_SIZE, 0);
  const auto* table = reinterpret_cast<const Xex2ImportHeader*>(getOptHeaderPtr(xex.data(), XEX_HEADER_IMPORT_LIBRARIES));
  if (!table) throw std::runtime_error("TU1 import table is missing.");
  const auto* strings = reinterpret_cast<const char*>(table + 1);
  std::vector<std::string_view> libraries;
  for (size_t offset = 0; offset < table->sizeOfStringTable;) {
    const auto name = std::string_view(strings + offset);
    libraries.push_back(name);
    offset += (name.size() + 4) & ~size_t{3};
  }
  auto* library = reinterpret_cast<const Xex2ImportLibrary*>(strings + table->sizeOfStringTable);
  for (size_t i = 0; i < table->numImports; ++i) {
    const auto name = libraries.at(uint16_t(library->name) & 0xFF);
    if (name != "xboxkrnl.exe" && name != "xam.xex") throw std::runtime_error("Unexpected TU1 import library.");
    if (name == "xam.xex") {
      xam_version = library->version;
    } else {
      kernel_version = library->version;
      kernel_min_version = library->minVersion;
    }
    const auto* records = reinterpret_cast<const Xex2ImportDescriptor*>(library + 1);
    const auto first = imports.size();
    for (size_t j = 0; j < library->numberOfImports; ++j) {
      const uint32_t address = records[j].firstThunk;
      if (address < image.base || uint64_t(address) + 4 > image.base + image.size)
        throw std::runtime_error("Import record outside the mapped image.");
      const auto symbol = image.symbols.find(address);
      if (symbol != image.symbols.end() && symbol->type == Symbol_Function) {
        if (imports.size() == first || imports.back().thunk) throw std::runtime_error("Orphan TU1 import thunk.");
        imports.back().thunk = address;
      } else {
        uint32_t value;
        // XenonUtils byte-swaps value records in place and replaces code records with host-dispatched thunks.
        std::memcpy(&value, image.data.get() + address - image.base, sizeof(value));
        if (value >> 24) throw std::runtime_error("Unrecognized TU1 import value record.");
        imports.push_back({address, 0, static_cast<uint16_t>(value), name == "xboxkrnl.exe"});
      }
    }
    library = reinterpret_cast<const Xex2ImportLibrary*>(records + library->numberOfImports);
  }
}

uint32_t Tu1Image::HeaderField(uint32_t key, uint32_t guest_header) const {
  for (size_t i = 0, count = ReadBe32(xex, 20); i < count; ++i) {
    const auto offset = 24 + i * 8;
    if (ReadBe32(xex, offset) != key) continue;
    const auto value = ReadBe32(xex, offset + 4);
    if ((key & 0xFF) == 0) return value;
    if ((key & 0xFF) == 1) return guest_header + static_cast<uint32_t>(offset + 4);
    return guest_header + value;
  }
  return 0;
}

std::span<const uint8_t> Tu1Image::Header() const { return std::span(xex).first(ReadBe32(xex, 8)); }

std::optional<Tu1Image::Resource> Tu1Image::FindXexResource(std::string_view name) const {
  const auto offset = HeaderField(XEX_HEADER_RESOURCE_INFO, 0);
  if (!offset) return std::nullopt;
  const auto header = Header();
  constexpr size_t kSizeField = 4, kRecordSize = 16;
  const auto size = ReadBe32(header, offset);
  if (size < kSizeField || size > header.size() - offset || (size - kSizeField) % kRecordSize)
    throw std::runtime_error("Invalid TU1 resource table.");
  for (size_t i = offset + kSizeField; i < offset + size; i += kRecordSize) {
    const std::string_view field(reinterpret_cast<const char*>(header.data() + i), 8);
    if (name != field.substr(0, field.find('\0'))) continue;
    const auto address = ReadBe32(header, i + 8);
    const auto length = ReadBe32(header, i + 12);
    if (address < image.base || uint64_t(address) + length > image.base + image.size)
      throw std::runtime_error("TU1 resource falls outside the mapped image.");
    return Resource{address, length};
  }
  return std::nullopt;
}

std::span<const uint8_t> Tu1Image::TlsData() const {
  const auto tls = HeaderField(XEX_HEADER_TLS_INFO, 0);
  const auto address = ReadBe32(xex, tls + 4);
  const auto size = ReadBe32(xex, tls + 12);
  if (!size) return {};
  if (address < image.base || uint64_t(address) + size > image.base + image.size || size > tls_static_size)
    throw std::runtime_error("Invalid TU1 TLS template.");
  return std::span(image.data.get() + address - image.base, size);
}

}  // namespace wrathfall::xenon
