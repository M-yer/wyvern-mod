#include "boost/game_sigs.hpp"
#include "loader/resolve.hpp"
#include "opt/opt_sigs.hpp"
#include "turbo/sites.hpp"

#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

using wyvern::Bytes;

namespace {
// Independent goldens, in Build field order (excluding ID/version and guard words).
struct Fixture {
  const char *version;
  std::array<uintptr_t, 19> addresses;
  uintptr_t creator, frameBuilder;
  std::array<uintptr_t, 13> optAddresses;
};
constexpr Fixture fixtures[] = {
  {"70.3", {0x135c3d00, 0x135c6430, 0x13fffa88, 0x135d0564, 0x135cb348,
            0x143c9520, 0x143c7670, 0x143c7658, 0x7abde04, 0x74ba1c4, 0x135b3d0c,
            0x907c930, 0x1180bafc, 0x8fe1730, 0x11806d8c, 0x11807208,
            0x137b4760, 0x137b4690, 0x135ce3f4}, 0x1410c308, 0x13f7c0b0,
           {0x09ed603c, 0x0ad58ba4, 0x0adcca68, 0x118478c0,
            0x0ad938b4, 0x0ad938e8, 0x0ad939b0, 0x0ad947f8, 0x0ad951fc, 0x0ad95278,
            0x0ad7fe58, 0x0ad9e2ec, 0x0ad5be08}},
  {"71.1", {0x135ea020, 0x135ec750, 0x14026c10, 0x135f6884, 0x135f1668,
            0x143f0700, 0x143ee860, 0x143ee848, 0x7ac3964, 0x74bfd24, 0x135da02c,
            0x90a1fd0, 0x11831db0, 0x9006dd0, 0x1182d040, 0x1182d4bc,
            0x137da9b0, 0x137da8e0, 0x135f4714}, 0x141334c8, 0x13fa3238,
           {0x09efbac8, 0x0ad7e660, 0x0adf2524, 0x1186db74,
            0x0adb9370, 0x0adb93a4, 0x0adb946c, 0x0adba2b4, 0x0adbacb8, 0x0adbad34,
            0x0ada5914, 0x0adc3da8, 0x0ad818c4}},
};

uint32_t word(Bytes code, size_t at) {
  assert(at + 4 <= code.size());
  uint32_t value;
  std::memcpy(&value, code.data() + at, 4);
  return value;
}

// Positive page displacements in these images. Require the same base register.
uintptr_t global(Bytes code, size_t at, size_t gap = 4, bool memory = false) {
  auto page = word(code, at), op = word(code, at + gap);
  assert((page & 0x9f000000) == 0x90000000 && (page & 31) == ((op >> 5) & 31));
  if (memory) assert((op & 0x3f000000) == 0x39000000); // integer LDR/STR, unsigned offset
  else assert((op & 0xffc00000) == 0x91000000);
  auto pages = ((page >> 29) & 3) | (((page >> 5) & 0x7ffff) << 2);
  return (at & ~size_t(4095)) + pages * 4096 + (((op >> 10) & 4095) << (memory ? op >> 30 : 0));
}

void unique(Bytes code, size_t expected, Bytes pattern, Bytes mask = {}) {
  // Search the longest literal run, then check wildcard-separated pieces.
  size_t start = 0, length = 0, run = 0;
  for (size_t i = 0; i < pattern.size(); ++i) {
    run = mask.empty() || mask[i] ? run + 1 : 0;
    if (run > length) { length = run; start = i + 1 - run; }
  }
  assert(length);
  unsigned hits = 0;
  for (size_t pos = start; pos < code.size();) {
    auto *p = static_cast<const uint8_t *>(memmem(code.data() + pos, code.size() - pos,
                                                 pattern.data() + start, length));
    if (!p) break;
    pos = p - code.data() + 1;
    size_t at = pos - 1 - start;
    if (at + pattern.size() > code.size()) break;
    size_t i = 0;
    while (i < pattern.size() && ((!mask.empty() && !mask[i]) || pattern[i] == code[at + i])) ++i;
    if (i == pattern.size()) {
      if (at != expected) fprintf(stderr, "expected %#zx, also matched %#zx\n", expected, at);
      assert(at == expected);
      ++hits;
    }
  }
  if (hits != 1) fprintf(stderr, "%#zx: %u hits\n", expected, hits);
  assert(hits == 1);
}

void boostSignature(Bytes code, size_t at, const char *signature, bool chain = false) {
  std::istringstream input(signature);
  std::vector<uint8_t> pattern, mask;
  for (std::string token; input >> token;) {
    mask.push_back(token != "?");
    pattern.push_back(token == "?" ? 0 : std::stoul(token, nullptr, 16));
  }
  unique(code, at, pattern, mask);
  if (chain) unique(code, at + 16, Bytes(pattern).subspan(16), Bytes(mask).subspan(16));
}

struct Reference {
  std::vector<std::array<uint8_t, 32>> windows;
  std::array<uintptr_t, 59> slotOffsets{};
};

void verify(Bytes file, Bytes code, const wyvern::Build &b, const Fixture &f, Reference &reference) {
  const auto &s = b.turbo;
  const std::array actual{b.factory, b.destroy, b.glTable, b.flip, b.submit, b.platformData,
                          b.caps, b.allocator, b.astc, b.bimg, b.shutdownEnd, b.resize, b.endFrame,
                          b.refresh, b.setResolution, b.setRenderResolution,
                          s.viewportPlt, s.bindPlt, s.viewportReturn};
  assert(actual == f.addresses && b.version == std::string("1.26.") + f.version);
  assert(global(code, b.factory + 0x18, 12, true) == b.allocator);
  assert(global(code, b.factory + 0x4c) == b.glTable);
  assert(global(code, b.factory + 0x1964) == b.caps);
  assert(global(code, b.shutdownEnd + 0x10) == f.creator);
  assert(global(code, b.shutdownEnd + 0xb1c) == b.platformData);
  assert(global(code, b.shutdownEnd + 0xb88) == b.caps);
  assert(global(code, b.flip + 0x39fc, 4, true) == b.platformData + 8);
  // Independent accesses to supported, vendor, depth/origin and device limits.
  assert(global(code, b.factory - 0x7c34, 4, true) == b.caps + 0x238);
  assert(global(code, b.factory + 0xb98, 4, true) == b.caps + 0x240);
  assert(global(code, b.factory + 0x2020, 12, true) == b.caps + 0x470);
  assert(global(code, b.factory - 0x13544, 4, true) == b.caps + 0x1558);
  assert(global(code, b.factory + 0x1cd0, 8, true) == b.caps + 0x1564);
  const auto init = b.shutdownEnd + 0xb88;
  assert(word(code, init + 0x30) == 0x5282a809); // mov w9, #0x1540
  assert(word(code, init + 0x3c) == 0x3d8552a0); // str q0, [x21,#0x1540] includes +1548/+154c
  assert(word(code, init + 0x44) == 0x8b0902a8); // x8 = x21 + x9
  assert(word(code, init + 0x54) == 0x3c834100); // stur q0, [x8,#0x34] includes +1578
  assert(word(code, b.factory + 0x1984) == 0xf101771f); // 93 formats
  assert(word(code, b.factory + 0x1988) == 0x792b6115); // strh at +15b0
  assert(word(code, b.submit + 0x306c) == 0xf9408b28); // View::rect at +110 in x25
  assert(wyvern::turbo::sitesMatch(reinterpret_cast<uintptr_t>(code.data()), s));
  assert(s.viewportReturn - 4 + (s.call[0] & 0x3ffffff) * 4 == s.viewportPlt);
  unique(code, s.viewportPlt, code.subspan(s.viewportPlt, 16));
  unique(code, s.bindPlt, code.subspan(s.bindPlt, 16));

  // Same instruction windows in both versions. Keep only the small reference
  // windows between mappings. None includes a relocated operand.
  const bool capture = reference.windows.empty();
  size_t index = 0;
  for (size_t at : {b.flip, b.submit + 8, b.astc + 8, b.bimg + 4, b.shutdownEnd + 24,
                    s.viewportReturn, b.factory + 0x196c, b.shutdownEnd + 0xb40,
                    b.submit + 0x9e8, b.submit + 0xcec, b.submit + 0xf00, // item & bind bases, item stride
                    b.submit + 0x25e8, b.submit + 0x2620, b.submit + 0x3410, // draw/compute bindings
                    b.submit + 0x9a4, b.submit + 0x180}) {
    if (capture) {
      reference.windows.emplace_back();
      std::memcpy(reference.windows.back().data(), code.data() + at, 32);
    }
    unique(code, at, reference.windows.at(index++));
  }
  namespace sig = wyvern::boost::game::sig;
  boostSignature(code, b.resize, sig::ResizeLambdaRun, true);
  boostSignature(code, b.endFrame, sig::FrameBuilderEndFrame, true);
  boostSignature(code, b.refresh, sig::MinecraftGameRefreshSize);
  boostSignature(code, b.setResolution, sig::FrameBuilderSetResolution);
  boostSignature(code, b.setRenderResolution, sig::FrameBuilderSetRenderResolution);

  namespace osig = wyvern::opt::sig;
  const std::array<const char *, 13> optSigs = {
      osig::GetLayerMask, osig::MaterialLookup, osig::SortVisibleChunks, osig::RenderStageSubmit,
      osig::StageParticleA, osig::StageParticleB, osig::StageActorShadow, osig::StageClouds,
      osig::StageWeatherA, osig::StageWeatherB, osig::AnimTexUpdateGate,
      osig::ActorRender, osig::BlockActorRender};
  for (size_t i = 0; i < optSigs.size(); ++i) {
    boostSignature(code, f.optAddresses[i], optSigs[i]);
  }

  const auto &elf = *reinterpret_cast<const Elf64_Ehdr *>(file.data());
  assert(elf.e_shoff + elf.e_shnum * sizeof(Elf64_Shdr) <= file.size());
  std::span sections(reinterpret_cast<const Elf64_Shdr *>(file.data() + elf.e_shoff), elf.e_shnum);
  struct Slot { uintptr_t address, value; unsigned hits{}; };
  Slot slots[] = {{b.glTable + 7*8, b.flip}, {b.glTable + 51*8, b.submit},
                  {f.creator + 7*40, b.factory}, {f.creator + 7*40 + 8, b.destroy},
                  {f.frameBuilder + 0x98, b.endFrame}, {f.frameBuilder + 0xf8, b.setResolution},
                  {f.frameBuilder + 0x100, b.setRenderResolution}};
  std::array<unsigned, 59> slotCount{};
  unsigned viewport = 0, bind = 0;
  for (auto &section : sections) {
    if (section.sh_type != SHT_RELA) continue;
    assert(section.sh_offset + section.sh_size <= file.size());
    auto *rel = reinterpret_cast<const Elf64_Rela *>(file.data() + section.sh_offset);
    for (auto &r : std::span(rel, section.sh_size / sizeof(*rel))) {
      if (ELF64_R_TYPE(r.r_info) == R_AARCH64_RELATIVE) {
        if (r.r_offset >= b.glTable && r.r_offset < b.glTable + 8 * slotCount.size()) {
          const auto index = (r.r_offset - b.glTable) / 8;
          const uintptr_t offset = r.r_addend - b.factory;
          if (capture) reference.slotOffsets[index] = offset;
          assert(reference.slotOffsets[index] == offset);
          ++slotCount[index];
        }
        for (auto &slot : slots)
          if (r.r_offset == slot.address && uintptr_t(r.r_addend) == slot.value) ++slot.hits;
      } else if (ELF64_R_TYPE(r.r_info) == R_AARCH64_JUMP_SLOT) {
        auto &sym = sections[section.sh_link];
        auto *symbols = reinterpret_cast<const Elf64_Sym *>(file.data() + sym.sh_offset);
        auto *names = reinterpret_cast<const char *>(file.data() + sections[sym.sh_link].sh_offset);
        auto *name = names + symbols[ELF64_R_SYM(r.r_info)].st_name;
        if (!strcmp(name, "glViewport") && r.r_offset == global(code, s.viewportPlt, 4, true)) ++viewport;
        if (!strcmp(name, "glBindFramebuffer") && r.r_offset == global(code, s.bindPlt, 4, true)) ++bind;
      }
    }
  }
  for (auto hits : slotCount) assert(hits == 1);
  for (auto &slot : slots) assert(slot.hits == 1);
  assert(viewport == 1 && bind == 1);
}
}  // namespace

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  struct Image { const char *version; uintptr_t factory; const Fixture *fixture{}; };
  Reference reference;
  for (auto image : {Image{"52.3", 0x113d6b34}, {"60.4", 0x11d9f74c}, {"66.1", 0x11da02ac},
                     {"70.3", 0x135c3d00, fixtures}, {"71.1", 0x135ea020, fixtures + 1}}) {
    auto path = std::string(argv[1]) + "/mcpe-1.26." + image.version + "/libminecraftpe.so";
    int fd = open(path.c_str(), O_RDONLY);
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) || st.st_size < long(sizeof(Elf64_Ehdr))) {
      perror(path.c_str());
      return 2;
    }
    auto *file = static_cast<const uint8_t *>(mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0));
    close(fd);
    if (file == MAP_FAILED) return 2;
    auto &elf = *reinterpret_cast<const Elf64_Ehdr *>(file);
    if (elf.e_machine != EM_AARCH64 || elf.e_phoff > size_t(st.st_size) ||
        sizeof(Elf64_Phdr) * elf.e_phnum > st.st_size - elf.e_phoff) return 2;
    const wyvern::Build *build = nullptr;
    Bytes code;
    wyvern::Matches matches;
    for (auto &p : std::span(reinterpret_cast<const Elf64_Phdr *>(file + elf.e_phoff), elf.e_phnum)) {
      if (p.p_offset > size_t(st.st_size) || p.p_filesz > st.st_size - p.p_offset) return 2;
      Bytes data(file + p.p_offset, p.p_filesz);
      if (p.p_type == PT_NOTE && !build) build = wyvern::matchBuild(data);
      if (p.p_type == PT_LOAD && (p.p_flags & PF_X)) {
        matches.scan(data, p.p_vaddr);
        if (!p.p_vaddr) code = data;
      }
    }
    assert(bool(build) == bool(image.fixture));
    assert(matches.factories == 1 && matches.destroys == 1 && matches.factory == image.factory &&
           matches.destroy == image.factory + 0x2730);
    if (build) {
      assert(matches.verified(*build) && code.size() >= build->turbo.viewportPlt + 16);
      verify({file, size_t(st.st_size)}, code, *build, *image.fixture, reference);
    }
    munmap(const_cast<uint8_t *>(file), st.st_size);
    printf("1.26.%s factory=%#lx destroy=%#lx %s PASS\n", image.version, matches.factory,
           matches.destroy, build ? "renderer, layout, Boost, Turbo" : "inactive");
  }
}
