#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <unistd.h>

#include "frame.hpp"
#include "kop/vk_yuv_manual.hpp"
#include "render/vulkan/vk_ycbcr.hpp"

namespace {

void check(bool ok, const char* expression, int line) {
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        std::exit(1);
    }
}
#define CHECK(expression) check((expression), #expression, __LINE__)

constexpr VkFormatFeatureFlags kSampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
constexpr VkFormatFeatureFlags kMidpoint =
    VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT;
constexpr VkFormatFeatureFlags kLinear =
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT;
VkFormatFeatureFlags features = kSampled | kMidpoint | kLinear;
VkFormatFeatureFlags p010_mod_features = kSampled;  // ANV: 无 chroma/conversion 位
VkFormatFeatureFlags plane_features =
    kSampled | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
bool expose_p010_modifier = false;
uint32_t p010_plane_count = 2;
uint64_t modifier_value = 0;
uint32_t plane_count = 2;
uint32_t descriptor_count = 3;
bool importable = true;
VkResult query_status = VK_SUCCESS;
unsigned queries = 0;

template <typename T>
T* find_in_chain(void* head, VkStructureType type) {
    auto* base = static_cast<VkBaseOutStructure*>(head);
    while (base) {
        if (base->sType == type) return reinterpret_cast<T*>(base);
        base = base->pNext;
    }
    return nullptr;
}

KopawFrame make_frame(int fd) {
    KopawFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.media_type = KOPAW_MEDIA_VIDEO;
    frame.memory_type = KOPAW_MEMORY_DMABUF;
    frame.drm_fourcc = kopaw::kDrmFormatNv12;
    frame.format.video.width = 1280;
    frame.format.video.height = 720;
    frame.plane_count = 2;
    frame.planes[0].fd = frame.planes[1].fd = fd;
    frame.planes[0].stride = frame.planes[1].stride = 1280;
    frame.planes[1].offset = 1280 * 720;
    frame.size = 1280 * 1080;
    frame.retain = [](KopawFrame*) {};
    frame.release = [](KopawFrame*) {};
    frame.color.range = KOPAW_COLOR_RANGE_LIMITED;
    frame.color.matrix = KOPAW_COLOR_MATRIX_BT709;
    frame.color.transfer = KOPAW_COLOR_TRANSFER_BT709;
    frame.color.primaries = KOPAW_COLOR_PRIMARIES_BT709;
    frame.color.chroma_location = KOPAW_CHROMA_LOCATION_CENTER;
    return frame;
}

} // namespace

// Simulated drivers deliberately expose different optimal/modifier features,
// so these tests exercise capability decisions without requiring a GPU.
extern "C" VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice, VkFormat format, VkFormatProperties2* properties) {
    CHECK(properties->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2);
    auto* list =
        static_cast<VkDrmFormatModifierPropertiesListEXT*>(properties->pNext);
    CHECK(list->sType ==
          VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
    properties->formatProperties.optimalTilingFeatures =
        kSampled | kMidpoint | kLinear;
    list->drmFormatModifierCount = 0;
    if (format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
        if (list->pDrmFormatModifierProperties) {
            list->pDrmFormatModifierProperties[0] = {modifier_value, plane_count,
                                                     features};
        }
        list->drmFormatModifierCount = 1;
        return;
    }
    if (!expose_p010_modifier) return;
    if (format == kop::vkmanual::kP010Format) {
        if (list->pDrmFormatModifierProperties) {
            list->pDrmFormatModifierProperties[0] = {
                modifier_value, p010_plane_count, p010_mod_features};
        }
        list->drmFormatModifierCount = 1;
    } else if (format == kop::vkmanual::kP010Plane0ViewFormat ||
               format == kop::vkmanual::kP010Plane1ViewFormat) {
        if (list->pDrmFormatModifierProperties) {
            list->pDrmFormatModifierProperties[0] = {modifier_value, 1,
                                                     plane_features};
        }
        list->drmFormatModifierCount = 1;
    }
}

extern "C" VKAPI_ATTR VkResult VKAPI_CALL
vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2* info,
    VkImageFormatProperties2* properties) {
    ++queries;
    CHECK(info->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2);
    CHECK(info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT);
    CHECK(info->usage == VK_IMAGE_USAGE_SAMPLED_BIT);
    auto* external =
        find_in_chain<VkPhysicalDeviceExternalImageFormatInfo>(
            const_cast<void*>(static_cast<const void*>(info->pNext)),
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    CHECK(external != nullptr);
    CHECK(external->handleType ==
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
    auto* modifier =
        find_in_chain<VkPhysicalDeviceImageDrmFormatModifierInfoEXT>(
            const_cast<void*>(static_cast<const void*>(info->pNext)),
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
    CHECK(modifier != nullptr);
    CHECK(modifier->drmFormatModifier == modifier_value);
    CHECK(modifier->sharingMode == VK_SHARING_MODE_EXCLUSIVE);
    auto* list = find_in_chain<VkImageFormatListCreateInfo>(
        const_cast<void*>(static_cast<const void*>(info->pNext)),
        VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO);
    if (info->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) {
        // VUID-VkPhysicalDeviceImageFormatInfo2-tiling-02313
        CHECK(list != nullptr);
        CHECK(list->viewFormatCount == 2);
    }
    auto* imported =
        find_in_chain<VkExternalImageFormatProperties>(
            properties->pNext,
            VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    CHECK(imported != nullptr);
    auto* ycbcr =
        find_in_chain<VkSamplerYcbcrConversionImageFormatProperties>(
            properties->pNext,
            VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES);
    imported->externalMemoryProperties.externalMemoryFeatures =
        importable ? VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT : 0;
    imported->externalMemoryProperties.compatibleHandleTypes =
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (ycbcr) {
        CHECK(ycbcr->sType ==
              VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES);
        ycbcr->combinedImageSamplerDescriptorCount = descriptor_count;
    }
    properties->imageFormatProperties.maxExtent = {4096, 4096, 1};
    return query_status;
}

int main() {
    FILE* object = std::tmpfile();
    FILE* other = std::tmpfile();
    CHECK(object && other);
    auto frame = make_frame(fileno(object));
    kopaw::YcbcrConfig config;
    std::string error;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
    CHECK(config.model == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
    CHECK(
        kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config, &error));
    CHECK(!config.manual_planes);
    CHECK(config.descriptor_count == 3);
    CHECK(config.filter == VK_FILTER_LINEAR);
    CHECK(config.range == VK_SAMPLER_YCBCR_RANGE_ITU_NARROW);
    CHECK(config.x_chroma_location == VK_CHROMA_LOCATION_MIDPOINT);
    CHECK(config.y_chroma_location == VK_CHROMA_LOCATION_MIDPOINT);

    // Matrix selection is contract-driven. Resolution never selects BT.601.
    frame.format.video.height = 480;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.model == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709);
    frame.color.matrix = KOPAW_COLOR_MATRIX_BT601;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.model == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601);
    frame = make_frame(fileno(object));
    frame.drm_fourcc = kopaw::kDrmFormatP010;
    frame.planes[0].stride = frame.planes[1].stride = 2560;
    frame.planes[1].offset *= 2;
    frame.size *= 2;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16);
    // expose_p010_modifier=false：模拟完全不暴露 P010 modifier 的驱动，仍须失败。
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    frame = make_frame(fileno(object));
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(
        kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config, &error));

    frame.color.range = KOPAW_COLOR_RANGE_FULL;
    frame.color.matrix = KOPAW_COLOR_MATRIX_BT2020_NCL;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.model == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020);
    CHECK(config.range == VK_SAMPLER_YCBCR_RANGE_ITU_FULL);
    frame = make_frame(fileno(object));
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));

    features = kSampled | VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    frame.color.chroma_location = KOPAW_CHROMA_LOCATION_TOPLEFT;
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    CHECK(config.x_chroma_location == VK_CHROMA_LOCATION_COSITED_EVEN);
    CHECK(config.y_chroma_location == VK_CHROMA_LOCATION_COSITED_EVEN);
    CHECK(
        kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config, &error));
    CHECK(config.filter == VK_FILTER_NEAREST);
    frame = make_frame(fileno(object));
    CHECK(kopaw::describe_ycbcr_frame(&frame, &config, &error));
    features = kSampled | kMidpoint |
               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    CHECK(
        kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config, &error));
    CHECK(config.filter == VK_FILTER_NEAREST);
    features = kSampled;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    features = kMidpoint;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    features = kSampled | kMidpoint;
    plane_count = 3;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    plane_count = 2;
    importable = false;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    importable = true;
    descriptor_count = 0;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    descriptor_count = 3;
    query_status = VK_ERROR_FORMAT_NOT_SUPPORTED;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    query_status = VK_SUCCESS;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 8192, 720, &config,
                                      &error));
    modifier_value = 123;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    config.modifier = 123;
    CHECK(
        kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config, &error));
    CHECK(queries > 0);

    // ---- P010 手动双平面回退 ----
    modifier_value = 0;
    expose_p010_modifier = true;
    p010_plane_count = 2;
    // ANV 真实形态：P010 modifier 只给 SAMPLED_IMAGE（甚至 linear filter 都无），
    // 无 MIDPOINT/COSITED、无 CONVERSION_LINEAR_FILTER。
    p010_mod_features = kSampled;
    plane_features =
        kSampled | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

    auto p010 = make_frame(fileno(object));
    p010.drm_fourcc = kopaw::kDrmFormatP010;
    p010.planes[0].stride = p010.planes[1].stride = 2560;
    p010.planes[1].offset *= 2;
    p010.size *= 2;
    p010.color.matrix = KOPAW_COLOR_MATRIX_BT2020_NCL;
    p010.color.range = KOPAW_COLOR_RANGE_LIMITED;
    p010.color.chroma_location = KOPAW_CHROMA_LOCATION_LEFT;
    CHECK(kopaw::describe_ycbcr_frame(&p010, &config, &error));
    CHECK(kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                     &error));
    CHECK(config.manual_planes);
    CHECK(config.descriptor_count == 2);
    CHECK(config.filter == VK_FILTER_LINEAR);
    CHECK(config.x_chroma_location == VK_CHROMA_LOCATION_COSITED_EVEN);
    CHECK(config.y_chroma_location == VK_CHROMA_LOCATION_MIDPOINT);
    CHECK(config.model == VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020);
    CHECK(std::fabs(kop::vkmanual::chroma_uv_offset(
                        config.x_chroma_location, p010.format.video.width) -
                    0.5f / 1280.0f) < 1e-9f);
    CHECK(kop::vkmanual::chroma_uv_offset(config.y_chroma_location,
                                          p010.format.video.height) == 0.0f);

    // UV 平面不支持 LINEAR 时退回 NEAREST，仍然可以手动采样。
    plane_features = kSampled;
    CHECK(kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                     &error));
    CHECK(config.manual_planes && config.filter == VK_FILTER_NEAREST);

    // 平面视图格式不支持 SAMPLED_IMAGE → 手动回退也必须失败。
    plane_features = 0;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    plane_features =
        kSampled | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;

    // P010 多平面自身 planeCount 非 2 或缺 SAMPLED_IMAGE → 失败。
    p010_plane_count = 1;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    p010_plane_count = 2;
    p010_mod_features = 0;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    p010_mod_features = kSampled;

    // 导入性 / 尺寸 / 查询状态约束对手动路径同样生效。
    importable = false;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    importable = true;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 8192, 720, &config,
                                      &error));
    query_status = VK_ERROR_FORMAT_NOT_SUPPORTED;
    CHECK(!kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                      &error));
    query_status = VK_SUCCESS;

    // 若驱动确实为 P010 提供了完整 YCbCr conversion 能力，转换快路径优先。
    // 当前 p010 帧 chroma_location=LEFT（x=COSITED_EVEN, y=MIDPOINT），
    // 转换路径要求同时支持 COSITED 与 MIDPOINT。
    p010_mod_features =
        kSampled | kMidpoint | kLinear |
        VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
    CHECK(kopaw::query_ycbcr_support(VK_NULL_HANDLE, 1280, 720, &config,
                                     &error));
    CHECK(!config.manual_planes);
    CHECK(config.descriptor_count == 3);

    // 手动路径不能掩盖 P010 帧自身的布局/色彩元数据错误。
    p010_mod_features = kSampled;
    auto bad_p010 = p010;
    bad_p010.color.matrix = KOPAW_COLOR_MATRIX_UNKNOWN;
    CHECK(!kopaw::describe_ycbcr_frame(&bad_p010, &config, &error));

    auto invalid = frame;
    invalid.struct_size = static_cast<uint32_t>(offsetof(KopawFrame, color));
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.color.range = KOPAW_COLOR_RANGE_UNKNOWN;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.color.matrix = KOPAW_COLOR_MATRIX_UNKNOWN;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.color.matrix = KOPAW_COLOR_MATRIX_BT2020_CL;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.color.chroma_location = KOPAW_CHROMA_LOCATION_BOTTOM;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.planes[1].fd = fileno(other);
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid.planes[1].fd = dup(frame.planes[0].fd);
    CHECK(invalid.planes[1].fd >= 0);
    CHECK(kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    close(invalid.planes[1].fd);
    invalid = frame;
    invalid.planes[1].offset = 1;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.planes[1].stride = 1;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.size -= 1;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.planes[1].modifier = 123;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid.planes[0].modifier = invalid.planes[1].modifier =
        kopaw::kDrmFormatModInvalid;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.format.video.width = 1279;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.plane_count = 3;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.retain = nullptr;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    invalid = frame;
    invalid.drm_fourcc = 0;
    CHECK(!kopaw::describe_ycbcr_frame(&invalid, &config, &error));
    CHECK(!kopaw::describe_ycbcr_frame(nullptr, &config, &error));
    std::fclose(object);
    std::fclose(other);
    std::puts(
        "YCbCr format, modifier, descriptor, manual P010 fallback and "
        "frame-layout checks passed");
}
