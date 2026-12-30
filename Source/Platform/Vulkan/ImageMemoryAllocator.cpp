//
//  Created by ktiays on 2026/12/5.
//  Copyright (c) 2026 ktiays. All rights reserved.
//

#include "Vulkan/ImageMemoryAllocator.h"
#include <algorithm>
#include <limits>

namespace ipr::vulkan {

namespace {

constexpr VkDeviceSize kMinimumImageAlignment = 4096;
// Separate tiny persistent textures (1x1 placeholders, 64x64 noise, 256x1 gradient LUTs, small icons)
// from larger render targets so a tiny image on an always-visible surface can never pin a 4-16 MiB
// render-target slab after panels hide.
constexpr VkDeviceSize kSmallAllocationLimit = 256u * 1024u;
constexpr VkDeviceSize kSmallInitialSlabSize = 2u * 1024u * 1024u;
constexpr VkDeviceSize kSmallDefaultSlabSize = 2u * 1024u * 1024u;
constexpr VkDeviceSize kSmallSlabSizeStep = 2u * 1024u * 1024u;
constexpr VkDeviceSize kLargeInitialSlabSize = 8u * 1024u * 1024u;
constexpr VkDeviceSize kLargeDefaultSlabSize = 8u * 1024u * 1024u;
constexpr VkDeviceSize kLargeSlabSizeStep = 4u * 1024u * 1024u;
constexpr VkDeviceSize kMaxSuballocatedSize = 8u * 1024u * 1024u;
constexpr VkDeviceSize kMaxWarmEmptySmallBytesPerType = 2u * 1024u * 1024u;
constexpr VkDeviceSize kMaxWarmEmptyLargeBytesPerType = 16u * 1024u * 1024u;
constexpr VkMemoryPropertyFlags kUnsupportedMemoryFlags =
    VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD;

VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment) {
    if (alignment <= 1) {
        return value;
    }
    const VkDeviceSize remainder = value % alignment;
    return remainder == 0 ? value : (value + (alignment - remainder));
}

bool memoryTypeEligible(
    const VkPhysicalDeviceMemoryProperties &properties,
    uint32_t typeIndex,
    uint32_t memoryTypeBits,
    VkMemoryPropertyFlags flags
) {
    if ((memoryTypeBits & (1u << typeIndex)) == 0) {
        return false;
    }
    const VkMemoryPropertyFlags typeFlags = properties.memoryTypes[typeIndex].propertyFlags;
    return (typeFlags & flags) == flags && (typeFlags & kUnsupportedMemoryFlags) == 0;
}

} // namespace

ImageMemoryAllocator::~ImageMemoryAllocator() {
    destroy();
}

void ImageMemoryAllocator::initialize(VkDevice device, const VkPhysicalDeviceMemoryProperties &properties) {
    std::lock_guard<std::mutex> lock(mutex_);
    device_ = device;
    properties_ = properties;
}

void ImageMemoryAllocator::destroy() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ != VK_NULL_HANDLE) {
        for (const Slab &slab : slabs_) {
            if (slab.memory != VK_NULL_HANDLE) {
                vkFreeMemory(device_, slab.memory, nullptr);
            }
        }
    }
    slabs_.clear();
    dedicatedAllocations_ = 0;
    dedicatedBytes_ = 0;
    device_ = VK_NULL_HANDLE;
}

void ImageMemoryAllocator::trimEmptySlabs() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    for (auto it = slabs_.begin(); it != slabs_.end();) {
        if (it->activeAllocations == 0) {
            if (it->memory != VK_NULL_HANDLE) {
                vkFreeMemory(device_, it->memory, nullptr);
            }
            it = slabs_.erase(it);
        } else {
            ++it;
        }
    }
}

ImageMemoryAllocator::Stats ImageMemoryAllocator::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats result;
    result.slabCount = slabs_.size();
    result.dedicatedAllocations = dedicatedAllocations_;
    result.dedicatedBytes = dedicatedBytes_;
    for (const Slab &slab : slabs_) {
        result.slabBytes += slab.size;
        result.activeSuballocatedBytes += slab.activeBytes;
        result.activeSuballocations += slab.activeAllocations;
        if (slab.activeAllocations == 0) {
            ++result.emptySlabCount;
            result.emptySlabBytes += slab.size;
        }
    }
    return result;
}

bool ImageMemoryAllocator::trySuballocateFromSlabs(
    const VkMemoryRequirements &requirements,
    VkMemoryPropertyFlags flags,
    VkDeviceSize alignment,
    bool smallClass,
    ImageMemoryAllocation &outAllocation
) {
    Slab *bestSlab = nullptr;
    size_t bestRangeIndex = 0;
    VkDeviceSize bestAlignedOffset = 0;
    VkDeviceSize bestWaste = std::numeric_limits<VkDeviceSize>::max();

    for (Slab &slab : slabs_) {
        if (slab.smallClass != smallClass ||
            !memoryTypeEligible(properties_, slab.memoryTypeIndex, requirements.memoryTypeBits, flags)) {
            continue;
        }
        for (size_t index = 0; index < slab.freeRanges.size(); ++index) {
            const FreeRange &range = slab.freeRanges[index];
            const VkDeviceSize alignedOffset = alignUp(range.offset, alignment);
            if (alignedOffset < range.offset) {
                continue;
            }
            const VkDeviceSize padding = alignedOffset - range.offset;
            if (padding > range.size || (range.size - padding) < requirements.size) {
                continue;
            }
            const VkDeviceSize waste = range.size - requirements.size;
            if (!bestSlab || waste < bestWaste) {
                bestSlab = &slab;
                bestRangeIndex = index;
                bestAlignedOffset = alignedOffset;
                bestWaste = waste;
            }
        }
    }

    if (!bestSlab) {
        return false;
    }

    const FreeRange chosen = bestSlab->freeRanges[bestRangeIndex];
    const VkDeviceSize prefixSize = bestAlignedOffset - chosen.offset;
    const VkDeviceSize allocEnd = bestAlignedOffset + requirements.size;
    const VkDeviceSize rangeEnd = chosen.offset + chosen.size;
    const VkDeviceSize suffixSize = rangeEnd - allocEnd;

    if (prefixSize > 0 && suffixSize > 0) {
        bestSlab->freeRanges[bestRangeIndex] = {chosen.offset, prefixSize};
        bestSlab->freeRanges.insert(
            bestSlab->freeRanges.begin() + static_cast<ptrdiff_t>(bestRangeIndex + 1),
            FreeRange{allocEnd, suffixSize}
        );
    } else if (prefixSize > 0) {
        bestSlab->freeRanges[bestRangeIndex] = {chosen.offset, prefixSize};
    } else if (suffixSize > 0) {
        bestSlab->freeRanges[bestRangeIndex] = {allocEnd, suffixSize};
    } else {
        bestSlab->freeRanges.erase(bestSlab->freeRanges.begin() + static_cast<ptrdiff_t>(bestRangeIndex));
    }

    ++bestSlab->activeAllocations;
    bestSlab->activeBytes += requirements.size;
    outAllocation.memory = bestSlab->memory;
    outAllocation.offset = bestAlignedOffset;
    outAllocation.size = requirements.size;
    outAllocation.memoryTypeIndex = bestSlab->memoryTypeIndex;
    outAllocation.slabId = bestSlab->id;
    return true;
}

VkResult ImageMemoryAllocator::allocateFromMemoryTypes(
    const VkMemoryRequirements &requirements,
    VkMemoryPropertyFlags flags,
    VkDeviceSize alignment,
    bool dedicated,
    ImageMemoryAllocation &outAllocation
) {
    const bool suballocate = !dedicated && requirements.size <= kMaxSuballocatedSize;
    const bool smallClass = requirements.size <= kSmallAllocationLimit;
    if (suballocate && trySuballocateFromSlabs(requirements, flags, alignment, smallClass, outAllocation)) {
        return VK_SUCCESS;
    }

    VkResult lastResult = VK_ERROR_FEATURE_NOT_PRESENT;
    for (uint32_t typeIndex = 0; typeIndex < properties_.memoryTypeCount; ++typeIndex) {
        if (!memoryTypeEligible(properties_, typeIndex, requirements.memoryTypeBits, flags)) {
            continue;
        }
        const uint32_t heapIndex = properties_.memoryTypes[typeIndex].heapIndex;
        const VkDeviceSize heapSize = properties_.memoryHeaps[heapIndex].size;
        lastResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        if (requirements.size > heapSize) {
            continue;
        }

        if (suballocate) {
            bool hasExistingSlab = false;
            for (const Slab &slab : slabs_) {
                if (slab.memoryTypeIndex == typeIndex && slab.smallClass == smallClass) {
                    hasExistingSlab = true;
                    break;
                }
            }
            const VkDeviceSize initialSlabSize = smallClass ? kSmallInitialSlabSize : kLargeInitialSlabSize;
            const VkDeviceSize defaultSlabSize = smallClass ? kSmallDefaultSlabSize : kLargeDefaultSlabSize;
            const VkDeviceSize slabStep = smallClass ? kSmallSlabSizeStep : kLargeSlabSizeStep;
            const VkDeviceSize baseSlabSize = hasExistingSlab ? defaultSlabSize : initialSlabSize;
            VkDeviceSize slabSize = std::max(baseSlabSize, alignUp(requirements.size, slabStep));
            slabSize = std::min(slabSize, defaultSlabSize);
            if (heapSize > 0) {
                const VkDeviceSize heapCap = std::max(requirements.size, heapSize / 8u);
                slabSize = std::min(slabSize, heapCap);
            }
            if (slabSize < requirements.size) {
                slabSize = requirements.size;
            }

            VkMemoryAllocateInfo slabInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            slabInfo.allocationSize = slabSize;
            slabInfo.memoryTypeIndex = typeIndex;
            VkDeviceMemory slabMemory = VK_NULL_HANDLE;
            lastResult = vkAllocateMemory(device_, &slabInfo, nullptr, &slabMemory);
            if (lastResult == VK_SUCCESS) {
                Slab slab;
                slab.id = nextSlabId_++;
                slab.memoryTypeIndex = typeIndex;
                slab.memory = slabMemory;
                slab.size = slabSize;
                slab.activeBytes = requirements.size;
                slab.activeAllocations = 1;
                slab.smallClass = smallClass;
                if (slabSize > requirements.size) {
                    slab.freeRanges.push_back({requirements.size, slabSize - requirements.size});
                }
                slabs_.push_back(std::move(slab));
                outAllocation.memory = slabMemory;
                outAllocation.offset = 0;
                outAllocation.size = requirements.size;
                outAllocation.memoryTypeIndex = typeIndex;
                outAllocation.slabId = slabs_.back().id;
                return VK_SUCCESS;
            }
            if (lastResult != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
                return lastResult;
            }
            if (slabSize == requirements.size) {
                continue;
            }
        }

        // Dedicated allocation for oversized, lazily-allocated, or slab-OOM fallback requests.
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = requirements.size;
        allocInfo.memoryTypeIndex = typeIndex;
        VkDeviceMemory dedicatedMemory = VK_NULL_HANDLE;
        lastResult = vkAllocateMemory(device_, &allocInfo, nullptr, &dedicatedMemory);
        if (lastResult == VK_SUCCESS) {
            ++dedicatedAllocations_;
            dedicatedBytes_ += requirements.size;
            outAllocation.memory = dedicatedMemory;
            outAllocation.offset = 0;
            outAllocation.size = requirements.size;
            outAllocation.memoryTypeIndex = typeIndex;
            outAllocation.slabId = 0;
            return VK_SUCCESS;
        }
        if (lastResult != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            return lastResult;
        }
    }
    return lastResult;
}

VkResult ImageMemoryAllocator::allocate(
    const VkMemoryRequirements &requirements,
    VkMemoryPropertyFlags requiredFlags,
    VkMemoryPropertyFlags preferredFlags,
    bool dedicatedPreferred,
    ImageMemoryAllocation &outAllocation
) {
    outAllocation = {};
    if (device_ == VK_NULL_HANDLE || requirements.size == 0) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    const VkDeviceSize alignment = std::max(requirements.alignment, kMinimumImageAlignment);
    std::lock_guard<std::mutex> lock(mutex_);

    const VkMemoryPropertyFlags combinedPreferred = requiredFlags | preferredFlags;
    if (combinedPreferred != requiredFlags) {
        const VkResult preferredResult = allocateFromMemoryTypes(
            requirements,
            combinedPreferred,
            alignment,
            dedicatedPreferred,
            outAllocation
        );
        if (preferredResult == VK_SUCCESS) {
            return VK_SUCCESS;
        }
    }

    return allocateFromMemoryTypes(
        requirements,
        requiredFlags,
        alignment,
        false,
        outAllocation
    );
}

void ImageMemoryAllocator::free(const ImageMemoryAllocation &allocation) {
    if (!allocation.valid()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    if (allocation.slabId == 0) {
        if (dedicatedAllocations_ > 0) {
            --dedicatedAllocations_;
        }
        dedicatedBytes_ = dedicatedBytes_ >= allocation.size ? (dedicatedBytes_ - allocation.size) : 0;
        vkFreeMemory(device_, allocation.memory, nullptr);
        return;
    }

    auto slabIt = std::find_if(slabs_.begin(), slabs_.end(), [&](const Slab &slab) {
        return slab.id == allocation.slabId;
    });
    if (slabIt == slabs_.end()) {
        return;
    }

    Slab &slab = *slabIt;
    auto insertPos = std::lower_bound(
        slab.freeRanges.begin(),
        slab.freeRanges.end(),
        allocation.offset,
        [](const FreeRange &range, VkDeviceSize offset) { return range.offset < offset; }
    );
    auto inserted = slab.freeRanges.insert(insertPos, FreeRange{allocation.offset, allocation.size});

    // Coalesce with the next range if contiguous.
    if (inserted + 1 != slab.freeRanges.end()) {
        auto next = inserted + 1;
        if (inserted->offset + inserted->size == next->offset) {
            inserted->size += next->size;
            slab.freeRanges.erase(next);
        }
    }
    // Coalesce with the previous range if contiguous.
    if (inserted != slab.freeRanges.begin()) {
        auto prev = inserted - 1;
        if (prev->offset + prev->size == inserted->offset) {
            prev->size += inserted->size;
            slab.freeRanges.erase(inserted);
        }
    }

    if (slab.activeAllocations > 0) {
        --slab.activeAllocations;
    }
    slab.activeBytes = slab.activeBytes >= allocation.size ? (slab.activeBytes - allocation.size) : 0;
    if (slab.activeAllocations == 0) {
        slab.lastFreedTick = ++freeTick_;
        const uint32_t memoryType = slab.memoryTypeIndex;
        const bool smallClass = slab.smallClass;
        const VkDeviceSize maxWarmEmpty = smallClass
            ? kMaxWarmEmptySmallBytesPerType
            : kMaxWarmEmptyLargeBytesPerType;
        VkDeviceSize emptyBytes = 0;
        for (const Slab &other : slabs_) {
            if (other.memoryTypeIndex == memoryType && other.smallClass == smallClass &&
                other.activeAllocations == 0) {
                emptyBytes += other.size;
            }
        }
        // Retain a bounded LRU reserve of empty slabs per memory type and size class to avoid kernel
        // allocation stalls across repeated transitions, while returning older excess slabs immediately.
        while (emptyBytes > maxWarmEmpty) {
            auto oldest = slabs_.end();
            for (auto it = slabs_.begin(); it != slabs_.end(); ++it) {
                if (it->memoryTypeIndex == memoryType && it->smallClass == smallClass &&
                    it->activeAllocations == 0) {
                    if (oldest == slabs_.end() || it->lastFreedTick < oldest->lastFreedTick) {
                        oldest = it;
                    }
                }
            }
            if (oldest == slabs_.end()) {
                break;
            }
            emptyBytes -= oldest->size;
            vkFreeMemory(device_, oldest->memory, nullptr);
            slabs_.erase(oldest);
        }
    }
}

} // namespace ipr::vulkan
