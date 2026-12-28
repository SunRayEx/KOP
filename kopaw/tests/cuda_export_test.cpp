// CUDA 解码表面 → 原生 DMA-BUF 导出回归测试。
//
// 合成 CUDA 帧（NV12 与 P010）经 CudaDmabufExporter 导出，再由同卡 Vulkan 设备
// 以 DMA-BUF 导入回读，与写入图案逐字节比对；同时覆盖槽位池上限的逐帧回退
// 信号、槽位复用、导出器先于在飞帧销毁以及 fd 不泄漏。
// 需要 NVIDIA 驱动（libcuda）和带 DMA-BUF 外部内存能力的同卡 Vulkan 设备，
// 否则以 77 跳过。设置 KOPAW_CUDA_TEST_MEDIA=<文件> 时追加真实 CUDA 解码链路：
// 导出结果与 av_hwframe_transfer_data 拉回的同一帧逐字节比对。

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <cuda.h>

#include "cuda_export.hpp"
#include "ffmpeg.hpp"
#include "frame.hpp"
#include "kop/vk_util.hpp"

namespace vk = kop::vkutil;

namespace {

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        std::exit(1);
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)

// fd 数量断言：失败时打印前后计数，便于区分泄漏与池化常驻 fd。
#define CHECK_FDS(before)                                                      \
    do {                                                                       \
        const size_t now_fds = open_fd_count();                                \
        if (now_fds != (before)) {                                             \
            std::fprintf(stderr, "FAIL line %d: fd count %zu -> %zu\n",        \
                         __LINE__, (before), now_fds);                         \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

int skip(const std::string& reason) {
    std::printf("cuda export: SKIP (%s)\n", reason.c_str());
    return 77;
}

uint8_t pattern(size_t index) { return static_cast<uint8_t>(index * 7 + 3); }

size_t open_fd_count() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return 0;
    size_t count = 0;
    while (readdir(dir) != nullptr)
        ++count;
    closedir(dir);
    return count > 2 ? count - 2 : 0;
}

// 测试侧只需要向设备缓冲写入图案的 driver API。
struct TestCuda {
    decltype(&cuCtxPushCurrent_v2) push = nullptr;
    decltype(&cuCtxPopCurrent_v2) pop = nullptr;
    decltype(&cuMemcpyHtoD_v2) memcpy_htod = nullptr;
    bool ok = false;
};

TestCuda load_test_cuda() {
    TestCuda cuda;
    void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return cuda;
    cuda.push = reinterpret_cast<decltype(cuda.push)>(
        dlsym(lib, "cuCtxPushCurrent_v2"));
    cuda.pop =
        reinterpret_cast<decltype(cuda.pop)>(dlsym(lib, "cuCtxPopCurrent_v2"));
    cuda.memcpy_htod = reinterpret_cast<decltype(cuda.memcpy_htod)>(
        dlsym(lib, "cuMemcpyHtoD_v2"));
    cuda.ok = cuda.push && cuda.pop && cuda.memcpy_htod;
    return cuda;
}

class ScopedContext {
  public:
    ScopedContext(const TestCuda& cuda, CUcontext context) : cuda_(cuda) {
        ok_ = cuda_.push(context) == CUDA_SUCCESS;
    }
    ~ScopedContext() {
        if (ok_) {
            CUcontext previous = nullptr;
            cuda_.pop(&previous);
        }
    }
    ScopedContext(const ScopedContext&) = delete;
    ScopedContext& operator=(const ScopedContext&) = delete;
    bool ok() const { return ok_; }

  private:
    const TestCuda& cuda_;
    bool ok_ = false;
};

void release(kopaw::OwnedFrame* frame) {
    KopawFrame* raw = frame->ptr();
    raw->release(raw);
}

// 导出帧在设备缓冲中的几何：期望值由写入图案按同一几何推出。
struct Geometry {
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t bytes_per_sample = 1;
    size_t y_index = 0;  // data[0] 相对缓冲起点的字节索引
    size_t y_pitch = 0;
    size_t uv_index = 0;
    size_t uv_pitch = 0;
};

// 同卡 Vulkan 消费端：把导出的 DMA-BUF 导入为 NV12/P010 图像并回读两平面。
class Consumer {
  public:
    Consumer() = default;
    ~Consumer() {
        if (pool_) vkDestroyCommandPool(ctx_.device, pool_, nullptr);
        vk::destroy(&ctx_);
    }
    Consumer(const Consumer&) = delete;
    Consumer& operator=(const Consumer&) = delete;

    bool init(const std::string& prefer_name, std::string* error) {
        if (!vk::create_instance({}, &ctx_.instance, error)) return false;
        if (!vk::pick_and_create_device(
                {VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME}, &ctx_, error,
                prefer_name)) {
            return false;
        }
        VkCommandPoolCreateInfo pool{};
        pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pool.queueFamilyIndex = ctx_.graphics_family;
        return vkCreateCommandPool(ctx_.device, &pool, nullptr, &pool_) ==
               VK_SUCCESS;
    }

    const std::string& device_name() const { return ctx_.device_name; }

    // 返回 [Y（stride*h）][UV（stride*h/2）]；失败返回空向量并填充 error。
    std::vector<uint8_t> readback(const KopawFrame* frame, bool p010,
                                  std::string* error) {
        const uint32_t w = frame->format.video.width;
        const uint32_t h = frame->format.video.height;
        const uint32_t stride = frame->planes[0].stride;
        const uint32_t bytes_per_sample = p010 ? 2 : 1;
        const VkFormat format =
            p010 ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        const size_t bytes = static_cast<size_t>(stride) * h * 3 / 2;
        std::vector<uint8_t> out;

        VkSubresourceLayout layouts[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            layouts[i].offset = frame->planes[i].offset;
            layouts[i].rowPitch = frame->planes[i].stride;
        }
        VkImageDrmFormatModifierExplicitCreateInfoEXT explicit_modifier{};
        explicit_modifier.sType =
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        explicit_modifier.drmFormatModifier = frame->planes[0].modifier;
        explicit_modifier.drmFormatModifierPlaneCount = 2;
        explicit_modifier.pPlaneLayouts = layouts;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        external.pNext = &explicit_modifier;
        VkImageCreateInfo image_info{};
        image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image_info.pNext = &external;
        image_info.imageType = VK_IMAGE_TYPE_2D;
        image_info.format = format;
        image_info.extent = {w, h, 1};
        image_info.mipLevels = 1;
        image_info.arrayLayers = 1;
        image_info.samples = VK_SAMPLE_COUNT_1_BIT;
        image_info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        image_info.usage =
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        // 外部写入的 LINEAR DMA-BUF 按 Vulkan 规范从 UNDEFINED 转入读取布局；
        // 导出端已在提交前同步写入完成。
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkResult result =
            vkCreateImage(ctx_.device, &image_info, nullptr, &image);

        VkMemoryRequirements requirements{};
        VkMemoryFdPropertiesKHR fd_properties{};
        fd_properties.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (result == VK_SUCCESS) {
            vkGetImageMemoryRequirements(ctx_.device, image, &requirements);
            result = ctx_.get_memory_fd_properties(
                ctx_.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                frame->planes[0].fd, &fd_properties);
        }
        const uint32_t memory_type =
            result == VK_SUCCESS
                ? vk::find_memory_type(ctx_.physical,
                                       requirements.memoryTypeBits &
                                           fd_properties.memoryTypeBits,
                                       0, nullptr)
                : UINT32_MAX;
        // fd 所有权：Vulkan 接管 dup，帧自己仍持有原始 fd。
        const int dup_fd = memory_type == UINT32_MAX
                               ? -1
                               : fcntl(frame->planes[0].fd, F_DUPFD_CLOEXEC, 0);
        if (result == VK_SUCCESS && (memory_type == UINT32_MAX || dup_fd < 0)) {
            result = VK_ERROR_UNKNOWN;
        }
        if (result == VK_SUCCESS) {
            VkMemoryDedicatedAllocateInfo dedicated{};
            dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            dedicated.image = image;
            VkImportMemoryFdInfoKHR import{};
            import.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
            import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            import.fd = dup_fd;
            import.pNext = &dedicated;
            VkMemoryAllocateInfo allocate{};
            allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            allocate.pNext = &import;
            allocate.allocationSize = requirements.size;
            allocate.memoryTypeIndex = memory_type;
            result = vkAllocateMemory(ctx_.device, &allocate, nullptr, &memory);
            if (result != VK_SUCCESS) close(dup_fd);
        }
        if (result == VK_SUCCESS)
            result = vkBindImageMemory(ctx_.device, image, memory, 0);

        VkBufferCreateInfo buffer_info{};
        buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer_info.size = bytes;
        buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (result == VK_SUCCESS)
            result =
                vkCreateBuffer(ctx_.device, &buffer_info, nullptr, &buffer);
        if (result == VK_SUCCESS) {
            VkMemoryRequirements buffer_requirements{};
            vkGetBufferMemoryRequirements(ctx_.device, buffer,
                                          &buffer_requirements);
            VkMemoryAllocateInfo buffer_allocate{};
            buffer_allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            buffer_allocate.allocationSize = buffer_requirements.size;
            buffer_allocate.memoryTypeIndex = vk::find_memory_type(
                ctx_.physical, buffer_requirements.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, nullptr);
            result = buffer_allocate.memoryTypeIndex == UINT32_MAX
                         ? VK_ERROR_UNKNOWN
                         : vkAllocateMemory(ctx_.device, &buffer_allocate,
                                            nullptr, &buffer_memory);
            if (result == VK_SUCCESS) {
                result =
                    vkBindBufferMemory(ctx_.device, buffer, buffer_memory, 0);
            }
        }
        VkCommandBufferAllocateInfo command_allocate{};
        command_allocate.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        command_allocate.commandPool = pool_;
        command_allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        command_allocate.commandBufferCount = 1;
        if (result == VK_SUCCESS) {
            result = vkAllocateCommandBuffers(ctx_.device, &command_allocate,
                                              &command);
        }
        VkFenceCreateInfo fence_info{};
        fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (result == VK_SUCCESS) {
            result = vkCreateFence(ctx_.device, &fence_info, nullptr, &fence);
        }
        if (result == VK_SUCCESS) {
            VkCommandBufferBeginInfo begin{};
            begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            result = vkBeginCommandBuffer(command, &begin);
        }
        if (result == VK_SUCCESS) {
            VkImageMemoryBarrier barrier{};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = image;
            barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &barrier);
            // 各平面以自身纹素大小计量：plane 0 每纹素 bytes_per_sample 字节，
            // plane 1 每纹素 2*bytes_per_sample 字节（覆盖 2x2 亮度块）。
            const uint32_t plane1_texel = 2 * bytes_per_sample;
            VkBufferImageCopy copies[2]{};
            copies[0].bufferRowLength = stride / bytes_per_sample;
            copies[0].bufferImageHeight = static_cast<int32_t>(h);
            copies[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
            copies[0].imageExtent = {w, h, 1};
            copies[1].bufferOffset = static_cast<VkDeviceSize>(stride) * h;
            copies[1].bufferRowLength = stride / plane1_texel;
            copies[1].bufferImageHeight = static_cast<int32_t>(h / 2);
            copies[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
            copies[1].imageExtent = {w / 2, h / 2, 1};
            vkCmdCopyImageToBuffer(command, image,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer,
                                   2, copies);
            VkMemoryBarrier host_barrier{};
            host_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            host_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                                 &host_barrier, 0, nullptr, 0, nullptr);
            result = vkEndCommandBuffer(command);
        }
        if (result == VK_SUCCESS) {
            VkSubmitInfo submit{};
            submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &command;
            result = vkQueueSubmit(ctx_.graphics_queue, 1, &submit, fence);
        }
        if (result == VK_SUCCESS) {
            result =
                vkWaitForFences(ctx_.device, 1, &fence, VK_TRUE, UINT64_MAX);
        }
        if (result == VK_SUCCESS) {
            out.resize(bytes);
            void* mapped = nullptr;
            result =
                vkMapMemory(ctx_.device, buffer_memory, 0, bytes, 0, &mapped);
            if (result == VK_SUCCESS) {
                std::memcpy(out.data(), mapped, bytes);
                vkUnmapMemory(ctx_.device, buffer_memory);
            }
        }

        if (fence) vkDestroyFence(ctx_.device, fence, nullptr);
        if (command) vkFreeCommandBuffers(ctx_.device, pool_, 1, &command);
        if (buffer) vkDestroyBuffer(ctx_.device, buffer, nullptr);
        if (buffer_memory) vkFreeMemory(ctx_.device, buffer_memory, nullptr);
        // 已绑定的图像必须先于其显存销毁。
        if (image) vkDestroyImage(ctx_.device, image, nullptr);
        if (memory) vkFreeMemory(ctx_.device, memory, nullptr);
        if (result != VK_SUCCESS) {
            out.clear();
            *error = "DMA-BUF import/readback failed (VkResult " +
                     std::to_string(result) + ")";
        }
        return out;
    }

  private:
    vk::DeviceContext ctx_{};
    VkCommandPool pool_ = VK_NULL_HANDLE;
};

// 比对回读结果与写入图案；返回失配字节数。
size_t count_mismatches(const std::vector<uint8_t>& data,
                        const KopawFrame* frame, const Geometry& geometry) {
    const uint32_t row_bytes = geometry.w * geometry.bytes_per_sample;
    const uint32_t stride = frame->planes[0].stride;
    const uint8_t* uv = data.data() + static_cast<size_t>(stride) * geometry.h;
    size_t bad = 0;
    for (uint32_t y = 0; y < geometry.h; ++y) {
        for (uint32_t x = 0; x < row_bytes; ++x) {
            const size_t index =
                geometry.y_index + static_cast<size_t>(y) * geometry.y_pitch;
            bad +=
                data[static_cast<size_t>(y) * stride + x] != pattern(index + x);
        }
    }
    for (uint32_t y = 0; y < geometry.h / 2; ++y) {
        for (uint32_t x = 0; x < row_bytes; ++x) {
            const size_t index =
                geometry.uv_index + static_cast<size_t>(y) * geometry.uv_pitch;
            bad +=
                uv[static_cast<size_t>(y) * stride + x] != pattern(index + x);
        }
    }
    return bad;
}

AVBufferRef* make_cuda_frames(AVBufferRef* device, AVPixelFormat sw_format,
                              uint32_t w, uint32_t h) {
    AVBufferRef* ref = av_hwframe_ctx_alloc(device);
    if (!ref) return nullptr;
    auto* frames = reinterpret_cast<AVHWFramesContext*>(ref->data);
    frames->format = AV_PIX_FMT_CUDA;
    frames->sw_format = sw_format;
    frames->width = static_cast<int>(w);
    frames->height = static_cast<int>(h);
    if (av_hwframe_ctx_init(ref) < 0) {
        av_buffer_unref(&ref);
        return nullptr;
    }
    return ref;
}

// 从 CUDA 帧池取一帧，向设备缓冲写入图案并导出。
bool export_filled(kopaw::CudaDmabufExporter& exporter, AVBufferRef* frames,
                   const TestCuda& cuda, CUcontext context,
                   uint32_t accepted_formats, kopaw::OwnedFrame** out,
                   Geometry* geometry, std::string* error) {
    *out = nullptr;
    AVFrame* hw = av_frame_alloc();
    if (!hw || av_hwframe_get_buffer(frames, hw, 0) < 0) {
        av_frame_free(&hw);
        *error = "av_hwframe_get_buffer";
        return false;
    }
    const uint8_t* base = hw->buf[0]->data;
    const size_t size = hw->buf[0]->size;
    std::vector<uint8_t> host(size);
    for (size_t i = 0; i < size; ++i)
        host[i] = pattern(i);
    bool copied = false;
    {
        ScopedContext scoped(cuda, context);
        copied =
            scoped.ok() && cuda.memcpy_htod(reinterpret_cast<CUdeviceptr>(base),
                                            host.data(), size) == CUDA_SUCCESS;
    }
    auto* pool = reinterpret_cast<AVHWFramesContext*>(frames->data);
    geometry->w = static_cast<uint32_t>(hw->width);
    geometry->h = static_cast<uint32_t>(hw->height);
    geometry->bytes_per_sample = pool->sw_format == AV_PIX_FMT_P010LE ? 2 : 1;
    geometry->y_index = static_cast<size_t>(hw->data[0] - base);
    geometry->y_pitch = static_cast<size_t>(hw->linesize[0]);
    geometry->uv_index =
        hw->data[1] ? static_cast<size_t>(hw->data[1] - base)
                    : geometry->y_index +
                          geometry->y_pitch * static_cast<size_t>(hw->height);
    geometry->uv_pitch = static_cast<size_t>(
        hw->linesize[1] > 0 ? hw->linesize[1] : hw->linesize[0]);
    bool busy = false;
    if (copied) {
        *out = exporter.export_frame(hw, accepted_formats, error, &busy);
        if (!*out && busy) *error += " (busy)";
    } else {
        *error = "cuMemcpyHtoD";
    }
    av_frame_free(&hw);
    return *out != nullptr;
}

bool test_format(kopaw::CudaDmabufExporter& exporter, AVBufferRef* device,
                 CUcontext context, const TestCuda& cuda, Consumer& consumer,
                 AVPixelFormat sw_format, uint32_t native_format, bool p010) {
    const char* name = p010 ? "P010" : "NV12";
    // 偶数尺寸；刻意不取 64KiB 对齐的大小，以覆盖驱动对平面的补齐。
    const uint32_t w = p010 ? 384 : 320;
    const uint32_t h = p010 ? 240 : 180;
    std::string error;
    AVBufferRef* frames = make_cuda_frames(device, sw_format, w, h);
    if (!frames) {
        std::fprintf(stderr, "FAIL: %s frames context\n", name);
        return false;
    }
    kopaw::OwnedFrame* frame = nullptr;
    Geometry geometry;
    if (!export_filled(exporter, frames, cuda, context, native_format, &frame,
                       &geometry, &error)) {
        std::fprintf(stderr, "FAIL: %s export: %s\n", name, error.c_str());
        av_buffer_unref(&frames);
        return false;
    }
    const KopawFrame* raw = frame->ptr();
    CHECK(raw->memory_type == KOPAW_MEMORY_DMABUF);
    CHECK(raw->plane_count == 2);
    CHECK(raw->format.video.width == w && raw->format.video.height == h);
    CHECK(raw->drm_fourcc == (p010 ? 0x30313050u : 0x3231564Eu));
    CHECK(raw->planes[0].fd >= 0 && raw->planes[0].fd == raw->dma_fd);
    CHECK(raw->planes[1].fd == raw->dma_fd);
    CHECK(raw->planes[0].offset == 0);
    CHECK(raw->planes[0].stride == w * geometry.bytes_per_sample);
    // UV 位于 Y 之后；偏移可以大于 Y 的紧凑大小（驱动补齐）。
    CHECK(raw->planes[1].offset >= raw->planes[0].stride * h);
    CHECK(raw->planes[1].stride == raw->planes[0].stride);
    CHECK(raw->size >=
          static_cast<uintptr_t>(raw->planes[1].offset) +
              static_cast<uintptr_t>(raw->planes[0].stride) * h / 2);
    CHECK(raw->planes[0].modifier == 0 &&
          raw->planes[1].modifier == 0);  // LINEAR
    CHECK(raw->acquire_fence.kind == KOPAW_SYNC_FENCE_NONE);

    const std::vector<uint8_t> data = consumer.readback(raw, p010, &error);
    if (data.empty()) {
        std::fprintf(stderr, "FAIL: %s readback: %s\n", name, error.c_str());
        release(frame);
        av_buffer_unref(&frames);
        return false;
    }
    const size_t bad = count_mismatches(data, raw, geometry);
    const uint32_t stride = raw->planes[0].stride;
    const uint32_t uv_offset = raw->planes[1].offset;
    release(frame);
    if (bad) {
        std::fprintf(stderr, "FAIL: %s %ux%u mismatched bytes=%zu\n", name, w,
                     h, bad);
        av_buffer_unref(&frames);
        return false;
    }
    CHECK(exporter.busy_slots() == 0);

    // 槽位复用：释放后再次导出不新建分配，fd 数量回到基线（槽位本身持有
    // 一个常驻的 DMA-BUF fd，因此基线取在首次导出之后）。
    const size_t fds_before = open_fd_count();
    const uint32_t live = exporter.live_slots();
    kopaw::OwnedFrame* again = nullptr;
    if (!export_filled(exporter, frames, cuda, context, native_format, &again,
                       &geometry, &error)) {
        std::fprintf(stderr, "FAIL: %s re-export: %s\n", name, error.c_str());
        av_buffer_unref(&frames);
        return false;
    }
    CHECK(exporter.live_slots() == live);
    release(again);
    CHECK_FDS(fds_before);
    av_buffer_unref(&frames);
    std::printf("  %s %ux%u stride=%u uv_offset=%u verified on %s\n", name, w,
                h, stride, uv_offset, consumer.device_name().c_str());
    return true;
}

bool test_pool(kopaw::CudaDmabufExporter& exporter, AVBufferRef* device,
               CUcontext context, const TestCuda& cuda, uint32_t max_slots) {
    AVBufferRef* frames = make_cuda_frames(device, AV_PIX_FMT_NV12, 160, 96);
    CHECK(frames != nullptr);
    // 上限是全局的：前面的格式测试已各占一个槽位，这里填满剩余容量。
    const uint32_t capacity = max_slots - exporter.live_slots();
    CHECK(capacity >= 2);
    std::vector<kopaw::OwnedFrame*> held;
    for (uint32_t i = 0; i < capacity; ++i) {
        kopaw::OwnedFrame* frame = nullptr;
        Geometry geometry;
        std::string error;
        if (!export_filled(exporter, frames, cuda, context,
                           kopaw::kNativeDmabufFormatNv12, &frame, &geometry,
                           &error)) {
            std::fprintf(stderr, "FAIL: pool slot %u: %s\n", i, error.c_str());
            return false;
        }
        held.push_back(frame);
    }
    // 其它尺寸的空闲槽位被就地回收，直到全部槽位都在飞；此后才应收到
    // 槽位耗尽信号——它是逐帧回退信号，不是永久失败。
    uint32_t extras = 0;
    for (;;) {
        AVFrame* hw = av_frame_alloc();
        CHECK(hw && av_hwframe_get_buffer(frames, hw, 0) >= 0);
        std::string error;
        bool busy = false;
        kopaw::OwnedFrame* extra = exporter.export_frame(
            hw, kopaw::kNativeDmabufFormatNv12, &error, &busy);
        av_frame_free(&hw);
        if (!extra) {
            CHECK(busy);
            break;
        }
        held.push_back(extra);
        ++extras;
    }
    CHECK(extras == max_slots - capacity);
    CHECK(exporter.live_slots() == max_slots);
    CHECK(exporter.busy_slots() == max_slots);
    for (kopaw::OwnedFrame* frame : held)
        release(frame);
    CHECK(exporter.busy_slots() == 0);
    // 在飞帧各持有一个 dup fd；全部归还后只剩槽位常驻 fd，此后的复用不应
    // 改变 fd 数量。
    const size_t fds_before = open_fd_count();
    // 归还后的槽位被复用，不新建分配。
    kopaw::OwnedFrame* again = nullptr;
    Geometry geometry;
    std::string error;
    if (!export_filled(exporter, frames, cuda, context,
                       kopaw::kNativeDmabufFormatNv12, &again, &geometry,
                       &error)) {
        std::fprintf(stderr, "FAIL: pool reuse: %s\n", error.c_str());
        return false;
    }
    CHECK(exporter.live_slots() == max_slots);
    release(again);
    CHECK_FDS(fds_before);
    av_buffer_unref(&frames);
    std::printf("  pool: %u slots, %u stale recycled, exhaustion reported as "
                "busy, slots reused\n",
                max_slots, extras);
    return true;
}

// 分辨率切换：池已被其它尺寸填满时，过时的空闲槽位被就地回收，在飞帧不受影响。
bool test_recycle(kopaw::CudaDmabufExporter& exporter, AVBufferRef* device,
                  CUcontext context, const TestCuda& cuda, Consumer& consumer,
                  uint32_t max_slots) {
    CHECK(exporter.live_slots() == max_slots);
    AVBufferRef* large = make_cuda_frames(device, AV_PIX_FMT_NV12, 640, 360);
    AVBufferRef* small = make_cuda_frames(device, AV_PIX_FMT_NV12, 96, 64);
    CHECK(large && small);
    std::vector<kopaw::OwnedFrame*> held;
    std::vector<Geometry> geometries;
    std::string error;
    kopaw::OwnedFrame* frame = nullptr;
    Geometry geometry;
    // 每个过时槽位都被回收成新尺寸，直到上限全部占用。
    while (export_filled(exporter, large, cuda, context,
                         kopaw::kNativeDmabufFormatNv12, &frame, &geometry,
                         &error)) {
        held.push_back(frame);
        geometries.push_back(geometry);
    }
    CHECK(held.size() == max_slots);
    CHECK(exporter.live_slots() == max_slots &&
          exporter.busy_slots() == max_slots);
    // 释放一帧后切换分辨率：唯一的空闲槽位被就地重建。
    release(held.back());
    held.pop_back();
    geometries.pop_back();
    if (!export_filled(exporter, small, cuda, context,
                       kopaw::kNativeDmabufFormatNv12, &frame, &geometry,
                       &error)) {
        std::fprintf(stderr, "FAIL: recycle: %s\n", error.c_str());
        return false;
    }
    CHECK(exporter.live_slots() == max_slots);
    const std::vector<uint8_t> small_data =
        consumer.readback(frame->ptr(), false, &error);
    CHECK(!small_data.empty() &&
          count_mismatches(small_data, frame->ptr(), geometry) == 0);
    release(frame);
    // 在飞的旧尺寸帧仍指向各自的槽位，内容不变。
    for (size_t i = 0; i < held.size(); ++i) {
        const std::vector<uint8_t> data =
            consumer.readback(held[i]->ptr(), false, &error);
        CHECK(!data.empty());
        CHECK(count_mismatches(data, held[i]->ptr(), geometries[i]) == 0);
    }
    for (kopaw::OwnedFrame* pending : held)
        release(pending);
    av_buffer_unref(&large);
    av_buffer_unref(&small);
    std::printf("  recycle: stale free slots rebuilt in place after a "
                "resolution change\n");
    return true;
}

// 导出器先于在飞帧销毁：帧只依赖 Vulkan 分配，数据仍可读，fd 最终全部回收。
bool test_exporter_outlived(AVBufferRef* device, CUcontext context,
                            const TestCuda& cuda, Consumer& consumer) {
    const size_t fds_before = open_fd_count();
    std::vector<kopaw::OwnedFrame*> held;
    std::vector<Geometry> geometries;
    {
        kopaw::CudaDmabufExporter exporter;
        std::string error;
        CHECK(exporter.init(device, 2, &error));
        AVBufferRef* frames =
            make_cuda_frames(device, AV_PIX_FMT_NV12, 160, 96);
        CHECK(frames != nullptr);
        for (int i = 0; i < 2; ++i) {
            kopaw::OwnedFrame* frame = nullptr;
            Geometry geometry;
            CHECK(export_filled(exporter, frames, cuda, context,
                                kopaw::kNativeDmabufFormatNv12, &frame,
                                &geometry, &error));
            held.push_back(frame);
            geometries.push_back(geometry);
        }
        av_buffer_unref(&frames);
    }
    for (size_t i = 0; i < held.size(); ++i) {
        std::string error;
        const std::vector<uint8_t> data =
            consumer.readback(held[i]->ptr(), false, &error);
        CHECK(!data.empty());
        CHECK(count_mismatches(data, held[i]->ptr(), geometries[i]) == 0);
    }
    for (kopaw::OwnedFrame* frame : held)
        release(frame);
    CHECK_FDS(fds_before);
    std::printf("  exporter destroyed before in-flight frames: data readable, "
                "fds reclaimed\n");
    return true;
}

// 可选：真实 CUDA 解码链路（KOPAW_CUDA_TEST_MEDIA）。
struct Decoder {
    AVFormatContext* format = nullptr;
    AVCodecContext* ctx = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    AVFrame* software = nullptr;
    AVPixelFormat hw_format = AV_PIX_FMT_NONE;
    int video_stream = -1;

    ~Decoder() {
        av_frame_free(&software);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&ctx);
        avformat_close_input(&format);
    }
};

AVPixelFormat pick_hw_format(AVCodecContext* ctx,
                             const AVPixelFormat* formats) {
    auto* decoder = static_cast<Decoder*>(ctx->opaque);
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE;
         ++format) {
        if (*format == decoder->hw_format) return *format;
    }
    return AV_PIX_FMT_NONE;
}

bool open_decoder(Decoder* decoder, const char* path, AVBufferRef* device,
                  std::string* error) {
    if (avformat_open_input(&decoder->format, path, nullptr, nullptr) < 0) {
        *error = "avformat_open_input";
        return false;
    }
    avformat_find_stream_info(decoder->format, nullptr);
    const AVCodec* codec = nullptr;
    for (unsigned i = 0; i < decoder->format->nb_streams; ++i) {
        const AVCodecParameters* parameters =
            decoder->format->streams[i]->codecpar;
        if (parameters->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        codec = avcodec_find_decoder(parameters->codec_id);
        for (int c = 0; codec; ++c) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(codec, c);
            if (!config) break;
            if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                config->device_type == AV_HWDEVICE_TYPE_CUDA) {
                decoder->hw_format = config->pix_fmt;
            }
        }
        decoder->video_stream = static_cast<int>(i);
        break;
    }
    if (!codec || decoder->hw_format == AV_PIX_FMT_NONE) {
        *error = "codec has no CUDA hw config";
        return false;
    }
    decoder->ctx = avcodec_alloc_context3(codec);
    if (!decoder->ctx) return false;
    avcodec_parameters_to_context(
        decoder->ctx,
        decoder->format->streams[decoder->video_stream]->codecpar);
    decoder->ctx->hw_device_ctx = av_buffer_ref(device);
    decoder->ctx->opaque = decoder;
    decoder->ctx->get_format = pick_hw_format;
    if (avcodec_open2(decoder->ctx, codec, nullptr) < 0) {
        *error = "avcodec_open2";
        return false;
    }
    decoder->packet = av_packet_alloc();
    decoder->frame = av_frame_alloc();
    decoder->software = av_frame_alloc();
    return decoder->packet && decoder->frame && decoder->software;
}

bool test_real_decode(kopaw::CudaDmabufExporter& exporter, AVBufferRef* device,
                      Consumer& consumer, const char* path) {
    Decoder decoder;
    std::string error;
    if (!open_decoder(&decoder, path, device, &error)) {
        std::fprintf(stderr, "FAIL: open decoder: %s\n", error.c_str());
        return false;
    }
    int verified = 0;
    while (verified < 30 &&
           av_read_frame(decoder.format, decoder.packet) >= 0) {
        const bool video = decoder.packet->stream_index == decoder.video_stream;
        int rc = video ? avcodec_send_packet(decoder.ctx, decoder.packet) : 0;
        av_packet_unref(decoder.packet);
        while (rc >= 0) {
            rc = avcodec_receive_frame(decoder.ctx, decoder.frame);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
            if (rc < 0) {
                std::fprintf(stderr, "FAIL: receive_frame %d\n", rc);
                return false;
            }
            if (decoder.frame->format == decoder.hw_format) {
                auto* frames = reinterpret_cast<AVHWFramesContext*>(
                    decoder.frame->hw_frames_ctx->data);
                const bool p010 = frames->sw_format == AV_PIX_FMT_P010LE;
                const int width = decoder.frame->width;
                const int height = decoder.frame->height;
                const size_t row_bytes =
                    static_cast<size_t>(width) * (p010 ? 2 : 1);
                bool busy = false;
                kopaw::OwnedFrame* out = exporter.export_frame(
                    decoder.frame, kopaw::kNativeDmabufFormatKnown, &error,
                    &busy);
                if (!out) {
                    std::fprintf(stderr, "FAIL: export frame %d: %s\n",
                                 verified, error.c_str());
                    return false;
                }
                const uint32_t stride = out->ptr()->planes[0].stride;
                const std::vector<uint8_t> data =
                    consumer.readback(out->ptr(), p010, &error);
                release(out);
                if (data.empty()) {
                    std::fprintf(stderr, "FAIL: readback frame %d: %s\n",
                                 verified, error.c_str());
                    return false;
                }
                if (av_hwframe_transfer_data(decoder.software, decoder.frame,
                                             0) < 0) {
                    std::fprintf(stderr, "FAIL: download frame %d\n", verified);
                    return false;
                }
                size_t bad = 0;
                for (int y = 0; y < height; ++y) {
                    for (size_t x = 0; x < row_bytes; ++x) {
                        bad += data[static_cast<size_t>(y) * stride + x] !=
                               decoder.software
                                   ->data[0][static_cast<size_t>(y) *
                                                 decoder.software->linesize[0] +
                                             x];
                    }
                }
                const uint8_t* uv =
                    data.data() + static_cast<size_t>(stride) * height;
                for (int y = 0; y < height / 2; ++y) {
                    for (size_t x = 0; x < row_bytes; ++x) {
                        bad += uv[static_cast<size_t>(y) * stride + x] !=
                               decoder.software
                                   ->data[1][static_cast<size_t>(y) *
                                                 decoder.software->linesize[1] +
                                             x];
                    }
                }
                if (bad) {
                    std::fprintf(stderr,
                                 "FAIL: frame %d mismatched bytes=%zu\n",
                                 verified, bad);
                    return false;
                }
                ++verified;
                av_frame_unref(decoder.software);
            }
            av_frame_unref(decoder.frame);
        }
    }
    std::printf("  real decode: %d frames verified against download\n",
                verified);
    return verified > 0;
}

// 完整测试套件：每次调用创建并销毁自己的导出器与消费端。
bool run_suite(AVBufferRef* device, CUcontext context, const TestCuda& cuda,
               const char* media, const char* label) {
    constexpr uint32_t kMaxSlots = 8;
    std::string error;
    kopaw::CudaDmabufExporter exporter;
    if (!exporter.init(device, kMaxSlots, &error)) {
        std::fprintf(stderr, "FAIL: exporter init (%s): %s\n", label,
                     error.c_str());
        return false;
    }
    std::printf("export device: %s\n", exporter.device_name().c_str());
    {
        // 普通失败必须清除调用方传入的 busy 标志，避免解码器把永久错误
        // 当作槽位暂时耗尽而逐帧重试。
        bool busy = true;
        std::string invalid_error;
        CHECK(exporter.export_frame(nullptr, kopaw::kNativeDmabufFormatKnown,
                                    &invalid_error, &busy) == nullptr);
        CHECK(!busy);
        CHECK(!invalid_error.empty());
    }
    Consumer consumer;
    if (!consumer.init(exporter.device_name(), &error)) {
        std::fprintf(stderr, "FAIL: consumer init (%s): %s\n", label,
                     error.c_str());
        return false;
    }
    CHECK(consumer.device_name() == exporter.device_name());

    bool ok = true;
    ok = test_format(exporter, device, context, cuda, consumer, AV_PIX_FMT_NV12,
                     kopaw::kNativeDmabufFormatNv12, false) &&
         ok;
    ok = test_format(exporter, device, context, cuda, consumer,
                     AV_PIX_FMT_P010LE, kopaw::kNativeDmabufFormatP010, true) &&
         ok;
    if (ok) ok = test_pool(exporter, device, context, cuda, kMaxSlots);
    if (ok)
        ok = test_recycle(exporter, device, context, cuda, consumer, kMaxSlots);
    if (ok) ok = test_exporter_outlived(device, context, cuda, consumer);
    if (ok && media && media[0]) {
        ok = test_real_decode(exporter, device, consumer, media);
    }
    return ok;
}

}  // namespace

int main() {
    const char* media = std::getenv("KOPAW_CUDA_TEST_MEDIA");
    AVBufferRef* device = nullptr;
    if (av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr,
                               0) < 0) {
        return skip("no CUDA device (NVIDIA driver or libcuda missing)");
    }
    const TestCuda cuda = load_test_cuda();
    if (!cuda.ok) {
        av_buffer_unref(&device);
        return skip("libcuda.so.1 cannot be loaded");
    }
    const CUcontext context =
        reinterpret_cast<AVCUDADeviceContext*>(
            reinterpret_cast<AVHWDeviceContext*>(device->data)->hwctx)
            ->cuda_ctx;

    // fd 不变量：驱动库会惰性持有/释放一部分 fd，跨库生命周期的绝对基线不可
    // 靠；整套测试连跑两遍，两遍结束后的 fd 数量必须相同。
    bool ok = run_suite(device, context, cuda, media, "pass 1");
    const size_t fds_after_first = open_fd_count();
    if (ok) ok = run_suite(device, context, cuda, media, "pass 2");
    const size_t fds_after_second = open_fd_count();
    av_buffer_unref(&device);
    if (ok && fds_after_second != fds_after_first) {
        std::fprintf(stderr, "FAIL: fd leak across passes (%zu -> %zu)\n",
                     fds_after_first, fds_after_second);
        ok = false;
    }
    std::printf("fd count after each pass: %zu, %zu\n", fds_after_first,
                fds_after_second);
    std::printf("cuda export: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
