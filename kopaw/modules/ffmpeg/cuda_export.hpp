// P2 硬解零拷贝（CUDA）：NVDEC 帧 → 设备内拷贝 → 原生 DMA-BUF。
//
// NVDEC 的解码表面由 CUVID 内部管理，不能像 VAAPI 那样直接导出；CUDA VMM
// 导出的 POSIX fd 也不是 Vulkan 可导入的 DMA-BUF。可行路径是在同一块 NVIDIA
// GPU 上用 Vulkan 分配带 OPAQUE_FD|DMA_BUF 双句柄的 LINEAR NV12/P010 图像：
// CUDA 以 opaque fd 导入该显存，cuMemcpy2D 在设备内拷入解码表面（不经过
// 系统内存），消费方拿到 DMA-BUF fd。
//   - NVIDIA 导入方忽略显式给出的第二平面偏移，按其对齐后的 Y 平面大小放置
//     UV；导出器据此安排布局，并在帧元数据中如实声明；
//   - 槽位按（尺寸、格式）池化，帧引用归零时归还。池状态由在飞帧共享，节点
//     销毁后仍存活的帧不会访问已释放的资源；
//   - 拷贝在解码器的 CUDA 流上执行并同步，帧不携带 acquire fence。
// 初始化失败返回 false；导出失败返回 nullptr，由解码节点回退拉回路径。
#pragma once
#include <memory>
#include <string>

#include "ffmpeg.hpp"  // libav* 统一入口
#include "ffmpeg_raii.hpp"

#include "../frame.hpp"
#include "native_dmabuf.hpp"

namespace kopaw {

class CudaDmabufExporter {
  public:
    CudaDmabufExporter() = default;
    ~CudaDmabufExporter();
    CudaDmabufExporter(const CudaDmabufExporter&) = delete;
    CudaDmabufExporter& operator=(const CudaDmabufExporter&) = delete;

    // device_ref 是解码器持有的 CUDA AVHWDeviceContext（AVCUDADeviceContext）。
    // 这里只借用其 CUcontext 完成设备内拷贝，导出器析构时设备必须仍然有效；
    // 已导出的帧只依赖 Vulkan 分配，可以比导出器活得久。
    // max_slots 限制同时存在的导出槽位数（空闲池 + 在飞帧）。
    bool init(AVBufferRef* device_ref, uint32_t max_slots, std::string* error);
    bool inited() const { return state_ != nullptr; }

    // 与 VaapiDmabufExporter::export_frame 同契约：hw_frame 必须是
    // AV_PIX_FMT_CUDA，表面格式为 NV12/P010 且被下游接受。返回的帧引用归零时：
    // 关闭 dup 出的 DMA-BUF fd → 槽位归还空闲池。失败返回 nullptr；
    // *busy 非空时置位表示失败原因只是槽位暂时耗尽（调用方可对该帧回退
    // 拉回路径而不必永久关闭原生输出）。
    OwnedFrame* export_frame(const AVFrame* hw_frame, uint32_t accepted_formats,
                             std::string* error, bool* busy = nullptr);

    const std::string& device_name() const;
    // 诊断/测试：已创建的槽位数与其中在飞的数量。
    uint32_t live_slots() const;
    uint32_t busy_slots() const;

  private:
    struct State;
    struct Lease;
    std::shared_ptr<State> state_;
};

}  // namespace kopaw
