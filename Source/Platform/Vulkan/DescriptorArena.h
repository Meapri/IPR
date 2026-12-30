//
//  Created by ktiays on 2026/11/11.
//  Copyright (c) 2026 ktiays. All rights reserved.
//

#pragma once

#include "Vulkan/Device.h"
#include "Vulkan/UploadArena.h"
#include <vulkan/vulkan.h>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace ipr::vulkan {

struct DescriptorBinding {
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize range = 0;
    VkImageView imageView = VK_NULL_HANDLE;
    VkImageLayout imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkSampler sampler = VK_NULL_HANDLE;

    static DescriptorBinding uniformBuffer(uint32_t binding, const BufferAllocation &slice) {
        return uniformBuffer(binding, slice.buffer, slice.offset, slice.size);
    }

    static DescriptorBinding uniformBuffer(
        uint32_t binding,
        VkBuffer buffer,
        VkDeviceSize offset,
        VkDeviceSize range
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        result.buffer = buffer;
        result.offset = offset;
        result.range = range;
        return result;
    }

    static DescriptorBinding storageBuffer(uint32_t binding, const BufferAllocation &slice) {
        return storageBuffer(binding, slice.buffer, slice.offset, slice.size);
    }

    static DescriptorBinding storageBuffer(
        uint32_t binding,
        VkBuffer buffer,
        VkDeviceSize offset,
        VkDeviceSize range
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        result.buffer = buffer;
        result.offset = offset;
        result.range = range;
        return result;
    }

    static DescriptorBinding combinedImageSampler(
        uint32_t binding,
        VkImageView view,
        VkSampler sampler,
        VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        result.imageView = view;
        result.imageLayout = layout;
        result.sampler = sampler;
        return result;
    }

    static DescriptorBinding sampledImage(
        uint32_t binding,
        VkImageView view,
        VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        result.imageView = view;
        result.imageLayout = layout;
        return result;
    }

    static DescriptorBinding storageImage(
        uint32_t binding,
        VkImageView view,
        VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        result.imageView = view;
        result.imageLayout = layout;
        return result;
    }

    static DescriptorBinding standaloneSampler(uint32_t binding, VkSampler sampler) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_SAMPLER;
        result.sampler = sampler;
        return result;
    }

    static DescriptorBinding inputAttachment(
        uint32_t binding,
        VkImageView view,
        VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL
    ) {
        DescriptorBinding result;
        result.binding = binding;
        result.type = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        result.imageView = view;
        result.imageLayout = layout;
        return result;
    }
};

/// Allocates transient `VkDescriptorSet`s from growable `VkDescriptorPool` chunks and resets them
/// behind `Device::retire` once the frame's GPU submission completes.
class DescriptorArena {
public:
    explicit DescriptorArena(Device &device);
    ~DescriptorArena();

    DescriptorArena(const DescriptorArena &) = delete;
    DescriptorArena &operator=(const DescriptorArena &) = delete;

    VkDescriptorSet allocate(VkDescriptorSetLayout layout, std::span<const DescriptorBinding> bindings);
    VkDescriptorSet allocate(VkDescriptorSetLayout layout, std::initializer_list<DescriptorBinding> bindings) {
        return allocate(layout, std::span<const DescriptorBinding>(bindings.begin(), bindings.size()));
    }

    void endFrame();
    void purge();

    uint64_t allocationsAndReset() {
        const uint64_t count = allocationsSinceReset_;
        allocationsSinceReset_ = 0;
        return count;
    }

    uint64_t cacheHitsAndReset() {
        const uint64_t count = cacheHitsSinceReset_;
        cacheHitsSinceReset_ = 0;
        return count;
    }

private:
    struct SingleImageKey {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        uint32_t binding = 0;
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        VkImageView imageView = VK_NULL_HANDLE;
        VkSampler sampler = VK_NULL_HANDLE;
        VkImageLayout imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        bool operator==(const SingleImageKey &) const = default;
    };

    struct SingleImageKeyHash {
        size_t operator()(const SingleImageKey &key) const noexcept {
            size_t h = std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.layout));
            h ^= std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.imageView)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.sampler)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= (static_cast<size_t>(key.binding) << 8) ^ (static_cast<size_t>(key.type) << 4) ^ static_cast<size_t>(key.imageLayout);
            return h;
        }
    };

    struct SingleBufferKey {
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        uint32_t binding = 0;
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        VkDeviceSize range = 0;

        bool operator==(const SingleBufferKey &) const = default;
    };

    struct SingleBufferKeyHash {
        size_t operator()(const SingleBufferKey &key) const noexcept {
            size_t h = std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.layout));
            h ^= std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.buffer)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= std::hash<uint64_t>{}(static_cast<uint64_t>(key.offset)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= std::hash<uint64_t>{}(static_cast<uint64_t>(key.range)) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= (static_cast<size_t>(key.binding) << 4) ^ static_cast<size_t>(key.type);
            return h;
        }
    };

    VkDescriptorPool createPool();

    struct PoolState {
        bool alive = true;
        std::vector<VkDescriptorPool> freePools;
    };

    Device &device_;
    std::vector<VkDescriptorPool> activePools_;
    std::shared_ptr<PoolState> poolState_;
    std::unordered_map<SingleImageKey, VkDescriptorSet, SingleImageKeyHash> singleImageCache_;
    std::unordered_map<SingleBufferKey, VkDescriptorSet, SingleBufferKeyHash> singleBufferCache_;
    uint64_t allocationsSinceReset_ = 0;
    uint64_t cacheHitsSinceReset_ = 0;
};

} // namespace ipr::vulkan
