#pragma once

#include "abi/rd_1_26_70.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

namespace wyvern::adapter {

namespace rd = wyvern::abi::rd_1_26_70;

struct BufferMeta {
  uint32_t size = 0;
  uint32_t stride = 0;
  uint16_t layoutHandle = rd::kInvalidHandle;
  uint16_t flags = 0;
  bool dynamic = false;
};

struct ProgramMeta {
  uint16_t vsh = rd::kInvalidHandle;
  uint16_t fsh = rd::kInvalidHandle;
};

struct TextureMeta {
  uint32_t flags = 0;
  bool external = false;
  bool externalOes = false;
  uintptr_t externalPtr = 0;
};

struct FrameBufferMeta {
  uint8_t numAttachments = 0;
  bool isWindow = false;
  void *nativeWindow = nullptr;  // Identity only, never dereferenced.
  uint16_t width = 0;
  uint16_t height = 0;
};

struct UniformMeta {
  rd::UniformType type = rd::UniformType::End;
  uint16_t num = 0;
  std::string name;
};

// RenderDragon 1.26.70.3 VertexLayout (0x54 bytes):
// +0x00 hash (u32), +0x04 stride (u16), +0x06 offset[19] (38B), +0x2c attributes[19] (38B), +0x52 pad (2B).
struct DecodedVertexLayout {
  uint32_t hash = 0;
  uint16_t stride = 0;
  uint16_t offset[19] = {};
  uint16_t attributes[19] = {};
};

inline DecodedVertexLayout decodeRdVertexLayout(const rd::VertexLayout &raw) {
  DecodedVertexLayout out{};
  const auto *bytes = reinterpret_cast<const uint8_t *>(&raw);
  std::memcpy(&out.hash, bytes + 0x00, sizeof(uint32_t));
  std::memcpy(&out.stride, bytes + 0x04, sizeof(uint16_t));
  std::memcpy(out.offset, bytes + 0x06, sizeof(out.offset));
  std::memcpy(out.attributes, bytes + 0x2c, sizeof(out.attributes));
  return out;
}

struct ResourceCounts {
  size_t indexBuffers = 0;
  size_t vertexBuffers = 0;
  size_t vertexLayouts = 0;
  size_t shaders = 0;
  size_t programs = 0;
  size_t textures = 0;
  size_t storageBuffers = 0;
  size_t frameBuffers = 0;
  size_t uniforms = 0;
};

// Pure handle-table tracker for all 59-slot RenderDragon resource namespaces.
// Host-testable and used by the Vulkan adapter to mirror handle lifetimes & metadata.
class ResourceTable {
public:
  void clear() {
    indexBuffers_.clear();
    vertexBuffers_.clear();
    vertexLayouts_.clear();
    shaders_.clear();
    programs_.clear();
    textures_.clear();
    storageBuffers_.clear();
    frameBuffers_.clear();
    uniforms_.clear();
    viewNames_.clear();
  }

  void registerIndexBuffer(uint16_t h, uint32_t size, uint16_t flags, bool dynamic) {
    if (h == rd::kInvalidHandle) return;
    indexBuffers_[h] = BufferMeta{size, 0, rd::kInvalidHandle, flags, dynamic};
  }
  void unregisterIndexBuffer(uint16_t h) { indexBuffers_.erase(h); }
  const BufferMeta *findIndexBuffer(uint16_t h) const {
    auto it = indexBuffers_.find(h);
    return it != indexBuffers_.end() ? &it->second : nullptr;
  }

  void registerVertexBuffer(uint16_t h, uint32_t size, uint16_t layout, uint16_t flags, bool dynamic) {
    if (h == rd::kInvalidHandle) return;
    vertexBuffers_[h] = BufferMeta{size, 0, layout, flags, dynamic};
  }
  void unregisterVertexBuffer(uint16_t h) { vertexBuffers_.erase(h); }
  const BufferMeta *findVertexBuffer(uint16_t h) const {
    auto it = vertexBuffers_.find(h);
    return it != vertexBuffers_.end() ? &it->second : nullptr;
  }

  void registerVertexLayout(uint16_t h, const rd::VertexLayout &raw) {
    if (h == rd::kInvalidHandle) return;
    vertexLayouts_[h] = decodeRdVertexLayout(raw);
  }
  void unregisterVertexLayout(uint16_t h) { vertexLayouts_.erase(h); }
  const DecodedVertexLayout *findVertexLayout(uint16_t h) const {
    auto it = vertexLayouts_.find(h);
    return it != vertexLayouts_.end() ? &it->second : nullptr;
  }

  void registerShader(uint16_t h) {
    if (h != rd::kInvalidHandle) shaders_[h] = true;
  }
  void unregisterShader(uint16_t h) { shaders_.erase(h); }
  bool hasShader(uint16_t h) const { return shaders_.find(h) != shaders_.end(); }

  void registerProgram(uint16_t h, uint16_t vsh, uint16_t fsh) {
    if (h == rd::kInvalidHandle) return;
    programs_[h] = ProgramMeta{vsh, fsh};
  }
  void unregisterProgram(uint16_t h) { programs_.erase(h); }
  const ProgramMeta *findProgram(uint16_t h) const {
    auto it = programs_.find(h);
    return it != programs_.end() ? &it->second : nullptr;
  }

  void registerTexture(uint16_t h, uint32_t flags, bool external = false, uintptr_t ptr = 0, bool oes = false) {
    if (h == rd::kInvalidHandle) return;
    textures_[h] = TextureMeta{flags, external, oes, ptr};
  }
  void overrideTextureInternal(uint16_t h, uintptr_t ptr, bool oes) {
    if (h == rd::kInvalidHandle) return;
    auto &t = textures_[h];
    t.external = true;
    t.externalOes = oes;
    t.externalPtr = ptr;
  }
  void unregisterTexture(uint16_t h) { textures_.erase(h); }
  const TextureMeta *findTexture(uint16_t h) const {
    auto it = textures_.find(h);
    return it != textures_.end() ? &it->second : nullptr;
  }

  void registerStorageBuffer(uint16_t h, uint32_t size, uint32_t stride, uint16_t flags) {
    if (h == rd::kInvalidHandle) return;
    storageBuffers_[h] = BufferMeta{size, stride, rd::kInvalidHandle, flags, true};
  }
  void unregisterStorageBuffer(uint16_t h) { storageBuffers_.erase(h); }
  const BufferMeta *findStorageBuffer(uint16_t h) const {
    auto it = storageBuffers_.find(h);
    return it != storageBuffers_.end() ? &it->second : nullptr;
  }

  void registerFrameBuffer(uint16_t h, uint8_t numAtt, bool isWin, uint16_t w = 0, uint16_t hgt = 0,
                           void *nativeWindow = nullptr) {
    if (h == rd::kInvalidHandle) return;
    frameBuffers_[h] = FrameBufferMeta{numAtt, isWin, nativeWindow, w, hgt};
  }
  void unregisterFrameBuffer(uint16_t h) { frameBuffers_.erase(h); }
  const FrameBufferMeta *findFrameBuffer(uint16_t h) const {
    auto it = frameBuffers_.find(h);
    return it != frameBuffers_.end() ? &it->second : nullptr;
  }

  void registerUniform(uint16_t h, rd::UniformType type, uint16_t num, const char *name) {
    if (h == rd::kInvalidHandle) return;
    uniforms_[h] = UniformMeta{type, num, name ? name : ""};
  }
  void unregisterUniform(uint16_t h) { uniforms_.erase(h); }
  const UniformMeta *findUniform(uint16_t h) const {
    auto it = uniforms_.find(h);
    return it != uniforms_.end() ? &it->second : nullptr;
  }

  void setViewName(uint16_t viewId, const char *name) {
    if (viewId < rd::kMaxViews && name) viewNames_[viewId] = name;
  }

  ResourceCounts counts() const {
    return ResourceCounts{
        .indexBuffers = indexBuffers_.size(),
        .vertexBuffers = vertexBuffers_.size(),
        .vertexLayouts = vertexLayouts_.size(),
        .shaders = shaders_.size(),
        .programs = programs_.size(),
        .textures = textures_.size(),
        .storageBuffers = storageBuffers_.size(),
        .frameBuffers = frameBuffers_.size(),
        .uniforms = uniforms_.size(),
    };
  }

private:
  std::unordered_map<uint16_t, BufferMeta> indexBuffers_;
  std::unordered_map<uint16_t, BufferMeta> vertexBuffers_;
  std::unordered_map<uint16_t, DecodedVertexLayout> vertexLayouts_;
  std::unordered_map<uint16_t, bool> shaders_;
  std::unordered_map<uint16_t, ProgramMeta> programs_;
  std::unordered_map<uint16_t, TextureMeta> textures_;
  std::unordered_map<uint16_t, BufferMeta> storageBuffers_;
  std::unordered_map<uint16_t, FrameBufferMeta> frameBuffers_;
  std::unordered_map<uint16_t, UniformMeta> uniforms_;
  std::unordered_map<uint16_t, std::string> viewNames_;
};

}  // namespace wyvern::adapter
