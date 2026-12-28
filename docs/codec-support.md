# KOPAW 编解码与硬解路径

KOPAW 的视频解码节点按 `AVCodecID` 打开 FFmpeg 原生 decoder，因此 HEVC10、HEVC、AVC、VP9 和 AV1 使用同一条解码管线，不需要为每种编码增加独立节点。

## 播放策略

`KOPAW_HWACCEL=auto`（默认）按 VAAPI -> CUDA 探测硬件设备，并检查当前 codec 的 `AVCodecHWConfig`。如果设备创建、codec 打开或 `get_format` 协商失败，自动回退软件解码。`none` 强制软件解码，`vaapi` 和 `cuda` 强制只尝试指定后端。

可选设备变量：

- `KOPAW_VAAPI_DEVICE=/dev/dri/renderD128`：指定 VAAPI render node。
- `KOPAW_CUDA_DEVICE=0`：指定 CUDA/CUVID 使用的 device index 或名称。
- `KOPAW_ZERO_COPY=0`：关闭 VAAPI DMA-BUF 原生输出，但不关闭硬件解码。
- `KOPAW_VK_DEVICE=Intel`：可选，按 Vulkan 设备名子串强制过滤；未设置时，VAAPI
  解码器通过 render node 的 `/sys/class/drm` PCI ID 自动优先选择同卡 Vulkan 设备
  （例如 Intel Iris Xe 的 iHD VAAPI 对应 Mesa Intel Vulkan），避免混合显卡机器
  默认选独显后跨厂商导入失败。

硬解实际选择的像素格式会记录在 `KOP_LOG=info|debug` 日志中。硬件格式不在 FFmpeg 提供的候选列表中时，KOPAW 只选择明确的软件格式，不会把另一种硬件格式误当作软件帧。

## 零拷贝边界

VAAPI 原生输出目前只接受单对象、双平面的 NV12/P010 DMA-BUF，并由 Vulkan YCbCr 导入（NV12 走 `VkSamplerYcbcrConversion`；P010 优先转换路径，驱动该 modifier 未暴露 YCbCr 转换/色度站点特性位时回退 `R10X6`/`R10X6G10X6` 单平面视图的手动双平面采样，同样零拷贝）。CUDA 原生输出同样只接受 NV12/P010，并要求消费方与解码在同一块 NVIDIA GPU。VAAPI 驱动导出多对象布局、modifier、平面步长、色彩元数据或 Vulkan 外部内存能力不匹配时，播放器关闭后续原生输出并继续使用 CPU RGBA 路径。该降级不影响 VAAPI/CUDA 硬件解码本身。

HDR10 静态元数据进入帧色彩 ABI 时会过滤占位值：CTA-861 的 `MaxCLL=0`（如 x265
未配置 `max-cll` 时发送的 `(0,0)` 占位 SEI）不置 `KOPAW_HDR_FLAG_CONTENT_LIGHT`；
`AVMasteringDisplayMetadata` 的原色/白点仅在 `has_primaries` 且白点非零时写入，
亮度独立处理，避免部分 MDCV SEI 把另一组有效值清零。

Mesa Intel iHD 实测：显式指定 `KOPAW_HWACCEL=vaapi` 播放 H.264 时，播放器自动选择
Intel Iris Xe Mesa Vulkan（不需要手工 `KOPAW_VK_DEVICE`），VAAPI 导出的 NV12
DMA-BUF 经 YCbCr 导入与合成保持零拷贝；`kopaw-player --kopms-bus` 到 KOPMS 的
跨进程路径实测 181 帧提交、0 dropped/rejected。HEVC 10-bit（P010，BT.2020 PQ +
MDCV/CLL）经 Intel iHD VAAPI 导出 Y-tiled modifier `0x100000000000002` DMA-BUF
到强制 Intel ANV 的 Vulkan 渲染器实测自动走 `path=manual-2plane` 手动双平面路径，
4 秒 121 帧播放完成、0 丢弃。跨厂商（Intel VAAPI → NVIDIA
Vulkan 或反向）仍不支持，DMA-BUF 外部内存导入失败会按上述契约回退 CPU。

CUDA/CUVID 解码路径可用：KOPAW 会按具体 codec 检查 FFmpeg 的 CUDA 配置，创建 CUDA device，并接收 CUDA 硬件帧后拉回系统内存，再由 swscale 转换。该路径支持 AVC/H.264、HEVC/H.265，并在 FFmpeg/驱动提供对应配置时支持 AV1、VP9。构建机装有 CUDA 工具包头文件时启用 CUDA 原生 DMA-BUF 导出（`libcuda` 运行期按需加载，未装 NVIDIA 驱动的机器照常加载二进制）：解码表面经同卡 Vulkan 分配和设备内拷贝导出为 LINEAR NV12/P010 DMA-BUF，由与解码同一块 GPU 上的 Vulkan 消费方导入。消费方不在同一块 GPU、Vulkan 缺少 DRM modifier/DMA-BUF 导出能力或 CUDA 帧布局不适合线性导出时保持系统内存输出；槽位暂时耗尽时仅该帧回退。实测环境（GeForce MX450，驱动 620）：合成 CUDA 帧的 NV12/P010 导出经同卡 Vulkan 导入回读逐字节一致（`ctest -R kopaw-cuda-export`）；该驱动未开放此 GPU 的 NVDEC，真实 CUDA 解码加导出的端到端链路需在具备 NVDEC 的环境验证（`KOPAW_CUDA_TEST_MEDIA=<H.264/HEVC 文件> kopaw-cuda-export-test`）。Intel i915 导入 NVIDIA 导出的 DMA-BUF 实测触发 `VK_ERROR_DEVICE_LOST`，跨厂商零拷贝不受支持。不能把 CUDA 硬解能力等同于 Vulkan YCbCr 零拷贝能力。实际可用性仍取决于 NVIDIA 驱动、GPU 解码能力和 FFmpeg 构建。已在外部 NVIDIA RTX 5060 环境实测确认 CUDA/CUVID 解码路径可用；仓库内仍保留按 codec/profile 的运行时探测和软件回退。

## 编码

`kopaw-transcode --vc` 支持直接传 FFmpeg encoder name，也提供稳定别名：

- `av1`：优先 `libsvtav1`，然后 `libaom-av1`、`av1`。
- `vp9`：优先 `libvpx-vp9`，然后 `vp9`。
- `hevc`：优先 `libx265`，然后 `hevc`。
- `h264`/`avc`：优先 `libx264`，然后 `h264`。

编码器是否可用仍取决于本机 FFmpeg 构建。硬件编码器可通过完整名称传入，例如 `av1_nvenc`、`hevc_nvenc`、`av1_vaapi` 或 `vp9_vaapi`，但对应硬件、驱动、像素格式和输出容器必须自行满足。

示例：

```text
KOPAW_HWACCEL=auto KOP_LOG=info kopaw-player input.mkv --backend vulkan
KOPAW_HWACCEL=cuda KOPAW_CUDA_DEVICE=0 kopaw-player input.mkv --no-audio
kopaw-transcode input.mkv output.webm --vc vp9 --ac libopus
kopaw-transcode input.mkv output.mkv --vc av1 --ac copy
```

## 验证建议

先查看本机能力：

```text
ffmpeg -decoders | grep -E 'av1|vp9|hevc|h264'
ffmpeg -hwaccels
ffmpeg -encoders | grep -E 'av1|vp9|hevc|h264'
```

日志中应区分以下状态：软件解码、硬件上下文已创建但实际格式协商失败、硬件帧实际生效、以及原生 DMA-BUF 导入失败后的 CPU 回退。真实 VAAPI/CUDA 能力仍需在目标设备上用对应媒体样本验证。
