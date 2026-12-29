#include "vk_scene.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>

#include "kop/color_pipeline.hpp"
#include "kop/hdr_metadata.hpp"
#include "kop/log.h"
#include "kop/vk_hdr_metadata.hpp"
#include "kop/vk_util.hpp"
#include "kop/vk_yuv_manual.hpp"
#include "hdr_metadata.hpp"

#ifdef KOPMS_SCENE_WINDOW
#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>
#endif

// 与 KOPAW 共用同一组全屏四边形 SPIR-V（kopms 构建期嵌入，符号相同）。
extern "C" {
extern const uint8_t kopaw_vert_spv[];
extern const unsigned int kopaw_vert_spv_len;
extern const uint8_t kopaw_frag_spv[];
extern const unsigned int kopaw_frag_spv_len;
extern const uint8_t kopaw_frag_nv12_spv[];
extern const unsigned int kopaw_frag_nv12_spv_len;
extern const uint8_t kopaw_frag_yuv_manual_spv[];
extern const unsigned int kopaw_frag_yuv_manual_spv_len;
}

namespace kopms {

namespace vkutil = kop::vkutil;

static const char* kTag = "kopms-scene";

namespace {

constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffull;
constexpr int kYuvFormatCount = 2;
constexpr int kYuvChromaVariantCount = 4;

// chroma_variant 编码：0=mid/mid，1=cosited/mid（LEFT），2=mid/cosited（TOP），
// 3=cosited/cosited（TOPLEFT）。同时用于转换路径 sampler 站点与手动路径 UV 偏移。
const VkChromaLocation kXChromaSites[kYuvChromaVariantCount] = {
    VK_CHROMA_LOCATION_MIDPOINT,
    VK_CHROMA_LOCATION_COSITED_EVEN,
    VK_CHROMA_LOCATION_MIDPOINT,
    VK_CHROMA_LOCATION_COSITED_EVEN,
};
const VkChromaLocation kYChromaSites[kYuvChromaVariantCount] = {
    VK_CHROMA_LOCATION_MIDPOINT,
    VK_CHROMA_LOCATION_MIDPOINT,
    VK_CHROMA_LOCATION_COSITED_EVEN,
    VK_CHROMA_LOCATION_COSITED_EVEN,
};

int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool vkfail(VkResult r, const char* what, std::string* error) {
    if (r == VK_SUCCESS) return false;
    if (error) *error = std::string(what) + " failed (VkResult " +
                        std::to_string(static_cast<int>(r)) + ")";
    KOP_LOG_ERROR(kTag, "%s", error ? error->c_str() : what);
    return true;
}

// DRM fourcc → VkFormat（M3 单平面 RGBA；P2 起支持 NV12 两平面 YUV 导入）。
bool drm_format_to_vk(uint32_t fourcc, VkFormat* out) {
    switch (fourcc) {
        case 0x34325258u:  // XR24 XRGB8888
        case 0x34325241u:  // AR24 ARGB8888
            *out = VK_FORMAT_B8G8R8A8_UNORM;
            return true;
        case 0x34324258u:  // XB24 XBGR8888
        case 0x34324241u:  // AB24 ABGR8888（KOPAW 导出格式）
            *out = VK_FORMAT_R8G8B8A8_UNORM;
            return true;
        case 0x3231564Eu:  // NV12（KOPAW VAAPI 解码原生导出，8bit）
            *out = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
            return true;
        case 0x30313050u:  // P010（HEVC Main10 等原生导出，10bit）
            *out = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
            return true;
        default:
            return false;
    }
}

// 两平面 YUV 格式：需要双平面视图 + YUV 管线（vkCreateImage 走同一外部内存路径）。
bool format_is_multiplane(uint32_t fourcc) {
    return fourcc == 0x3231564Eu ||   // NV12
           fourcc == 0x30313050u;     // P010
}

bool same_dmabuf_object(int first, int second) {
    struct stat a{}, b{};
    return first >= 0 && second >= 0 && fstat(first, &a) == 0 &&
           fstat(second, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

// The scene uses RGB_IDENTITY conversions, then applies range/matrix/transfer
// in the fragment shader. Chroma siting is still a sampler property and
// therefore selects one immutable-sampler variant.
bool describe_yuv_color(const KopawColorMetadata& color, bool present,
                        int32_t* chroma_variant, std::string* error) {
    if (!present) {
        if (error) *error = "YUV DMA-BUF lacks explicit color metadata";
        return false;
    }
    if (color.range != KOPAW_COLOR_RANGE_LIMITED &&
        color.range != KOPAW_COLOR_RANGE_FULL) {
        if (error) *error = "YUV DMA-BUF has unknown color range";
        return false;
    }
    switch (color.matrix) {
        case KOPAW_COLOR_MATRIX_BT601:
        case KOPAW_COLOR_MATRIX_BT709:
        case KOPAW_COLOR_MATRIX_BT2020_NCL:
            break;
        case KOPAW_COLOR_MATRIX_BT2020_CL:
            if (error) *error = "BT.2020 constant-luminance requires shader reconstruction";
            return false;
        default:
            if (error) *error = "YUV DMA-BUF has unknown color matrix";
            return false;
    }
    switch (color.chroma_location) {
        case KOPAW_CHROMA_LOCATION_UNKNOWN:
        case KOPAW_CHROMA_LOCATION_CENTER:
            *chroma_variant = 0;  // midpoint, midpoint
            return true;
        case KOPAW_CHROMA_LOCATION_LEFT:
            *chroma_variant = 1;  // cosited, midpoint
            return true;
        case KOPAW_CHROMA_LOCATION_TOP:
            *chroma_variant = 2;  // midpoint, cosited
            return true;
        case KOPAW_CHROMA_LOCATION_TOPLEFT:
            *chroma_variant = 3;  // cosited, cosited
            return true;
        case KOPAW_CHROMA_LOCATION_BOTTOM:
        case KOPAW_CHROMA_LOCATION_BOTTOMLEFT:
            if (error) *error = "bottom-aligned chroma needs explicit reconstruction";
            return false;
        default:
            if (error) *error = "YUV DMA-BUF has invalid chroma location";
            return false;
    }
}

int dup_cloexec(int fd) {
    if (fd < 0) return -1;
    return static_cast<int>(fcntl(fd, F_DUPFD_CLOEXEC, 3));
}

// 检查某具体 DRM modifier 是否允许按指定 chroma_variant 做 YCbCr 转换采样。
// VkImage 以 VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT 创建时，特性位必须看
// VkDrmFormatModifierPropertiesEXT::drmFormatModifierTilingFeatures，而不能
// 只看 optimalTilingFeatures。
bool modifier_supports_conversion(VkPhysicalDevice physical, VkFormat format,
                                  uint64_t modifier, uint32_t planes,
                                  int variant) {
    if (variant < 0 || variant >= kYuvChromaVariantCount) return false;
    VkFormatFeatureFlags feat = 0;
    if (!kop::vkmanual::query_modifier_entry(physical, format, modifier, planes,
                                             &feat, nullptr)) {
        return false;
    }
    if (!(feat & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return false;
    auto site_ok = [feat](VkChromaLocation loc) {
        return loc == VK_CHROMA_LOCATION_COSITED_EVEN
                   ? (feat & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT) != 0
                   : (feat & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT) != 0;
    };
    if (!site_ok(kXChromaSites[variant]) || !site_ok(kYChromaSites[variant])) {
        return false;
    }
    // create_ycbcr 按 optimalTilingFeatures 是否同时具备 LINEAR 与
    // YCBCR_CONVERSION_LINEAR_FILTER 决定 chromaFilter 用 LINEAR 还是 NEAREST；
    // 这里用同一判定，并在选 LINEAR 时要求该 modifier 也允许 linear 采样。
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(physical, format, &fp);
    const VkFormatFeatureFlags linear_both =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT;
    const bool linear =
        (fp.optimalTilingFeatures & linear_both) == linear_both;
    if (linear && !(feat & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        return false;
    }
    return true;
}

}  // namespace

struct VulkanScene::Impl {
    VulkanScene* owner = nullptr;

    // 设备与命令
    vkutil::DeviceContext ctx{};
    Options options{};
    VkQueue queue = VK_NULL_HANDLE;

    // 管线
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    // Two formats times four chroma sites. Matrix/range/transfer remain
    // per-frame push constants; chroma siting is baked into Vulkan's immutable
    // sampler.
    VkSamplerYcbcrConversion ycbcr[kYuvFormatCount][kYuvChromaVariantCount]{};
    VkSampler ycbcr_sampler[kYuvFormatCount][kYuvChromaVariantCount]{};
    VkDescriptorSetLayout dsl_yuv[kYuvFormatCount][kYuvChromaVariantCount]{};
    // P010 手动双平面回退（不依赖 VkSamplerYcbcrConversion，适配 Mesa ANV P010
    // modifier 缺 MIDPOINT/COSITED 特性位的情形）：binding 0=Y（NEAREST），
    // binding 1=UV（LINEAR 或 NEAREST，由 modifier 能力决定，sampler 非 immutable）。
    VkDescriptorSetLayout dsl_yuv_manual = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout_yuv_manual = VK_NULL_HANDLE;
    VkPipeline pipeline_yuv_manual = VK_NULL_HANDLE;
    VkSampler manual_sampler_y = VK_NULL_HANDLE;
    VkSampler manual_sampler_uv_linear = VK_NULL_HANDLE;
    VkSampler manual_sampler_uv_nearest = VK_NULL_HANDLE;
    bool manual_yuv_logged = false;
    VkPipelineLayout
        pipeline_layout_yuv[kYuvFormatCount][kYuvChromaVariantCount]{};
    VkPipeline pipeline_yuv[kYuvFormatCount][kYuvChromaVariantCount]{};
    bool ycbcr_ok = false;
    bool hdr_sdr_warning_logged = false;
    VkFormat target_format = VK_FORMAT_B8G8R8A8_UNORM;
    bool ext_swapchain_colorspace = false;
    bool ext_hdr_metadata = false;
    bool surface_hdr_capable = false;
    bool hdr_output = false;
    PFN_vkSetHdrMetadataEXT set_hdr_metadata = nullptr;
    bool hdr_metadata_dirty = false;
    KopawColorMetadata hdr_content_color{};
    bool has_hdr_content_color = false;

    int output_color_primaries() const {
        switch (options.display.color_space) {
            case DisplayColorSpace::DCI_P3:
            case DisplayColorSpace::WGC:
            case DisplayColorSpace::DISPLAY_P3:
                return KOPAW_COLOR_PRIMARIES_P3;
            case DisplayColorSpace::REC2020:
            case DisplayColorSpace::ACES:
                return KOPAW_COLOR_PRIMARIES_BT2020;
            case DisplayColorSpace::SRGB:
            case DisplayColorSpace::REC709:
            case DisplayColorSpace::NTSC:
            default:
                return KOPAW_COLOR_PRIMARIES_BT709;
        }
    }

    int output_mode() const {
        return hdr_output ? kop::kColorOutHdr10 : kop::kColorOutSdr;
    }

    void update_hdr_metadata(const KopawColorMetadata& color) {
        if (!merge_frame_hdr_metadata(color, &hdr_content_color)) return;
        has_hdr_content_color = true;
        hdr_metadata_dirty = true;
    }

    void apply_hdr_metadata() {
        hdr_metadata_dirty = false;
        if (!hdr_output || !ext_hdr_metadata || !set_hdr_metadata ||
            swapchain == VK_NULL_HANDLE) {
            return;
        }
        const kop::Hdr10Metadata meta = kop::build_hdr10_metadata(
            has_hdr_content_color ? &hdr_content_color : nullptr,
            options.display.peak_nits);
        const VkHdrMetadataEXT metadata = kop::to_vk_hdr_metadata(meta);
        set_hdr_metadata(ctx.device, 1, &swapchain, &metadata);
    }

    VkDescriptorPool dpool = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;

    // 离屏/直出目标：双缓冲交替，均可导出 DMA-BUF
    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
        uint32_t stride = 0;
        uint64_t modifier = 0;
    };
    Target targets[2]{};
    uint32_t cur_target = 0;

    // 窗口呈现（可选）
    bool windowed = false;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D swap_extent{0, 0};
    std::vector<VkImage> swap_images;
    std::vector<VkImageView> swap_views;
    std::vector<VkFramebuffer> swap_fbs;
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    VkSemaphore present_sem = VK_NULL_HANDLE;
    uint32_t swap_index = 0;

    // 合成完成 fence（可导出 sync fd，供 explicit-sync release fence）
    VkFence composite_fence = VK_NULL_HANDLE;
    // 有未完成合成时为 true（导出 payload / 等待完成后复位）
    bool fence_in_flight_ = false;
    // fence 当前持有已完成的合成 payload（可安全导出 sync fd）。
    // vkGetFenceFdKHR 在 fence 未 signal 时会阻塞等待，故必须由
    // wait_composite_fence 成功后才置位，导出后清零。
    bool fence_signalled_ = false;
    uint64_t composite_count_ = 0;
    uint64_t composite_serial_ = 0;
    bool force_empty_composite_ = false;
    // 最近一次已完成合成的 release fence fd（拥有；take_release_fence dup）
    int last_release_fd = -1;

    // 场景窗口的待呈现帧（每窗口最多一帧 = 回压边界）
    struct Item {
        uint64_t window_id = 0;
        uint64_t session_id = 0;
        uint32_t frame_id = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        bool layout_done = false;  // UNDEFINED→GENERAL 已转换
        bool yuv = false;          // 两平面 YUV 导入（pipeline_yuv 绘制）
        bool yuv_manual = false;   // 手动双平面单平面视图路径（pipeline_yuv_manual）
        int32_t bits10 = 0;        // 1 = P010（10bit 量化）
        int32_t chroma_variant = 0;
        KopawColorMetadata color{};
        bool has_color_metadata = false;  // false = 色彩字段不可信，RGBA 路径直通
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;     // YUV: COLOR 或 PLANE_0
        VkImageView view_uv = VK_NULL_HANDLE;  // yuv_manual: PLANE_1
        VkDescriptorSet dset = VK_NULL_HANDLE;
    };
    std::map<uint64_t, Item> pending;
    std::vector<Item> presented;  // 已合成、待 GPU 完成/flip 后释放

    Stats stats{};

    void destroy_item_resources(Item* item) {
        if (item->dset != VK_NULL_HANDLE) {
            vkFreeDescriptorSets(ctx.device, dpool, 1, &item->dset);
            item->dset = VK_NULL_HANDLE;
        }
        if (item->view_uv != VK_NULL_HANDLE) {
            vkDestroyImageView(ctx.device, item->view_uv, nullptr);
            item->view_uv = VK_NULL_HANDLE;
        }
        if (item->view != VK_NULL_HANDLE) {
            vkDestroyImageView(ctx.device, item->view, nullptr);
            item->view = VK_NULL_HANDLE;
        }
        if (item->image != VK_NULL_HANDLE) {
            vkDestroyImage(ctx.device, item->image, nullptr);
            item->image = VK_NULL_HANDLE;
        }
        if (item->memory != VK_NULL_HANDLE) {
            vkFreeMemory(ctx.device, item->memory, nullptr);
            item->memory = VK_NULL_HANDLE;
        }
    }

    void release_item(Item* item) {
        if (!item) return;
        if (getenv("KOPMS_RELEASE_DEBUG")) {
            KOP_LOG_DEBUG("kopms-scene", "fire release frame=%u win=%llu",
                          item->frame_id,
                          static_cast<unsigned long long>(item->window_id));
        }
        if (owner && owner->release_fn_) {
            owner->release_fn_(item->window_id, item->session_id,
                               item->frame_id);
        }
        destroy_item_resources(item);
    }

    void fire_releases() {
        for (Item& item : presented) release_item(&item);
        presented.clear();
    }

    bool wait_composite_fence(std::string* error) {
        if (composite_fence == VK_NULL_HANDLE || !fence_in_flight_) return true;
        VkResult r = vkWaitForFences(ctx.device, 1, &composite_fence, VK_TRUE,
                                     static_cast<uint64_t>(options.fence_timeout_ms) *
                                         1000000ull);
        if (r == VK_TIMEOUT) {
            if (error) *error = "composite fence timeout";
            KOP_LOG_WARN(kTag, "合成 fence 等待超时（%d ms）", options.fence_timeout_ms);
            return false;
        }
        if (r != VK_SUCCESS) {
            vkfail(r, "vkWaitForFences(composite)", error);
            return false;
        }
        fence_in_flight_ = false;
        fence_signalled_ = true;  // payload 已就绪，可导出
        return true;
    }

    // 已 signal 的合成 fence 转移为 sync fd（fence 复位，下轮 submit 前会
    // 再 vkResetFences，语义不受影响）。
    void cache_release_fence() {
        if (last_release_fd >= 0) {
            ::close(last_release_fd);
            last_release_fd = -1;
        }
        if (composite_fence == VK_NULL_HANDLE || !fence_signalled_) return;
        // 初始"创建即 signal"的 payload 不代表任何合成，拒绝导出的驱动
        // 会得到 -1；因此只在真实合成完成过后导出。
        VkFenceGetFdInfoKHR info{};
        info.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR;
        info.fence = composite_fence;
        info.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        int fd = -1;
        if (ctx.get_fence_fd && ctx.get_fence_fd(ctx.device, &info, &fd) == VK_SUCCESS &&
            fd >= 0) {
            last_release_fd = fd;
            fence_in_flight_ = false;  // payload 已转移，fence 复位
            fence_signalled_ = false;
        }
    }

    bool create_render_pass(VkFormat format, std::string* error) {
        VkAttachmentDescription color{};
        color.format = format;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_GENERAL;  // 便于 DMA-BUF 再导出/复用
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkSubpassDependency dep{};
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        VkRenderPassCreateInfo rp{};
        rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rp.attachmentCount = 1;
        rp.pAttachments = &color;
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        rp.dependencyCount = 1;
        rp.pDependencies = &dep;
        return vkfail(vkCreateRenderPass(ctx.device, &rp, nullptr, &render_pass),
                      "vkCreateRenderPass", error);
    }

    // NV12/P010 use RGB_IDENTITY conversions: fixed function extracts and
    // reconstructs chroma, but performs no YCbCr->RGB math, so the sampled
    // value is the format's raw channel order (Cr, Y, Cb); nv12.frag remaps
    // that and applies the explicit range/matrix. The four supported sites
    // need separate immutable samplers.
    bool create_ycbcr(std::string* error) {
        // VUID-vkCreateSamplerYcbcrConversion-ycbcr-00907：必须先启用
        // samplerYcbcrConversion feature（vk_util 在支持时已开启）。未启用时
        // 仍可走 P010 手动双平面路径。
        if (!ctx.sampler_ycbcr_conversion) return false;
        const VkFormat fmts[kYuvFormatCount] = {
            VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16,
        };
        const VkChromaLocation* x_sites = kXChromaSites;
        const VkChromaLocation* y_sites = kYChromaSites;
        bool available = false;
        for (int i = 0; i < kYuvFormatCount; ++i) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(ctx.physical, fmts[i], &fp);
            if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0) {
                KOP_LOG_INFO(kTag, "格式 0x%x 不支持 YCbCr 转换采样，YUV 导入禁用",
                             static_cast<unsigned>(fmts[i]));
                continue;
            }
            const bool linear =
                (fp.optimalTilingFeatures &
                 (VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT)) ==
                (VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                 VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT);
            for (int variant = 0; variant < kYuvChromaVariantCount; ++variant) {
                VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
                if (x_sites[variant] == VK_CHROMA_LOCATION_MIDPOINT ||
                    y_sites[variant] == VK_CHROMA_LOCATION_MIDPOINT) {
                    need |= VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT;
                }
                if (x_sites[variant] == VK_CHROMA_LOCATION_COSITED_EVEN ||
                    y_sites[variant] == VK_CHROMA_LOCATION_COSITED_EVEN) {
                    need |= VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
                }
                if ((fp.optimalTilingFeatures & need) != need) continue;

                VkSamplerYcbcrConversionCreateInfo yci{};
                yci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
                yci.format = fmts[i];
                yci.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
                yci.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
                yci.components = {VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY};
                yci.xChromaOffset = x_sites[variant];
                yci.yChromaOffset = y_sites[variant];
                yci.chromaFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                yci.forceExplicitReconstruction = VK_FALSE;
                if (vkfail(vkCreateSamplerYcbcrConversion(ctx.device, &yci, nullptr,
                                                          &ycbcr[i][variant]),
                           "vkCreateSamplerYcbcrConversion", error)) {
                    return false;
                }
                VkSamplerYcbcrConversionInfo conv_info{};
                conv_info.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
                conv_info.conversion = ycbcr[i][variant];
                VkSamplerCreateInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                si.pNext = &conv_info;
                si.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                si.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                if (vkfail(vkCreateSampler(ctx.device, &si, nullptr,
                                           &ycbcr_sampler[i][variant]),
                           "vkCreateSampler(ycbcr)", error)) {
                    return false;
                }
                VkDescriptorSetLayoutBinding bind{};
                bind.binding = 0;
                bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bind.descriptorCount = 1;
                bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                bind.pImmutableSamplers = &ycbcr_sampler[i][variant];
                VkDescriptorSetLayoutCreateInfo dli{};
                dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                dli.bindingCount = 1;
                dli.pBindings = &bind;
                if (vkfail(vkCreateDescriptorSetLayout(ctx.device, &dli, nullptr,
                                                       &dsl_yuv[i][variant]),
                           "vkCreateDescriptorSetLayout(yuv)", error)) {
                    return false;
                }
                available = true;
            }
        }
        return available;
    }

    // 从片段着色器 + 描述符布局装配管线（共享顶点着色器与固定功能状态）。
    // push_bytes>0 时在管线布局上声明片段 stage 的 push constant 区。
    bool build_pipeline(VkShaderModule vs, VkShaderModule fs,
                        VkDescriptorSetLayout layout, uint32_t push_bytes,
                        VkPipelineLayout* out_layout, VkPipeline* out_pipeline,
                        std::string* error) {
        VkPushConstantRange pc{};
        if (push_bytes > 0) {
            pc.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            pc.offset = 0;
            pc.size = push_bytes;
        }
        VkPipelineLayoutCreateInfo pli{};
        pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &layout;
        pli.pushConstantRangeCount = push_bytes > 0 ? 1u : 0u;
        pli.pPushConstantRanges = push_bytes > 0 ? &pc : nullptr;
        if (vkfail(vkCreatePipelineLayout(ctx.device, &pli, nullptr, out_layout),
                   "vkCreatePipelineLayout", error)) {
            return false;
        }

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs;
        stages[1].pName = "main";

        VkPipelineInputAssemblyStateCreateInfo ia{};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        VkPipelineViewportStateCreateInfo vp{};
        vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{};
        rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{};
        ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState att{};
        att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{};
        cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        cb.attachmentCount = 1;
        cb.pAttachments = &att;
        VkDynamicState dyn_states[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                       VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{};
        dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dyn.dynamicStateCount = 2;
        dyn.pDynamicStates = dyn_states;

        VkGraphicsPipelineCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pi.stageCount = 2;
        pi.pStages = stages;
        pi.pInputAssemblyState = &ia;
        pi.pViewportState = &vp;
        pi.pRasterizationState = &rs;
        pi.pMultisampleState = &ms;
        pi.pColorBlendState = &cb;
        pi.pDynamicState = &dyn;
        pi.layout = *out_layout;
        pi.renderPass = render_pass;
        return !vkfail(vkCreateGraphicsPipelines(ctx.device, VK_NULL_HANDLE, 1, &pi,
                                                 nullptr, out_pipeline),
                       "vkCreateGraphicsPipelines", error);
    }

    // 与输出像素格式无关的共享描述符布局、immutable 采样器与 YCbCr 转换。
    // 只创建一次：即使输出 target_format/render_pass/pipeline 重建，已有
    // Item 的 VkDescriptorSet 仍然与新 pipeline_layout 完全兼容。
    bool create_descriptor_layouts(std::string* error) {
        VkSamplerCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        si.magFilter = VK_FILTER_LINEAR;
        si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkfail(vkCreateSampler(ctx.device, &si, nullptr, &sampler),
                   "vkCreateSampler", error)) {
            return true;  // 本函数与 create_pipeline 同惯例：true = 失败
        }
        VkDescriptorSetLayoutBinding bind{};
        bind.binding = 0;
        bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bind.descriptorCount = 1;
        bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dli{};
        dli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dli.bindingCount = 1;
        dli.pBindings = &bind;
        if (vkfail(vkCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &dsl),
                   "vkCreateDescriptorSetLayout", error)) {
            return true;
        }
        // 手动双平面回退：非 immutable 双采样器 + 双绑定 DSL（只建一次，
        // switch_to_sdr / 交换链重建只重建 pipeline，不重建这些布局与采样器）。
        VkSamplerCreateInfo msi{};
        msi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        msi.magFilter = msi.minFilter = VK_FILTER_NEAREST;
        msi.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        msi.addressModeU = msi.addressModeV = msi.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkfail(vkCreateSampler(ctx.device, &msi, nullptr, &manual_sampler_y),
                   "vkCreateSampler(manual_y)", error)) {
            return true;
        }
        if (vkfail(vkCreateSampler(ctx.device, &msi, nullptr,
                                   &manual_sampler_uv_nearest),
                   "vkCreateSampler(manual_uv_nearest)", error)) {
            return true;
        }
        msi.magFilter = msi.minFilter = VK_FILTER_LINEAR;
        if (vkfail(vkCreateSampler(ctx.device, &msi, nullptr,
                                   &manual_sampler_uv_linear),
                   "vkCreateSampler(manual_uv_linear)", error)) {
            return true;
        }
        VkDescriptorSetLayoutBinding mbind[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            mbind[i].binding = i;
            mbind[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            mbind[i].descriptorCount = 1;
            mbind[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo mdli{};
        mdli.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        mdli.bindingCount = 2;
        mdli.pBindings = mbind;
        if (vkfail(vkCreateDescriptorSetLayout(ctx.device, &mdli, nullptr,
                                               &dsl_yuv_manual),
                   "vkCreateDescriptorSetLayout(yuv_manual)", error)) {
            return true;
        }
        // 两平面 YUV：per-format ycbcr 转换（RGB_IDENTITY）+ immutable 采样器
        ycbcr_ok = create_ycbcr(error);
        return false;
    }

    bool create_pipeline(std::string* error) {
        // 惯例：true = 失败（与 init 中 if (create_*(error)) return true 一致）。
        VkShaderModuleCreateInfo smci{};
        smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smci.codeSize = kopaw_vert_spv_len;
        smci.pCode = reinterpret_cast<const uint32_t*>(kopaw_vert_spv);
        VkShaderModule vs = VK_NULL_HANDLE;
        VkShaderModule fs = VK_NULL_HANDLE;
        VkShaderModule fs_yuv = VK_NULL_HANDLE;
        if (vkfail(vkCreateShaderModule(ctx.device, &smci, nullptr, &vs),
                   "vkCreateShaderModule(vs)", error)) {
            return true;
        }
        smci.codeSize = kopaw_frag_spv_len;
        smci.pCode = reinterpret_cast<const uint32_t*>(kopaw_frag_spv);
        if (vkfail(vkCreateShaderModule(ctx.device, &smci, nullptr, &fs),
                   "vkCreateShaderModule(fs)", error)) {
            vkDestroyShaderModule(ctx.device, vs, nullptr);
            return true;
        }
        smci.codeSize = kopaw_frag_nv12_spv_len;
        smci.pCode = reinterpret_cast<const uint32_t*>(kopaw_frag_nv12_spv);
        if (vkfail(vkCreateShaderModule(ctx.device, &smci, nullptr, &fs_yuv),
                   "vkCreateShaderModule(fs_yuv)", error)) {
            vkDestroyShaderModule(ctx.device, vs, nullptr);
            vkDestroyShaderModule(ctx.device, fs, nullptr);
            return true;
        }
        const bool ok_rgba = build_pipeline(vs, fs, dsl, sizeof(kop::ColorPushConstants),
                                            &pipeline_layout, &pipeline, error);
        bool ok_yuv = ok_rgba;
        for (int i = 0; ok_yuv && ycbcr_ok && i < kYuvFormatCount; ++i) {
            for (int variant = 0;
                 ok_yuv && variant < kYuvChromaVariantCount; ++variant) {
                if (dsl_yuv[i][variant] == VK_NULL_HANDLE) continue;
                ok_yuv = build_pipeline(vs, fs_yuv, dsl_yuv[i][variant],
                                        sizeof(kop::ColorPushConstants),
                                        &pipeline_layout_yuv[i][variant],
                                        &pipeline_yuv[i][variant], error);
            }
        }
        bool ok_manual = ok_rgba;
        if (dsl_yuv_manual != VK_NULL_HANDLE) {
            VkShaderModule fs_manual = VK_NULL_HANDLE;
            VkShaderModuleCreateInfo mci{};
            mci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            mci.codeSize = kopaw_frag_yuv_manual_spv_len;
            mci.pCode =
                reinterpret_cast<const uint32_t*>(kopaw_frag_yuv_manual_spv);
            if (vkfail(vkCreateShaderModule(ctx.device, &mci, nullptr, &fs_manual),
                       "vkCreateShaderModule(fs_yuv_manual)", error)) {
                vkDestroyShaderModule(ctx.device, vs, nullptr);
                vkDestroyShaderModule(ctx.device, fs, nullptr);
                vkDestroyShaderModule(ctx.device, fs_yuv, nullptr);
                return true;
            }
            ok_manual = build_pipeline(
                vs, fs_manual, dsl_yuv_manual,
                sizeof(kop::YuvManualPushConstants), &pipeline_layout_yuv_manual,
                &pipeline_yuv_manual, error);
            vkDestroyShaderModule(ctx.device, fs_manual, nullptr);
        }
        vkDestroyShaderModule(ctx.device, vs, nullptr);
        vkDestroyShaderModule(ctx.device, fs, nullptr);
        vkDestroyShaderModule(ctx.device, fs_yuv, nullptr);
        return !(ok_rgba && ok_yuv && ok_manual);  // 惯例：true = 失败
    }

    bool create_target(Target& t, std::string* error) {
        VkImageCreateInfo ii{};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = target_format;
        ii.extent = {options.width, options.height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = ctx.ext_drm_modifier
                        ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT
                        : VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkExternalMemoryImageCreateInfo external{};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageDrmFormatModifierListCreateInfoEXT modifier_list{};
        const uint64_t linear = 0;  // DRM_FORMAT_MOD_LINEAR
        if (ctx.ext_drm_modifier) {
            modifier_list.sType =
                VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
            modifier_list.drmFormatModifierCount = 1;
            modifier_list.pDrmFormatModifiers = &linear;
            external.pNext = &modifier_list;
            ii.pNext = &external;
        } else {
            ii.pNext = &external;
        }
        if (vkfail(vkCreateImage(ctx.device, &ii, nullptr, &t.image),
                   "vkCreateImage(target)", error)) {
            return true;
        }
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(ctx.device, t.image, &req);
        VkExportMemoryAllocateInfo export_mem{};
        export_mem.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        export_mem.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryDedicatedAllocateInfo dedicated{};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.image = t.image;
        export_mem.pNext = &dedicated;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.pNext = &export_mem;
        ai.memoryTypeIndex = vkutil::find_memory_type(
            ctx.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            error);
        if (ai.memoryTypeIndex == UINT32_MAX) return true;
        if (vkfail(vkAllocateMemory(ctx.device, &ai, nullptr, &t.memory),
                   "vkAllocateMemory(target)", error)) {
            return true;
        }
        if (vkfail(vkBindImageMemory(ctx.device, t.image, t.memory, 0),
                   "vkBindImageMemory(target)", error)) {
            return true;
        }
        VkImageSubresource sub{ctx.ext_drm_modifier
                                    ? VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT
                                    : VK_IMAGE_ASPECT_COLOR_BIT,
                               0, 0};
        VkSubresourceLayout layout_res{};
        vkGetImageSubresourceLayout(ctx.device, t.image, &sub, &layout_res);
        if (layout_res.rowPitch == 0 && ctx.ext_drm_modifier) {
            sub.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            vkGetImageSubresourceLayout(ctx.device, t.image, &sub, &layout_res);
        }
        t.stride = static_cast<uint32_t>(layout_res.rowPitch);
        t.modifier = ctx.ext_drm_modifier ? 0 : kDrmFormatModInvalid;
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = t.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = target_format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkfail(vkCreateImageView(ctx.device, &vi, nullptr, &t.view),
                   "vkCreateImageView(target)", error)) {
            return true;
        }
        VkFramebufferCreateInfo fbi{};
        fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbi.renderPass = render_pass;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &t.view;
        fbi.width = options.width;
        fbi.height = options.height;
        fbi.layers = 1;
        return vkfail(vkCreateFramebuffer(ctx.device, &fbi, nullptr, &t.fb),
                      "vkCreateFramebuffer(target)", error);
    }

    void destroy_target(Target& t) {
        if (t.fb) vkDestroyFramebuffer(ctx.device, t.fb, nullptr);
        if (t.view) vkDestroyImageView(ctx.device, t.view, nullptr);
        if (t.image) vkDestroyImage(ctx.device, t.image, nullptr);
        if (t.memory) vkFreeMemory(ctx.device, t.memory, nullptr);
        t = {};
    }

    void destroy_output_pipelines() {
        if (pipeline) vkDestroyPipeline(ctx.device, pipeline, nullptr);
        pipeline = VK_NULL_HANDLE;
        for (int i = 0; i < kYuvFormatCount; ++i) {
            for (int variant = 0; variant < kYuvChromaVariantCount; ++variant) {
                if (pipeline_yuv[i][variant]) {
                    vkDestroyPipeline(ctx.device, pipeline_yuv[i][variant], nullptr);
                    pipeline_yuv[i][variant] = VK_NULL_HANDLE;
                }
                if (pipeline_layout_yuv[i][variant]) {
                    vkDestroyPipelineLayout(
                        ctx.device, pipeline_layout_yuv[i][variant], nullptr);
                    pipeline_layout_yuv[i][variant] = VK_NULL_HANDLE;
                }
            }
        }
        if (pipeline_yuv_manual) {
            vkDestroyPipeline(ctx.device, pipeline_yuv_manual, nullptr);
            pipeline_yuv_manual = VK_NULL_HANDLE;
        }
        if (pipeline_layout_yuv_manual) {
            vkDestroyPipelineLayout(ctx.device, pipeline_layout_yuv_manual, nullptr);
            pipeline_layout_yuv_manual = VK_NULL_HANDLE;
        }
        if (pipeline_layout) {
            vkDestroyPipelineLayout(ctx.device, pipeline_layout, nullptr);
            pipeline_layout = VK_NULL_HANDLE;
        }
    }

    // 原地 HDR10 → SDR 降级：只销毁与输出像素格式绑定的目标、render pass 和
    // pipeline/layout；保留 dsl/dsl_yuv/dsl_yuv_manual 与 pending/presented Item
    // （它们的 descriptor 只引用输入图像与场景级 sampler，不依赖输出格式），
    // 不触碰帧释放回调状态。
    bool switch_to_sdr(std::string* error) {
        if (windowed || !hdr_output) {
            if (error) *error = "当前场景不是 HDR10 直出模式";
            return false;
        }
        vkDeviceWaitIdle(ctx.device);
        for (Target& t : targets) destroy_target(t);
        destroy_output_pipelines();
        if (render_pass) vkDestroyRenderPass(ctx.device, render_pass, nullptr);
        render_pass = VK_NULL_HANDLE;

        target_format = VK_FORMAT_B8G8R8A8_UNORM;
        hdr_output = false;
        if (create_render_pass(target_format, error) || create_pipeline(error) ||
            create_target(targets[0], error) ||
            create_target(targets[1], error)) {
            return false;
        }
        fence_in_flight_ = false;
        fence_signalled_ = false;
        hdr_content_color = {};
        has_hdr_content_color = false;
        hdr_metadata_dirty = false;
        KOP_LOG_WARN(kTag, "HDR10 直出不可用，已原地切换为 SDR（B8G8R8A8）合成目标");
        return true;
    }

#ifdef KOPMS_SCENE_WINDOW
    bool create_swapchain(std::string* error) {
        VkSurfaceCapabilitiesKHR caps{};
        if (vkfail(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx.physical, surface,
                                                             &caps),
                   "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", error)) {
            return true;
        }
        uint32_t n_fmt = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical, surface, &n_fmt, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(n_fmt);
        vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical, surface, &n_fmt,
                                             formats.data());
        surface_hdr_capable = false;
        for (const auto& f : formats) {
            if (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                surface_hdr_capable = true;
                break;
            }
        }
        hdr_output = ext_swapchain_colorspace && surface_hdr_capable &&
                     (options.display.hdr == HdrMode::HDR10 ||
                      options.display.hdr == HdrMode::Auto);
        swap_format = VK_FORMAT_B8G8R8A8_UNORM;
        VkColorSpaceKHR swap_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        if (hdr_output) {
            swap_format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            swap_color_space = VK_COLOR_SPACE_HDR10_ST2084_EXT;
        } else {
            for (const auto& f : formats) {
                if ((f.format == VK_FORMAT_B8G8R8A8_UNORM ||
                     f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
                    f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    swap_format = f.format;
                    break;
                }
            }
        }
        swap_extent = caps.currentExtent;
        if (swap_extent.width == UINT32_MAX) {
            swap_extent = {options.width, options.height};
        }
        uint32_t image_count = caps.minImageCount + 1;
        if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
            image_count = caps.maxImageCount;
        }
        VkSwapchainCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = surface;
        sci.minImageCount = image_count;
        sci.imageFormat = swap_format;
        sci.imageColorSpace = hdr_output ? VK_COLOR_SPACE_HDR10_ST2084_EXT
                                          : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        sci.imageExtent = swap_extent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        sci.clipped = VK_TRUE;
        VkResult swap_result = vkCreateSwapchainKHR(ctx.device, &sci, nullptr, &swapchain);
        if (swap_result != VK_SUCCESS && hdr_output) {
            KOP_LOG_WARN(kTag, "HDR10 swapchain 创建失败，回退 SDR");
            hdr_output = false;
            swap_format = VK_FORMAT_B8G8R8A8_UNORM;
            sci.imageFormat = swap_format;
            sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
            swap_result = vkCreateSwapchainKHR(ctx.device, &sci, nullptr, &swapchain);
        }
        if (swap_result != VK_SUCCESS) {
            vkfail(swap_result, "vkCreateSwapchainKHR", error);
            return true;
        }
        uint32_t n = 0;
        vkGetSwapchainImagesKHR(ctx.device, swapchain, &n, nullptr);
        swap_images.resize(n);
        vkGetSwapchainImagesKHR(ctx.device, swapchain, &n, swap_images.data());
        swap_views.resize(n);
        swap_fbs.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            VkImageViewCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            vi.image = swap_images[i];
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = swap_format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            if (vkfail(vkCreateImageView(ctx.device, &vi, nullptr, &swap_views[i]),
                       "vkCreateImageView(swap)", error)) {
                return true;
            }
            VkFramebufferCreateInfo fbi{};
            fbi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
            fbi.renderPass = render_pass;
            fbi.attachmentCount = 1;
            fbi.pAttachments = &swap_views[i];
            fbi.width = swap_extent.width;
            fbi.height = swap_extent.height;
            fbi.layers = 1;
            if (vkfail(vkCreateFramebuffer(ctx.device, &fbi, nullptr, &swap_fbs[i]),
                       "vkCreateFramebuffer(swap)", error)) {
                return true;
            }
        }
        VkSemaphoreCreateInfo sem{};
        sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkfail(vkCreateSemaphore(ctx.device, &sem, nullptr, &acquire_sem),
                   "vkCreateSemaphore(acquire)", error) ||
            vkfail(vkCreateSemaphore(ctx.device, &sem, nullptr, &present_sem),
                   "vkCreateSemaphore(present)", error)) {
            return true;
        }
        // 每次 HDR 交换链（重）建后都提交元数据：已有累积内容时沿用，
        // 尚未收到带 HDR 元数据的帧时提交 Rec.2020/D65 + peak_nits 默认值。
        apply_hdr_metadata();
        return false;
    }

    void destroy_swapchain() {
        for (auto fb : swap_fbs) vkDestroyFramebuffer(ctx.device, fb, nullptr);
        for (auto v : swap_views) vkDestroyImageView(ctx.device, v, nullptr);
        swap_fbs.clear();
        swap_views.clear();
        if (swapchain != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(ctx.device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
        swap_images.clear();
        if (acquire_sem != VK_NULL_HANDLE) {
            vkDestroySemaphore(ctx.device, acquire_sem, nullptr);
            acquire_sem = VK_NULL_HANDLE;
        }
        if (present_sem != VK_NULL_HANDLE) {
            vkDestroySemaphore(ctx.device, present_sem, nullptr);
            present_sem = VK_NULL_HANDLE;
        }
    }
#endif
};

VulkanScene::VulkanScene() = default;

VulkanScene::~VulkanScene() { shutdown(); }

bool VulkanScene::init(const Options& options, GLFWwindow* window, std::string* error) {
    if (inited_) return true;
    if (!impl_) impl_ = std::make_unique<Impl>();
    Impl& s = *impl_;
    s.owner = this;
    s.options = options;
    s.windowed = options.windowed;
    if (!validate_display_config(s.options.display, error)) return true;
    s.options.width = s.options.display.width;
    s.options.height = s.options.display.height;
    KOP_LOG_INFO(kTag, "display config %ux%u scale=%.2f colorspace=%s hdr=%s",
                 s.options.width, s.options.height, s.options.display.scale,
                 display_color_space_name(s.options.display.color_space),
                 hdr_mode_name(s.options.display.hdr));

    std::vector<const char*> instance_exts;
    std::vector<const char*> device_exts;
    std::vector<const char*> optional_device_exts;
    std::vector<const char*> enabled_optional_exts;
#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        if (!window) {
            if (error) *error = "windowed 场景需要 GLFW 窗口";
            return true;
        }
        uint32_t n = 0;
        const char** exts = glfwGetRequiredInstanceExtensions(&n);
        if (!exts) {
            if (error) *error = "GLFW 不支持 Vulkan surface";
            return true;
        }
        instance_exts.assign(exts, exts + n);
        device_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        uint32_t instance_extension_count = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &instance_extension_count,
                                               nullptr);
        std::vector<VkExtensionProperties> instance_extensions(
            instance_extension_count);
        vkEnumerateInstanceExtensionProperties(nullptr, &instance_extension_count,
                                               instance_extensions.data());
        for (const auto& ext : instance_extensions) {
            if (std::strcmp(ext.extensionName,
                            VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0) {
                instance_exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
                s.ext_swapchain_colorspace = true;
                break;
            }
        }
        optional_device_exts.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    }
#else
    (void)window;
    if (s.windowed) {
        if (error) *error = "场景窗口呈现未编译（KOPMS_SCENE_WINDOW=0）";
        return true;
    }
#endif

    if (!vkutil::create_instance(instance_exts, &s.ctx.instance, error)) return true;
    // P2：NV12 解码帧直通需要 DRM modifier 导入；设备不支持时降级重试
    // （仅 LINEAR modifier 可导入，KOPAW 直通帧将按格式拒收并回退）。
    std::vector<const char*> full_exts = device_exts;
    full_exts.push_back(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
    const char* preferred_device = std::getenv("KOPMS_VULKAN_DEVICE_NAME");
    const std::string preferred_name = preferred_device ? preferred_device : "";
    if (!preferred_name.empty()) {
        KOP_LOG_INFO(kTag, "Vulkan GPU preference=%s", preferred_name.c_str());
    }
    if (!vkutil::pick_and_create_device(full_exts, optional_device_exts,
                                        &enabled_optional_exts, &s.ctx, error,
                                        preferred_name,
                                        options.preferred_vendor_id,
                                        options.preferred_device_id)) {
        KOP_LOG_WARN(kTag, "DRM modifier 导入不可用，降级无 modifier 设备（%s）",
                     error ? error->c_str() : "");
        enabled_optional_exts.clear();
        if (!vkutil::pick_and_create_device(device_exts, optional_device_exts,
                                            &enabled_optional_exts, &s.ctx, error,
                                            preferred_name,
                                            options.preferred_vendor_id,
                                            options.preferred_device_id)) return true;
    }
    s.ext_hdr_metadata = std::find(
        enabled_optional_exts.begin(), enabled_optional_exts.end(),
        VK_EXT_HDR_METADATA_EXTENSION_NAME) != enabled_optional_exts.end();
    s.set_hdr_metadata = s.ext_hdr_metadata
                             ? reinterpret_cast<PFN_vkSetHdrMetadataEXT>(
                                   vkGetDeviceProcAddr(
                                       s.ctx.device, "vkSetHdrMetadataEXT"))
                             : nullptr;
    s.queue = s.ctx.graphics_queue;

#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        const VkResult surface_result =
            glfwCreateWindowSurface(s.ctx.instance, window, nullptr, &s.surface);
        if (vkfail(surface_result, "glfwCreateWindowSurface", error)) return true;
        VkBool32 present_ok = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(s.ctx.physical, s.ctx.graphics_family,
                                             s.surface, &present_ok);
        if (!present_ok) {
            if (error) *error = "图形队列不支持该窗口 surface 的呈现";
            return true;
        }
    }
#endif

    s.target_format = VK_FORMAT_B8G8R8A8_UNORM;
    s.hdr_output = false;
    if (!s.windowed && direct_mode_ && options.display.hdr == HdrMode::HDR10) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(
            s.ctx.physical, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &fp);
        if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0) {
            s.target_format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            s.hdr_output = true;
            KOP_LOG_INFO(kTag,
                         "DRM 直出使用 HDR10/PQ 10-bit 合成目标（A2B10G10R10）");
        } else {
            KOP_LOG_WARN(kTag,
                         "Vulkan 设备不支持 A2B10G10R10 颜色附件，直出回退 SDR");
        }
    }
    if (s.create_descriptor_layouts(error)) return true;
    if (s.create_render_pass(s.target_format, error)) return true;
    if (s.create_pipeline(error)) return true;

    VkCommandPoolCreateInfo pool{};
    pool.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = s.ctx.graphics_family;
    if (vkfail(vkCreateCommandPool(s.ctx.device, &pool, nullptr, &s.cmd_pool),
               "vkCreateCommandPool(scene)", error)) {
        return true;
    }
    VkCommandBufferAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    alloc.commandPool = s.cmd_pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = 1;
    if (vkfail(vkAllocateCommandBuffers(s.ctx.device, &alloc, &s.cmd),
               "vkAllocateCommandBuffers(scene)", error)) {
        return true;
    }

    VkDescriptorPoolSize ps{};
    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    // 单平面 RGBA 与转换 YUV 集合为 1 绑定，手动双平面为 2 绑定
    //（maxSets=64，手动路径最坏 64*2=128，256 留有裕量）
    ps.descriptorCount = 256;
    VkDescriptorPoolCreateInfo dpi{};
    dpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpi.maxSets = 64;
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (vkfail(vkCreateDescriptorPool(s.ctx.device, &dpi, nullptr, &s.dpool),
               "vkCreateDescriptorPool(scene)", error)) {
        return true;
    }

    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;  // 首轮 render 无需等待
    VkExportFenceCreateInfo efi{};
    efi.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO;
    efi.handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
    fci.pNext = &efi;
    if (vkfail(vkCreateFence(s.ctx.device, &fci, nullptr, &s.composite_fence),
               "vkCreateFence(composite)", error)) {
        return true;
    }

#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        if (s.create_swapchain(error)) return true;
        if (s.swap_format != s.target_format) {
            // 交换链格式与初始 render pass 不兼容：重建 render pass + 管线
            s.target_format = s.swap_format;
            s.destroy_output_pipelines();
            vkDestroyRenderPass(s.ctx.device, s.render_pass, nullptr);
            s.render_pass = VK_NULL_HANDLE;
            if (s.create_render_pass(s.swap_format, error)) return true;
            if (s.create_pipeline(error)) return true;
        }
    } else
#endif
    {
        if (s.create_target(s.targets[0], error)) return true;
        if (s.create_target(s.targets[1], error)) return true;
    }

    inited_ = true;
    KOP_LOG_INFO(kTag, "Vulkan 场景就绪（%s %ux%u device=%s）",
                 s.windowed ? "windowed" : "offscreen", options.width, options.height,
                 s.ctx.device_name.c_str());
    return false;
}

void VulkanScene::shutdown() {
    if (!impl_) {
        inited_ = false;
        return;
    }
    Impl& s = *impl_;
    if (s.ctx.device != VK_NULL_HANDLE) vkDeviceWaitIdle(s.ctx.device);
    for (auto& item : s.pending) s.destroy_item_resources(&item.second);
    s.pending.clear();
    s.fire_releases();
#ifdef KOPMS_SCENE_WINDOW
    s.destroy_swapchain();
    if (s.surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(s.ctx.instance, s.surface, nullptr);
        s.surface = VK_NULL_HANDLE;
    }
#endif
    for (Impl::Target& t : s.targets) {
        if (t.fb) vkDestroyFramebuffer(s.ctx.device, t.fb, nullptr);
        if (t.view) vkDestroyImageView(s.ctx.device, t.view, nullptr);
        if (t.image) vkDestroyImage(s.ctx.device, t.image, nullptr);
        if (t.memory) vkFreeMemory(s.ctx.device, t.memory, nullptr);
        t = {};
    }
    if (s.last_release_fd >= 0) ::close(s.last_release_fd);
    s.last_release_fd = -1;
    if (s.composite_fence) vkDestroyFence(s.ctx.device, s.composite_fence, nullptr);
    if (s.dpool) vkDestroyDescriptorPool(s.ctx.device, s.dpool, nullptr);
    s.destroy_output_pipelines();
    if (s.dsl_yuv_manual)
        vkDestroyDescriptorSetLayout(s.ctx.device, s.dsl_yuv_manual, nullptr);
    if (s.manual_sampler_y)
        vkDestroySampler(s.ctx.device, s.manual_sampler_y, nullptr);
    if (s.manual_sampler_uv_linear)
        vkDestroySampler(s.ctx.device, s.manual_sampler_uv_linear, nullptr);
    if (s.manual_sampler_uv_nearest)
        vkDestroySampler(s.ctx.device, s.manual_sampler_uv_nearest, nullptr);
    s.pipeline_yuv_manual = VK_NULL_HANDLE;
    s.pipeline_layout_yuv_manual = VK_NULL_HANDLE;
    s.dsl_yuv_manual = VK_NULL_HANDLE;
    s.manual_sampler_y = s.manual_sampler_uv_linear =
        s.manual_sampler_uv_nearest = VK_NULL_HANDLE;
    for (int i = 0; i < kYuvFormatCount; ++i) {
        for (int variant = 0; variant < kYuvChromaVariantCount; ++variant) {
            if (s.dsl_yuv[i][variant]) {
                vkDestroyDescriptorSetLayout(s.ctx.device, s.dsl_yuv[i][variant], nullptr);
            }
            if (s.ycbcr_sampler[i][variant]) {
                vkDestroySampler(s.ctx.device, s.ycbcr_sampler[i][variant], nullptr);
            }
            if (s.ycbcr[i][variant]) {
                vkDestroySamplerYcbcrConversion(s.ctx.device, s.ycbcr[i][variant], nullptr);
            }
            s.dsl_yuv[i][variant] = VK_NULL_HANDLE;
            s.ycbcr_sampler[i][variant] = VK_NULL_HANDLE;
            s.ycbcr[i][variant] = VK_NULL_HANDLE;
        }
    }
    if (s.dsl) vkDestroyDescriptorSetLayout(s.ctx.device, s.dsl, nullptr);
    if (s.sampler) vkDestroySampler(s.ctx.device, s.sampler, nullptr);
    if (s.render_pass) vkDestroyRenderPass(s.ctx.device, s.render_pass, nullptr);
    if (s.cmd_pool) vkDestroyCommandPool(s.ctx.device, s.cmd_pool, nullptr);
    s.composite_fence = VK_NULL_HANDLE;
    s.dpool = VK_NULL_HANDLE;
    s.dsl = VK_NULL_HANDLE;
    s.sampler = VK_NULL_HANDLE;
    s.render_pass = VK_NULL_HANDLE;
    s.cmd_pool = VK_NULL_HANDLE;
    vkutil::destroy(&s.ctx);
    inited_ = false;
}

bool VulkanScene::submit(uint64_t window_id, const ImportRequest& request,
                         std::string* error) {
    if (!inited_ || !impl_) {
        if (error) *error = "scene 未初始化";
        return false;
    }
    Impl& s = *impl_;
    if (s.pending.find(window_id) != s.pending.end()) {
        // 回压：该窗口上一帧仍在合成/呈现管线中。
        if (error) *error = "窗口上一帧仍在飞（回压拒收）";
        ++s.stats.rejected_frames;
        return false;
    }
    if (request.plane_count == 0 || request.plane_count > KOPAW_MAX_DMABUF_PLANES ||
        !request.plane_fds || request.width == 0 || request.height == 0) {
        if (error) *error = "import request 无效";
        ++s.stats.rejected_frames;
        return false;
    }
    VkFormat format = VK_FORMAT_UNDEFINED;
    if (!drm_format_to_vk(request.format, &format)) {
        if (error) *error = "不支持的 DRM 像素格式";
        ++s.stats.rejected_frames;
        return false;
    }
    const bool is_yuv = format_is_multiplane(request.format);
    int32_t chroma_variant = 0;
    if (is_yuv &&
        !describe_yuv_color(request.color, request.has_color_metadata,
                            &chroma_variant, error)) {
        ++s.stats.rejected_frames;
        return false;
    }
    // Vulkan 单一 VkImage 只能对应一份外部内存：多平面帧必须共享同一 fd。
    for (uint32_t i = 1; i < request.plane_count; ++i) {
        if (!same_dmabuf_object(request.plane_fds[i], request.plane_fds[0])) {
            if (error) *error = "多平面帧的平面必须位于同一 DMA-BUF";
            ++s.stats.rejected_frames;
            return false;
        }
    }

    const int64_t fence_begin = now_us();
    // explicit-sync 消费点：acquire fence 有界等待（sync fd signaled = POLLIN）。
    if (request.acquire_fence_kind == KOPAW_SYNC_FENCE_FD) {
        if (request.acquire_fence_fd < 0) {
            if (error) *error = "acquire fence fd 无效";
            return false;
        }
        pollfd pfd{request.acquire_fence_fd, POLLIN, 0};
        const int r = ::poll(&pfd, 1, s.options.fence_timeout_ms);
        s.stats.fence_wait_us_total += static_cast<uint64_t>(now_us() - fence_begin);
        if (r == 0) {
            if (error) *error = "acquire fence 等待超时";
            return false;
        }
        if (r < 0) {
            if (error) *error = "acquire fence poll 失败";
            return false;
        }
    }
    const int64_t import_begin = now_us();

    Impl::Item item{};
    item.window_id = window_id;
    item.session_id = request.session_id;
    item.frame_id = request.frame_id;
    item.w = request.width;
    item.h = request.height;
    item.yuv = is_yuv;
    item.bits10 = request.format == 0x30313050u ? 1 : 0;  // P010 → 10bit
    item.chroma_variant = chroma_variant;
    item.color = request.color;
    item.has_color_metadata = request.has_color_metadata;
    if (item.yuv && !s.hdr_output && !s.hdr_sdr_warning_logged &&
        (item.color.transfer == KOPAW_COLOR_TRANSFER_PQ ||
         item.color.transfer == KOPAW_COLOR_TRANSFER_HLG)) {
        s.hdr_sdr_warning_logged = true;
        KOP_LOG_WARN(kTag,
                     "HDR 帧按 PQ/HLG 色调映射到 SDR 目标（以内容声明峰值为锚），"
                     "不做完整 HDR 输出变换");
    }

    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent = {request.width, request.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkExternalMemoryImageCreateInfo external{};
    external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageDrmFormatModifierExplicitCreateInfoEXT explicit_mod{};
    VkSubresourceLayout plane_layouts[KOPAW_MAX_DMABUF_PLANES] = {};
    if (s.ctx.ext_drm_modifier && request.plane_modifiers &&
        request.plane_modifiers[0] != kDrmFormatModInvalid) {
        ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        for (uint32_t i = 0; i < request.plane_count; ++i) {
            plane_layouts[i].offset =
                request.plane_offsets ? request.plane_offsets[i] : 0;
            plane_layouts[i].rowPitch =
                request.plane_strides ? request.plane_strides[i] : 0;
        }
        explicit_mod.sType =
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
        explicit_mod.drmFormatModifier = request.plane_modifiers[0];
        explicit_mod.drmFormatModifierPlaneCount = request.plane_count;
        explicit_mod.pPlaneLayouts = plane_layouts;
        external.pNext = &explicit_mod;
        ii.pNext = &external;
    } else {
        // DMA-BUF 的实际 layout 必须由 modifier 描述。把它伪装成 OPTIMAL
        // 图像会产生未定义导入，常见表现是 Intel 上 vkAllocateMemory 失败或
        // GPU fence 永不完成。
        if (error) {
            *error = "DMA-BUF 导入需要已协商的 DRM modifier 扩展和显式 modifier";
        }
        ++s.stats.rejected_frames;
        return false;
    }

    // 两平面 YUV 路径决策（必须在 vkCreateImage 前定好，决定 MUTABLE_FORMAT
    // 与 VkImageFormatListCreateInfo）：转换路径优先；P010 在该 modifier 上
    // 缺 YCbCr conversion 特性位（如 Intel ANV）时回退手动双平面采样。
    bool use_manual = false;
    VkFilter manual_uv_filter = VK_FILTER_LINEAR;
    if (is_yuv) {
        const int fi = item.bits10 ? 1 : 0;
        const uint64_t mod = request.plane_modifiers[0];
        // KOPMS_FORCE_MANUAL_YUV：现场排障/跨路径对照用，强制 P010 绕过硬件
        // YCbCr conversion 走手动双平面路径（不支持手动路径的格式照常处理）。
        static const bool force_manual_yuv =
            getenv("KOPMS_FORCE_MANUAL_YUV") != nullptr;
        bool conv_ok =
            !(force_manual_yuv && format == kop::vkmanual::kP010Format) &&
            s.ycbcr_ok && s.ctx.sampler_ycbcr_conversion &&
            s.ycbcr[fi][chroma_variant] != VK_NULL_HANDLE &&
            s.dsl_yuv[fi][chroma_variant] != VK_NULL_HANDLE &&
            s.pipeline_yuv[fi][chroma_variant] != VK_NULL_HANDLE &&
            modifier_supports_conversion(
                s.ctx.physical, format, mod, request.plane_count,
                chroma_variant);
        if (!conv_ok && format == kop::vkmanual::kP010Format &&
            request.plane_count == 2 &&
            s.dsl_yuv_manual != VK_NULL_HANDLE &&
            s.pipeline_yuv_manual != VK_NULL_HANDLE) {
            conv_ok = kop::vkmanual::query_p010_manual_support(
                s.ctx.physical, mod, request.width, request.height,
                &manual_uv_filter, nullptr, nullptr);
            use_manual = conv_ok;
        }
        if (!conv_ok) {
            s.destroy_item_resources(&item);
            if (error) {
                *error = "场景不支持该 YUV 格式/modifier/色度位置组合";
            }
            ++s.stats.rejected_frames;
            return false;
        }
    }

    VkImageFormatListCreateInfo manual_format_list{};
    if (use_manual) {
        static const VkFormat kManualViews[2] = {
            kop::vkmanual::kP010Plane0ViewFormat,
            kop::vkmanual::kP010Plane1ViewFormat};
        manual_format_list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
        manual_format_list.viewFormatCount = 2;
        manual_format_list.pViewFormats = kManualViews;
        manual_format_list.pNext = ii.pNext;
        ii.pNext = &manual_format_list;
        ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        item.yuv_manual = true;
        if (!s.manual_yuv_logged) {
            s.manual_yuv_logged = true;
            KOP_LOG_INFO(kTag,
                         "P010 path=manual-2plane（modifier=0x%llx, "
                         "uv_filter=%s，单平面 Y/UV 视图 + 着色器 YCbCr 重建）",
                         static_cast<unsigned long long>(
                             request.plane_modifiers[0]),
                         manual_uv_filter == VK_FILTER_LINEAR ? "LINEAR"
                                                              : "NEAREST");
        }
    }
    if (vkfail(vkCreateImage(s.ctx.device, &ii, nullptr, &item.image),
               "vkCreateImage(import)", error)) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(s.ctx.device, item.image, &req);
    if (!s.ctx.get_memory_fd_properties) {
        if (error) *error = "设备缺少 vkGetMemoryFdPropertiesKHR";
        s.destroy_item_resources(&item);
        ++s.stats.rejected_frames;
        return false;
    }
    VkMemoryFdPropertiesKHR fd_properties{};
    fd_properties.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    const VkResult fd_result = s.ctx.get_memory_fd_properties(
        s.ctx.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
        request.plane_fds[0], &fd_properties);
    if (vkfail(fd_result, "vkGetMemoryFdPropertiesKHR(import)", error)) {
        s.destroy_item_resources(&item);
        ++s.stats.rejected_frames;
        return false;
    }
    const uint32_t compatible_bits = req.memoryTypeBits & fd_properties.memoryTypeBits;
    if (compatible_bits == 0) {
        if (error) *error = "DMA-BUF fd 与图像没有共同的 Vulkan 内存类型";
        s.destroy_item_resources(&item);
        ++s.stats.rejected_frames;
        return false;
    }
    const int import_fd = dup_cloexec(request.plane_fds[0]);
    if (import_fd < 0) {
        if (error) *error = "复制 DMA-BUF fd 失败";
        s.destroy_item_resources(&item);
        ++s.stats.rejected_frames;
        return false;
    }
    VkImportMemoryFdInfoKHR import_mem{};
    import_mem.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    import_mem.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import_mem.fd = import_fd;
    VkMemoryDedicatedAllocateInfo dedicated{};
    dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.image = item.image;
    import_mem.pNext = &dedicated;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.pNext = &import_mem;
    ai.memoryTypeIndex = vkutil::find_memory_type(
        s.ctx.physical, compatible_bits, 0, error);
    if (ai.memoryTypeIndex == UINT32_MAX) {
        ::close(import_fd);
        s.destroy_item_resources(&item);
        return false;
    }
    if (vkfail(vkAllocateMemory(s.ctx.device, &ai, nullptr, &item.memory),
               "vkAllocateMemory(import)", error)) {
        // Vulkan consumes the import fd only when allocation succeeds.
        ::close(import_fd);
        s.destroy_item_resources(&item);
        return false;
    }
    if (vkfail(vkBindImageMemory(s.ctx.device, item.image, item.memory, 0),
               "vkBindImageMemory(import)", error)) {
        s.destroy_item_resources(&item);
        return false;
    }
    if (!item.yuv) {
        // 单平面 RGBA：整图视图 + 单绑定描述符
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = item.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkfail(vkCreateImageView(s.ctx.device, &vi, nullptr, &item.view),
                   "vkCreateImageView(import)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkDescriptorSetAllocateInfo dai{};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = s.dpool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &s.dsl;
        if (vkfail(vkAllocateDescriptorSets(s.ctx.device, &dai, &item.dset),
                   "vkAllocateDescriptorSets(import)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkDescriptorImageInfo dii{};
        dii.sampler = s.sampler;
        dii.imageView = item.view;
        dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = item.dset;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &dii;
        vkUpdateDescriptorSets(s.ctx.device, 1, &write, 0, nullptr);
    } else if (item.yuv_manual) {
        // 手动双平面：PLANE_0（Y）/ PLANE_1（CbCr）单平面视图，非 YCbCr 转换
        // 格式，无需 VkSamplerYcbcrConversionInfo；普通非 immutable 双采样器。
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = item.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = kop::vkmanual::kP010Plane0ViewFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 1, 0, 1};
        if (vkfail(vkCreateImageView(s.ctx.device, &vi, nullptr, &item.view),
                   "vkCreateImageView(yuv manual PLANE_0)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        vi.format = kop::vkmanual::kP010Plane1ViewFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 1, 0, 1};
        if (vkfail(vkCreateImageView(s.ctx.device, &vi, nullptr, &item.view_uv),
                   "vkCreateImageView(yuv manual PLANE_1)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkDescriptorSetAllocateInfo dai{};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = s.dpool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &s.dsl_yuv_manual;
        if (vkfail(vkAllocateDescriptorSets(s.ctx.device, &dai, &item.dset),
                   "vkAllocateDescriptorSets(yuv manual)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkSampler uv_sampler =
            manual_uv_filter == VK_FILTER_LINEAR ? s.manual_sampler_uv_linear
                                                 : s.manual_sampler_uv_nearest;
        VkDescriptorImageInfo dii[2] = {
            {s.manual_sampler_y, item.view, VK_IMAGE_LAYOUT_GENERAL},
            {uv_sampler, item.view_uv, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet write[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            write[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write[i].dstSet = item.dset;
            write[i].dstBinding = i;
            write[i].descriptorCount = 1;
            write[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write[i].pImageInfo = &dii[i];
        }
        vkUpdateDescriptorSets(s.ctx.device, 2, write, 0, nullptr);
    } else {
        const int fi = item.bits10 ? 1 : 0;
        const int variant = item.chroma_variant;
        if (variant < 0 || variant >= kYuvChromaVariantCount ||
            s.ycbcr[fi][variant] == VK_NULL_HANDLE ||
            s.dsl_yuv[fi][variant] == VK_NULL_HANDLE) {
            s.destroy_item_resources(&item);
            if (error) *error = "场景不支持该 YUV 格式/色度位置组合";
            return false;
        }
        // 整图视图（COLOR aspect 覆盖两平面）挂 ycbcr 转换：平面提取与色度
        // 上采样由采样器固定功能完成
        VkSamplerYcbcrConversionInfo conv_info{};
        conv_info.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
        conv_info.conversion = s.ycbcr[fi][variant];
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.pNext = &conv_info;
        vi.image = item.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkfail(vkCreateImageView(s.ctx.device, &vi, nullptr, &item.view),
                   "vkCreateImageView(yuv import)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkDescriptorSetAllocateInfo dai{};
        dai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dai.descriptorPool = s.dpool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &s.dsl_yuv[fi][variant];
        if (vkfail(vkAllocateDescriptorSets(s.ctx.device, &dai, &item.dset),
                   "vkAllocateDescriptorSets(yuv)", error)) {
            s.destroy_item_resources(&item);
            return false;
        }
        VkDescriptorImageInfo dii{};
        dii.imageView = item.view;  // immutable sampler，无需填 sampler
        dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = item.dset;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        write.pImageInfo = &dii;
        vkUpdateDescriptorSets(s.ctx.device, 1, &write, 0, nullptr);
    }

    s.pending.emplace(window_id, item);
    s.stats.import_us_total += static_cast<uint64_t>(now_us() - import_begin);
    ++s.stats.imported_frames;
    return true;
}

bool VulkanScene::backpressured(uint64_t window_id) const {
    return impl_ && impl_->pending.find(window_id) != impl_->pending.end();
}

bool VulkanScene::has_pending_items() const {
    return impl_ && !impl_->pending.empty();
}

bool VulkanScene::render(const std::vector<LayoutItem>& layout_items,
                         std::string* error) {
    if (!inited_ || !impl_) {
        if (error) *error = "scene 未初始化";
        return false;
    }
    Impl& s = *impl_;
    if (!direct_mode_) {
        // 呈现节拍：上一帧 GPU 完成 → 先导出本次合成 payload（作为
        // explicit-sync 的 release fence）→ 再释放上一组窗口帧。
        if (!s.wait_composite_fence(error)) return false;
        s.cache_release_fence();
        s.fire_releases();
    }
    if (getenv("KOPMS_RELEASE_DEBUG") && !s.pending.empty()) {
        std::string ids;
        for (const auto& p : s.pending) {
            ids += std::to_string(p.second.frame_id) + " ";
        }
        KOP_LOG_DEBUG("kopms-scene", "render: pending frames = %s", ids.c_str());
    }
    const bool force_empty = s.force_empty_composite_;
    s.force_empty_composite_ = false;
    if (s.pending.empty() && !force_empty) {
        return true;  // 无新内容也无待释放帧
    }

    const int64_t started = now_us();
#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        VkResult acq = vkAcquireNextImageKHR(s.ctx.device, s.swapchain, UINT64_MAX,
                                             s.acquire_sem, VK_NULL_HANDLE,
                                             &s.swap_index);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR || acq == VK_SUBOPTIMAL_KHR) {
            vkDeviceWaitIdle(s.ctx.device);
            s.destroy_swapchain();
            if (s.create_swapchain(error)) return false;
            acq = vkAcquireNextImageKHR(s.ctx.device, s.swapchain, UINT64_MAX,
                                        s.acquire_sem, VK_NULL_HANDLE, &s.swap_index);
        }
        if (vkfail(acq, "vkAcquireNextImageKHR", error)) return false;
    }
#endif

    vkResetCommandBuffer(s.cmd, 0);
    VkCommandBufferBeginInfo cb_begin{};
    cb_begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cb_begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkfail(vkBeginCommandBuffer(s.cmd, &cb_begin),
               "vkBeginCommandBuffer(composite)", error)) {
        return false;
    }

    VkClearValue clear{};
    clear.color = {{0.03f, 0.03f, 0.045f, 1.0f}};
    VkRenderPassBeginInfo rp{};
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = s.render_pass;
    rp.clearValueCount = 1;
    rp.pClearValues = &clear;
#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        rp.framebuffer = s.swap_fbs[s.swap_index];
        rp.renderArea.extent = s.swap_extent;
    } else
#endif
    {
        rp.framebuffer = s.targets[s.cur_target].fb;
        rp.renderArea.extent = {s.options.width, s.options.height};
    }
    vkCmdBeginRenderPass(s.cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);

    // z 升序绘制；调用方负责把焦点窗口排最后。
    std::vector<const LayoutItem*> order;
    order.reserve(layout_items.size());
    for (const auto& item : layout_items) {
        if (s.pending.find(item.window_id) != s.pending.end()) order.push_back(&item);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const LayoutItem* a, const LayoutItem* b) {
                         return a->z < b->z;
                     });
    std::vector<Impl::Item> drawn;
    if (getenv("KOPMS_RELEASE_DEBUG") && !order.empty()) {
        // 布局外挂起项检测：window 在 pending 但不在 layout → 永不绘制
        for (const auto& pend : s.pending) {
            bool in_layout = false;
            for (const auto* li : order) {
                if (li->window_id == pend.first) in_layout = true;
            }
            if (!in_layout) {
                KOP_LOG_WARN("kopms-scene",
                             "pending 项不在布局中：window=%llu（将滞留）",
                             static_cast<unsigned long long>(pend.first));
            }
        }
    }
    for (const LayoutItem* li : order) {
        auto it = s.pending.find(li->window_id);
        Impl::Item& item = it->second;
        if (!item.layout_done) {
            // 导入图像首个使用点：UNDEFINED→GENERAL（跨进程内容由 fence 保证）。
            VkImageMemoryBarrier to_general{};
            to_general.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            to_general.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            to_general.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            to_general.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_general.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_general.image = item.image;
            to_general.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(s.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &to_general);
            item.layout_done = true;
        }
        const uint32_t fb_w = s.windowed ? s.swap_extent.width : s.options.width;
        const uint32_t fb_h = s.windowed ? s.swap_extent.height : s.options.height;
        if (li->rect.w == 0 || li->rect.h == 0 || li->rect.x >= (int32_t)fb_w ||
            li->rect.y >= (int32_t)fb_h) {
            continue;
        }
        const uint32_t w = std::min<uint32_t>(li->rect.w, fb_w - li->rect.x);
        const uint32_t h = std::min<uint32_t>(li->rect.h, fb_h - li->rect.y);
        VkViewport viewport{static_cast<float>(li->rect.x),
                            static_cast<float>(li->rect.y),
                            static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
        VkRect2D scissor{{li->rect.x, li->rect.y}, {w, h}};
        vkCmdSetViewport(s.cmd, 0, 1, &viewport);
        vkCmdSetScissor(s.cmd, 0, 1, &scissor);
        if (item.yuv_manual) {
            vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              s.pipeline_yuv_manual);
            vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    s.pipeline_layout_yuv_manual, 0, 1,
                                    &item.dset, 0, nullptr);
            kop::YuvManualPushConstants pc{};
            pc.bits10 = item.bits10;
            pc.matrix = static_cast<int32_t>(item.color.matrix);
            pc.range = static_cast<int32_t>(item.color.range);
            pc.transfer = static_cast<int32_t>(item.color.transfer);
            pc.peak_in = kop::declared_peak_luminance(item.color);
            pc.out_mode = s.output_mode();
            pc.primaries = item.has_color_metadata
                               ? static_cast<int32_t>(item.color.primaries)
                               : KOPAW_COLOR_PRIMARIES_UNKNOWN;
            pc.sdr_ref = s.options.display.sdr_white_nits;
            pc.chroma_dx = kop::vkmanual::chroma_uv_offset(
                kXChromaSites[item.chroma_variant], item.w);
            pc.chroma_dy = kop::vkmanual::chroma_uv_offset(
                kYChromaSites[item.chroma_variant], item.h);
            if (s.hdr_output && item.has_color_metadata) {
                s.update_hdr_metadata(item.color);
            }
            vkCmdPushConstants(s.cmd, s.pipeline_layout_yuv_manual,
                               VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        } else if (item.yuv) {
            const int fi = item.bits10 ? 1 : 0;
            const int variant = item.chroma_variant;
            vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              s.pipeline_yuv[fi][variant]);
            vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    s.pipeline_layout_yuv[fi][variant], 0, 1,
                                    &item.dset,
                                    0, nullptr);
            const kop::ColorPushConstants pc{
                item.bits10,
                static_cast<int32_t>(item.color.matrix),
                static_cast<int32_t>(item.color.range),
                static_cast<int32_t>(item.color.transfer),
                kop::declared_peak_luminance(item.color),
                s.output_mode(),
                item.has_color_metadata
                    ? static_cast<int32_t>(item.color.primaries)
                    : KOPAW_COLOR_PRIMARIES_UNKNOWN,
                s.options.display.sdr_white_nits};
            if (s.hdr_output && item.has_color_metadata) {
                s.update_hdr_metadata(item.color);
            }
            vkCmdPushConstants(s.cmd, s.pipeline_layout_yuv[fi][variant],
                               VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        } else {
            vkCmdBindPipeline(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipeline);
            vkCmdBindDescriptorSets(s.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    s.pipeline_layout, 0, 1, &item.dset, 0, nullptr);
            // RGBA 路径同样按帧声明的 transfer 走色彩管线；未声明时直通。
            const kop::ColorPushConstants pc{
                0,
                0,
                0,
                item.has_color_metadata
                    ? static_cast<int32_t>(item.color.transfer)
                    : KOPAW_COLOR_TRANSFER_UNKNOWN,
                item.has_color_metadata
                    ? kop::declared_peak_luminance(item.color)
                    : 1000.0f,
                s.output_mode(),
                item.has_color_metadata
                    ? static_cast<int32_t>(item.color.primaries)
                    : KOPAW_COLOR_PRIMARIES_UNKNOWN,
                s.options.display.sdr_white_nits};
            if (s.hdr_output && item.has_color_metadata) {
                s.update_hdr_metadata(item.color);
            }
            vkCmdPushConstants(s.cmd, s.pipeline_layout,
                               VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
        }
        vkCmdDraw(s.cmd, 4, 1, 0, 0);
        drawn.push_back(item);
    }
    if (s.hdr_metadata_dirty) s.apply_hdr_metadata();
    vkCmdEndRenderPass(s.cmd);
    if (vkfail(vkEndCommandBuffer(s.cmd), "vkEndCommandBuffer(composite)", error))
        return false;

    vkResetFences(s.ctx.device, 1, &s.composite_fence);
    s.fence_signalled_ = false;  // 复位后 payload 不再可用，直到下次等待成功
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &s.cmd;
#ifdef KOPMS_SCENE_WINDOW
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    if (s.windowed) {
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &s.acquire_sem;
        submit.pWaitDstStageMask = &wait_stage;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &s.present_sem;
    }
#endif
    if (vkfail(vkQueueSubmit(s.queue, 1, &submit, s.composite_fence),
               "vkQueueSubmit(composite)", error)) {
        return false;
    }
    s.fence_in_flight_ = true;
    ++s.composite_count_;
    ++s.composite_serial_;
#ifdef KOPMS_SCENE_WINDOW
    if (s.windowed) {
        VkPresentInfoKHR present{};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &s.present_sem;
        present.swapchainCount = 1;
        present.pSwapchains = &s.swapchain;
        present.pImageIndices = &s.swap_index;
        const VkResult pr = vkQueuePresentKHR(s.queue, &present);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR &&
            pr != VK_ERROR_OUT_OF_DATE_KHR) {
            vkfail(pr, "vkQueuePresentKHR", error);
            return false;
        }
    }
#endif
    s.cur_target ^= 1u;
    for (Impl::Item& item : drawn) {
        s.pending.erase(item.window_id);
        s.presented.push_back(item);
    }
    s.stats.composite_us_total += static_cast<uint64_t>(now_us() - started);
    s.stats.presented_frames += drawn.size();
    return true;
}

bool VulkanScene::render_background(std::string* error) {
    if (!inited_ || !impl_) {
        if (error) *error = "scene 未初始化";
        return false;
    }
    impl_->force_empty_composite_ = true;
    const bool ok = render({}, error);
    impl_->force_empty_composite_ = false;
    return ok;
}

int VulkanScene::take_release_fence() {
    if (!impl_) return -1;
    // render() 在等待上一合成完成后缓存 signaled fence fd；这里只做 dup。
    return dup_cloexec(impl_->last_release_fd);
}

VulkanScene::Stats VulkanScene::stats() const {
    return impl_ ? impl_->stats : Stats{};
}

bool VulkanScene::export_composite_dmabuf(int* fd, uint32_t* stride, uint32_t* width,
                                          uint32_t* height, std::string* error) {
    if (!inited_ || !impl_) {
        if (error) *error = "scene 未初始化";
        return false;
    }
    Impl& s = *impl_;
    // 直出路径：导出前必须等合成 fence，避免 KMS 扫描出撕裂的半成品。
    if (!s.wait_composite_fence(error)) return false;
    const Impl::Target& t = s.targets[s.cur_target ^ 1u];
    VkMemoryGetFdInfoKHR info{};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    info.memory = t.memory;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int out_fd = -1;
    if (vkfail(s.ctx.get_memory_fd(s.ctx.device, &info, &out_fd),
               "vkGetMemoryFdKHR(composite)", error)) {
        return false;
    }
    if (fd) *fd = out_fd;
    if (stride) *stride = t.stride;
    if (width) *width = s.options.width;
    if (height) *height = s.options.height;
    return true;
}

void VulkanScene::complete_direct_present() {
    if (!impl_) return;
    // page-flip 完成：上一组合成帧可以释放。
    impl_->fire_releases();
}

uint64_t VulkanScene::composite_serial() const {
    return impl_ ? impl_->composite_serial_ : 0;
}

bool VulkanScene::requeue_direct_present() {
    if (!inited_ || !impl_ || !direct_mode_) return false;
    Impl& s = *impl_;
    bool handled = false;
    for (Impl::Item& item : s.presented) {
        handled = true;
        if (s.pending.find(item.window_id) != s.pending.end()) {
            // 已有更新的同窗口待合成帧：旧帧不再呈现，但必须按生命周期
            // 契约触发 release 回调，不能只销毁 Vulkan 资源。
            s.release_item(&item);
            continue;
        }
        const uint64_t window_id = item.window_id;
        s.pending.emplace(window_id, std::move(item));
    }
    s.presented.clear();
    return handled;
}

// 场景公开的 HDR 直出状态与最近帧色彩元数据查询。
bool VulkanScene::hdr_output_active() const {
    return inited_ && impl_ && impl_->hdr_output;
}

uint32_t VulkanScene::composite_fourcc() const {
    if (inited_ && impl_ && impl_->hdr_output) {
        // VK_FORMAT_A2B10G10R10_UNORM_PACK32 ↔ DRM_FORMAT_ABGR2101010
        return 0x30334241u;
    }
    // VK_FORMAT_B8G8R8A8_UNORM ↔ DRM_FORMAT_ARGB8888
    return 0x34325241u;
}

uint64_t VulkanScene::composite_modifier() const {
    if (!inited_ || !impl_) return kDrmFormatModInvalid;
    return impl_->targets[impl_->cur_target ^ 1u].modifier;
}

bool VulkanScene::last_hdr_color_metadata(KopawColorMetadata* out) const {
    if (!impl_ || !impl_->has_hdr_content_color || !out) return false;
    *out = impl_->hdr_content_color;
    return true;
}

bool VulkanScene::downgrade_hdr_to_sdr(std::string* error) {
    if (!inited_ || !impl_) {
        if (error) *error = "scene 未初始化";
        return false;
    }
    return impl_->switch_to_sdr(error);
}

}  // namespace kopms
