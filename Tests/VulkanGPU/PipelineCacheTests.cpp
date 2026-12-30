//
//  Created by the UiUi Linux port on 2026/12/30.
//

#include "Support/VulkanTestSupport.h"
#include "Vulkan/LayerRenderer.h"
#include "Vulkan/PipelineCacheFile.h"
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace ipr::vulkan;
using iprtest::require;

namespace {

/// A directory removed with everything in it when the case ends.
struct TemporaryDirectory {
    std::filesystem::path path;

    TemporaryDirectory() {
        std::string pattern = (std::filesystem::temp_directory_path() / "ipr-pipeline-cache.XXXXXX").string();
        require(::mkdtemp(pattern.data()) != nullptr, "a temporary directory is created");
        path = pattern;
    }
    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::shared_ptr<Device> makeDevice(const std::string &path) {
    Device::Options options;
    options.enablesSurfaceExtensions = false;
    options.pipelineCachePath = path;
    auto device = Device::create(options);
    require(device != nullptr, "a device is created");
    return device;
}

std::vector<uint8_t> contents(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void replaceContents(const std::string &path, const std::vector<uint8_t> &data) {
    std::ofstream(path, std::ios::binary | std::ios::trunc)
        .write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
}

void testPipelinesPersistAcrossDevices() {
    TemporaryDirectory directory;
    const std::string path = directory.path / "nested" / "pipelines.cache";
    {
        auto device = makeDevice(path);
        require(!device->loadedPipelineCache(), "a missing file starts an empty cache");
        LayerRenderer renderer(device);
        require(renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM), "pipelines are prepared");
        require(std::filesystem::exists(path), "preparing pipelines saves them");
    }
    const auto saved = contents(path);
    {
        auto device = makeDevice(path);
        require(device->loadedPipelineCache(), "the next device loads the file");
        LayerRenderer renderer(device);
        require(renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM), "pipelines are prepared from the file");
    }
    require(contents(path) == saved, "a launch that adds no pipeline leaves the file as it was");
    size_t files = 0;
    for ([[maybe_unused]] const auto &entry : std::filesystem::directory_iterator(directory.path / "nested")) {
        ++files;
    }
    require(files == 1, "no temporary file is left behind");
}

void testUnusableFilesAreReplaced() {
    TemporaryDirectory directory;
    const std::string path = directory.path / "pipelines.cache";
    {
        auto device = makeDevice(path);
        LayerRenderer renderer(device);
        renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM);
    }
    const auto valid = contents(path);
    require(valid.size() > sizeof(VkPipelineCacheHeaderVersionOne), "the cache holds pipelines");

    auto otherDriver = valid;
    otherDriver[offsetof(VkPipelineCacheHeaderVersionOne, pipelineCacheUUID)] ^= 0xff;
    auto otherDevice = valid;
    otherDevice[offsetof(VkPipelineCacheHeaderVersionOne, deviceID)] ^= 0xff;
    const std::vector<uint8_t> truncated(valid.begin(), valid.begin() + 7);
    for (const auto &data : {otherDriver, otherDevice, truncated, std::vector<uint8_t>{}}) {
        replaceContents(path, data);
        {
            auto device = makeDevice(path);
            require(!device->loadedPipelineCache(), "a file of another device or driver is ignored");
            LayerRenderer renderer(device);
            require(renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM), "pipelines are prepared without it");
        }
        require(makeDevice(path)->loadedPipelineCache(), "and it is replaced by a usable one");
    }
}

void testProcessesMergeTheirPipelines() {
    TemporaryDirectory directory;
    const std::string path = directory.path / "pipelines.cache";
    // Both start before either saves, as two applications launched together do.
    auto first = makeDevice(path);
    auto second = makeDevice(path);
    {
        LayerRenderer renderer(first);
        renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM);
    }
    const size_t firstBytes = contents(path).size();
    {
        LayerRenderer renderer(second);
        renderer.prepare(VK_FORMAT_R16G16B16A16_SFLOAT);
    }
    second.reset();
    require(contents(path).size() >= firstBytes, "the later save keeps the earlier one's pipelines");
    first.reset();
    require(makeDevice(path)->loadedPipelineCache(), "the merged file loads");
}

void testEmptyPathKeepsTheCacheInMemory() {
    auto device = makeDevice({});
    require(!device->loadedPipelineCache() && !device->savePipelineCache(), "there is nothing to load or save");
    require(device->pipelineCache() != VK_NULL_HANDLE, "pipelines are still cached in memory");
}

void testIdenticalCacheMergeSkipsRedundantDiskWrite() {
    TemporaryDirectory directory;
    const std::string path = directory.path / "pipelines.cache";
    // Two cold devices compile the exact same pipelines; the second save merges with disk, finds
    // the resulting blob identical, and must skip the temp-file write+rename (preserving the inode).
    auto first = makeDevice(path);
    auto second = makeDevice(path);
    {
        LayerRenderer renderer(first);
        require(renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM), "first device prepares pipelines");
    }
    struct stat beforeStat{};
    require(::stat(path.c_str(), &beforeStat) == 0, "cache file exists after first save");
    const auto beforeBytes = contents(path);
    const uint64_t hashA = pipelineCacheBlobHash(beforeBytes);
    auto mutated = beforeBytes;
    mutated.back() ^= 0x01;
    require(hashA != pipelineCacheBlobHash(mutated), "blob hash changes when any byte changes");

    {
        LayerRenderer renderer(second);
        require(renderer.prepare(VK_FORMAT_B8G8R8A8_UNORM), "second device prepares identical pipelines");
    }
    second.reset();
    struct stat afterStat{};
    require(::stat(path.c_str(), &afterStat) == 0, "cache file still exists");
    require(beforeStat.st_ino == afterStat.st_ino, "identical merged blob skips atomic rewrite");
    require(contents(path) == beforeBytes, "cache file contents are unchanged");
}

} // namespace

int main() {
    return iprtest::runTests({
        {"PipelinesPersistAcrossDevices", testPipelinesPersistAcrossDevices},
        {"UnusableFilesAreReplaced", testUnusableFilesAreReplaced},
        {"ProcessesMergeTheirPipelines", testProcessesMergeTheirPipelines},
        {"EmptyPathKeepsTheCacheInMemory", testEmptyPathKeepsTheCacheInMemory},
        {"IdenticalCacheMergeSkipsRedundantDiskWrite", testIdenticalCacheMergeSkipsRedundantDiskWrite},
    });
}
