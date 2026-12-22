#include "shader_blob.h"

#include <cstring>

namespace wyvern::vk {
namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

class ByteReader {
public:
  ByteReader(const uint8_t *data, size_t size) : data_(data), size_(size) {}

  size_t remaining() const { return size_ - pos_; }

  template <typename T>
  bool read(T &out) {
    if (remaining() < sizeof(T)) return false;
    std::memcpy(&out, data_ + pos_, sizeof(T));
    pos_ += sizeof(T);
    return true;
  }

  bool readBytes(void *dst, size_t n) {
    if (remaining() < n) return false;
    if (n > 0) std::memcpy(dst, data_ + pos_, n);
    pos_ += n;
    return true;
  }

  bool skip(size_t n) {
    if (remaining() < n) return false;
    pos_ += n;
    return true;
  }

private:
  const uint8_t *data_ = nullptr;
  size_t size_ = 0;
  size_t pos_ = 0;
};

template <typename T>
void appendPod(std::vector<uint8_t> &buf, const T &val) {
  const auto *p = reinterpret_cast<const uint8_t *>(&val);
  buf.insert(buf.end(), p, p + sizeof(T));
}

}  // namespace

const char *shaderStageName(ShaderStage stage) {
  switch (stage) {
    case ShaderStage::Vertex: return "vertex";
    case ShaderStage::Fragment: return "fragment";
    case ShaderStage::Compute: return "compute";
    default: return "unknown";
  }
}

bool parseBgfxShaderBlob(const uint8_t *data, size_t size, BgfxShaderBlob &out, std::string &errorOut) {
  out = BgfxShaderBlob{};
  if (!data || size < 14) {
    errorOut = "shader blob is null or smaller than minimum bgfx header (14 bytes)";
    return false;
  }

  ByteReader r(data, size);
  if (!r.read(out.magic)) {
    errorOut = "failed to read shader magic";
    return false;
  }

  if (!bgfx::isShaderBin(out.magic)) {
    errorOut = "invalid bgfx shader magic (expected VSH/FSH/CSH)";
    return false;
  }

  if (bgfx::isShaderType(out.magic, 'V')) {
    out.stage = ShaderStage::Vertex;
  } else if (bgfx::isShaderType(out.magic, 'F')) {
    out.stage = ShaderStage::Fragment;
  } else if (bgfx::isShaderType(out.magic, 'C')) {
    out.stage = ShaderStage::Compute;
  } else {
    errorOut = "unsupported shader stage magic";
    return false;
  }

  out.version = bgfx::getShaderVersion(out.magic);
  if ((out.stage == ShaderStage::Compute && out.version < 3) ||
      (out.stage == ShaderStage::Vertex && out.version < 5) ||
      (out.stage == ShaderStage::Fragment && out.version < 5)) {
    errorOut = "unsupported legacy bgfx shader version (" + std::to_string(out.version) + ")";
    return false;
  }

  if (!r.read(out.hashIn)) {
    errorOut = "truncated shader blob reading hashIn";
    return false;
  }

  if (out.version < 6) {
    out.hashOut = out.hashIn;
  } else {
    if (!r.read(out.hashOut)) {
      errorOut = "truncated shader blob reading hashOut";
      return false;
    }
  }

  uint16_t uniformCount = 0;
  if (!r.read(uniformCount)) {
    errorOut = "truncated shader blob reading uniform count";
    return false;
  }

  out.uniforms.reserve(uniformCount);
  for (uint16_t i = 0; i < uniformCount; ++i) {
    BgfxUniformDecl u{};
    uint8_t nameSize = 0;
    if (!r.read(nameSize)) {
      errorOut = "truncated shader blob reading uniform name length";
      return false;
    }
    u.name.resize(nameSize);
    if (!r.readBytes(u.name.data(), nameSize)) {
      errorOut = "truncated shader blob reading uniform name";
      return false;
    }
    if (!r.read(u.rawType) || !r.read(u.num) || !r.read(u.regIndex) || !r.read(u.regCount)) {
      errorOut = "truncated shader blob reading uniform metadata";
      return false;
    }
    if (out.version >= 8) {
      if (!r.read(u.texComponent) || !r.read(u.texDimension) || !r.read(u.texFormat)) {
        errorOut = "truncated shader blob reading v8+ texture metadata";
        return false;
      }
    }
    out.uniforms.push_back(std::move(u));
  }

  uint32_t shaderSize = 0;
  if (!r.read(shaderSize)) {
    errorOut = "truncated shader blob reading shader code size";
    return false;
  }
  if (shaderSize == 0 || shaderSize > r.remaining()) {
    errorOut = "invalid shader code size (" + std::to_string(shaderSize) + ", remaining=" +
               std::to_string(r.remaining()) + ")";
    return false;
  }

  out.code.resize(shaderSize);
  if (!r.readBytes(out.code.data(), shaderSize)) {
    errorOut = "truncated shader blob reading shader code";
    return false;
  }

  // bgfx appends a NUL terminator byte after the shader code payload.
  if (r.remaining() >= 1) {
    r.skip(1);
  }

  if (out.code.size() >= 4 && (out.code.size() % 4) == 0) {
    uint32_t firstWord = 0;
    std::memcpy(&firstWord, out.code.data(), sizeof(firstWord));
    out.payloadIsSpirv = (firstWord == kSpirvMagic);
  }

  // Optional trailing attribute list & uniform buffer byte size (present in bgfx v5+ blobs).
  if (r.remaining() >= 1) {
    uint8_t numAttrs = 0;
    if (r.read(numAttrs)) {
      if (r.remaining() >= static_cast<size_t>(numAttrs) * sizeof(uint16_t)) {
        out.attrIds.resize(numAttrs);
        for (uint8_t i = 0; i < numAttrs; ++i) {
          r.read(out.attrIds[i]);
        }
      }
    }
  }

  if (r.remaining() >= sizeof(uint16_t)) {
    r.read(out.uniformBufferSize);
  }

  return true;
}

std::vector<uint8_t> buildBgfxShaderBlob(ShaderStage stage,
                                         uint8_t version,
                                         uint32_t hashIn,
                                         const std::vector<BgfxUniformDecl> &uniforms,
                                         const std::string &glslSource,
                                         const std::vector<uint16_t> &attrIds,
                                         uint16_t uniformBufferSize) {
  std::vector<uint8_t> buf;
  char tag = 'V';
  if (stage == ShaderStage::Fragment) tag = 'F';
  else if (stage == ShaderStage::Compute) tag = 'C';

  const uint32_t magic = BX_MAKEFOURCC(tag, 'S', 'H', version);
  appendPod(buf, magic);
  appendPod(buf, hashIn);
  if (version >= 6) {
    appendPod(buf, hashIn);
  }

  const uint16_t count = static_cast<uint16_t>(uniforms.size());
  appendPod(buf, count);
  for (const auto &u : uniforms) {
    const uint8_t nameLen = static_cast<uint8_t>(u.name.size() > 255 ? 255 : u.name.size());
    appendPod(buf, nameLen);
    buf.insert(buf.end(), u.name.begin(), u.name.begin() + nameLen);
    appendPod(buf, u.rawType);
    appendPod(buf, u.num);
    appendPod(buf, u.regIndex);
    appendPod(buf, u.regCount);
    if (version >= 8) {
      appendPod(buf, u.texComponent);
      appendPod(buf, u.texDimension);
      appendPod(buf, u.texFormat);
    }
  }

  const uint32_t codeSize = static_cast<uint32_t>(glslSource.size());
  appendPod(buf, codeSize);
  buf.insert(buf.end(), glslSource.begin(), glslSource.end());
  buf.push_back(0);  // NUL terminator per bgfx binary layout

  const uint8_t numAttrs = static_cast<uint8_t>(attrIds.size() > 255 ? 255 : attrIds.size());
  appendPod(buf, numAttrs);
  for (uint8_t i = 0; i < numAttrs; ++i) {
    appendPod(buf, attrIds[i]);
  }
  appendPod(buf, uniformBufferSize);
  return buf;
}

}  // namespace wyvern::vk
