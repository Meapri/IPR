//
//  Created by the UiUi Linux port on 2026/12/30.
//

#include "Vulkan/PipelineCacheFile.h"
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace ipr::vulkan {

namespace {

bool readAll(int fd, uint8_t *destination, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = ::read(fd, destination + offset, size - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        offset += static_cast<size_t>(count);
    }
    return true;
}

} // namespace

std::string defaultPipelineCachePath() {
    #if defined(__linux__) && !defined(__ANDROID__)
    constexpr const char *kFile = "/uiui-linux/ipr-vk-pipeline.cache";
    if (const char *cache = std::getenv("XDG_CACHE_HOME"); cache && cache[0] == '/') {
        return std::string(cache) + kFile;
    }
    if (const char *home = std::getenv("HOME"); home && home[0] == '/') {
        return std::string(home) + "/.cache" + kFile;
    }
    #endif
    return {};
}

uint64_t pipelineCacheBlobHash(std::span<const uint8_t> data) {
    constexpr uint64_t kOffsetBasis = 14695981039346656037ull;
    constexpr uint64_t kPrime = 1099511628211ull;
    uint64_t hash = kOffsetBasis ^ static_cast<uint64_t>(data.size());
    size_t offset = 0;
    while (offset + sizeof(uint64_t) <= data.size()) {
        uint64_t word = 0;
        std::memcpy(&word, data.data() + offset, sizeof(word));
        hash ^= word;
        hash *= kPrime;
        offset += sizeof(uint64_t);
    }
    while (offset < data.size()) {
        hash ^= static_cast<uint64_t>(data[offset++]);
        hash *= kPrime;
    }
    return hash;
}

bool pipelineCacheMatchesDevice(std::span<const uint8_t> data, const VkPhysicalDeviceProperties &properties) {
    VkPipelineCacheHeaderVersionOne header{};
    if (data.size() < sizeof(header)) {
        return false;
    }
    std::memcpy(&header, data.data(), sizeof(header));
    return header.headerSize >= sizeof(header) && header.headerSize <= data.size() &&
        header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
        header.vendorID == properties.vendorID &&
        header.deviceID == properties.deviceID &&
        std::memcmp(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

std::vector<uint8_t> readPipelineCacheFile(const std::string &path, const VkPhysicalDeviceProperties &properties) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size < static_cast<off_t>(sizeof(VkPipelineCacheHeaderVersionOne))) {
        ::close(fd);
        return {};
    }
    const size_t fileSize = static_cast<size_t>(info.st_size);
    // Validate the Vulkan header before allocating and reading a multi-megabyte cache blob.
    VkPipelineCacheHeaderVersionOne header{};
    if (!readAll(fd, reinterpret_cast<uint8_t *>(&header), sizeof(header)) ||
        header.headerSize < sizeof(header) || header.headerSize > fileSize ||
        header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
        header.vendorID != properties.vendorID ||
        header.deviceID != properties.deviceID ||
        std::memcmp(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
        ::close(fd);
        return {};
    }
    std::vector<uint8_t> data(fileSize);
    std::memcpy(data.data(), &header, sizeof(header));
    const bool ok = readAll(fd, data.data() + sizeof(header), fileSize - sizeof(header));
    ::close(fd);
    if (!ok) {
        return {};
    }
    return data;
}

bool writePipelineCacheFile(const std::string &path, std::span<const uint8_t> data) {
    std::error_code error;
    const std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, error);
        if (error) {
            return false;
        }
    }
    // A unique file beside the target, so the rename stays within one file system.
    std::string temporary = path + ".XXXXXX";
    const int descriptor = ::mkstemp(temporary.data());
    if (descriptor < 0) {
        return false;
    }
    bool complete = true;
    for (size_t written = 0; written < data.size();) {
        const ssize_t count = ::write(descriptor, data.data() + written, data.size() - written);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            complete = false;
            break;
        }
        written += static_cast<size_t>(count);
    }
    // Without this a power loss can leave the renamed file with missing contents.
    complete = complete && ::fsync(descriptor) == 0;
    complete = ::close(descriptor) == 0 && complete;
    if (!complete || std::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

} // namespace ipr::vulkan
