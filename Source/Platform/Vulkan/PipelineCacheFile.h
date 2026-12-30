//
//  Created by the UiUi Linux port on 2026/12/30.
//

#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ipr::vulkan {

/// `$XDG_CACHE_HOME/uiui-linux/ipr-vk-pipeline.cache` (`~/.cache/...` without the variable) on desktop
/// Linux. Empty, which keeps the cache in memory, where neither is an absolute path and on Android,
/// whose applications own their cache directory.
std::string defaultPipelineCachePath();

/// Fast 64-bit content hash for detecting unchanged pipeline cache blobs without redundant disk writes.
uint64_t pipelineCacheBlobHash(std::span<const uint8_t> data);

/// Whether `data` starts with the `VkPipelineCacheHeaderVersionOne` this device and driver wrote.
bool pipelineCacheMatchesDevice(std::span<const uint8_t> data, const VkPhysicalDeviceProperties &properties);

/// The file's contents, or nothing when it is missing, unreadable or from another device or driver.
std::vector<uint8_t> readPipelineCacheFile(const std::string &path, const VkPhysicalDeviceProperties &properties);

/// Replaces the file atomically: readers and concurrent writers only ever see a complete cache.
/// Creates missing parent directories.
bool writePipelineCacheFile(const std::string &path, std::span<const uint8_t> data);

} // namespace ipr::vulkan
