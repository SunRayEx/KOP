#include "cuda_export.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <cuda.h>

#include "kop/log.h"
#include "kop/vk_util.hpp"
#include "color_metadata.hpp"

namespace kopaw {

namespace vkutil = kop::vkutil;

static const char* kTag = "cuda-export";

namespace {

constexpr VkExternalMemoryHandleTypeFlags kHandleTypes =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

// CUDA driver API 经 dlopen 按需解析：kopaw-modules 不链接 libcuda，未安装
// NVIDIA 驱动的机器照常加载；FFmpeg 自身的 CUDA 后端同样是运行期加载。
struct CudaApi {
    void* lib = nullptr;
    decltype(&cuDriverGetVersion) driver_get_version = nullptr;
    decltype(&cuCtxPushCurrent_v2) ctx_push_current = nullptr;
    decltype(&cuCtxPopCurrent_v2) ctx_pop_current = nullptr;
    decltype(&cuCtxGetDevice) ctx_get_device = nullptr;
    decltype(&cuDeviceGetName) device_get_name = nullptr;
    decltype(&cuDeviceGetPCIBusId) device_get_pci_bus_id = nullptr;
    decltype(&cuImportExternalMemory) import_external_memory = nullptr;
    decltype(&cuExternalMemoryGetMappedBuffer)
        external_memory_get_mapped_buffer = nullptr;
    using DestroyExternalMemory = CUresult (*)(CUexternalMemory);
    DestroyExternalMemory destroy_external_memory = nullptr;
    decltype(&cuMemFree_v2) mem_free = nullptr;
    decltype(&cuMemcpy2DAsync_v2) memcpy2d_async = nullptr;
    decltype(&cuStreamSynchronize) stream_synchronize = nullptr;
    decltype(&cuGetErrorString) get_error_string = nullptr;
};

// 进程生命周期内常驻一份，不 dlclose：FFmpeg 也长期持有同一库的引用。
const CudaApi* load_cuda_api(std::string* error) {
    static CudaApi api;
    static std::string load_error;
    static std::once_flag once;
    std::call_once(once, [] {
        api.lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!api.lib) {
            const char* detail = dlerror();
            load_error = std::string("无法加载 libcuda.so.1：") +
                         (detail ? detail : "未知错误");
            return;
        }
        auto sym = [](const char* name) { return dlsym(api.lib, name); };
        api.driver_get_version =
            reinterpret_cast<decltype(api.driver_get_version)>(
                sym("cuDriverGetVersion"));
        api.ctx_push_current = reinterpret_cast<decltype(api.ctx_push_current)>(
            sym("cuCtxPushCurrent_v2"));
        api.ctx_pop_current = reinterpret_cast<decltype(api.ctx_pop_current)>(
            sym("cuCtxPopCurrent_v2"));
        api.ctx_get_device = reinterpret_cast<decltype(api.ctx_get_device)>(
            sym("cuCtxGetDevice"));
        api.device_get_name = reinterpret_cast<decltype(api.device_get_name)>(
            sym("cuDeviceGetName"));
        api.device_get_pci_bus_id =
            reinterpret_cast<decltype(api.device_get_pci_bus_id)>(
                sym("cuDeviceGetPCIBusId"));
        api.import_external_memory =
            reinterpret_cast<decltype(api.import_external_memory)>(
                sym("cuImportExternalMemory"));
        api.external_memory_get_mapped_buffer =
            reinterpret_cast<decltype(api.external_memory_get_mapped_buffer)>(
                sym("cuExternalMemoryGetMappedBuffer"));
        // CUDA 11 导出 cuDestroyExternalMemory，CUDA 12 起改名为
        // cuExternalMemoryDestroy；两者签名相同。
        api.destroy_external_memory =
            reinterpret_cast<CudaApi::DestroyExternalMemory>(
                sym("cuExternalMemoryDestroy"));
        if (!api.destroy_external_memory) {
            api.destroy_external_memory =
                reinterpret_cast<CudaApi::DestroyExternalMemory>(
                    sym("cuDestroyExternalMemory"));
        }
        api.mem_free =
            reinterpret_cast<decltype(api.mem_free)>(sym("cuMemFree_v2"));
        api.memcpy2d_async = reinterpret_cast<decltype(api.memcpy2d_async)>(
            sym("cuMemcpy2DAsync_v2"));
        api.stream_synchronize =
            reinterpret_cast<decltype(api.stream_synchronize)>(
                sym("cuStreamSynchronize"));
        api.get_error_string = reinterpret_cast<decltype(api.get_error_string)>(
            sym("cuGetErrorString"));
        if (!api.ctx_push_current || !api.ctx_pop_current ||
            !api.ctx_get_device || !api.device_get_name ||
            !api.import_external_memory ||
            !api.external_memory_get_mapped_buffer ||
            !api.destroy_external_memory || !api.mem_free ||
            !api.memcpy2d_async || !api.stream_synchronize) {
            load_error = "libcuda 缺少外部内存导入或拷贝接口";
        }
    });
    if (!api.lib || !load_error.empty()) {
        if (error) {
            *error = load_error.empty() ? "无法加载 libcuda.so.1" : load_error;
        }
        return nullptr;
    }
    return &api;
}

std::string cuda_error(const CudaApi* cu, CUresult rc, const char* what) {
    const char* text = nullptr;
    if (cu->get_error_string) cu->get_error_string(rc, &text);
    return std::string(what) + " failed (CUDA " +
           std::to_string(static_cast<int>(rc)) +
           (text ? std::string(" ") + text : "") + ")";
}

// 借用解码器的 CUcontext；析构时恢复先前的上下文。
class ScopedCudaContext {
  public:
    ScopedCudaContext(const CudaApi* cu, CUcontext ctx) : cu_(cu) {
        ok_ = cu_->ctx_push_current(ctx) == CUDA_SUCCESS;
    }
    ~ScopedCudaContext() {
        if (!ok_) return;
        CUcontext previous = nullptr;
        cu_->ctx_pop_current(&previous);
    }
    ScopedCudaContext(const ScopedCudaContext&) = delete;
    ScopedCudaContext& operator=(const ScopedCudaContext&) = delete;
    bool ok() const { return ok_; }

  private:
    const CudaApi* cu_;
    bool ok_ = false;
};

bool vk_failed(VkResult r, const char* what, std::string* error) {
    if (r == VK_SUCCESS) return false;
    if (error) {
        *error = std::string(what) + " failed (VkResult " +
                 std::to_string(static_cast<int>(r)) + ")";
    }
    KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : what);
    return true;
}

bool instance_extension_supported(const char* name) {
    uint32_t count = 0;
    if (vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr) !=
        VK_SUCCESS) {
        return false;
    }
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data());
    for (const auto& extension : extensions) {
        if (std::strcmp(extension.extensionName, name) == 0) return true;
    }
    return false;
}

// "domain:bus:device.function"（十六进制）与 Vulkan PCI 属性比对。
bool pci_bus_id_matches(const char* bus_id,
                        const VkPhysicalDevicePCIBusInfoPropertiesEXT& pci) {
    unsigned domain = 0, bus = 0, device = 0, function = 0;
    if (!bus_id || std::sscanf(bus_id, "%x:%x:%x.%x", &domain, &bus, &device,
                               &function) != 4) {
        return false;
    }
    return domain == pci.pciDomain && bus == pci.pciBus &&
           device == pci.pciDevice && function == pci.pciFunction;
}

}  // namespace

struct CudaDmabufExporter::State {
    struct Slot {
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t native_format = kNativeDmabufFormatNone;  // NV12 / P010
        uint32_t bytes_per_sample = 1;
        uint32_t stride = 0;  // 行距（字节）
        uint64_t off_uv = 0;  // 第二平面在对象内的偏移
        uint64_t size = 0;    // 导出对象大小
        bool in_use = false;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        // 槽位持有原始导出 fd；每帧使用其 dup，由 close_external_fds 关闭。
        int dma_fd = -1;
        CUexternalMemory ext_mem = nullptr;
        CUdeviceptr mapped = 0;
    };

    const CudaApi* cu = nullptr;
    // 借用解码器上下文与流；release_cuda 后 cuda_ctx 置空。
    CUcontext cuda_ctx = nullptr;
    CUstream stream = nullptr;
    vkutil::DeviceContext vk;
    uint32_t max_slots = 0;
    std::mutex mx;
    // 稳定指针池：Slot 一经创建地址不变，在飞帧凭指针归还。
    std::vector<std::unique_ptr<Slot>> slots;

    ~State();

    // 取得一个匹配（尺寸、格式）的槽位；上限已满时就地回收一个过时的空闲
    // 槽位（地址不变），仍在飞的槽位不会被选中。只有槽位耗尽才置 *busy；
    // 创建/导入失败属于永久错误。
    Slot* acquire(uint32_t w, uint32_t h, uint32_t native_format,
                  std::string* error, bool* busy);
    void release(Slot* slot);
    // 解码器设备仍然有效时释放全部 CUDA 映射；数据留在 Vulkan 分配中。
    void release_cuda();
    bool create_slot(Slot* slot, std::string* error);
    // 调用方持有 mx；需要解码器上下文仍然有效。
    void release_cuda_resources(Slot* slot);
    void destroy_vulkan(Slot* slot);
};

// 在飞帧对槽位的占用：帧的最后一个引用释放时归还槽位，并让池状态保持存活。
struct CudaDmabufExporter::Lease {
    std::shared_ptr<State> state;
    State::Slot* slot = nullptr;
    ~Lease();
};

CudaDmabufExporter::Lease::~Lease() {
    if (state && slot) state->release(slot);
}

CudaDmabufExporter::State::~State() {
    // 只剩 Vulkan 资源：CUDA 映射已随 release_cuda 释放。
    for (auto& slot : slots)
        destroy_vulkan(slot.get());
    vkutil::destroy(&vk);
}

void CudaDmabufExporter::State::destroy_vulkan(Slot* slot) {
    if (slot->image) vkDestroyImage(vk.device, slot->image, nullptr);
    if (slot->memory) vkFreeMemory(vk.device, slot->memory, nullptr);
    if (slot->dma_fd >= 0) close(slot->dma_fd);
    *slot = Slot{};
}

CudaDmabufExporter::State::Slot*
CudaDmabufExporter::State::acquire(uint32_t w, uint32_t h,
                                   uint32_t native_format, std::string* error,
                                   bool* busy) {
    if (busy) *busy = false;
    std::lock_guard<std::mutex> lock(mx);
    for (auto& slot : slots) {
        if (!slot->in_use && slot->w == w && slot->h == h &&
            slot->native_format == native_format) {
            slot->in_use = true;
            return slot.get();
        }
    }
    std::unique_ptr<Slot> created;
    Slot* slot = nullptr;
    if (slots.size() < max_slots) {
        created = std::make_unique<Slot>();
        slot = created.get();
    } else {
        for (auto& existing : slots) {
            if (!existing->in_use &&
                (existing->w != w || existing->h != h ||
                 existing->native_format != native_format)) {
                // 分辨率/格式变化后旧尺寸的空闲槽位已无用：原地重建以保持
                // 地址稳定，在飞帧仍凭旧指针归还各自槽位。
                slot = existing.get();
                release_cuda_resources(slot);
                destroy_vulkan(slot);
                break;
            }
        }
        if (!slot) {
            if (busy) *busy = true;
            if (error) *error = "导出槽位已耗尽（等待在飞帧释放）";
            return nullptr;
        }
    }
    slot->w = w;
    slot->h = h;
    slot->native_format = native_format;
    slot->bytes_per_sample = native_format == kNativeDmabufFormatP010 ? 2 : 1;
    slot->stride = w * slot->bytes_per_sample;
    if (!create_slot(slot, error)) {
        release_cuda_resources(slot);
        destroy_vulkan(slot);
        return nullptr;
    }
    slot->in_use = true;
    if (created) slots.push_back(std::move(created));
    return slot;
}

void CudaDmabufExporter::State::release(Slot* slot) {
    std::lock_guard<std::mutex> lock(mx);
    slot->in_use = false;
}

void CudaDmabufExporter::State::release_cuda() {
    std::lock_guard<std::mutex> lock(mx);
    if (!cuda_ctx) return;
    for (auto& slot : slots)
        release_cuda_resources(slot.get());
    cuda_ctx = nullptr;
    stream = nullptr;
}

void CudaDmabufExporter::State::release_cuda_resources(Slot* slot) {
    if (!slot->mapped && !slot->ext_mem) return;
    ScopedCudaContext ctx(cu, cuda_ctx);
    if (!ctx.ok()) return;
    if (slot->mapped) {
        cu->mem_free(slot->mapped);
        slot->mapped = 0;
    }
    if (slot->ext_mem) {
        cu->destroy_external_memory(slot->ext_mem);
        slot->ext_mem = nullptr;
    }
}

bool CudaDmabufExporter::State::create_slot(Slot* slot, std::string* error) {
    const VkFormat format =
        slot->native_format == kNativeDmabufFormatNv12
            ? VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
            : VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;

    // 显式 LINEAR 布局。NVIDIA 导入方不采用显式给出的第二平面偏移，而是按
    // 自己补齐后的 Y 平面大小放置 UV：首轮创建后读取驱动报告的平面大小，
    // 两者不一致时按驱动的大小重建图像。
    uint64_t off_uv = static_cast<uint64_t>(slot->stride) * slot->h;
    for (int pass = 0; pass < 2; ++pass) {
        VkSubresourceLayout layouts[2]{};
        layouts[0].offset = 0;
        layouts[0].rowPitch = slot->stride;
        layouts[1].offset = off_uv;
        layouts[1].rowPitch = slot->stride;
        VkImageDrmFormatModifierExplicitCreateInfoEXT explicit_modifier{};
        explicit_modifier.sType =
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        explicit_modifier.drmFormatModifier = kDrmFormatModLinear;
        explicit_modifier.drmFormatModifierPlaneCount = 2;
        explicit_modifier.pPlaneLayouts = layouts;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = kHandleTypes;
        external.pNext = &explicit_modifier;
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.pNext = &external;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {slot->w, slot->h, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        info.usage =
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        if (vk_failed(vkCreateImage(vk.device, &info, nullptr, &image),
                      "vkCreateImage(CUDA export)", error)) {
            return false;
        }
        VkSubresourceLayout plane0{};
        VkImageSubresource subresource{VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0};
        vkGetImageSubresourceLayout(vk.device, image, &subresource, &plane0);
        if (pass == 0 && plane0.size > off_uv) {
            off_uv = plane0.size;
            vkDestroyImage(vk.device, image, nullptr);
            continue;
        }
        slot->image = image;
        slot->off_uv = off_uv;
        break;
    }

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(vk.device, slot->image, &requirements);
    const uint64_t uv_bytes = static_cast<uint64_t>(slot->stride) * slot->h / 2;
    uint64_t size = off_uv + uv_bytes;
    if (size < requirements.size) size = requirements.size;
    const uint64_t alignment =
        requirements.alignment ? requirements.alignment : 1;
    size = (size + alignment - 1) / alignment * alignment;

    uint32_t memory_type =
        vkutil::find_memory_type(vk.physical, requirements.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, nullptr);
    if (memory_type == UINT32_MAX) {
        memory_type = vkutil::find_memory_type(
            vk.physical, requirements.memoryTypeBits, 0, error);
    }
    if (memory_type == UINT32_MAX) return false;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = slot->image;
    VkExportMemoryAllocateInfo export_info{};
    export_info.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_info.handleTypes = kHandleTypes;
    export_info.pNext = &dedicated;
    VkMemoryAllocateInfo allocate{};
    allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocate.pNext = &export_info;
    allocate.allocationSize = size;
    allocate.memoryTypeIndex = memory_type;
    if (vk_failed(
            vkAllocateMemory(vk.device, &allocate, nullptr, &slot->memory),
            "vkAllocateMemory(CUDA export)", error)) {
        return false;
    }
    slot->size = size;
    if (vk_failed(vkBindImageMemory(vk.device, slot->image, slot->memory, 0),
                  "vkBindImageMemory(CUDA export)", error)) {
        return false;
    }

    // 同一份分配导出两种句柄：DMA-BUF 交给消费方，opaque fd 交给 CUDA 写入。
    VkMemoryGetFdInfoKHR fd_info{};
    fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fd_info.memory = slot->memory;
    fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (vk_failed(vk.get_memory_fd(vk.device, &fd_info, &slot->dma_fd),
                  "vkGetMemoryFdKHR(DMA_BUF)", error)) {
        return false;
    }
    int opaque_fd = -1;
    fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    if (vk_failed(vk.get_memory_fd(vk.device, &fd_info, &opaque_fd),
                  "vkGetMemoryFdKHR(OPAQUE_FD)", error)) {
        return false;
    }

    ScopedCudaContext ctx(cu, cuda_ctx);
    if (!ctx.ok()) {
        close(opaque_fd);
        if (error)
            *error =
                cuda_error(cu, CUDA_ERROR_INVALID_CONTEXT, "cuCtxPushCurrent");
        return false;
    }
    // cuImportExternalMemory 成功后接管 opaque fd。
    CUDA_EXTERNAL_MEMORY_HANDLE_DESC handle{};
    handle.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
    handle.handle.fd = opaque_fd;
    handle.size = slot->size;
    CUresult rc = cu->import_external_memory(&slot->ext_mem, &handle);
    if (rc != CUDA_SUCCESS) {
        close(opaque_fd);
        if (error) *error = cuda_error(cu, rc, "cuImportExternalMemory");
        KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : "");
        return false;
    }
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC buffer{};
    buffer.size = slot->size;
    rc = cu->external_memory_get_mapped_buffer(&slot->mapped, slot->ext_mem,
                                               &buffer);
    if (rc != CUDA_SUCCESS) {
        if (error)
            *error = cuda_error(cu, rc, "cuExternalMemoryGetMappedBuffer");
        KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : "");
        return false;
    }
    return true;
}

CudaDmabufExporter::~CudaDmabufExporter() {
    if (state_) state_->release_cuda();
}

bool CudaDmabufExporter::init(AVBufferRef* device_ref, uint32_t max_slots,
                              std::string* error) {
    if (inited()) return true;
    if (max_slots == 0) {
        if (error) *error = "导出器需要 max_slots > 0";
        return false;
    }
    if (!device_ref || !device_ref->data) {
        if (error) *error = "缺少 CUDA 设备上下文";
        return false;
    }
    const CudaApi* cu = load_cuda_api(error);
    if (!cu) return false;
    auto* device = reinterpret_cast<AVHWDeviceContext*>(device_ref->data);
    if (device->type != AV_HWDEVICE_TYPE_CUDA || !device->hwctx) {
        if (error) *error = "设备上下文不是 CUDA 硬解上下文";
        return false;
    }
    auto* cuda_device = static_cast<AVCUDADeviceContext*>(device->hwctx);

    auto state = std::make_shared<State>();
    state->cu = cu;
    state->cuda_ctx = cuda_device->cuda_ctx;
    state->stream = cuda_device->stream;
    state->max_slots = max_slots;

    char name[128] = "?";
    char bus_id[32] = {};
    int driver_version = 0;
    {
        ScopedCudaContext ctx(cu, state->cuda_ctx);
        if (!ctx.ok()) {
            if (error)
                *error = cuda_error(cu, CUDA_ERROR_INVALID_CONTEXT,
                                    "cuCtxPushCurrent");
            return false;
        }
        CUdevice cu_device = 0;
        if (cu->ctx_get_device(&cu_device) != CUDA_SUCCESS ||
            cu->device_get_name(name, sizeof(name), cu_device) !=
                CUDA_SUCCESS) {
            if (error) *error = "无法读取 CUDA 设备名称";
            return false;
        }
        if (cu->device_get_pci_bus_id) {
            cu->device_get_pci_bus_id(bus_id, sizeof(bus_id), cu_device);
        }
        if (cu->driver_get_version) cu->driver_get_version(&driver_version);
    }

    // 导出分配必须落在解码所用的同一块 GPU 上：CUDA 导入要求同一设备。
    // Vulkan 侧先按设备名选中，再用 PCI 总线号（扩展可用时）核对。
    std::vector<const char*> instance_extensions;
    const bool pci_info =
        instance_extension_supported(VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    if (pci_info)
        instance_extensions.push_back(VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    if (!vkutil::create_instance(instance_extensions, &state->vk.instance,
                                 error)) {
        KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : "");
        return false;
    }
    if (!vkutil::pick_and_create_device(
            {VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME}, &state->vk,
            error, name)) {
        KOP_LOG_ERROR(kTag, "没有与 CUDA 设备 %s 同卡的 DMA-BUF 导出能力：%s",
                      name, error ? error->c_str() : "");
        return false;
    }
    if (pci_info && bus_id[0]) {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{};
        pci.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &pci;
        vkGetPhysicalDeviceProperties2(state->vk.physical, &properties);
        if (!pci_bus_id_matches(bus_id, pci)) {
            if (error) {
                *error = std::string("Vulkan 导出设备 ") +
                         state->vk.device_name + " 与 CUDA 设备 " + name +
                         "（" + bus_id + "）不是同一块 GPU";
            }
            KOP_LOG_ERROR(kTag, "%s",
                          error ? error->c_str() : "CUDA/Vulkan 设备不匹配");
            return false;
        }
    }

    KOP_LOG_INFO(kTag,
                 "CUDA DMA-BUF 导出器就绪：%s（%s，CUDA driver %d，Vulkan %s）",
                 name, bus_id[0] ? bus_id : "PCI 未知", driver_version,
                 state->vk.device_name.c_str());
    state_ = std::move(state);
    return true;
}

OwnedFrame* CudaDmabufExporter::export_frame(const AVFrame* hw,
                                             uint32_t accepted_formats,
                                             std::string* error, bool* busy) {
    if (busy) *busy = false;
    if (!state_) {
        if (error) *error = "导出器未初始化";
        return nullptr;
    }
    if (!hw || hw->format != AV_PIX_FMT_CUDA || !hw->hw_frames_ctx ||
        !hw->hw_frames_ctx->data) {
        if (error) *error = "非 CUDA 硬解帧";
        return nullptr;
    }
    const auto* frames =
        reinterpret_cast<AVHWFramesContext*>(hw->hw_frames_ctx->data);
    uint32_t native_format = kNativeDmabufFormatNone;
    switch (frames->sw_format) {
        case AV_PIX_FMT_NV12:
            native_format = kNativeDmabufFormatNv12;
            break;
        case AV_PIX_FMT_P010LE:
            native_format = kNativeDmabufFormatP010;
            break;
        default:
            break;
    }
    if (native_format == kNativeDmabufFormatNone) {
        if (error) *error = "表面格式未注册原生 DMA-BUF 导出器";
        return nullptr;
    }
    if (!native_dmabuf_format_supported(accepted_formats, native_format)) {
        if (error) *error = "下游未协商该原生表面格式";
        return nullptr;
    }
    if (hw->width <= 0 || hw->height <= 0 || (hw->width & 1) ||
        (hw->height & 1) || !hw->data[0] || hw->linesize[0] <= 0) {
        if (error) *error = "CUDA 帧尺寸或布局不适合线性导出";
        return nullptr;
    }

    State* state = state_.get();
    State::Slot* slot = state->acquire(
        static_cast<uint32_t>(hw->width),
        static_cast<uint32_t>(hw->height), native_format, error, busy);
    if (!slot) return nullptr;

    // 设备内拷贝：在解码器的上下文与流上执行，同步后帧即可被外部读取。
    bool copied = false;
    {
        ScopedCudaContext ctx(state->cu, state->cuda_ctx);
        if (ctx.ok()) {
            const size_t row_bytes =
                static_cast<size_t>(hw->width) * slot->bytes_per_sample;
            const int uv_pitch =
                hw->linesize[1] > 0 ? hw->linesize[1] : hw->linesize[0];
            const uint8_t* uv =
                hw->data[1]
                    ? hw->data[1]
                    : hw->data[0] +
                          static_cast<ptrdiff_t>(hw->linesize[0]) * hw->height;
            CUDA_MEMCPY2D copy{};
            copy.srcXInBytes = 0;
            copy.srcY = 0;
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcPitch = static_cast<size_t>(hw->linesize[0]);
            copy.dstXInBytes = 0;
            copy.dstY = 0;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstPitch = slot->stride;
            copy.WidthInBytes = row_bytes;

            copy.srcDevice = reinterpret_cast<CUdeviceptr>(hw->data[0]);
            copy.dstDevice = slot->mapped;
            copy.Height = static_cast<size_t>(hw->height);
            CUresult rc = state->cu->memcpy2d_async(&copy, state->stream);

            copy.srcDevice = reinterpret_cast<CUdeviceptr>(uv);
            copy.srcPitch = static_cast<size_t>(uv_pitch);
            copy.dstDevice = slot->mapped + slot->off_uv;
            copy.Height = static_cast<size_t>(hw->height) / 2;
            if (rc == CUDA_SUCCESS)
                rc = state->cu->memcpy2d_async(&copy, state->stream);
            if (rc == CUDA_SUCCESS)
                rc = state->cu->stream_synchronize(state->stream);
            if (rc == CUDA_SUCCESS) {
                copied = true;
            } else if (error) {
                *error = cuda_error(state->cu, rc, "cuMemcpy2DAsync");
            }
        } else if (error) {
            *error = "CUDA 上下文已释放，无法导出";
        }
    }
    if (!copied) {
        state->release(slot);
        KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : "导出拷贝失败");
        return nullptr;
    }

    OwnedFrame* out = make_external_frame(KOPAW_MEDIA_VIDEO, hw->pts, hw->pts);
    const int fd = fcntl(slot->dma_fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        state->release(slot);
        delete out;
        if (error) *error = "DMA-BUF fd 复制失败";
        return nullptr;
    }
    out->frame.drm_fourcc = native_format == kNativeDmabufFormatNv12
                                ? kDrmFormatNv12
                                : kDrmFormatP010;
    out->frame.format.video.width = static_cast<uint32_t>(hw->width);
    out->frame.format.video.height = static_cast<uint32_t>(hw->height);
    out->frame.color = color_metadata_from_av_frame(hw);
    out->frame.size = static_cast<uintptr_t>(slot->size);
    out->frame.dma_fd = fd;
    // DMABUF 帧的本地句柄约定为首个对象 fd（跨进程传输走协议层的 fd 通道）
    out->frame.dma_buf_handle =
        static_cast<uint64_t>(static_cast<uintptr_t>(fd));
    out->frame.plane_count = 2;
    for (uint32_t i = 0; i < 2; ++i) {
        out->frame.planes[i].fd = fd;
        out->frame.planes[i].offset =
            static_cast<uint32_t>(i == 0 ? 0 : slot->off_uv);
        out->frame.planes[i].stride = slot->stride;
        out->frame.planes[i].modifier = kDrmFormatModLinear;
    }
    // 拷贝已在导出前同步完成，数据就绪，置 NONE
    out->frame.acquire_fence.kind = KOPAW_SYNC_FENCE_NONE;

    auto* lease = new Lease{state_, slot};
    out->external_ctx = lease;
    out->external_release = [](void* ctx, OwnedFrame*) {
        delete static_cast<Lease*>(ctx);
    };
    KOP_LOG_DEBUG(kTag,
                  "导出 %dx%d fourcc=0x%08x fd=%d stride=%u uv_offset=%llu",
                  hw->width, hw->height, out->frame.drm_fourcc, fd,
                  slot->stride, static_cast<unsigned long long>(slot->off_uv));
    return out;
}

const std::string& CudaDmabufExporter::device_name() const {
    static const std::string empty;
    return state_ ? state_->vk.device_name : empty;
}

uint32_t CudaDmabufExporter::live_slots() const {
    if (!state_) return 0;
    std::lock_guard<std::mutex> lock(state_->mx);
    return static_cast<uint32_t>(state_->slots.size());
}

uint32_t CudaDmabufExporter::busy_slots() const {
    if (!state_) return 0;
    std::lock_guard<std::mutex> lock(state_->mx);
    uint32_t busy = 0;
    for (const auto& slot : state_->slots)
        busy += slot->in_use ? 1 : 0;
    return busy;
}

}  // namespace kopaw
