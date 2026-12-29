// P2 核心链路测试：VulkanScene NV12 两平面导入 → YUV→RGB 合成 → 目标回读。
//
// 生产端在本进程用 Vulkan 导出 NV12 LINEAR DMA-BUF（等价 VAAPI 解码帧的
// 交付形态：两平面共享同一 DRM 对象、双平面 stride/offset、无 acquire
// fence——解码同步已在生产侧完成）；VulkanScene 以 BUS 同款路径导入、
// 合成、导出目标；读回端逐点核对 BT.601 有限范围转换结果：
//   Y=64,  U=V=128 → RGB ≈ (64-16)*1.164  = 56
//   Y=200, U=V=128 → RGB ≈ (200-16)*1.164 = 214
// 无 DMA-BUF 能力的环境以 77 跳过。
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "kop/vk_util.hpp"
#include "kop/vk_yuv_manual.hpp"
#include "vk_scene.hpp"

namespace {

constexpr uint32_t kW = 64;
constexpr uint32_t kH = 48;
constexpr uint32_t kNv12Fourcc = 0x3231564Eu;  // DRM_FORMAT_NV12

int fail(const char* message) {
    std::fprintf(stderr, "vk nv12 scene: FAIL %s\n", message);
    return 1;
}

int skip(const std::string& reason) {
    std::fprintf(stdout, "vk nv12 scene: SKIP (%s)\n", reason.c_str());
    return 77;
}

// 参考实现（与 kopaw/modules/render/shaders/color.glsl 同一公式）：
// 非线性编码值 → EOTF 线性化 →（PQ/HLG 色调映射）→ sRGB OETF 编码。
// 8bit 有限范围展开：(Y-16)/219，色度为中性时非线性 RGB == Y。
float eotf_bt709(float v) {
    return v < 0.081f ? v / 4.5f
                     : std::pow((v + 0.099f) / 1.099f, 1.0f / 0.45f);
}

float eotf_pq(float v) {
    const float m1 = 2610.0f / 16384.0f;
    const float m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f;
    const float c2 = 2413.0f / 4096.0f * 32.0f;
    const float c3 = 2392.0f / 4096.0f * 32.0f;
    const float em = std::pow(v, 1.0f / m2);
    return 10000.0f * std::pow((em - c1) / (c2 - c3 * em), 1.0f / m1);
}

float tonemap(float lin, float peak_in) {
    const float t = lin / peak_in;
    const float scale = (t <= 1.0f ? 1.0f : (2.0f - 1.0f / t) / t) / peak_in;
    return lin * scale;
}

float oetf_srgb(float l) {
    return l <= 0.0031308f ? l * 12.92f
                           : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
}

// 有限范围 luma 编码值 → 期望的 8bit 输出（0-255 浮点，BT.709 传递函数）
float expect_sdr(uint8_t y) {
    return oetf_srgb(eotf_bt709((y - 16.0f) / 219.0f)) * 255.0f;
}

// 有限范围 luma 编码值 → PQ 解码 + 以 max_cll 为锚的色调映射 → sRGB 编码
float expect_pq(uint8_t y, float max_cll) {
    return oetf_srgb(tonemap(eotf_pq((y - 16.0f) / 219.0f), max_cll)) * 255.0f;
}

double pq_eotf_cd(double v) {
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    const double vc = std::min(1.0, std::max(0.0, v));
    const double em = std::pow(vc, 1.0 / m2);
    return 10000.0 * std::pow(std::max(em - c1, 0.0) / (c2 - c3 * em), 1.0 / m1);
}

double pq_oetf_code(double l_cd) {
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    const double lc = std::min(10000.0, std::max(0.0, l_cd)) / 10000.0;
    const double l = std::pow(lc, m1);
    return std::min(1.0, std::max(0.0, std::pow((c1 + c2 * l) / (1.0 + c3 * l), m2)));
}

// 与 nv12.frag（8bit 有限范围 + KDF BT.601 精确逆矩阵）及 color.glsl（PQ EOTF
// → Rec.2020 原色转换 → PQ OETF，HDR10 直出不加应用侧 tone map）逐项同源。
void expected_hdr10(uint8_t y8, uint8_t u8, uint8_t v8, uint32_t out10[3]) {
    const double y = (static_cast<double>(y8) - 16.0) / 219.0;
    // C'_B/C'_R 定义域 [-0.5, 0.5]，分母为 2*Cs（即 (code-128)/(2*112)）。
    const double u = (static_cast<double>(u8) - 128.0) / (2.0 * 112.0);
    const double v = (static_cast<double>(v8) - 128.0) / (2.0 * 112.0);
    const double kr = 0.299, kb = 0.114, kg = 1.0 - kr - kb;
    const double cr_scale = 2.0 * (1.0 - kr);
    const double cb_scale = 2.0 * (1.0 - kb);
    const double nonlin[3] = {
        y + cr_scale * v,
        y - (kb * cb_scale / kg) * u - (kr * cr_scale / kg) * v,
        y + cb_scale * u};
    const double lin_r = pq_eotf_cd(nonlin[0]);
    const double lin_g = pq_eotf_cd(nonlin[1]);
    const double lin_b = pq_eotf_cd(nonlin[2]);
    // GLSL mat3 列主序展开（BT.601 走默认的 BT.709→2020 近似矩阵）。
    const double r2020 = 0.6274040 * lin_r + 0.3292830 * lin_g + 0.0433130 * lin_b;
    const double g2020 = 0.0690970 * lin_r + 0.9195410 * lin_g + 0.0113620 * lin_b;
    const double b2020 = 0.0163910 * lin_r + 0.0880130 * lin_g + 0.8955960 * lin_b;
    out10[0] = static_cast<uint32_t>(std::lround(pq_oetf_code(r2020) * 1023.0));
    out10[1] = static_cast<uint32_t>(std::lround(pq_oetf_code(g2020) * 1023.0));
    out10[2] = static_cast<uint32_t>(std::lround(pq_oetf_code(b2020) * 1023.0));
}

double clamp01(double v) { return std::min(1.0, std::max(0.0, v)); }

double eotf1_cpu(double v, int tf) {
    if (tf == KOPAW_COLOR_TRANSFER_SRGB) {
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    }
    if (tf == KOPAW_COLOR_TRANSFER_GAMMA22) {
        return std::pow(clamp01(v), 2.2);
    }
    if (tf == KOPAW_COLOR_TRANSFER_PQ) return pq_eotf_cd(v);
    if (tf == KOPAW_COLOR_TRANSFER_HLG) {
        const double a = 0.17883277, b = 0.28466892, c = 0.55991073;
        return v <= 0.5 ? v * v / 3.0 : (std::exp((v - c) / a) + b) / 12.0;
    }
    return v < 0.081 ? v / 4.5 : std::pow((v + 0.099) / 1.099, 1.0 / 0.45);
}

// 与 color.glsl 的 GLSL 列主序 mat3 完全一致的矩阵乘（m 按行主序给出）。
void mul3(const double m[9], const double v[3], double out[3]) {
    out[0] = m[0] * v[0] + m[1] * v[1] + m[2] * v[2];
    out[1] = m[3] * v[0] + m[4] * v[1] + m[5] * v[2];
    out[2] = m[6] * v[0] + m[7] * v[1] + m[8] * v[2];
}

// 与 nv12.frag / quad_yuv_manual.frag + color.glsl 逐项同源：
// 输入原始归一化采样值（未做范围扩展），输出最终编码后的 RGB（[0,1]）。
void yuv_to_rgb_out(double y_raw, double u_raw, double v_raw, bool bits10,
                    int matrix, int range, int transfer, int primaries,
                    bool hdr10_out, double peak_in, double sdr_ref,
                    double out[3]) {
    double y, u, v;
    if (range == KOPAW_COLOR_RANGE_FULL) {
        const double q = bits10 ? 1023.0 : 255.0;
        const double cz_full = (bits10 ? 512.0 : 128.0) / q;
        y = y_raw;
        u = u_raw - cz_full;
        v = v_raw - cz_full;
    } else {
        const double q = bits10 ? 1023.0 : 255.0;
        const double yb = bits10 ? 64.0 : 16.0;
        const double ys = bits10 ? 876.0 : 219.0;
        const double cz = bits10 ? 512.0 : 128.0;
        const double cs = bits10 ? 448.0 : 112.0;
        y = (y_raw * q - yb) / ys;
        u = (u_raw * q - cz) / (2.0 * cs);
        v = (v_raw * q - cz) / (2.0 * cs);
    }
    double kr = 0.299, kb = 0.114;
    if (matrix == KOPAW_COLOR_MATRIX_BT709) {
        kr = 0.2126;
        kb = 0.0722;
    } else if (matrix == KOPAW_COLOR_MATRIX_BT2020_NCL) {
        kr = 0.2627;
        kb = 0.0593;
    }
    const double kg = 1.0 - kr - kb;
    const double cr_scale = 2.0 * (1.0 - kr);
    const double cb_scale = 2.0 * (1.0 - kb);
    const double nonlin[3] = {
        y + cr_scale * v,
        y - (kb * cb_scale / kg) * u - (kr * cr_scale / kg) * v,
        y + cb_scale * u};

    if (!hdr10_out) {
        if (transfer == KOPAW_COLOR_TRANSFER_UNKNOWN) {
            for (int c = 0; c < 3; ++c) out[c] = clamp01(nonlin[c]);
            return;
        }
        double lin[3] = {eotf1_cpu(nonlin[0], transfer),
                         eotf1_cpu(nonlin[1], transfer),
                         eotf1_cpu(nonlin[2], transfer)};
        double mapped[3];
        if (primaries == KOPAW_COLOR_PRIMARIES_BT2020) {
            const double m[9] = {1.660491, -0.587641, -0.072850,
                                 -0.124550, 1.132900, -0.008349,
                                 -0.018151, -0.100579, 1.118729};
            mul3(m, lin, mapped);
        } else if (primaries == KOPAW_COLOR_PRIMARIES_P3) {
            const double m[9] = {1.224745, -0.224904, 0.0,
                                 -0.042058, 1.042081, 0.0,
                                 -0.019642, -0.078655, 1.098537};
            mul3(m, lin, mapped);
        } else {
            for (int c = 0; c < 3; ++c) mapped[c] = lin[c];
        }
        if (transfer == KOPAW_COLOR_TRANSFER_PQ ||
            transfer == KOPAW_COLOR_TRANSFER_HLG) {
            const double pk =
                transfer == KOPAW_COLOR_TRANSFER_HLG ? 1.0 : peak_in;
            const double luma =
                0.2126 * mapped[0] + 0.7152 * mapped[1] + 0.0722 * mapped[2];
            const double t = luma / std::max(pk, 1e-6);
            const double u = t <= 1.0 ? t : 2.0 - 1.0 / t;
            const double scale =
                (t <= 1.0 ? 1.0 : u / t) / std::max(pk, 1e-6);
            for (int c = 0; c < 3; ++c) mapped[c] *= scale;
        }
        for (int c = 0; c < 3; ++c) {
            const double l = mapped[c];
            const double s = l <= 0.0031308
                                 ? l * 12.92
                                 : 1.055 * std::pow(std::max(l, 0.0), 1.0 / 2.4) -
                                       0.055;
            out[c] = clamp01(s);
        }
        return;
    }

    const double sr = sdr_ref > 0.0 ? sdr_ref : 203.0;
    double abs_lin[3];
    if (transfer == KOPAW_COLOR_TRANSFER_UNKNOWN) {
        for (int c = 0; c < 3; ++c) abs_lin[c] = nonlin[c] * sr;
    } else {
        for (int c = 0; c < 3; ++c) abs_lin[c] = eotf1_cpu(nonlin[c], transfer);
        const double mul = transfer == KOPAW_COLOR_TRANSFER_PQ
                               ? 1.0
                               : (transfer == KOPAW_COLOR_TRANSFER_HLG
                                      ? 1000.0
                                      : sr);
        for (int c = 0; c < 3; ++c) abs_lin[c] *= mul;
    }
    double lin2020[3];
    if (primaries == KOPAW_COLOR_PRIMARIES_BT2020) {
        for (int c = 0; c < 3; ++c) lin2020[c] = abs_lin[c];
    } else if (primaries == KOPAW_COLOR_PRIMARIES_P3) {
        const double m[9] = {0.7538330, 0.1985974, 0.0475696,
                             0.0457438, 0.9417772, 0.0124789,
                             -0.0012103, 0.0176017, 0.9836086};
        mul3(m, abs_lin, lin2020);
    } else {
        const double m[9] = {0.6274040, 0.3292830, 0.0433130,
                             0.0690970, 0.9195410, 0.0113620,
                             0.0163910, 0.0880130, 0.8955960};
        mul3(m, abs_lin, lin2020);
    }
    for (int c = 0; c < 3; ++c) out[c] = pq_oetf_code(lin2020[c]);
}

// 独立的 NV12 LINEAR 外部内存源：一次性上传完毕后导出 DMA-BUF 并冻结内容，
// 避免在已被另一个 VkDevice 导入后再改写同一图像内存（跨设备外部内存风险）。
struct Nv12Source {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBuffer stage = VK_NULL_HANDLE;
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    uint32_t y_offset = 0;
    uint32_t uv_offset = 0;
    uint32_t y_stride = 0;
    uint32_t uv_stride = 0;
    int fd = -1;

    void destroy(VkDevice dev) {
        if (fd >= 0) ::close(fd);
        if (stage) vkDestroyBuffer(dev, stage, nullptr);
        if (stage_mem) vkFreeMemory(dev, stage_mem, nullptr);
        if (image) vkDestroyImage(dev, image, nullptr);
        if (memory) vkFreeMemory(dev, memory, nullptr);
        *this = {};
        fd = -1;
    }
};

bool make_nv12_source(kop::vkutil::DeviceContext* producer, uint8_t y_left,
                      uint8_t y_right, uint8_t u_left, uint8_t v_left,
                      uint8_t u_right, uint8_t v_right, Nv12Source* out,
                      std::string* reason, bool split_vertical = false) {
    VkDevice dev = producer->device;
    VkPhysicalDevice phys = producer->physical;
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    ii.extent = {kW, kH, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageDrmFormatModifierListCreateInfoEXT mod_list{};
    const uint64_t linear = 0;
    mod_list.sType =
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    mod_list.drmFormatModifierCount = 1;
    mod_list.pDrmFormatModifiers = &linear;
    external.pNext = &mod_list;
    ii.pNext = &external;
    if (vkCreateImage(dev, &ii, nullptr, &out->image) != VK_SUCCESS) {
        *reason = "NV12 source vkCreateImage failed";
        return false;
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev, out->image, &req);
    VkExportMemoryAllocateInfo export_mem{};
    export_mem.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_mem.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = out->image;
    export_mem.pNext = &dedicated;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.pNext = &export_mem;
    ai.memoryTypeIndex = kop::vkutil::find_memory_type(
        phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, reason);
    if (ai.memoryTypeIndex == UINT32_MAX) return false;
    if (vkAllocateMemory(dev, &ai, nullptr, &out->memory) != VK_SUCCESS ||
        vkBindImageMemory(dev, out->image, out->memory, 0) != VK_SUCCESS) {
        *reason = "NV12 source memory alloc/bind failed";
        return false;
    }

    VkImageSubresource sub0{VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0};
    VkImageSubresource sub1{VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0};
    VkSubresourceLayout l0{}, l1{};
    vkGetImageSubresourceLayout(dev, out->image, &sub0, &l0);
    vkGetImageSubresourceLayout(dev, out->image, &sub1, &l1);
    out->y_offset = static_cast<uint32_t>(l0.offset);
    out->uv_offset = static_cast<uint32_t>(l1.offset);
    out->y_stride = static_cast<uint32_t>(l0.rowPitch);
    out->uv_stride = static_cast<uint32_t>(l1.rowPitch);
    const VkDeviceSize y_bytes = l0.rowPitch * kH;

    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = l1.offset + l1.rowPitch * (kH / 2) + 64;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    vkCreateBuffer(dev, &bi, nullptr, &out->stage);
    VkMemoryRequirements sreq{};
    vkGetBufferMemoryRequirements(dev, out->stage, &sreq);
    VkMemoryAllocateInfo sai{};
    sai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    sai.allocationSize = sreq.size;
    sai.memoryTypeIndex = kop::vkutil::find_memory_type(
        phys, sreq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        reason);
    if (sai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(dev, &sai, nullptr, &out->stage_mem) != VK_SUCCESS ||
        vkBindBufferMemory(dev, out->stage, out->stage_mem, 0) != VK_SUCCESS) {
        *reason = "NV12 source staging alloc failed";
        return false;
    }
    void* mapped = nullptr;
    vkMapMemory(dev, out->stage_mem, 0, sreq.size, 0, &mapped);
    auto* bytes = static_cast<uint8_t*>(mapped);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const bool left_side =
                split_vertical ? (y < kH / 2) : (x < kW / 2);
            bytes[y * l0.rowPitch + x] = left_side ? y_left : y_right;
        }
    }
    for (uint32_t cy = 0; cy < kH / 2; ++cy) {
        auto* row = bytes + y_bytes + cy * l1.rowPitch;
        for (uint32_t cx = 0; cx < kW / 2; ++cx) {
            const bool left_side =
                split_vertical ? (cy < kH / 4) : (cx < kW / 4);
            row[cx * 2] = left_side ? u_left : u_right;
            row[cx * 2 + 1] = left_side ? v_left : v_right;
        }
    }
    vkUnmapMemory(dev, out->stage_mem);

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = producer->graphics_family;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cai, &cmd);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = out->image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);
    VkBufferImageCopy regions[2]{};
    regions[0].bufferOffset = 0;
    regions[0].bufferRowLength = out->y_stride;
    regions[0].bufferImageHeight = kH;
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    regions[0].imageExtent = {kW, kH, 1};
    regions[1].bufferOffset = y_bytes;
    regions[1].bufferRowLength = out->uv_stride / 2;
    regions[1].bufferImageHeight = kH / 2;
    regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    regions[1].imageExtent = {kW / 2, kH / 2, 1};
    vkCmdCopyBufferToImage(cmd, out->stage, out->image, VK_IMAGE_LAYOUT_GENERAL,
                           2, regions);
    vkEndCommandBuffer(cmd);
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    vkQueueSubmit(producer->graphics_queue, 1, &submit, fence);
    const VkResult wait_r =
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 5'000'000'000ull);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    if (wait_r != VK_SUCCESS) {
        *reason = "NV12 source upload fence wait failed";
        return false;
    }

    VkMemoryGetFdInfoKHR fd_info{};
    fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fd_info.memory = out->memory;
    fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (!producer->get_memory_fd ||
        producer->get_memory_fd(dev, &fd_info, &out->fd) != VK_SUCCESS ||
        out->fd < 0) {
        *reason = "NV12 source export fd failed";
        return false;
    }
    return true;
}

constexpr uint32_t kP010Fourcc = 0x30313050u;  // DRM_FORMAT_P010

// P010 LINEAR 外部内存源：保留原始 10bit 码值以便 CPU 参考逐像素比对。
// 平面 1 的 R10X6G10X6_UNORM_2PACK16 单平面视图中 .r = Cb、.g = Cr，
// 因此每个 UV texel 连续写两个 uint16_t（cb << 6, cr << 6）。
struct P010Source {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkBuffer stage = VK_NULL_HANDLE;
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    uint32_t y_offset = 0;
    uint32_t uv_offset = 0;
    uint32_t y_stride = 0;
    uint32_t uv_stride = 0;
    int fd = -1;
    std::vector<uint16_t> y_codes;
    std::vector<uint16_t> cb_codes;
    std::vector<uint16_t> cr_codes;

    void destroy(VkDevice dev) {
        if (fd >= 0) ::close(fd);
        fd = -1;
        if (stage) vkDestroyBuffer(dev, stage, nullptr);
        if (stage_mem) vkFreeMemory(dev, stage_mem, nullptr);
        if (image) vkDestroyImage(dev, image, nullptr);
        if (memory) vkFreeMemory(dev, memory, nullptr);
        stage = VK_NULL_HANDLE;
        stage_mem = VK_NULL_HANDLE;
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
    }
};

bool make_p010_source(kop::vkutil::DeviceContext* producer, P010Source* out,
                      std::string* reason) {
    VkDevice dev = producer->device;
    VkPhysicalDevice phys = producer->physical;
    const VkFormat fmt = kop::vkmanual::kP010Format;

    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(phys, fmt, &fp);
    if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0) {
        *reason = "P010 SAMPLED_IMAGE not supported on producer";
        return false;
    }

    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {kW, kH, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageDrmFormatModifierListCreateInfoEXT mod_list{};
    const uint64_t linear = 0;
    mod_list.sType =
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    mod_list.drmFormatModifierCount = 1;
    mod_list.pDrmFormatModifiers = &linear;
    external.pNext = &mod_list;
    ii.pNext = &external;
    if (vkCreateImage(dev, &ii, nullptr, &out->image) != VK_SUCCESS) {
        *reason = "P010 LINEAR source vkCreateImage failed";
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(dev, out->image, &req);
    VkExportMemoryAllocateInfo export_mem{};
    export_mem.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_mem.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = out->image;
    export_mem.pNext = &dedicated;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.pNext = &export_mem;
    ai.memoryTypeIndex = kop::vkutil::find_memory_type(
        phys, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, reason);
    if (ai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(dev, &ai, nullptr, &out->memory) != VK_SUCCESS ||
        vkBindImageMemory(dev, out->image, out->memory, 0) != VK_SUCCESS) {
        *reason = "P010 source memory alloc/bind failed";
        return false;
    }

    VkImageSubresource sub0{VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0};
    VkImageSubresource sub1{VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0};
    VkSubresourceLayout l0{}, l1{};
    vkGetImageSubresourceLayout(dev, out->image, &sub0, &l0);
    vkGetImageSubresourceLayout(dev, out->image, &sub1, &l1);
    out->y_offset = static_cast<uint32_t>(l0.offset);
    out->uv_offset = static_cast<uint32_t>(l1.offset);
    out->y_stride = static_cast<uint32_t>(l0.rowPitch);
    out->uv_stride = static_cast<uint32_t>(l1.rowPitch);
    const VkDeviceSize y_bytes = l0.rowPitch * kH;

    // 相邻色度纹素差 ~19/29 码（10bit）：LINEAR 下 MIDPOINT 与 COSITED 的
    // 相位差会产生可观测的插值差异，确保 chroma_dx/dy 被测试真实覆盖。
    out->y_codes.resize(static_cast<size_t>(kW) * kH);
    out->cb_codes.resize(static_cast<size_t>(kW / 2) * (kH / 2));
    out->cr_codes.resize(static_cast<size_t>(kW / 2) * (kH / 2));
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            out->y_codes[y * kW + x] =
                static_cast<uint16_t>(360 + ((x * 13 + y * 7) % 300));
        }
    }
    for (uint32_t cy = 0; cy < kH / 2; ++cy) {
        for (uint32_t cx = 0; cx < kW / 2; ++cx) {
            out->cb_codes[cy * (kW / 2) + cx] =
                static_cast<uint16_t>(410 + ((cx * 19 + cy * 23) % 150));
            out->cr_codes[cy * (kW / 2) + cx] =
                static_cast<uint16_t>(450 + ((cx * 29 + cy * 17) % 160));
        }
    }

    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = l1.offset + l1.rowPitch * (kH / 2) + 64;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(dev, &bi, nullptr, &out->stage) != VK_SUCCESS) {
        *reason = "P010 staging buffer failed";
        return false;
    }
    VkMemoryRequirements sreq{};
    vkGetBufferMemoryRequirements(dev, out->stage, &sreq);
    VkMemoryAllocateInfo sai{};
    sai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    sai.allocationSize = sreq.size;
    sai.memoryTypeIndex = kop::vkutil::find_memory_type(
        phys, sreq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        reason);
    if (sai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(dev, &sai, nullptr, &out->stage_mem) != VK_SUCCESS ||
        vkBindBufferMemory(dev, out->stage, out->stage_mem, 0) != VK_SUCCESS) {
        *reason = "P010 source staging alloc failed";
        return false;
    }
    void* mapped = nullptr;
    if (vkMapMemory(dev, out->stage_mem, 0, sreq.size, 0, &mapped) != VK_SUCCESS) {
        *reason = "P010 staging map failed";
        return false;
    }
    auto* bytes = static_cast<uint8_t*>(mapped);
    memset(bytes, 0, static_cast<size_t>(bi.size));
    for (uint32_t y = 0; y < kH; ++y) {
        auto* row = reinterpret_cast<uint16_t*>(bytes + y * l0.rowPitch);
        for (uint32_t x = 0; x < kW; ++x) {
            row[x] = static_cast<uint16_t>(out->y_codes[y * kW + x] << 6);
        }
    }
    for (uint32_t cy = 0; cy < kH / 2; ++cy) {
        auto* row =
            reinterpret_cast<uint16_t*>(bytes + y_bytes + cy * l1.rowPitch);
        for (uint32_t cx = 0; cx < kW / 2; ++cx) {
            row[cx * 2] =
                static_cast<uint16_t>(out->cb_codes[cy * (kW / 2) + cx] << 6);
            row[cx * 2 + 1] =
                static_cast<uint16_t>(out->cr_codes[cy * (kW / 2) + cx] << 6);
        }
    }
    vkUnmapMemory(dev, out->stage_mem);

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = producer->graphics_family;
    VkCommandPool pool = VK_NULL_HANDLE;
    vkCreateCommandPool(dev, &cpi, nullptr, &pool);
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(dev, &cai, &cmd);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = out->image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_dst);
    // PLANE_0 兼容格式 R10X6_UNORM_PACK16（2B/texel，W×H），
    // PLANE_1 兼容格式 R10X6G10X6_UNORM_2PACK16（4B/texel，W/2×H/2）。
    VkBufferImageCopy regions[2]{};
    regions[0].bufferOffset = 0;
    regions[0].bufferRowLength = out->y_stride / 2;
    regions[0].bufferImageHeight = kH;
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    regions[0].imageExtent = {kW, kH, 1};
    regions[1].bufferOffset = y_bytes;
    regions[1].bufferRowLength = out->uv_stride / 4;
    regions[1].bufferImageHeight = kH / 2;
    regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    regions[1].imageExtent = {kW / 2, kH / 2, 1};
    vkCmdCopyBufferToImage(cmd, out->stage, out->image, VK_IMAGE_LAYOUT_GENERAL,
                           2, regions);
    vkEndCommandBuffer(cmd);
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    vkQueueSubmit(producer->graphics_queue, 1, &submit, fence);
    const VkResult wait_r =
        vkWaitForFences(dev, 1, &fence, VK_TRUE, 5'000'000'000ull);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    if (wait_r != VK_SUCCESS) {
        *reason = "P010 source upload fence wait failed";
        return false;
    }

    VkMemoryGetFdInfoKHR fd_info{};
    fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fd_info.memory = out->memory;
    fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (!producer->get_memory_fd ||
        producer->get_memory_fd(dev, &fd_info, &out->fd) != VK_SUCCESS ||
        out->fd < 0) {
        *reason = "P010 source export fd failed";
        return false;
    }
    return true;
}

// 平面纹素坐标 (tx, ty) 处的双线性插值（texel 中心在整数坐标，远处边界采样
// 不会触发 CLAMP_TO_EDGE，与驱动线性插值等价）。
double sample_plane_bilinear(const std::vector<double>& texels, uint32_t cw,
                             uint32_t ch, double tx, double ty) {
    const double fx = std::floor(tx), fy = std::floor(ty);
    const double ax = tx - fx, ay = ty - fy;
    const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
    auto at = [&](int x, int y) {
        return texels[static_cast<size_t>(y) * cw + static_cast<size_t>(x)];
    };
    return (1.0 - ay) * ((1.0 - ax) * at(x0, y0) + ax * at(x0 + 1, y0)) +
           ay * ((1.0 - ax) * at(x0, y0 + 1) + ax * at(x0 + 1, y0 + 1));
}

// 通过独立 reader 设备把场景导出的 DMA-BUF 合成目标（layout=GENERAL、LINEAR）
// 拷回 host buffer，返回紧密排列的 w*h 个 32bit texel。
bool readback_target_words(kop::vkutil::DeviceContext* reader, int fd,
                           uint64_t modifier, uint32_t stride, uint32_t w,
                           uint32_t h, VkFormat format,
                           std::vector<uint32_t>* out, std::string* reason) {
    if (modifier != 0 && modifier != 0x00ffffffffffffffull) {
        *reason = "readback helper only supports LINEAR target modifier";
        return false;
    }
    struct Tmp {
        VkDevice dev = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory imem = VK_NULL_HANDLE;
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory bmem = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize bsize = 0;
        ~Tmp() {
            if (mapped) vkUnmapMemory(dev, bmem);
            if (fence) vkDestroyFence(dev, fence, nullptr);
            if (pool) vkDestroyCommandPool(dev, pool, nullptr);
            if (buf) vkDestroyBuffer(dev, buf, nullptr);
            if (bmem) vkFreeMemory(dev, bmem, nullptr);
            if (image) vkDestroyImage(dev, image, nullptr);
            if (imem) vkFreeMemory(dev, imem, nullptr);
        }
    } t;
    t.dev = reader->device;

    VkImageCreateInfo ti{};
    ti.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ti.imageType = VK_IMAGE_TYPE_2D;
    ti.format = format;
    ti.extent = {w, h, 1};
    ti.mipLevels = 1;
    ti.arrayLayers = 1;
    ti.samples = VK_SAMPLE_COUNT_1_BIT;
    ti.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ti.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ti.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExternalMemoryImageCreateInfo texternal{};
    texternal.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    texternal.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkSubresourceLayout tlayout{};
    tlayout.rowPitch = stride;
    VkImageDrmFormatModifierExplicitCreateInfoEXT tmod{};
    tmod.sType =
        VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    tmod.drmFormatModifier = 0;
    tmod.drmFormatModifierPlaneCount = 1;
    tmod.pPlaneLayouts = &tlayout;
    texternal.pNext = &tmod;
    ti.pNext = &texternal;
    if (vkCreateImage(t.dev, &ti, nullptr, &t.image) != VK_SUCCESS) {
        *reason = "readback vkCreateImage failed";
        return false;
    }
    VkMemoryRequirements treq{};
    vkGetImageMemoryRequirements(t.dev, t.image, &treq);
    const int import_fd = ::dup(fd);
    if (import_fd < 0) {
        *reason = "readback dup fd failed";
        return false;
    }
    VkImportMemoryFdInfoKHR import_mem{};
    import_mem.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    import_mem.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import_mem.fd = import_fd;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = t.image;
    import_mem.pNext = &dedicated;
    VkMemoryAllocateInfo tai{};
    tai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    tai.allocationSize = treq.size;
    tai.pNext = &import_mem;
    VkMemoryFdPropertiesKHR fd_props{};
    fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (!reader->get_memory_fd_properties ||
        reader->get_memory_fd_properties(
            t.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd,
            &fd_props) != VK_SUCCESS) {
        ::close(import_fd);
        *reason = "readback vkGetMemoryFdPropertiesKHR failed";
        return false;
    }
    tai.memoryTypeIndex = kop::vkutil::find_memory_type(
        reader->physical, treq.memoryTypeBits & fd_props.memoryTypeBits, 0,
        reason);
    if (tai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(t.dev, &tai, nullptr, &t.imem) != VK_SUCCESS ||
        vkBindImageMemory(t.dev, t.image, t.imem, 0) != VK_SUCCESS) {
        ::close(import_fd);
        *reason = "readback target import memory failed";
        return false;
    }
    ::close(import_fd);

    t.bsize = static_cast<VkDeviceSize>(w) * h * 4;
    VkBufferCreateInfo rbi{};
    rbi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    rbi.size = t.bsize;
    rbi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(t.dev, &rbi, nullptr, &t.buf) != VK_SUCCESS) {
        *reason = "readback buffer create failed";
        return false;
    }
    VkMemoryRequirements breq{};
    vkGetBufferMemoryRequirements(t.dev, t.buf, &breq);
    VkMemoryAllocateInfo bai{};
    bai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bai.allocationSize = breq.size;
    bai.memoryTypeIndex = kop::vkutil::find_memory_type(
        reader->physical, breq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        reason);
    if (bai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(t.dev, &bai, nullptr, &t.bmem) != VK_SUCCESS ||
        vkBindBufferMemory(t.dev, t.buf, t.bmem, 0) != VK_SUCCESS ||
        vkMapMemory(t.dev, t.bmem, 0, breq.size, 0, &t.mapped) != VK_SUCCESS) {
        *reason = "readback buffer alloc/map failed";
        return false;
    }

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = reader->graphics_family;
    if (vkCreateCommandPool(t.dev, &cpi, nullptr, &t.pool) != VK_SUCCESS) {
        *reason = "readback pool failed";
        return false;
    }
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = t.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(t.dev, &cai, &cmd);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    VkImageMemoryBarrier to_src{};
    to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_src.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_src.image = t.image;
    to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_src.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &to_src);
    VkBufferImageCopy region{};
    region.bufferRowLength = w;
    region.bufferImageHeight = h;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           t.buf, 1, &region);
    vkEndCommandBuffer(cmd);

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(t.dev, &fci, nullptr, &t.fence) != VK_SUCCESS) {
        *reason = "readback fence create failed";
        return false;
    }
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    if (vkQueueSubmit(reader->graphics_queue, 1, &submit, t.fence) != VK_SUCCESS ||
        vkWaitForFences(t.dev, 1, &t.fence, VK_TRUE, 5'000'000'000ull) !=
            VK_SUCCESS) {
        *reason = "readback submit/wait failed";
        return false;
    }
    out->resize(static_cast<size_t>(w) * h);
    memcpy(out->data(), t.mapped, out->size() * sizeof(uint32_t));
    return true;
}

}  // namespace

int main() {
    std::string reason;

    // ---- 生产端：导出 NV12 LINEAR DMA-BUF（两平面同一对象）----
    kop::vkutil::DeviceContext producer{};
    if (!kop::vkutil::create_instance({}, &producer.instance, &reason)) {
        return skip("producer instance unavailable: " + reason);
    }
    std::vector<const char*> prod_exts{VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
    if (!kop::vkutil::pick_and_create_device(prod_exts, &producer, &reason)) {
        return skip("producer device unavailable: " + reason);
    }

    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    ii.extent = {kW, kH, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageDrmFormatModifierListCreateInfoEXT mod_list{};
    const uint64_t linear = 0;  // DRM_FORMAT_MOD_LINEAR
    mod_list.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    mod_list.drmFormatModifierCount = 1;
    mod_list.pDrmFormatModifiers = &linear;
    external.pNext = &mod_list;
    ii.pNext = &external;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(producer.device, &ii, nullptr, &image) != VK_SUCCESS) {
        return skip("NV12 external image unsupported on this driver");
    }
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(producer.device, image, &req);
    VkExportMemoryAllocateInfo export_mem{};
    export_mem.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    export_mem.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = image;
    export_mem.pNext = &dedicated;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.pNext = &export_mem;
    ai.memoryTypeIndex = kop::vkutil::find_memory_type(
        producer.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        &reason);
    if (ai.memoryTypeIndex == UINT32_MAX) return fail("producer memory type");
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (vkAllocateMemory(producer.device, &ai, nullptr, &memory) != VK_SUCCESS) {
        return fail("producer vkAllocateMemory");
    }
    if (vkBindImageMemory(producer.device, image, memory, 0) != VK_SUCCESS) {
        return fail("producer vkBindImageMemory");
    }

    // 平面布局（LINEAR：stride/offset 由驱动查询）
    VkSubresourceLayout plane_layout[2]{};
    const VkImageAspectFlagBits aspects[2] = {VK_IMAGE_ASPECT_PLANE_0_BIT,
                                              VK_IMAGE_ASPECT_PLANE_1_BIT};
    for (int p = 0; p < 2; ++p) {
        VkImageSubresource sub{aspects[p], 0, 0};
        vkGetImageSubresourceLayout(producer.device, image, &sub, &plane_layout[p]);
    }
    const VkDeviceSize y_bytes = plane_layout[0].rowPitch * kH;
    const VkDeviceSize uv_bytes = plane_layout[1].rowPitch * (kH / 2);

    // staging：左半 Y=64（暗），右半 Y=200（亮）；UV 恒 128（中性色度）
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = y_bytes + uv_bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer stage = VK_NULL_HANDLE;
    if (vkCreateBuffer(producer.device, &bi, nullptr, &stage) != VK_SUCCESS) {
        return fail("producer staging buffer");
    }
    VkMemoryRequirements sreq{};
    vkGetBufferMemoryRequirements(producer.device, stage, &sreq);
    VkMemoryAllocateInfo sai{};
    sai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    sai.allocationSize = sreq.size;
    sai.memoryTypeIndex = kop::vkutil::find_memory_type(
        producer.physical, sreq.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        &reason);
    if (sai.memoryTypeIndex == UINT32_MAX) return fail("staging memory type");
    VkDeviceMemory smem = VK_NULL_HANDLE;
    if (vkAllocateMemory(producer.device, &sai, nullptr, &smem) != VK_SUCCESS) {
        return fail("staging allocate");
    }
    vkBindBufferMemory(producer.device, stage, smem, 0);
    void* mapped = nullptr;
    if (vkMapMemory(producer.device, smem, 0, sreq.size, 0, &mapped) != VK_SUCCESS) {
        return fail("staging map");
    }
    auto* bytes = static_cast<uint8_t*>(mapped);
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            bytes[y * plane_layout[0].rowPitch + x] = (x < kW / 2) ? 64 : 200;
        }
    }
    for (VkDeviceSize i = 0; i < uv_bytes; ++i) {
        bytes[y_bytes + i] = 128;
    }

    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = producer.graphics_family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(producer.device, &cpi, nullptr, &pool) != VK_SUCCESS) {
        return fail("producer cmd pool");
    }
    VkCommandBufferAllocateInfo cai{};
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(producer.device, &cai, &cmd) != VK_SUCCESS) {
        return fail("producer cmd buffer");
    }
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = image;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                         &to_dst);
    // staging 按各 plane 的实际 rowPitch 填充：驱动常把 NV12 的 Y 步长对齐到
    // 大于 width 的值（本机 width=64、Y pitch=128）。必须把这些步长作为
    // bufferRowLength 告诉拷贝命令，否则逐行读取会错位，产生隔行式坏图。
    VkBufferImageCopy regions[2]{};
    regions[0].bufferOffset = 0;
    regions[0].bufferRowLength =
        static_cast<uint32_t>(plane_layout[0].rowPitch);  // R8: 1B/texel
    regions[0].bufferImageHeight = kH;
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    regions[0].imageExtent = {kW, kH, 1};
    regions[1].bufferOffset = y_bytes;
    regions[1].bufferRowLength =
        static_cast<uint32_t>(plane_layout[1].rowPitch) / 2;  // R8G8: 2B/texel
    regions[1].bufferImageHeight = kH / 2;
    regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    regions[1].imageExtent = {kW / 2, kH / 2, 1};
    vkCmdCopyBufferToImage(cmd, stage, image, VK_IMAGE_LAYOUT_GENERAL, 2, regions);
    vkEndCommandBuffer(cmd);
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateFence(producer.device, &fci, nullptr, &fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    vkQueueSubmit(producer.graphics_queue, 1, &submit, fence);
    vkWaitForFences(producer.device, 1, &fence, VK_TRUE, 5'000'000'000ull);
    vkDestroyFence(producer.device, fence, nullptr);

    // ---- 自检：把写入后的 NV12 图像读回，确认生产端内容正确 ----
    {
        VkCommandBufferBeginInfo vbegin{};
        vbegin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        vbegin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &vbegin);
        VkBufferImageCopy vregions[2]{};
        vregions[0].bufferOffset = 0;
        vregions[0].bufferRowLength =
            static_cast<uint32_t>(plane_layout[0].rowPitch);
        vregions[0].bufferImageHeight = kH;
        vregions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
        vregions[0].imageExtent = {kW, kH, 1};
        vregions[1].bufferOffset = y_bytes;
        vregions[1].bufferRowLength =
            static_cast<uint32_t>(plane_layout[1].rowPitch) / 2;
        vregions[1].bufferImageHeight = kH / 2;
        vregions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
        vregions[1].imageExtent = {kW / 2, kH / 2, 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, stage, 2,
                               vregions);
        vkEndCommandBuffer(cmd);
        VkFence vfence = VK_NULL_HANDLE;
        vkCreateFence(producer.device, &fci, nullptr, &vfence);
        VkSubmitInfo vsubmit{};
        vsubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        vsubmit.commandBufferCount = 1;
        vsubmit.pCommandBuffers = &cmd;
        vkQueueSubmit(producer.graphics_queue, 1, &vsubmit, vfence);
        vkWaitForFences(producer.device, 1, &vfence, VK_TRUE, 5'000'000'000ull);
        vkDestroyFence(producer.device, vfence, nullptr);
        if (bytes[0] != 64 || bytes[40] != 200 ||
            bytes[plane_layout[0].rowPitch * 20 + 40] != 200 ||
            bytes[y_bytes] != 128) {
            return fail("producer NV12 content check");
        }
    }

    VkMemoryGetFdInfoKHR fd_info{};
    fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fd_info.memory = memory;
    fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int nv12_fd = -1;
    if (producer.get_memory_fd(producer.device, &fd_info, &nv12_fd) != VK_SUCCESS ||
        nv12_fd < 0) {
        return fail("producer export fd");
    }

    // ---- 场景：BUS 同款导入/合成路径 ----
    kopms::VulkanScene scene;
    kopms::VulkanScene::Options opts{};
    opts.windowed = false;
    opts.width = kW;
    opts.height = kH;
    opts.display.width = kW;
    opts.display.height = kH;
    if (scene.init(opts, nullptr, &reason)) {
        return fail(("scene init: " + reason).c_str());
    }
    uint32_t released = 0;
    scene.set_release_callback(
        [&](uint64_t, uint64_t, uint32_t) { ++released; });
    const uint32_t expected_releases = 2;

    kopms::VulkanScene::ImportRequest request{};
    request.width = kW;
    request.height = kH;
    request.format = kNv12Fourcc;
    request.plane_count = 2;
    int plane_fds[2] = {nv12_fd, nv12_fd};  // 同一 DRM 对象（去重后的接收形态）
    uint32_t offsets[2] = {static_cast<uint32_t>(plane_layout[0].offset),
                           static_cast<uint32_t>(plane_layout[1].offset)};
    uint32_t strides[2] = {static_cast<uint32_t>(plane_layout[0].rowPitch),
                           static_cast<uint32_t>(plane_layout[1].rowPitch)};
    uint64_t modifiers[2] = {linear, linear};
    request.plane_fds = plane_fds;
    request.plane_offsets = offsets;
    request.plane_strides = strides;
    request.plane_modifiers = modifiers;
    request.acquire_fence_kind = KOPAW_SYNC_FENCE_NONE;
    request.has_color_metadata = true;
    request.color.range = KOPAW_COLOR_RANGE_LIMITED;
    request.color.matrix = KOPAW_COLOR_MATRIX_BT601;
    request.color.primaries = KOPAW_COLOR_PRIMARIES_BT601;
    request.color.chroma_location = KOPAW_CHROMA_LOCATION_CENTER;

    // 两个窗口并排，导入同一张 NV12，但走不同传递函数：左窗 SDR（BT.709
    // 直上 sRGB），右窗 HDR（PQ + MaxCLL=2000 做色调映射）。
    request.color.transfer = KOPAW_COLOR_TRANSFER_BT709;
    request.session_id = 1;
    request.frame_id = 1;
    if (!scene.submit(1, request, &reason)) {
        return fail(("scene submit sdr: " + reason).c_str());
    }

    request.color.transfer = KOPAW_COLOR_TRANSFER_PQ;
    request.color.hdr.flags = KOPAW_HDR_FLAG_CONTENT_LIGHT;
    request.color.hdr.max_cll = 4000;  // cd/m²，色调映射锚点
    request.session_id = 2;
    request.frame_id = 2;
    if (!scene.submit(2, request, &reason)) {
        return fail(("scene submit pq: " + reason).c_str());
    }

    const int32_t half = static_cast<int32_t>(kW / 2);
    std::vector<kopms::VulkanScene::LayoutItem> layout(2);
    layout[0].window_id = 1;
    layout[0].z = 0;
    layout[0].rect = {0, 0, half, static_cast<int32_t>(kH)};
    layout[1].window_id = 2;
    layout[1].z = 0;
    layout[1].rect = {half, 0, half, static_cast<int32_t>(kH)};
    if (!scene.render(layout, &reason)) {
        return fail(("scene render: " + reason).c_str());
    }

    // 导出目标（内部等待合成 fence）→ 读回端导入
    int target_fd = -1;
    uint32_t target_stride = 0, target_w = 0, target_h = 0;
    if (!scene.export_composite_dmabuf(&target_fd, &target_stride, &target_w,
                                       &target_h, &reason)) {
        return fail(("export composite: " + reason).c_str());
    }

    // ---- 读回端：独立设备导入目标并逐点核对 YUV→RGB ----
    {
        kop::vkutil::DeviceContext reader{};
        if (!kop::vkutil::create_instance({}, &reader.instance, &reason)) {
            return skip("reader instance unavailable: " + reason);
        }
        std::vector<const char*> r_exts{VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
        if (!kop::vkutil::pick_and_create_device(r_exts, &reader, &reason)) {
            return skip("reader device unavailable: " + reason);
        }
        VkImageCreateInfo ti{};
        ti.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ti.imageType = VK_IMAGE_TYPE_2D;
        ti.format = VK_FORMAT_B8G8R8A8_UNORM;
        ti.extent = {target_w, target_h, 1};
        ti.mipLevels = 1;
        ti.arrayLayers = 1;
        ti.samples = VK_SAMPLE_COUNT_1_BIT;
        ti.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ti.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ti.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkExternalMemoryImageCreateInfo texternal{};
        texternal.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        texternal.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageDrmFormatModifierExplicitCreateInfoEXT tmod{};
        VkSubresourceLayout tlayout{};
        tlayout.rowPitch = target_stride;
        tmod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        tmod.drmFormatModifier = linear;
        tmod.drmFormatModifierPlaneCount = 1;
        tmod.pPlaneLayouts = &tlayout;
        texternal.pNext = &tmod;
        ti.pNext = &texternal;
        VkImage timage = VK_NULL_HANDLE;
        if (vkCreateImage(reader.device, &ti, nullptr, &timage) != VK_SUCCESS) {
            return fail("reader vkCreateImage(target)");
        }
        VkMemoryRequirements treq{};
        vkGetImageMemoryRequirements(reader.device, timage, &treq);
        const int import_fd = ::dup(target_fd);
        if (import_fd < 0) return fail("dup target fd");
        VkImportMemoryFdInfoKHR import_mem{};
        import_mem.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        import_mem.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        import_mem.fd = import_fd;
        VkMemoryDedicatedAllocateInfo tdedicated{};
        tdedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        tdedicated.image = timage;
        import_mem.pNext = &tdedicated;
        VkMemoryAllocateInfo tai{};
        tai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        tai.allocationSize = treq.size;
        tai.pNext = &import_mem;
        VkMemoryFdPropertiesKHR fd_props{};
        fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
        if (!reader.get_memory_fd_properties ||
            reader.get_memory_fd_properties(
                reader.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                target_fd, &fd_props) != VK_SUCCESS) {
            return fail("reader vkGetMemoryFdPropertiesKHR");
        }
        tai.memoryTypeIndex =
            kop::vkutil::find_memory_type(reader.physical,
                                          treq.memoryTypeBits & fd_props.memoryTypeBits,
                                          0, &reason);
        if (tai.memoryTypeIndex == UINT32_MAX) return fail("reader memory type");
        VkDeviceMemory tmem = VK_NULL_HANDLE;
        if (vkAllocateMemory(reader.device, &tai, nullptr, &tmem) != VK_SUCCESS) {
            return fail("reader vkAllocateMemory");
        }
        if (vkBindImageMemory(reader.device, timage, tmem, 0) != VK_SUCCESS) {
            return fail("reader vkBindImageMemory");
        }

        VkBufferCreateInfo rbi{};
        rbi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        rbi.size = static_cast<VkDeviceSize>(target_stride) * target_h;
        rbi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer rbuffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(reader.device, &rbi, nullptr, &rbuffer) != VK_SUCCESS) {
            return fail("reader readback buffer");
        }
        VkMemoryRequirements breq{};
        vkGetBufferMemoryRequirements(reader.device, rbuffer, &breq);
        VkMemoryAllocateInfo bai{};
        bai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        bai.allocationSize = breq.size;
        bai.memoryTypeIndex = kop::vkutil::find_memory_type(
            reader.physical, breq.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &reason);
        if (bai.memoryTypeIndex == UINT32_MAX) return fail("readback memory type");
        VkDeviceMemory bmem = VK_NULL_HANDLE;
        if (vkAllocateMemory(reader.device, &bai, nullptr, &bmem) != VK_SUCCESS) {
            return fail("readback allocate");
        }
        vkBindBufferMemory(reader.device, rbuffer, bmem, 0);
        void* rmapped = nullptr;
        if (vkMapMemory(reader.device, bmem, 0, breq.size, 0, &rmapped) != VK_SUCCESS) {
            return fail("readback map");
        }

        VkCommandPoolCreateInfo rcpi{};
        rcpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        rcpi.queueFamilyIndex = reader.graphics_family;
        VkCommandPool rpool = VK_NULL_HANDLE;
        vkCreateCommandPool(reader.device, &rcpi, nullptr, &rpool);
        VkCommandBufferAllocateInfo rcai{};
        rcai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        rcai.commandPool = rpool;
        rcai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        rcai.commandBufferCount = 1;
        VkCommandBuffer rcmd = VK_NULL_HANDLE;
        vkAllocateCommandBuffers(reader.device, &rcai, &rcmd);
        VkCommandBufferBeginInfo rbegin{};
        rbegin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        rbegin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(rcmd, &rbegin);
        VkImageMemoryBarrier to_src{};
        to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        to_src.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        to_src.image = timage;
        to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(rcmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &to_src);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {target_w, target_h, 1};
        vkCmdCopyImageToBuffer(rcmd, timage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               rbuffer, 1, &region);
        vkEndCommandBuffer(rcmd);
        VkFence rfence = VK_NULL_HANDLE;
        vkCreateFence(reader.device, &fci, nullptr, &rfence);
        VkSubmitInfo rsubmit{};
        rsubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        rsubmit.commandBufferCount = 1;
        rsubmit.pCommandBuffers = &rcmd;
        vkQueueSubmit(reader.graphics_queue, 1, &rsubmit, rfence);
        vkWaitForFences(reader.device, 1, &rfence, VK_TRUE, 5'000'000'000ull);

        // 采样点远离中线（x=31/32 处 LINEAR 过滤会混合左右亮度）
        struct Probe {
            uint32_t x;
            float expect;
            const char* note;
        };
        // 两窗口并排（各 32 宽），同一张 NV12（左半 Y=64 暗、右半 Y=200 亮）。
        // 每窗取两个探针：一个落在暗半、一个落在亮半，均远离中线与窗口边界。
        // 期望值由上面的参考实现算出（BT.709 直上 sRGB / PQ+MaxCLL 色调映射）。
        const Probe probes[4] = {
            {4,  expect_sdr(64),  "sdr dark"},
            {26, expect_sdr(200), "sdr bright"},
            {36, expect_pq(64, 4000.0f),  "pq dark"},
            {58, expect_pq(200, 4000.0f), "pq bright"},
        };
        const auto* pixels = static_cast<const uint8_t*>(rmapped);
        for (const Probe& p : probes) {
            const uint8_t* px =
                pixels + static_cast<size_t>(24) * target_stride + p.x * 4;
            const float b = px[0], g = px[1], r = px[2];
            std::fprintf(stdout,
                         "vk nv12 scene: probe x=%u (%s) rgb=(%.0f,%.0f,%.0f)"
                         " expect=%.1f\n",
                         p.x, p.note, r, g, b, p.expect);
            if (fabsf(r - p.expect) > 2.0f || fabsf(g - p.expect) > 2.0f ||
                fabsf(b - p.expect) > 2.0f) {
                std::fprintf(stderr,
                             "probe x=%u (%s): got (%.0f,%.0f,%.0f), want %.1f\n",
                             p.x, p.note, r, g, b, p.expect);
                return fail("NV12 色彩管线（YUV→RGB→传递函数）结果超出容差");
            }
        }

        vkDestroyFence(reader.device, rfence, nullptr);
        vkUnmapMemory(reader.device, bmem);
        vkFreeMemory(reader.device, bmem, nullptr);
        vkDestroyBuffer(reader.device, rbuffer, nullptr);
        vkDestroyCommandPool(reader.device, rpool, nullptr);
        vkDestroyImage(reader.device, timage, nullptr);
        vkFreeMemory(reader.device, tmem, nullptr);
        kop::vkutil::destroy(&reader);
    }

    // ---- 释放：再次 render 触发 fire_releases，帧生命周期闭合 ----
    scene.render({}, &reason);
    if (released != expected_releases)
        return fail("release callback not fired for every submitted frame");
    ::close(target_fd);

    // ---- DRM 直出 HDR10：10-bit 合成目标 + 像素级 PQ/原色回读 + 元数据合并 ----
    {
        // 为 HDR 段独立创建一块非中性且左右色度不同的 NV12 源（不与上面已被
        // scene 导入过的 image 共享/复写内存），使 R/G/B 三通道互不相同，
        // 能够暴露 A2B10G10R10 通道位序错位或原色矩阵顺序错误（纯灰测不出）。
        constexpr uint8_t kLeftU = 112, kLeftV = 155;
        constexpr uint8_t kRightU = 140, kRightV = 112;
        Nv12Source hdr_src{};
        if (!make_nv12_source(&producer, 64, 200, kLeftU, kLeftV, kRightU,
                              kRightV, &hdr_src, &reason)) {
            return fail(("NV12 HDR source: " + reason).c_str());
        }
        int hdr_plane_fds[2] = {hdr_src.fd, hdr_src.fd};
        uint32_t hdr_offsets[2] = {hdr_src.y_offset, hdr_src.uv_offset};
        uint32_t hdr_strides[2] = {hdr_src.y_stride, hdr_src.uv_stride};
        uint64_t hdr_modifiers[2] = {linear, linear};

        kopms::VulkanScene hdr_scene;
        kopms::VulkanScene::Options hdr_opts{};
        hdr_opts.windowed = false;
        hdr_opts.width = kW;
        hdr_opts.height = kH;
        hdr_opts.display.width = kW;
        hdr_opts.display.height = kH;
        hdr_opts.display.hdr = kopms::HdrMode::HDR10;
        hdr_scene.set_direct_mode(true);
        if (hdr_scene.init(hdr_opts, nullptr, &reason)) {
            return fail(("HDR direct scene init: " + reason).c_str());
        }
        uint32_t hdr_released = 0;
        hdr_scene.set_release_callback(
            [&](uint64_t, uint64_t, uint32_t) { ++hdr_released; });

        kopms::VulkanScene::ImportRequest hdr_req = request;
        hdr_req.plane_fds = hdr_plane_fds;
        hdr_req.plane_offsets = hdr_offsets;
        hdr_req.plane_strides = hdr_strides;
        hdr_req.plane_modifiers = hdr_modifiers;
        hdr_req.session_id = 3;
        hdr_req.frame_id = 3;
        hdr_req.color.transfer = KOPAW_COLOR_TRANSFER_PQ;
        hdr_req.color.hdr.flags = KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                                  KOPAW_HDR_FLAG_CONTENT_LIGHT;
        hdr_req.color.hdr.display_primaries[0] = 70800;
        hdr_req.color.hdr.display_primaries[1] = 29200;
        hdr_req.color.hdr.display_primaries[2] = 17000;
        hdr_req.color.hdr.display_primaries[3] = 79700;
        hdr_req.color.hdr.display_primaries[4] = 13100;
        hdr_req.color.hdr.display_primaries[5] = 4600;
        hdr_req.color.hdr.white_point[0] = 31270;
        hdr_req.color.hdr.white_point[1] = 32900;
        hdr_req.color.hdr.max_luminance = 4000000;
        hdr_req.color.hdr.min_luminance = 5;
        hdr_req.color.hdr.max_cll = 1800;
        hdr_req.color.hdr.max_fall = 600;
        if (!hdr_scene.submit(3, hdr_req, &reason)) {
            return fail(("HDR direct submit: " + reason).c_str());
        }
        // 上层覆盖一个不带 HDR flags 的 SDR BT.709 窗口（z 更高、最后绘制），
        // 用来验证 overlay 不会覆盖 HDR 视频的 mastering/CLL side data。
        kopms::VulkanScene::ImportRequest overlay_req = hdr_req;
        overlay_req.session_id = 4;
        overlay_req.frame_id = 4;
        overlay_req.color.transfer = KOPAW_COLOR_TRANSFER_BT709;
        overlay_req.color.hdr.flags = 0;
        overlay_req.color.hdr.display_primaries[0] = 12345;
        overlay_req.color.hdr.max_cll = 999;
        overlay_req.color.hdr.max_luminance = 111111;
        if (!hdr_scene.submit(4, overlay_req, &reason)) {
            return fail(("SDR overlay submit: " + reason).c_str());
        }
        std::vector<kopms::VulkanScene::LayoutItem> hdr_layout(2);
        hdr_layout[0].window_id = 3;
        hdr_layout[0].z = 0;
        hdr_layout[0].rect = {0, 0, half, static_cast<int32_t>(kH)};
        hdr_layout[1].window_id = 4;
        hdr_layout[1].z = 1;
        hdr_layout[1].rect = {half, 0, half, static_cast<int32_t>(kH)};
        if (!hdr_scene.render(hdr_layout, &reason)) {
            return fail(("HDR direct render: " + reason).c_str());
        }
        int hdr_fd = -1;
        uint32_t hdr_stride = 0, hdr_w = 0, hdr_h = 0;
        if (!hdr_scene.export_composite_dmabuf(&hdr_fd, &hdr_stride, &hdr_w,
                                               &hdr_h, &reason)) {
            return fail(("HDR direct export: " + reason).c_str());
        }
        const bool hdr_active = hdr_scene.hdr_output_active();
        const uint32_t expected_fourcc = hdr_active ? 0x30334241u : 0x34325241u;
        if (hdr_scene.composite_fourcc() != expected_fourcc ||
            hdr_w != kW || hdr_h != kH || hdr_stride == 0 || hdr_fd < 0) {
            return fail("HDR direct export metadata/fourcc mismatch");
        }
        if (!hdr_active) {
            std::fprintf(stdout,
                         "vk nv12 scene: HDR10 direct target unavailable, "
                         "SDR fallback verified\n");
            hdr_scene.complete_direct_present();
            if (hdr_released != 2) {
                return fail("SDR fallback scene release callback count");
            }
        } else {
            const uint64_t comp_mod = hdr_scene.composite_modifier();
            if (comp_mod != 0 && comp_mod != 0x00ffffffffffffffull) {
                return fail("HDR composite target modifier is unexpected");
            }
            KopawColorMetadata meta{};
            if (!hdr_scene.last_hdr_color_metadata(&meta) ||
                meta.hdr.max_cll != 1800 || meta.hdr.max_fall != 600 ||
                meta.hdr.max_luminance != 4000000 ||
                meta.hdr.display_primaries[0] != 70800 ||
                meta.hdr.white_point[0] != 31270) {
                return fail("SDR overlay overwrote accumulated HDR metadata");
            }

            // 独立 reader 导入 AB30 DMA-BUF，回读 window 3（左半屏）的两个点：
            // x=4 对应源图左半 (Y=64,U=112,V=155)，x=28 对应源图右半
            // (Y=200,U=140,V=112)，均远离源色度分界（源 x≈8.5 与 x≈56.5）。
            kop::vkutil::DeviceContext ab_reader{};
            if (!kop::vkutil::create_instance({}, &ab_reader.instance, &reason)) {
                return skip("AB30 reader instance unavailable: " + reason);
            }
            std::vector<const char*> ab_exts{
                VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
            if (!kop::vkutil::pick_and_create_device(ab_exts, &ab_reader, &reason)) {
                return skip("AB30 reader device unavailable: " + reason);
            }
            VkImageCreateInfo ti{};
            ti.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            ti.imageType = VK_IMAGE_TYPE_2D;
            ti.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            ti.extent = {hdr_w, hdr_h, 1};
            ti.mipLevels = 1;
            ti.arrayLayers = 1;
            ti.samples = VK_SAMPLE_COUNT_1_BIT;
            ti.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            ti.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ti.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkExternalMemoryImageCreateInfo texternal{};
            texternal.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
            texternal.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            VkImageDrmFormatModifierExplicitCreateInfoEXT tmod{};
            VkSubresourceLayout tlayout{};
            tlayout.rowPitch = hdr_stride;
            tmod.sType =
                VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
            tmod.drmFormatModifier = linear;
            tmod.drmFormatModifierPlaneCount = 1;
            tmod.pPlaneLayouts = &tlayout;
            texternal.pNext = &tmod;
            ti.pNext = &texternal;
            VkImage timage = VK_NULL_HANDLE;
            if (vkCreateImage(ab_reader.device, &ti, nullptr, &timage) != VK_SUCCESS) {
                return fail("AB30 reader vkCreateImage");
            }
            VkMemoryRequirements treq{};
            vkGetImageMemoryRequirements(ab_reader.device, timage, &treq);
            const int import_fd = ::dup(hdr_fd);
            if (import_fd < 0) return fail("dup AB30 target fd");
            VkImportMemoryFdInfoKHR import_mem{};
            import_mem.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
            import_mem.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
            import_mem.fd = import_fd;
            VkMemoryDedicatedAllocateInfo tdedicated{};
            tdedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
            tdedicated.image = timage;
            import_mem.pNext = &tdedicated;
            VkMemoryAllocateInfo tai{};
            tai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            tai.allocationSize = treq.size;
            tai.pNext = &import_mem;
            VkMemoryFdPropertiesKHR fd_props{};
            fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
            if (!ab_reader.get_memory_fd_properties ||
                ab_reader.get_memory_fd_properties(
                    ab_reader.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                    hdr_fd, &fd_props) != VK_SUCCESS) {
                return fail("AB30 reader vkGetMemoryFdPropertiesKHR");
            }
            tai.memoryTypeIndex = kop::vkutil::find_memory_type(
                ab_reader.physical, treq.memoryTypeBits & fd_props.memoryTypeBits,
                0, &reason);
            if (tai.memoryTypeIndex == UINT32_MAX) {
                return fail("AB30 reader memory type");
            }
            VkDeviceMemory tmem = VK_NULL_HANDLE;
            if (vkAllocateMemory(ab_reader.device, &tai, nullptr, &tmem) !=
                    VK_SUCCESS ||
                vkBindImageMemory(ab_reader.device, timage, tmem, 0) != VK_SUCCESS) {
                return fail("AB30 reader import memory");
            }

            VkBufferCreateInfo rbi{};
            rbi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            rbi.size = static_cast<VkDeviceSize>(hdr_stride) * hdr_h;
            rbi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VkBuffer rbuffer = VK_NULL_HANDLE;
            vkCreateBuffer(ab_reader.device, &rbi, nullptr, &rbuffer);
            VkMemoryRequirements breq{};
            vkGetBufferMemoryRequirements(ab_reader.device, rbuffer, &breq);
            VkMemoryAllocateInfo bai{};
            bai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            bai.allocationSize = breq.size;
            bai.memoryTypeIndex = kop::vkutil::find_memory_type(
                ab_reader.physical, breq.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                &reason);
            VkDeviceMemory bmem = VK_NULL_HANDLE;
            if (bai.memoryTypeIndex == UINT32_MAX ||
                vkAllocateMemory(ab_reader.device, &bai, nullptr, &bmem) !=
                    VK_SUCCESS) {
                return fail("AB30 readback memory");
            }
            vkBindBufferMemory(ab_reader.device, rbuffer, bmem, 0);
            void* rmapped = nullptr;
            vkMapMemory(ab_reader.device, bmem, 0, breq.size, 0, &rmapped);

            VkCommandPoolCreateInfo rcpi{};
            rcpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            rcpi.queueFamilyIndex = ab_reader.graphics_family;
            VkCommandPool rpool = VK_NULL_HANDLE;
            vkCreateCommandPool(ab_reader.device, &rcpi, nullptr, &rpool);
            VkCommandBufferAllocateInfo rcai{};
            rcai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            rcai.commandPool = rpool;
            rcai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            rcai.commandBufferCount = 1;
            VkCommandBuffer rcmd = VK_NULL_HANDLE;
            vkAllocateCommandBuffers(ab_reader.device, &rcai, &rcmd);
            VkCommandBufferBeginInfo rbegin{};
            rbegin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            rbegin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(rcmd, &rbegin);
            VkImageMemoryBarrier to_src{};
            to_src.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_src.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_src.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_src.image = timage;
            to_src.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(rcmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 1, &to_src);
            VkBufferImageCopy region{};
            region.bufferRowLength = hdr_stride / 4;
            region.bufferImageHeight = hdr_h;
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {hdr_w, hdr_h, 1};
            vkCmdCopyImageToBuffer(rcmd, timage,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuffer,
                                   1, &region);
            vkEndCommandBuffer(rcmd);
            VkFence rfence = VK_NULL_HANDLE;
            vkCreateFence(ab_reader.device, &fci, nullptr, &rfence);
            VkSubmitInfo rsubmit{};
            rsubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            rsubmit.commandBufferCount = 1;
            rsubmit.pCommandBuffers = &rcmd;
            vkQueueSubmit(ab_reader.graphics_queue, 1, &rsubmit, rfence);
            vkWaitForFences(ab_reader.device, 1, &rfence, VK_TRUE,
                            5'000'000'000ull);

            const auto* words = static_cast<const uint32_t*>(rmapped);
            const uint32_t stride_words = hdr_stride / 4;
            struct AbProbe {
                uint32_t x;
                uint32_t exp[3];
                const char* name;
            };
            uint32_t exp_left[3], exp_right[3];
            expected_hdr10(64, kLeftU, kLeftV, exp_left);
            expected_hdr10(200, kRightU, kRightV, exp_right);
            const AbProbe probes[2] = {{4, {exp_left[0], exp_left[1], exp_left[2]},
                                        "hdr10 source-left"},
                                       {28, {exp_right[0], exp_right[1],
                                             exp_right[2]},
                                        "hdr10 source-right"}};
            bool pixels_ok = true;
            for (const AbProbe& p : probes) {
                const uint32_t w = words[24 * stride_words + p.x];
                const uint32_t r = w & 0x3ffu;
                const uint32_t g = (w >> 10) & 0x3ffu;
                const uint32_t b = (w >> 20) & 0x3ffu;
                const uint32_t a = (w >> 30) & 0x3u;
                std::fprintf(stdout,
                             "vk nv12 scene: %s AB30=(%u,%u,%u,a=%u) "
                             "expect=(%u,%u,%u,a=3)\n",
                             p.name, r, g, b, a, p.exp[0], p.exp[1], p.exp[2]);
                if (a != 3u || std::abs(static_cast<int>(r) - static_cast<int>(p.exp[0])) > 6 ||
                    std::abs(static_cast<int>(g) - static_cast<int>(p.exp[1])) > 6 ||
                    std::abs(static_cast<int>(b) - static_cast<int>(p.exp[2])) > 6) {
                    pixels_ok = false;
                }
            }

            vkDestroyFence(ab_reader.device, rfence, nullptr);
            vkUnmapMemory(ab_reader.device, bmem);
            vkFreeMemory(ab_reader.device, bmem, nullptr);
            vkDestroyBuffer(ab_reader.device, rbuffer, nullptr);
            vkDestroyCommandPool(ab_reader.device, rpool, nullptr);
            vkDestroyImage(ab_reader.device, timage, nullptr);
            vkFreeMemory(ab_reader.device, tmem, nullptr);
            kop::vkutil::destroy(&ab_reader);
            if (!pixels_ok) {
                return fail("HDR10 AB30 pixel PQ/Rec.2020/swizzle mismatch");
            }

            ::close(hdr_fd);
            hdr_scene.complete_direct_present();
            if (hdr_released != 2) {
                return fail("HDR direct release callback count before downgrade");
            }

            // 原地 HDR→SDR 降级后必须能立即用 SDR 目标继续合成/导出，且生命周期闭合。
            if (!hdr_scene.downgrade_hdr_to_sdr(&reason)) {
                return fail(("in-place SDR downgrade failed: " + reason).c_str());
            }
            if (hdr_scene.downgrade_hdr_to_sdr(&reason)) {
                return fail("second downgrade on SDR scene must be rejected");
            }
            if (hdr_scene.hdr_output_active() ||
                hdr_scene.composite_fourcc() != 0x34325241u) {
                return fail("HDR scene did not switch composite_fourcc to AR24");
            }
            kopms::VulkanScene::ImportRequest sdr_after = overlay_req;
            sdr_after.session_id = 5;
            sdr_after.frame_id = 5;
            if (!hdr_scene.submit(5, sdr_after, &reason) ||
                !hdr_scene.render({{5, 0, {0, 0, kW, kH}, false}}, &reason)) {
                return fail(("render after SDR downgrade: " + reason).c_str());
            }
            int sdr_fd = -1;
            uint32_t sdr_stride = 0, sdr_w = 0, sdr_h = 0;
            if (!hdr_scene.export_composite_dmabuf(&sdr_fd, &sdr_stride, &sdr_w,
                                                   &sdr_h, &reason) ||
                sdr_fd < 0 || sdr_w != kW || sdr_h != kH) {
                return fail("export after in-place SDR downgrade failed");
            }
            ::close(sdr_fd);
            hdr_scene.complete_direct_present();
            if (hdr_released != 3) {
                return fail("release callback broken after SDR downgrade");
            }

            // 直出串行化/失败退回 pending：空 render 不递增 composite_serial；
            // requeue 保留输入帧且不提前 release，同窗口已有新帧时旧帧必须
            // 触发 release 回调，最终帧释放数量与提交数量一致。
            const uint64_t serial_empty = hdr_scene.composite_serial();
            if (!hdr_scene.render({}, &reason) ||
                hdr_scene.composite_serial() != serial_empty ||
                hdr_scene.has_pending_items() ||
                hdr_scene.requeue_direct_present()) {
                return fail("empty direct render changed serial or requeued");
            }
            kopms::VulkanScene::ImportRequest requeue_req = sdr_after;
            requeue_req.session_id = 6;
            requeue_req.frame_id = 6;
            if (!hdr_scene.submit(6, requeue_req, &reason) ||
                !hdr_scene.render({{6, 0, {0, 0, kW, kH}, false}}, &reason)) {
                return fail(("direct render before requeue: " + reason).c_str());
            }
            const uint64_t serial_one = hdr_scene.composite_serial();
            if (serial_one != serial_empty + 1 ||
                !hdr_scene.render({{6, 0, {0, 0, kW, kH}, false}}, &reason) ||
                hdr_scene.composite_serial() != serial_one) {
                return fail("composite_serial did not track actual composites");
            }
            if (!hdr_scene.requeue_direct_present() ||
                !hdr_scene.has_pending_items() || hdr_released != 3) {
                return fail("requeue did not retain presented frames");
            }
            if (!hdr_scene.render({{6, 0, {0, 0, kW, kH}, false}}, &reason) ||
                hdr_scene.has_pending_items() ||
                hdr_scene.composite_serial() != serial_one + 1) {
                return fail("re-render after requeue failed");
            }
            requeue_req.frame_id = 7;
            if (!hdr_scene.submit(6, requeue_req, &reason)) {
                return fail(("newer frame submit while presented: " +
                             reason)
                                .c_str());
            }
            if (!hdr_scene.requeue_direct_present() ||
                !hdr_scene.has_pending_items() || hdr_released != 4) {
                return fail("requeue did not release superseded presented frame");
            }
            if (!hdr_scene.render({{6, 0, {0, 0, kW, kH}, false}}, &reason) ||
                !hdr_scene.export_composite_dmabuf(&sdr_fd, &sdr_stride,
                                                   &sdr_w, &sdr_h, &reason)) {
                return fail(("render/export newer frame after requeue: " +
                             reason)
                                .c_str());
            }
            ::close(sdr_fd);
            hdr_scene.complete_direct_present();
            if (hdr_released != 5 || hdr_scene.has_pending_items()) {
                return fail("frame lifecycle mismatch after requeue tests");
            }
            const uint64_t serial_bg = hdr_scene.composite_serial();
            if (!hdr_scene.render_background(&reason) ||
                hdr_scene.composite_serial() != serial_bg + 1 ||
                !hdr_scene.export_composite_dmabuf(&sdr_fd, &sdr_stride,
                                                   &sdr_w, &sdr_h, &reason)) {
                return fail("background composite or export failed");
            }
            ::close(sdr_fd);
            hdr_scene.complete_direct_present();

            std::fprintf(stdout,
                         "vk nv12 scene: HDR10 AB30 PQ pixel readback + "
                         "metadata accumulation + SDR downgrade + direct "
                         "serialization/requeue lifecycle verified\n");
        }
        hdr_scene.shutdown();
        hdr_src.destroy(producer.device);
    }

    ::close(nv12_fd);
    vkUnmapMemory(producer.device, smem);
    vkFreeMemory(producer.device, smem, nullptr);
    vkDestroyBuffer(producer.device, stage, nullptr);
    vkDestroyCommandPool(producer.device, pool, nullptr);
    vkDestroyImage(producer.device, image, nullptr);
    vkFreeMemory(producer.device, memory, nullptr);
    scene.shutdown();

    // ---- 共用读回端：NV12 垂直不对称与 P010 各组用例复用同一 reader 设备 ----
    kop::vkutil::DeviceContext reader{};
    if (!kop::vkutil::create_instance({}, &reader.instance, &reason)) {
        return skip("reader instance unavailable: " + reason);
    }
    std::vector<const char*> r_exts{
        VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME};
    if (!kop::vkutil::pick_and_create_device(r_exts, &reader, &reason)) {
        return skip("reader device unavailable: " + reason);
    }

    // 1) NV12 垂直方向非对称测试：上半屏暗（Y=64, U=112, V=155），下半屏亮
    // （Y=200, U=140, V=112）。旧 quad.vert 的 uv.y 翻转会把亮半屏画到上面，
    // 左右对称图案测不出，必须垂直非对称才能捕获方向回归。
    {
        Nv12Source vsrc{};
        if (!make_nv12_source(&producer, 64, 200, 112, 155, 140, 112, &vsrc,
                              &reason, /*split_vertical=*/true)) {
            return fail(("NV12 vertical source: " + reason).c_str());
        }
        kopms::VulkanScene vscene;
        kopms::VulkanScene::Options vopts{};
        vopts.windowed = false;
        vopts.width = kW;
        vopts.height = kH;
        vopts.display.width = kW;
        vopts.display.height = kH;
        if (vscene.init(vopts, nullptr, &reason)) {
            return fail(("vertical scene init: " + reason).c_str());
        }
        uint32_t v_released = 0;
        vscene.set_release_callback(
            [&](uint64_t, uint64_t, uint32_t) { ++v_released; });

        int vfds[2] = {vsrc.fd, vsrc.fd};
        uint32_t voffs[2] = {vsrc.y_offset, vsrc.uv_offset};
        uint32_t vstr[2] = {vsrc.y_stride, vsrc.uv_stride};
        uint64_t vmod[2] = {0, 0};
        kopms::VulkanScene::ImportRequest vreq{};
        vreq.width = kW;
        vreq.height = kH;
        vreq.format = kNv12Fourcc;
        vreq.plane_count = 2;
        vreq.plane_fds = vfds;
        vreq.plane_offsets = voffs;
        vreq.plane_strides = vstr;
        vreq.plane_modifiers = vmod;
        vreq.has_color_metadata = true;
        vreq.color.range = KOPAW_COLOR_RANGE_LIMITED;
        vreq.color.matrix = KOPAW_COLOR_MATRIX_BT601;
        vreq.color.primaries = KOPAW_COLOR_PRIMARIES_BT601;
        vreq.color.transfer = KOPAW_COLOR_TRANSFER_BT709;
        vreq.color.chroma_location = KOPAW_CHROMA_LOCATION_CENTER;
        vreq.session_id = 10;
        vreq.frame_id = 1;
        if (!vscene.submit(10, vreq, &reason) ||
            !vscene.render({{10, 0, {0, 0, kW, kH}, false}}, &reason)) {
            return fail(("vertical render: " + reason).c_str());
        }
        int tfd = -1;
        uint32_t tstride = 0, tw = 0, th = 0;
        if (!vscene.export_composite_dmabuf(&tfd, &tstride, &tw, &th, &reason)) {
            return fail(("vertical export: " + reason).c_str());
        }
        std::vector<uint32_t> px;
        const bool rb_ok = readback_target_words(
            &reader, tfd, vscene.composite_modifier(), tstride, tw, th,
            VK_FORMAT_B8G8R8A8_UNORM, &px, &reason);
        ::close(tfd);
        if (!rb_ok) return fail(("vertical readback: " + reason).c_str());

        double top_rgb[3], bot_rgb[3];
        yuv_to_rgb_out(64.0 / 255.0, 112.0 / 255.0, 155.0 / 255.0, false,
                       KOPAW_COLOR_MATRIX_BT601, KOPAW_COLOR_RANGE_LIMITED,
                       KOPAW_COLOR_TRANSFER_BT709,
                       KOPAW_COLOR_PRIMARIES_BT601, false, 1000.0, 203.0,
                       top_rgb);
        yuv_to_rgb_out(200.0 / 255.0, 140.0 / 255.0, 112.0 / 255.0, false,
                       KOPAW_COLOR_MATRIX_BT601, KOPAW_COLOR_RANGE_LIMITED,
                       KOPAW_COLOR_TRANSFER_BT709,
                       KOPAW_COLOR_PRIMARIES_BT601, false, 1000.0, 203.0,
                       bot_rgb);
        auto texel_rgb = [&](uint32_t x, uint32_t y, int c) -> int {
            const uint32_t w = px[static_cast<size_t>(y) * tw + x];
            if (c == 0) return static_cast<int>((w >> 16) & 0xffu);
            if (c == 1) return static_cast<int>((w >> 8) & 0xffu);
            return static_cast<int>(w & 0xffu);
        };
        bool ok = true;
        for (uint32_t y : {4u, 6u, kH - 7u, kH - 5u}) {
            const bool is_top = y < kH / 2;
            const double* exp = is_top ? top_rgb : bot_rgb;
            std::fprintf(stdout,
                         "vk nv12 scene: vertical probe y=%u rgb=(%d,%d,%d) "
                         "expect=(%.1f,%.1f,%.1f)\n",
                         y, texel_rgb(8, y, 0), texel_rgb(8, y, 1),
                         texel_rgb(8, y, 2), exp[0] * 255.0, exp[1] * 255.0,
                         exp[2] * 255.0);
            for (int c = 0; c < 3; ++c) {
                if (std::abs(texel_rgb(8, y, c) - exp[c] * 255.0) > 2.5) {
                    ok = false;
                }
            }
        }
        // 顶部暗、底部亮必须拉开至少 60 个 8bit 码值（防上下颠倒/色度纵向错位）。
        const int delta_top_bot = texel_rgb(8, kH - 5, 0) - texel_rgb(8, 5, 0);
        vscene.render({}, &reason);
        vscene.shutdown();
        vsrc.destroy(producer.device);
        if (v_released != 1) return fail("vertical scene release count");
        if (!ok || delta_top_bot < 60) {
            return fail("NV12 vertical orientation probe failed (upside-down?)");
        }
        std::fprintf(stdout,
                     "vk nv12 scene: NV12 vertical asymmetry + quad.vert "
                     "orientation verified\n");
    }

    // 2) P010 非中性色度像素级测试：同一源覆盖 SDR 输出（BT.2020 有限范围 PQ
    // 色调映射 LEFT / CENTER、全范围 BT.709 TOPLEFT）与 HDR10 AB30 直出。
    // 在 Intel ANV 上 P010 无 YCbCr conversion 特性位，走手动双平面路径；
    // 在 NVIDIA 上走转换路径；两条路径与 CPU 参考公式完全一致。
    {
        P010Source psrc{};
        if (!make_p010_source(&producer, &psrc, &reason)) {
            std::fprintf(stdout,
                         "vk nv12 scene: SKIP P010 manual cases (%s)\n",
                         reason.c_str());
            psrc.destroy(producer.device);
        } else {
            int pfds[2] = {psrc.fd, psrc.fd};
            uint32_t poffs[2] = {psrc.y_offset, psrc.uv_offset};
            uint32_t pstr[2] = {psrc.y_stride, psrc.uv_stride};
            uint64_t pmod[2] = {0, 0};

            auto make_req = [&](uint64_t sid, uint32_t fid, int matrix,
                                int range, int transfer, int primaries,
                                int chroma_loc, uint16_t max_cll) {
                kopms::VulkanScene::ImportRequest r{};
                r.width = kW;
                r.height = kH;
                r.format = kP010Fourcc;
                r.plane_count = 2;
                r.plane_fds = pfds;
                r.plane_offsets = poffs;
                r.plane_strides = pstr;
                r.plane_modifiers = pmod;
                r.has_color_metadata = true;
                r.color.range = range;
                r.color.matrix = matrix;
                r.color.transfer = transfer;
                r.color.primaries = primaries;
                r.color.chroma_location = chroma_loc;
                r.color.hdr.flags = KOPAW_HDR_FLAG_CONTENT_LIGHT |
                                    KOPAW_HDR_FLAG_MASTERING_DISPLAY;
                r.color.hdr.max_cll = max_cll;
                r.color.hdr.max_fall = 400;
                r.color.hdr.max_luminance = 4000000;
                r.color.hdr.min_luminance = 5;
                r.color.hdr.display_primaries[0] = 70800;
                r.color.hdr.display_primaries[1] = 29200;
                r.color.hdr.display_primaries[2] = 17000;
                r.color.hdr.display_primaries[3] = 79700;
                r.color.hdr.display_primaries[4] = 13100;
                r.color.hdr.display_primaries[5] = 4600;
                r.color.hdr.white_point[0] = 31270;
                r.color.hdr.white_point[1] = 32900;
                r.session_id = sid;
                r.frame_id = fid;
                return r;
            };

            std::vector<double> cb_n(psrc.cb_codes.size()),
                cr_n(psrc.cr_codes.size());
            for (size_t i = 0; i < cb_n.size(); ++i) {
                cb_n[i] = psrc.cb_codes[i] / 1023.0;
                cr_n[i] = psrc.cr_codes[i] / 1023.0;
            }
            // 在 (px, py) 按 chroma_dx/dy 做 CPU 双线性采样后算参考输出。
            auto expect_at = [&](uint32_t px, uint32_t py, int matrix, int range,
                                 int transfer, int primaries, bool hdr10_out,
                                 uint32_t loc, double peak_in, double sdr_ref,
                                 double out[3]) {
                uint32_t variant = 0;
                if (loc == KOPAW_CHROMA_LOCATION_LEFT) variant = 1;
                else if (loc == KOPAW_CHROMA_LOCATION_TOP) variant = 2;
                else if (loc == KOPAW_CHROMA_LOCATION_TOPLEFT) variant = 3;
                const double q = 1023.0;
                const double y_raw = psrc.y_codes[py * kW + px] / q;
                const double dx = (variant == 1 || variant == 3) ? 0.5 / kW : 0.0;
                const double dy = (variant == 2 || variant == 3) ? 0.5 / kH : 0.0;
                const double tx =
                    ((px + 0.5) / kW + dx) * (kW / 2) - 0.5;
                const double ty =
                    ((py + 0.5) / kH + dy) * (kH / 2) - 0.5;
                const double cb = sample_plane_bilinear(cb_n, kW / 2, kH / 2,
                                                        tx, ty);
                const double cr = sample_plane_bilinear(cr_n, kW / 2, kH / 2,
                                                        tx, ty);
                yuv_to_rgb_out(y_raw, cb, cr, true, matrix, range, transfer,
                               primaries, hdr10_out, peak_in, sdr_ref, out);
            };

            struct SdrCase {
                const char* name;
                int matrix;
                int range;
                int transfer;
                uint32_t chroma_loc;
            };
            const SdrCase sdr_cases[3] = {
                {"P010 BT.2020 PQ->SDR LEFT (cosited x)",
                 KOPAW_COLOR_MATRIX_BT2020_NCL, KOPAW_COLOR_RANGE_LIMITED,
                 KOPAW_COLOR_TRANSFER_PQ, KOPAW_CHROMA_LOCATION_LEFT},
                {"P010 BT.2020 PQ->SDR CENTER (midpoint)",
                 KOPAW_COLOR_MATRIX_BT2020_NCL, KOPAW_COLOR_RANGE_LIMITED,
                 KOPAW_COLOR_TRANSFER_PQ, KOPAW_CHROMA_LOCATION_CENTER},
                {"P010 BT.2020 FULL BT.709 TOPLEFT (cosited x+y)",
                 KOPAW_COLOR_MATRIX_BT2020_NCL, KOPAW_COLOR_RANGE_FULL,
                 KOPAW_COLOR_TRANSFER_BT709, KOPAW_CHROMA_LOCATION_TOPLEFT},
            };

            kopms::VulkanScene pscene;
            kopms::VulkanScene::Options popts{};
            popts.windowed = false;
            popts.width = kW;
            popts.height = kH;
            popts.display.width = kW;
            popts.display.height = kH;
            if (pscene.init(popts, nullptr, &reason)) {
                return fail(("P010 SDR scene init: " + reason).c_str());
            }
            uint32_t p_released = 0;
            pscene.set_release_callback(
                [&](uint64_t, uint64_t, uint32_t) { ++p_released; });
            const uint32_t probes_x[4] = {8, 21, 40, 55};
            const uint32_t probes_y[3] = {8, 20, 36};
            bool sdr_ok = true;
            double max_diff = 0.0;
            for (int ci = 0; ci < 3; ++ci) {
                const SdrCase& c = sdr_cases[ci];
                auto req = make_req(20 + ci, ci + 1, c.matrix, c.range,
                                    c.transfer, KOPAW_COLOR_PRIMARIES_BT2020,
                                    c.chroma_loc, 1000);
                const uint64_t wid = 20 + ci;
                if (!pscene.submit(wid, req, &reason) ||
                    !pscene.render({{wid, 0, {0, 0, kW, kH}, false}},
                                   &reason)) {
                    pscene.shutdown();
                    psrc.destroy(producer.device);
                    return fail(("P010 SDR submit/render: " + reason).c_str());
                }
                int tfd = -1;
                uint32_t tstride = 0, tw = 0, th = 0;
                if (!pscene.export_composite_dmabuf(&tfd, &tstride, &tw, &th,
                                                    &reason)) {
                    pscene.shutdown();
                    psrc.destroy(producer.device);
                    return fail(("P010 SDR export: " + reason).c_str());
                }
                std::vector<uint32_t> px;
                const bool rb_ok = readback_target_words(
                    &reader, tfd, pscene.composite_modifier(), tstride, tw, th,
                    VK_FORMAT_B8G8R8A8_UNORM, &px, &reason);
                ::close(tfd);
                if (!rb_ok) {
                    pscene.shutdown();
                    psrc.destroy(producer.device);
                    return fail(("P010 SDR readback: " + reason).c_str());
                }
                for (uint32_t py : probes_y) {
                    for (uint32_t pxx : probes_x) {
                        double e[3];
                        expect_at(pxx, py, c.matrix, c.range, c.transfer,
                                  KOPAW_COLOR_PRIMARIES_BT2020, false,
                                  c.chroma_loc, 1000.0, 203.0, e);
                        const uint32_t w = px[py * tw + pxx];
                        const int got[3] = {static_cast<int>((w >> 16) & 0xff),
                                            static_cast<int>((w >> 8) & 0xff),
                                            static_cast<int>(w & 0xff)};
                        for (int ch = 0; ch < 3; ++ch) {
                            const double diff =
                                std::abs(got[ch] - e[ch] * 255.0);
                            if (diff > max_diff) max_diff = diff;
                            if (diff > 2.5) {
                                std::fprintf(stderr,
                                             "%s mismatch at (%u,%u) ch=%d: "
                                             "got=%d expect=%.2f\n",
                                             c.name, pxx, py, ch, got[ch],
                                             e[ch] * 255.0);
                                sdr_ok = false;
                            }
                        }
                    }
                }
                std::fprintf(stdout,
                             "vk nv12 scene: %s checked (max diff so far "
                             "%.2f/255)\n",
                             c.name, max_diff);
            }
            // 空 render 触发释放回调结算。
            pscene.render({}, &reason);
            pscene.shutdown();
            if (p_released != 3) {
                psrc.destroy(producer.device);
                return fail("P010 SDR release callback count");
            }
            if (!sdr_ok) {
                psrc.destroy(producer.device);
                return fail("P010 SDR pixel readback mismatch");
            }

            // HDR10 直出：P010 + PQ + BT.2020 → AB30。
            kopms::VulkanScene phdr;
            kopms::VulkanScene::Options hopts{};
            hopts.windowed = false;
            hopts.width = kW;
            hopts.height = kH;
            hopts.display.width = kW;
            hopts.display.height = kH;
            hopts.display.hdr = kopms::HdrMode::HDR10;
            phdr.set_direct_mode(true);
            if (phdr.init(hopts, nullptr, &reason)) {
                psrc.destroy(producer.device);
                return fail(("P010 HDR scene init: " + reason).c_str());
            }
            uint32_t phdr_released = 0;
            phdr.set_release_callback(
                [&](uint64_t, uint64_t, uint32_t) { ++phdr_released; });
            auto hreq = make_req(30, 1, KOPAW_COLOR_MATRIX_BT2020_NCL,
                                 KOPAW_COLOR_RANGE_LIMITED,
                                 KOPAW_COLOR_TRANSFER_PQ,
                                 KOPAW_COLOR_PRIMARIES_BT2020,
                                 KOPAW_CHROMA_LOCATION_LEFT, 1200);
            if (!phdr.submit(30, hreq, &reason) ||
                !phdr.render({{30, 0, {0, 0, kW, kH}, false}}, &reason)) {
                phdr.shutdown();
                psrc.destroy(producer.device);
                return fail(("P010 HDR submit/render: " + reason).c_str());
            }
            int hfd = -1;
            uint32_t hstride = 0, hw = 0, hh = 0;
            if (!phdr.export_composite_dmabuf(&hfd, &hstride, &hw, &hh,
                                              &reason)) {
                phdr.shutdown();
                psrc.destroy(producer.device);
                return fail(("P010 HDR export: " + reason).c_str());
            }
            bool h_ok = true;
            KopawColorMetadata hmeta{};
            if (!phdr.last_hdr_color_metadata(&hmeta) ||
                hmeta.hdr.max_cll != 1200 || hmeta.hdr.max_fall != 400) {
                h_ok = false;
                std::fprintf(stderr, "P010 manual path HDR metadata missing\n");
            }
            if (phdr.hdr_output_active()) {
                if (phdr.composite_fourcc() != 0x30334241u) {
                    h_ok = false;
                }
                std::vector<uint32_t> px;
                const bool rb_ok = readback_target_words(
                    &reader, hfd, phdr.composite_modifier(), hstride, hw, hh,
                    VK_FORMAT_A2B10G10R10_UNORM_PACK32, &px, &reason);
                ::close(hfd);
                if (!rb_ok) {
                    phdr.shutdown();
                    psrc.destroy(producer.device);
                    return fail(("P010 HDR readback: " + reason).c_str());
                }
                double worst10 = 0.0;
                for (uint32_t py : probes_y) {
                    for (uint32_t pxx : probes_x) {
                        double e[3];
                        expect_at(pxx, py, KOPAW_COLOR_MATRIX_BT2020_NCL,
                                  KOPAW_COLOR_RANGE_LIMITED,
                                  KOPAW_COLOR_TRANSFER_PQ,
                                  KOPAW_COLOR_PRIMARIES_BT2020, true,
                                  KOPAW_CHROMA_LOCATION_LEFT, 1200.0, 203.0, e);
                        const uint32_t w = px[py * hw + pxx];
                        const int got[3] = {static_cast<int>(w & 0x3ffu),
                                            static_cast<int>((w >> 10) & 0x3ffu),
                                            static_cast<int>((w >> 20) & 0x3ffu)};
                        if (((w >> 30) & 0x3u) != 3u) h_ok = false;
                        for (int ch = 0; ch < 3; ++ch) {
                            const double diff =
                                std::abs(got[ch] - std::lround(e[ch] * 1023.0));
                            if (diff > worst10) worst10 = diff;
                            if (diff > 6.0) {
                                std::fprintf(stderr,
                                             "P010 HDR10 AB30 mismatch at "
                                             "(%u,%u) ch=%d: got=%d expect=%.1f\n",
                                             pxx, py, ch, got[ch],
                                             e[ch] * 1023.0);
                                h_ok = false;
                            }
                        }
                    }
                }
                std::fprintf(stdout,
                             "vk nv12 scene: P010 HDR10 AB30 manual path "
                             "max diff=%.1f/1023\n",
                             worst10);
            } else {
                ::close(hfd);
                std::fprintf(stdout,
                             "vk nv12 scene: P010 HDR target unavailable, "
                             "SDR fallback only\n");
            }
            phdr.complete_direct_present();
            phdr.shutdown();
            psrc.destroy(producer.device);
            if (phdr_released != 1) {
                return fail("P010 HDR release callback count");
            }
            if (!h_ok) {
                return fail("P010 HDR10 pixel/metadata verification failed");
            }
        }
    }

    kop::vkutil::destroy(&reader);
    kop::vkutil::destroy(&producer);
    std::fprintf(stdout, "vk nv12 scene: PASS\n");
    return 0;
}
