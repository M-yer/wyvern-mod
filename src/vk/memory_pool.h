#pragma once
#include <vulkan/vulkan.h>
#include <iterator>
#include <map>

namespace wyvern::vk {

// First-fit free list over one VkDeviceMemory block. Drivers may cap live allocations at 4096
// (maxMemoryAllocationCount) and a modded world needs about that many buffers and textures.
class RangeAllocator {
 public:
  explicit RangeAllocator(VkDeviceSize capacity) : capacity_(capacity) { free_[0] = capacity; }

  bool allocate(VkDeviceSize size, VkDeviceSize alignment, VkDeviceSize &offset) {
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      const auto [start, length] = *it;
      const VkDeviceSize aligned = (start + alignment - 1) / alignment * alignment;
      const VkDeviceSize pad = aligned - start;
      if (length < pad || length - pad < size) continue;
      free_.erase(it);
      if (pad) free_[start] = pad;
      if (length - pad > size) free_[aligned + size] = length - pad - size;
      offset = aligned;
      return true;
    }
    return false;
  }

  void release(VkDeviceSize offset, VkDeviceSize size) {
    auto it = free_.emplace(offset, size).first;
    const auto next = std::next(it);
    if (next != free_.end() && offset + size == next->first) {
      it->second += next->second;
      free_.erase(next);
    }
    if (it != free_.begin()) {
      const auto prev = std::prev(it);
      if (prev->first + prev->second == offset) {
        prev->second += it->second;
        free_.erase(it);
      }
    }
  }

  bool empty() const { return free_.size() == 1 && free_.begin()->second == capacity_; }

 private:
  VkDeviceSize capacity_;
  std::map<VkDeviceSize, VkDeviceSize> free_;  // offset -> length
};

struct MemoryBlock {
  VkDeviceMemory memory;
  uint32_t type;
  bool host;
  uint8_t *mapped;
  RangeAllocator ranges;
};

struct MemorySlice {
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize offset = 0, size = 0;
  uint8_t *mapped = nullptr;     // host slices stay mapped for their whole life
  MemoryBlock *block = nullptr;  // null: dedicated allocation
  explicit operator bool() const { return memory != VK_NULL_HANDLE; }
};

}  // namespace wyvern::vk
