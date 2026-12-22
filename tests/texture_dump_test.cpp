#include "vk/texture_dump.h"

#include <cstdio>
#include <cstdlib>

using namespace wyvern::texdump;

static void check(bool ok, const char *what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
  }
}
static uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

int main() {
  const uint8_t msg[] = "123456789";
  check(crc32(msg, 9) == 0xCBF43926u, "crc32 vector");
  check(adler32(msg, 9) == 0x091E01DEu, "adler32 vector");

  const uint8_t px[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 1, 2, 3, 4};
  const auto png = encodePng(px, 2, 2);
  const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  check(png.size() > 8 && std::equal(sig, sig + 8, png.begin()), "signature");
  check(be32(&png[8]) == 13 && std::equal(&png[12], &png[16], "IHDR"), "IHDR chunk");
  check(be32(&png[16]) == 2 && be32(&png[20]) == 2, "IHDR size");
  check(png[24] == 8 && png[25] == 6, "IHDR depth/colour type");
  check(be32(&png[29]) == crc32(&png[12], 17), "IHDR crc");
  const uint32_t idatLen = be32(&png[33]);
  check(std::equal(&png[37], &png[41], "IDAT"), "IDAT chunk");
  check(be32(&png[41 + idatLen]) == crc32(&png[37], 4 + idatLen), "IDAT crc");
  // zlib: header, one stored final block (2 rows * (1 + 8) = 18 bytes), adler of the filtered rows.
  const uint8_t *z = &png[41];
  check(z[0] == 0x78 && z[2] == 1 && z[3] == 18 && z[4] == 0, "zlib stored block");
  std::vector<uint8_t> raw(z + 7, z + 7 + 18);
  check(raw[0] == 0 && raw[9] == 0 && raw[1] == 255 && raw[10] == 0 && raw[17] == 4, "scanlines");
  check(be32(z + 7 + 18) == adler32(raw.data(), raw.size()), "adler32");
  const size_t end = 41 + idatLen + 4;
  check(be32(&png[end]) == 0 && std::equal(&png[end + 4], &png[end + 8], "IEND"), "IEND");
  check(png.size() == end + 12, "no trailing bytes");
  std::puts("texture_dump_test OK");
}
