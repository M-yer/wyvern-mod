#pragma once
#include <vulkan/vulkan.h>
#include <cstddef>

namespace wyvern::vk {

struct PendingBufferCopy {
  VkBuffer src, dst;
  VkDeviceSize srcOffset, dstOffset, size;
  VkBufferUsageFlags usage;
  VkPipelineStageFlags srcStages;
};

struct BufferCopyBarriers {
  VkPipelineStageFlags preSrcStages = 0;
  VkAccessFlags preSrcAccess = 0;
  VkPipelineStageFlags postDstStages = 0;
  VkAccessFlags postDstAccess = 0;
};

inline BufferCopyBarriers computeBufferCopyBarriers(const PendingBufferCopy *copies, size_t count,
                                                    bool computeEnabled) {
  BufferCopyBarriers b{};
  b.postDstStages = VK_PIPELINE_STAGE_HOST_BIT;
  b.postDstAccess = VK_ACCESS_HOST_WRITE_BIT;
  for (size_t i = 0; i < count; ++i) {
    const auto &c = copies[i];
    VkPipelineStageFlags src = c.srcStages;
    if (!computeEnabled) src &= ~VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    b.preSrcStages |= src;
    if (c.usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) {
      b.postDstStages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
      b.postDstAccess |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    if (c.usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) {
      b.postDstStages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
      b.postDstAccess |= VK_ACCESS_INDEX_READ_BIT;
    }
    if (c.usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) {
      b.postDstStages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
      b.postDstAccess |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    if (c.usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) {
      b.postDstStages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
      if (computeEnabled) b.postDstStages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      b.postDstAccess |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    }
  }
  if (b.preSrcStages & (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT))
    b.preSrcAccess |= VK_ACCESS_SHADER_WRITE_BIT;
  if (b.preSrcStages & VK_PIPELINE_STAGE_TRANSFER_BIT)
    b.preSrcAccess |= VK_ACCESS_TRANSFER_WRITE_BIT;
  return b;
}

}  // namespace wyvern::vk
