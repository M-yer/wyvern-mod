#include "resolve.hpp"

#include <cstring>
#include <link.h>
#include <string_view>

namespace wyvern {
namespace {
constexpr Build builds[] = {
  {{0xc4,0x9c,0xfa,0x3e,0x05,0x86,0x91,0x04,0xc8,0x91,
    0x54,0x06,0xb8,0x86,0x59,0x45,0xb9,0xd9,0xc8,0xa7}, "1.26.70.3",
   0x135c3d00, 0x135c6430, 0x13fffa88, 0x135d0564, 0x135cb348,
   0x143c9520, 0x143c7670, 0x143c7658, 0x7abde04, 0x74ba1c4, 0x135b3d0c,
   0x907c930, 0x1180bafc, 0x8fe1730, 0x11806d8c, 0x11807208,
   {0x137b4760, 0x137b4690, 0x135ce3f4,
    {0xf00045d0, 0xf9424211, 0x91120210, 0xd61f0220},
    {0xf00045d0, 0xf9420e11, 0x91106210, 0xd61f0220}, {0x940798dc, 0x79421f33}}},
  {{0xfe,0x42,0xaf,0x05,0x77,0x97,0x17,0x40,0xc9,0x2f,
    0xf1,0x8c,0xd3,0x29,0x78,0xef,0x42,0x87,0xd8,0x24}, "1.26.71.1",
   0x135ea020, 0x135ec750, 0x14026c10, 0x135f6884, 0x135f1668,
   0x143f0700, 0x143ee860, 0x143ee848, 0x7ac3964, 0x74bfd24, 0x135da02c,
   0x90a1fd0, 0x11831db0, 0x9006dd0, 0x1182d040, 0x1182d4bc,
   {0x137da9b0, 0x137da8e0, 0x135f4714,
    {0x900045f0, 0xf9430a11, 0x91184210, 0xd61f0220},
    {0x900045f0, 0xf942d611, 0x9116a210, 0xd61f0220}, {0x940798a8, 0x79421f33}}},
};
// REPORT-2, factory +0x28. The destroy pair skips the two global-address instructions.
constexpr uint8_t factoryWindow[] = {
    0xe1,0x03,0x1f,0xaa, 0xa2,0x03,0xa0,0x72, 0xe3,0x03,0x1f,0xaa, 0xe4,0x03,0x1f,0xaa,
    0xe5,0x03,0x1f,0x2a, 0x09,0x01,0x40,0xf9, 0xe0,0x03,0x08,0xaa, 0x29,0x09,0x40,0xf9};
constexpr uint8_t destroyEntry[] = {
    0xfd,0x7b,0xbb,0xa9, 0xf9,0x0b,0x00,0xf9, 0xf8,0x5f,0x02,0xa9,
    0xf6,0x57,0x03,0xa9, 0xf4,0x4f,0x04,0xa9, 0xfd,0x03,0x00,0x91};
constexpr uint8_t destroyBody[] = {0x76,0x5a,0x47,0x91, 0xc8,0x5a,0x6c,0x39, 0x68,0x01,0x00,0x34};

template<class Visitor>
void eachMatch(Bytes code, Bytes pattern, Visitor visit) {
  size_t start = 0;
  while (start < code.size()) {
    auto *hit = static_cast<const uint8_t *>(
        memmem(code.data() + start, code.size() - start, pattern.data(), pattern.size()));
    if (!hit) break;
    size_t offset = hit - code.data();
    visit(offset);
    start = offset + 1;
  }
}
}  // namespace

const Build *matchBuild(Bytes notes) {
  while (notes.size() >= sizeof(Elf64_Nhdr)) {
    Elf64_Nhdr header;
    std::memcpy(&header, notes.data(), sizeof(header));
    notes = notes.subspan(sizeof(header));
    const size_t name = (size_t(header.n_namesz) + 3) & ~size_t(3);
    const size_t desc = (size_t(header.n_descsz) + 3) & ~size_t(3);
    if (name + desc > notes.size()) return nullptr;
    if (header.n_type == NT_GNU_BUILD_ID && header.n_namesz == 4 &&
        !std::memcmp(notes.data(), "GNU", 4)) {
      for (const auto &build : builds)
        if (header.n_descsz == sizeof(build.id) &&
            !std::memcmp(notes.data() + name, build.id, sizeof(build.id))) return &build;
      return nullptr;
    }
    notes = notes.subspan(name + desc);
  }
  return nullptr;
}

void Matches::scan(Bytes code, uintptr_t rva) {
  eachMatch(code, factoryWindow, [&](size_t pos) {
    if (pos >= 0x28 && (rva + pos) % 4 == 0) {
      ++factories;
      factory = rva + pos - 0x28;
    }
  });
  eachMatch(code, destroyEntry, [&](size_t pos) {
    if ((rva + pos) % 4 == 0 && code.size() - pos >= 32 + sizeof(destroyBody) &&
        !std::memcmp(code.data() + pos + 32, destroyBody, sizeof(destroyBody))) {
      ++destroys;
      destroy = rva + pos;
    }
  });
}

static Targets lookup(bool scan) {
  struct Request { Targets result; bool scan; } request{{}, scan};
  dl_iterate_phdr([](dl_phdr_info *info, size_t, void *out) {
    std::string_view path(info->dlpi_name ? info->dlpi_name : "");
    if (path.substr(path.rfind('/') + 1) != "libminecraftpe.so") return 0;
    auto base = info->dlpi_addr;
    std::span headers(info->dlpi_phdr, info->dlpi_phnum);
    auto bytes = [base](const Elf64_Phdr &p) {
      return Bytes(reinterpret_cast<const uint8_t *>(base + p.p_vaddr), p.p_filesz);
    };
    auto &req = *static_cast<Request *>(out);
    auto *res = &req.result;
    res->base = base;
    for (const auto &p : headers)
      if (p.p_type == PT_NOTE && (res->build = matchBuild(bytes(p)))) break;
    if (!res->build) {
      res->status = ResolveStatus::BuildIdMismatch;
      return 1;
    }
    if (!req.scan) return 1;
    Matches found;
    for (const auto &p : headers)
      if (p.p_type == PT_LOAD && (p.p_flags & (PF_R | PF_X)) == (PF_R | PF_X))
        found.scan(bytes(p), p.p_vaddr);
    res->matches = found;
    if (found.verified(*res->build)) {
      res->status = ResolveStatus::Ok;
      res->factory = reinterpret_cast<void *>(base + found.factory);
      res->destroy = reinterpret_cast<void *>(base + found.destroy);
    } else {
      res->status = ResolveStatus::SigMismatch;
    }
    return 1;
  }, &request);
  return request.result;
}

GameImage identifyGame() {
  const auto image = lookup(false);
  return {image.build, image.base};
}
Targets resolve() { return lookup(true); }
}  // namespace wyvern
