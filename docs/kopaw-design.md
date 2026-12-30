# KOPAW 设计（Kongar Pipe Audio/Video Wire）

KOP 的音视频管线子系统，第一优先级。本文记录 MVP 已实现的设计与后续演进方向。

> 定位：KOPAW 当前是建立在 KOP 管线基线（`kopbase`）之上的可嵌入实时音视频图引擎，
> 向 PipeWire 类系统服务演进；服务化 daemon/IPC、多客户端设备与路由、会话/权限尚未完成。
> KOPAW 不依赖 KOPMS 即可独立运行；KOPMS 也不依赖 KOPAW 服务即可启动和显示。

## 1. 模型

- **图（Graph）**：节点 + 有向链路。节点实现（C++）经 `KopawNodeDesc` 注册；
  引擎（Rust）持有全部链路与队列。
- **节点**：四种形态
  - **源节点**（无入边）：引擎线程运行其 `vtable.run`，主动生产（demuxer）；
  - **响应式节点**：引擎线程从入边队列拉帧，调 `vtable.send`（解码器、音频汇聚）；
    多入边响应式节点（P2/ABI 5.2，需提供 `vtable.send_port`）：引擎单线程轮询
    各端口队列并按端口投递，节点内串行（混音/合流类节点）。按声明的输入端口数
    选择回调：即使只连接端口 1，仍调用 `send_port(..., 1)`，未连接端口不等待 EOS；
  - **自驱动节点**（`self_driven`）：引擎线程运行 `run`，节点用 `kopaw_node_recv(_port)`
    拉取并自持节奏（视频渲染节点）；
  - **池调度模式**（`kopaw_graph_set_workers`）：单入边响应式节点改由共享
    工作窃取线程池执行（串行化 drain），源/自驱动/多入边响应式节点仍各占一线程。
    启动前可用 `set_workers(0)` 切回专用线程；启动时冻结配置，后续设置返回已选值。
    图先安装所有池调度目标，再发布 `RUNNING` 并启动节点线程。宿主观察到
    `RUNNING` 后即可发帧，无需等待 `start` 返回。
- **帧（KopawFrame）**：跨 ABI 的独占所有权媒体帧。MVP 布局：
  视频 = RGBA8 打包（stride=width×4）；音频 = f32 交错（48kHz/立体声）。
  `pts`/`dts` 统一为微秒。媒体内存由 `uint64_t dma_buf_handle` 标识：CPU 帧
  只保存当前进程的地址别名，DMA-BUF 帧保存本地句柄；EOS 以帧标志在数据面传递
  （与数据严格有序）。`KopawFrame` 及其媒体语义留在 KOPAW；通用缓冲/节点/通道
  模型属于 `kopbase`，上层以 `KopBaseBuffer::payload_type` 扩展。
- **队列**：每条链路一个有界队列，复用基线 `kop_base::queue::BufferQueue<KopawFrame>`
  （停止标志轮询；KOPAW 通过 `BufferContract` 适配 `KopawFrame` 的 retain/release，
  保留既有 `FrameQueue` 兼容类型）。发送阻塞 = 天然背压；停止/析构时滞留帧统一归还
  生产者，**零泄漏**（kopaw-core 单元测试覆盖：自然结束/中途停止/自驱动/未连接丢弃）。

**销毁约束**：宿主必须确保 `kopaw_graph_free` 只调用一次，并在调用前停止其他线程对该图的 API 调用。不要从帧 `retain`/`release`、事件或节点回调中调用 `kopaw_graph_free`；回调应通知宿主在线程外完成销毁。当前延迟销毁机制无法保证外部 API 调用栈上的回调安全退出。

## 2. 时钟与 A/V 同步

```
音频汇聚节点 PortAudio 回调线程
    └─ 按已消费帧数上报媒体位置 → kopaw_graph_clock_set()
                                     └─ MediaClock = 基线 PipelineClock（互斥保护 + 单调插值）
视频渲染节点（自驱动）
    └─ 每帧取 target=pts，与 clock.now() 比较
        · 提前 0.8ms 内 sleep 等待（分片 2ms，保持停止响应）
        · 时钟未激活（无音频流/未起播）→ 以首帧为原点的墙上时钟节拍
```

音频为主时钟（对齐 PipeWire/Weston 惯例）；音画偏差由视频侧单向量调整。
注意：音频汇聚节点构造早于图创建，player 必须在入图后回填图句柄与节点 id
（P1 期间修复的静默失效问题——此前主时钟上报从未真正生效）。

## 3. P1 引入的机制

**帧池化与引用计数**（`kopaw/modules/frame.hpp`）
- `OwnedFrame` 携带原子引用计数；`FramePool` 全局按 (media_type, 容量) 分桶回收，
  解码输出稳态零 malloc（单桶上限 32，超出直接销毁）；池生命周期 = 进程，
  节点销毁后滞留帧安全回收。
- tee/多出边投递时引擎逐边 retain；帧 ABI 含 `memory_type`/`dma_buf_handle`/`dma_fd`
  （DMA-BUF 外部内存就绪：最后一个 release 关闭 fd；硬件导出路径仍待接入）。

**tee 与多出边**
- 同一输出端口可 connect 多条边；emit 逐边阻塞投递（慢消费者整体背压），
  投递第 i>0 条边前 retain；retain 缺失且多边 → 丢弃帧并返回 E_INVALID。
- 多入边（P2）：每个输入端口至多一条入边；响应式节点多入边需提供
  `send_port`（ABI 5.2 新增能力位 `KOPAW_CAP_MULTI_INPUT`），自驱动节点
  直接 `kopaw_node_recv_port` 按端口拉取。EOS 按端口终结：非汇聚节点自行
  向下游转发（合流节点在全部输入终结后才转发 EOS），汇聚节点延迟记账不变。

**P2 插件与过滤/网络路径**
- 插件 ABI 位于 `kopaw/abi/include/kopaw_plugin.h`：主/次版本、能力位、结构体大小和
  必需函数由 `PluginRegistry` 在 `dlopen` 后校验；有输出端口的插件节点还必须提供
  `bind_output`，由 `PluginLoader` 在 `kopaw_graph_add_node` 后回填实际端口句柄
  （Rust 图引擎本身不隐式调用 `bind_output`，普通 C++ 节点同样由宿主显式
  `set_output(s)`）；`kopaw/plugins/demo/` 提供可实际透传的 demo。
- `VideoFilterNode`/`AudioFilterNode` 将 FFmpeg `AVFilterGraph` 封装为普通 KOPAW 节点，
  player 可重复使用 `--filter video:<链>`/`--filter audio:<链>`。
- `kopaw-transcode` 支持本地文件与 RTSP/HTTP(S) 输入、lavfi、编码、封装和输出；网络
  I/O 通过 `AVIOInterruptCB` 区分主动停止、超时、EAGAIN 和断连。

**硬解码探测与回退**（`kopaw/modules/ffmpeg/hwaccel.cpp`）
- `KOPAW_HWACCEL=auto|none|vaapi|cuda`（默认 auto，顺序 vaapi→cuda）；
- 探测 = avcodec_get_hw_config 查 hw pix fmt + av_hwdevice_ctx_create；
- 运行期回退：解码器可能在 hw 初始化失败后以纯软格式列表重新协商 get_format，
  回调接受首个软格式并动态关闭硬解帧路径（mpeg4@FFmpeg8 实测走此路径）；
  HEVC/H.264 在 Intel TigerLake 上 VAAPI 真硬解直通。

**P2 调度演进与硬解零拷贝（ABI 5.2）**

**多入边与 pull 式节点、工作窃取调度（kopaw-core 调度器演进）**
- `KopawNodeVTable` 追加可选 `send_port(user, frame, port)`；声明 inputs>1 的
  响应式节点必须提供。引擎为其单开一线程，轮询各端口有界队列（2ms 粒度）
  并按端口调用回调——节点回调严格串行，与池模式 drain 的串行化约定一致。
  池调度（`KOPAW_SCHED=pool`）下多入边节点仍占专线程；其余单入边响应式节点
  进入 `NodeExec` 池执行体。每次任务最多处理一个有界批次，仍有积压时重新排队，
  让其他就绪节点获得执行机会。
- 池内背压：同一图的 worker 向已满的池节点发帧时，如果下游任务已排队但尚未
  执行，该 worker 可在当前调用栈上先消费下游一批旧帧，再重试入队。队列锁分别
  保护任务排队和回调执行状态；交接时复用已有任务，`send` 和 `release` 均在锁外
  执行。这样单 worker 也能处理一次解码输出多帧的串联管线，保持 FIFO、队列容量
  与节点内串行。外部生产者仍等待空位；有环依赖或节点回调自身阻塞不在此保证内。
- 自驱动节点多端口 pull（`kopaw_node_recv_port`）为既有能力，本轮补齐双端口
  拉取与混流单测；单元测试覆盖：两源合流（send_port）、池模式多入边、
  自驱动双端口、EOS 逐端口终结与零泄漏。
- KopawFrame 追加 `drm_fourcc`（见下），帧结构仍按 `struct_size` 前缀兼容。

**硬解零拷贝：hw frames → DMA-BUF 导出 → Vulkan YCbCr/KOPMS 导入**
- `VaapiDmabufExporter`（`modules/ffmpeg/vaapi_export.cpp`）：解码表面经
  `vaExportSurfaceHandle(DRM_PRIME_2, READ_ONLY | COMPOSED_LAYERS)` 导出为
  单对象双平面 NV12/P010 DMA-BUF；导出前 `vaSyncSurface` 等待解码完成（VAAPI 无
  sync_file 导出，acquire fence 置 NONE）；帧为 `KOPAW_MEMORY_DMABUF`，
  携带 `drm_fourcc`/planes[]（fd/offset/stride/modifier）；
- 表面生命周期：帧持有 `AVFrame` 克隆（`external_release`），最后一个 release
  先关 fd 再归还解码器表面池——帧不回指节点；单对象布局校验失败/克隆失败
  直接回退，绝不交付可能被复用的表面；
- Vulkan 后端导入（`vulkan_backend.cpp::import_yuv`）：external memory fd 导入
  （对导入 fd 做 `F_DUPFD_CLOEXEC`，避免与帧 release 的关闭双重 close）、
  DRM modifier 显式布局、整图 YCbCr 视图和每帧导入；槽位复用时经 inflight
  fence 保证旧导入的 GPU 使用结束后销毁。转换对象按帧色彩元数据选择
  BT.601/709/2020 NCL 与 full/limited range，固定功能输出 RGB 后与 CPU RGBA
  复用 `quad.frag`；混合显卡上播放器通过 VAAPI render node 的 PCI ID 自动优先
  选择同卡 Vulkan 设备（KOPMS 同理跟随选中的带 connected 输出的 KMS card）；
- player `--zero-copy on|off|auto`（默认 auto）：仅在 Vulkan 本地渲染直连
  或 KOPMS 直通（无滤镜/插件节点）时请求原生输出；`KOPAW_ZERO_COPY=0` 强制关闭。
  VAAPI 导出失败后解码器永久回退 `av_hwframe_transfer_data` 软拷贝路径；
  本地渲染端导入失败时丢弃当前帧，RenderNode 通知解码器关闭原生输出，后续帧自动回到 CPU 路径；
- `KopmsSinkNode` 识别 `KOPAW_MEMORY_DMABUF` 且有 `drm_fourcc` 的帧，直接把
  planes/fence 包装为 BUS2LAYER `FRAME_SUBMIT`，不会先转成 RGBA 再二次导出；
- `CudaDmabufExporter`（`modules/ffmpeg/cuda_export.cpp`，构建机有 CUDA 工具包
  头文件时启用，`libcuda` 运行期按需加载）：NVDEC 表面由 CUVID 内部管理，CUDA
  VMM 导出的 POSIX fd 也不是 Vulkan 可导入的 DMA-BUF，因此在同一块 NVIDIA GPU
  上用 Vulkan 分配带 `OPAQUE_FD|DMA_BUF` 双句柄的 LINEAR NV12/P010 图像；CUDA 以
  opaque fd 导入显存，`cuMemcpy2D` 在解码器的上下文与流上完成设备内拷贝并同步
  （不经过系统内存，但有一次显存内拷贝），消费方拿到 DMA-BUF fd。NVIDIA 导入方
  不采用显式的第二平面偏移，而按自身补齐的 Y 平面大小放置 UV：导出器按驱动
  报告的平面大小安排布局，并在 `planes[]` 中如实声明；
- CUDA 导出槽位按（尺寸、格式）池化（上限 8）。在飞帧共享池状态，可比导出器
  活得久；分辨率变化后过时的空闲槽位原地重建。槽位耗尽只对该帧返回回退信号
  （解码器拉回系统内存），驱动或格式能力导致的失败才永久回退；
- CUDA 导出要求 Vulkan 消费方与解码在同一块 NVIDIA GPU：按设备名选中并在
  `VK_EXT_pci_bus_info` 可用时核对 PCI 总线号，不一致则初始化失败并保持 CPU
  路径。实测 Intel i915 导入 NVIDIA DMA-BUF 触发 `VK_ERROR_DEVICE_LOST`，NVIDIA
  也不能采样 Intel 导出的双平面 VAAPI 表面，跨厂商零拷贝不在保证范围内；
- 其他 VAAPI/CUDA 表面格式仍走软拷贝回退。

**延迟记账（音频尾部修复）**
- 汇聚节点不再由引擎在 EOS 交付时自动计数，改为显式 `kopaw_node_sink_done`；
  音频在 PortAudio 回调排空环形缓冲、全部样本播出后才记账——FINISHED 触发时
  尾部不再截断；视频渲染在最后一帧绘制后记账。

**性能基线**
- 每节点：delivered / busy_us / busy_max_us（响应式节点 send 耗时，含下游背压）；
- 每链路：`enqueued` 统计成功入队的帧（含 EOS），`dequeued` 统计移出队列的帧，
  包括停止或出错时清理的积压帧，不等于节点处理成功次数。池模式按批次出队，
  `max_occ` 是队列锁内记录的峰值，不含正在处理的批次；普通通道为近似峰值。
- `wait_us` 累计队列满时生产者等待空位的微秒数（普通通道休眠，池模式条件变量
  等待，含重新获得锁的时间）。`assists` 统计 worker 因满队列协助消费下游的批次
  数，普通通道为 0。协助执行耗时不计入等待。运行中各计数独立采样。
- `kopaw_graph_stats_json` 导出 JSON；player 退出时打印，
  `KOPAW_STATS=1` 时每 5s 周期打印。

**渲染（两后端）**
- 统一 `compute_letterbox`：视频按纵横比居中，黑边由整窗 clear 填充；
- Vulkan：帧缓冲尺寸变化 → swapchain/管线重建（含最小化恢复）；
- OpenGL：GL 3.3 core（GL_GLEXT_PROTOTYPES 经 glvnd 直链），双缓冲纹理 +
  UNPACK_ROW_LENGTH 支持 stride，垂直同步，`--backend opengl` 选择。

## 3.1 P3-M3 零拷贝（ABI 5.1）

**KopawFrame 三类内存后端**
- `KOPAW_MEMORY_CPU`：地址别名，原 MVP 路径不变；
- `KOPAW_MEMORY_DMABUF`：外部 DMA-BUF，最后一个 release 关闭 fd；
- `KOPAW_MEMORY_VULKAN`（5.1 新增）：生产者 Vulkan 设备持有可导出 VkImage，
  `dma_buf_handle` 为本地 VkImage 句柄（仅同进程 ABI 消费有效），planes[] 携带
  导出的 DMA-BUF fd/stride/modifier 供跨进程导入；对应能力位
  `KOPAW_CAP_VULKAN_EXTERNAL`（0x100），引擎能力掩码扩至 0x1ff。
- `OwnedFrame` 新增 `external_ctx/external_release` 钩子：引用归零时先关闭全部
  外部 fd，再由生产者归还图像资源（导出器空闲池）——帧不回指节点、也不回指引擎。

**Vulkan 图像导出（`modules/render/vulkan/vk_dma_export.cpp`）**
- `VulkanDmabufExporter::export_cpu_frame()`：CPU RGBA → staging → 可导出 VkImage
  （DRM modifier LINEAR；无 modifier 扩展时退回 LINEAR tiling）→ 提交后经
  `vkGetFenceFdKHR` 导出 sync-fence 作为 acquire fence；
- 图像池按尺寸复用、上限即背压边界（池耗尽时导出失败，由上游队列消解）；
- 行距/偏移经 `vkGetImageSubresourceLayout`（modifier 图像用 MEMORY_PLANE aspect）。

**KOPMS 零拷贝汇聚节点（`modules/kopms/kopms_sink_node.cpp`）**
- 响应式汇聚：CPU 帧 → 导出 → `KopmsFrameDescriptor` 包装（retain/release 映射到
  KopawFrame 引用计数）→ BUS2LAYER 提交；
- 在飞上限（默认 3）构成生产端背压：send 阻塞泵 FRAME_RELEASE，图停止安全
 （500ms 有界超时后丢帧）；
- EOS 时排空全部在飞后才 `kopaw_node_sink_done` 记账；
- player 经 `--kopms-bus NAME [--kopms-window ID]` 启用；连接时完成 HELLO 能力
 协商并执行 CONTROL WINDOW_CREATE/WINDOW_ATTACH 绑定目标窗口。

**共享 Vulkan 装置（`common/src/vk_util.cpp`）**
- KOPAW 导出器与 KOPMS 场景共用的窗口无关 instance/device 装配：图形队列 +
  外部内存/DMA-BUF/sync-fence 扩展过滤、`vkGetMemoryFdKHR/vkGetFenceFdKHR`
  设备级命令解析（加载器不静态导出）。

## 4. MVP 数据流（kopaw-player）

```
test_media.mkv (mpeg4+mp2)
  demuxer ─┬─ 包帧 ─ video_decoder ─ RGBA 帧 ─ video_render（Vulkan/GLFW 窗口）
           └─ 包帧 ─ audio_decoder ─ f32/48k/2ch ─ audio_sink（SPSC ring → PortAudio）
```

- 解码输出在节点内完成标准化（sws→RGBA、swr→f32/48k/2ch），帧格式对下游统一；
- 视频渲染：双缓冲乒乓纹理 + 动态渲染（Vulkan 1.3 dynamic rendering）+ FIFO 垂直同步；
  着色器仅做全屏采样；
- 音频：SPSC 无锁环形缓冲（`kop/spsc_ring.h`），PortAudio 后端默认使用系统
  默认输出路由（检测 PipeWire/Pulse 仅用于诊断，不强制切换 PCM）；显式
  `KOPAW_AUDIO_BACKEND=alsa` 限制到 PortAudio ALSA host，`null` 后端只消费帧并
  推进时钟。真实后端在 150ms 预缓冲后起播，EOS 后若剩余样本不足预缓冲阈值则
  直接排空，回调内零锁零分配。
- PortAudio 汇总统计在节点析构时打印 `callbacks/frames/underflow/overflow/
  underrun/consumed`；回调与软件环形缓冲欠载均用原子计数。`sink_done` 只在
  `null` 后端消费完 EOS，或真实后端回调排空 ring 后记账，避免 FINISHED 截断尾部。

### Vulkan YCbCr 渲染

KOPAW 的 NV12/P010 原生帧优先使用 `VkSamplerYcbcrConversion`（`YCBCR_601/709/2020`
模型，硬件完成范围扩展、色度上采样和 YCbCr→RGB）配合 `quad.frag` 输出；KOPAW 本地
不使用 `nv12.frag`。该着色器仍会被嵌入，因为 KOPMS 使用 RGB identity 的 YCbCr
转换提取/上采样平面，再在 `nv12.frag` 中应用矩阵。
帧 ABI（5.3）携带完整 `KopawColorMetadata`，两条渲染路径都按帧声明的
传递函数走 EOTF → 色调映射 → sRGB OETF（共享 `shaders/color.glsl` 与
`common/include/kop/color_pipeline.hpp`）；transfer 未声明时直通。渲染器
不得根据宽高推断矩阵或范围。

**P010 手动双平面回退（`path=manual-2plane`）**：部分 Mesa 驱动（典型为 Intel
ANV 的 P010 格式 `VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16`）的
`drmFormatModifierTilingFeatures` 只有 `0x1d001`（`SAMPLED_IMAGE`、
`TRANSFER_*`、`SAMPLED_IMAGE_FILTER_LINEAR`），没有
`MIDPOINT/COSITED_CHROMA_SAMPLES` 和 `YCBCR_CONVERSION_LINEAR_FILTER`。
此时为 P010 创建带 `VkSamplerYcbcrConversion` 的 `COLOR` 视图违反规范
（VUID-01650/01651/01652 系列），`VkSamplerYcbcrConversion` 的
`ycbcr-00907` 门控也不允许在 feature 未启用时强建转换对象。合规零拷贝做法是
按多平面表单平面视图规则绕过 YCbCr 转换：

- 能力查询封装在 header-only `common/include/kop/vk_yuv_manual.hpp`
  （`namespace kop::vkmanual`，供 KOPAW 与 KOPMS 共用）。先查转换路径，P010
  转换不可用且 `query_p010_manual_support` 通过时置 `YcbcrConfig::manual_planes`
  （NV12 暂不走手动回退），日志打印 `path=manual-2plane`。
- `VkImageCreateInfo` 置 `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT`，`pNext` 依次挂
  `VkImageFormatListCreateInfo`（2 个视图格式，位于 `VkExternalMemoryImageCreateInfo`
  / `VkImageDrmFormatModifierExplicitCreateInfoEXT` 之前）以满足
  VUID-02353；`usage` 只需 `SAMPLED`（不置 `DISJOINT`，`vkGetImageMemoryRequirements`
  按整图一次分配绑定）。
- 分别用 `VK_IMAGE_ASPECT_PLANE_0_BIT` + `VK_FORMAT_R10X6_UNORM_PACK16` 和
  `VK_IMAGE_ASPECT_PLANE_1_BIT` + `VK_FORMAT_R10X6G10X6_UNORM_2PACK16` 建
  两个单平面视图（identity swizzle，不挂 `VkSamplerYcbcrConversionInfo`）。
  两者不是 Table 24 的 YCbCr 格式，采样直接返回 `code10/1023` 的 UNORM，
  plane 1 的 `.r` = Cb、`.g` = Cr。Y 用 NEAREST 采样器，UV 用 LINEAR（modifier
  支持 `SAMPLED_IMAGE_FILTER_LINEAR` 时）或 NEAREST。
- `quad_yuv_manual.frag`（40 字节 `kop::YuvManualPushConstants`）在着色器内
  完成色度站点相位偏移（`chroma_dx/dy`：MIDPOINT=0，COSITED_EVEN=`0.5/W`、
  `0.5/H`，`W/H` 为源帧宽高，与 letterbox 无关）、limited/full range 扩展
  （full 色度中点 `2^(n-1)/(2^n-1)`）和精确 KDF 逆矩阵，再调用 `color.glsl` 的
  `kopaw_apply_color_out` 并 `clamp(0,1)`。该公式与硬件转换模型在 Intel ANV
  实测误差 `< 1 LSB/1023`，也是 KOPMS `nv12.frag` 的同一套数学。
- 非 disjoint 多平面图像的 `VkImageMemoryBarrier` 的 `aspectMask` 必须为
  `VK_IMAGE_ASPECT_COLOR_BIT`（VUID-VkImageMemoryBarrier-image-09242），
  不能写 `PLANE_0_BIT | PLANE_1_BIT`。`Imported::view_uv` 随 `destroy_imported`
  在视图/图像/内存销毁序列中一并释放。
- 所有创建 `VkSamplerYcbcrConversion` 的设备（`vk_util::pick_and_create_device`、
  KOPAW `VulkanBackend`、KOPMS `vk_scene`）在 `VkDeviceCreateInfo.pNext` 链
  `VkPhysicalDeviceSamplerYcbcrConversionFeatures` 显式启用
  `samplerYcbcrConversion`；不支持该 feature 时 `DeviceContext::
  sampler_ycbcr_conversion=false`，KOPMS `create_ycbcr` 提前跳过而仍可走 P010
  手动路径。
- `shaders/quad.vert` 的 `uv = pos`（不再做 `1.0 - pos.y` 翻转）：Vulkan 正高度
  viewport 下 NDC `y=-1` 对应 framebuffer 第 0 行，与源图像 `uv.y=0` 同向；旧的
  OpenGL 式翻转会使 Vulkan 输出上下颠倒。

输出端两种模式由 push constant 的 `out_mode` 选择（前 20 字节布局不变，SDR
消费端按原样填充即可）：

- `out_mode=0`（SDR，默认）：HDR 内容以声明峰值为锚色调映射到 sRGB 8-bit UNORM；
  KOPMS 无 HDR10 surface 或 swapchain 创建失败时安全回退该路径。
- `out_mode=1`（HDR10）：统一到绝对亮度 cd/m²（PQ 的 EOTF 输出已是绝对值，
  HLG 乘名义峰 1000，SDR 传递函数乘 BT.2408 参考白 203）→ 内容原色矩阵
  （BT.709 / Display-P3 → Rec.2020，矩阵值从色度坐标推导并与单元测试逐项比对）
  → ST.2084 PQ OETF，写入 A2B10G10R10 + HDR10_ST2084 交换链。HDR10 是绝对
  编码，应用侧不做色调映射，高光收敛交给显示器。

显示能力协商见 `vk_hdr.hpp` 与 KOPMS `VulkanScene`：表面存在
A2B10G10R10+ST.2084 对且 swapchain colorspace 扩展可用时，窗口路径可启用 HDR10；
设备支持 `VK_EXT_hdr_metadata` 时通过 `vkGetDeviceProcAddr` 动态提交 mastering display、
MaxCLL 和 MaxFALL。静态元数据统一由共享头 `common/include/kop/hdr_metadata.hpp`
构建：`build_hdr10_metadata` 对缺失字段块回退 Rec.2020/D65、参考峰（KOPAW 固定
1000 cd/m²，KOPMS 用 `display.peak_nits`）与 0.005 cd/m²，未声明或为 0 的
MaxCLL/MaxFALL 回退 mastering max；`merge_frame_hdr_metadata` 按 MDCV 原色组、
MDCV 亮度和 CLL 三个字段块逐帧累积，SDR/OSD 层与占位值不覆盖有效块，再经
`to_vk_hdr_metadata` 映射为 `VkHdrMetadataEXT`。KOPAW 与 KOPMS 在 HDR10 交换链
创建/重建（Auto 升级、缩放、OUT_OF_DATE）时都会重新提交元数据，KOPMS 每帧合并
全部窗口项后至多提交一次。播放器 `--hdr auto`（默认）与 KOPMS HDR 配置在能力不足
或 swapchain 创建失败时安全回退 SDR。上述默认值、字段块合并与 `VkHdrMetadataEXT`
映射由 `kopaw-vk-hdr-test` 与 `kopms-hdr-metadata-test` 的纯函数测试覆盖，无需 GPU。

- 设备显式启用 Vulkan 1.3 dynamic rendering 和可选的 sampler YCbCr
  conversion；DMA-BUF、DRM modifier、foreign queue 扩展缺失时仍可渲染 CPU RGBA。
- 按实际格式与 DRM modifier 查询采样、色度位置和外部内存导入能力，优先
  midpoint 与线性过滤，能力不足时选择 cosited/nearest；NV12 与 P010 独立判断。
  `dmabuf_format_mask` 在 P010 仅具备手动双平面能力（无 YCbCr 转换）时同样开放
  P010，使解码器仍能原生零拷贝输出。
- 按格式、modifier、BT.601/709 矩阵缓存转换对象、immutable sampler、布局、
  管线及描述符池。池容量使用驱动报告的 `combinedImageSamplerDescriptorCount`，
  交换链重建时同步重建 RGBA 和已缓存的 YCbCr 管线。
- 导入接受单对象、双平面、显式 modifier（包括 LINEAR=0）、偶数尺寸且生产者
  已完成同步的 NV12/P010。未知 modifier、多对象或外部 acquire fence 会明确拒绝，
  不尝试猜测 optimal tiling。图像内存类型取 image requirements 与 fd properties
  的交集，导入失败时关闭复制的 fd。
- 每个飞行槽位持有原始帧引用，等待该槽位 fence 后释放，避免解码表面在 GPU
  采样结束前被回收。图像通过 GENERAL 布局与 foreign queue ownership 转移交接。

FFmpeg 侧 side data → ABI 转换（`modules/ffmpeg/color_metadata.cpp`）也做了
防污染门控：`AVContentLightMetadata.MaxCLL == 0` 视为 CTA-861“未指定”而不置
`KOPAW_HDR_FLAG_CONTENT_LIGHT`（x265 未配 `max-cll` 时会发 `(0,0)` 占位 SEI）；
`AVMasteringDisplayMetadata` 的 `has_primaries` 与 `has_luminance` 独立处理，
只有 `white_point` 非零的完整原色组才写 `display_primaries`/`white_point`，避免
部分 MDCV SEI 把另一组有效数据清零。亮度字段在 ABI 中统一为 milli-cd/m²
（`0.001 cd/m²`），原色/白点坐标为 100000 刻度，原色顺序 R, G, B。

回归检查：`cmake --build --preset relwithdebinfo --target kopaw-vk-ycbcr-test`
和 `ctest --test-dir build/relwithdebinfo -R '^kopaw-vk-ycbcr$' --output-on-failure`
（覆盖转换优先、P010 手动回退的 `VkImageFormatListCreateInfo`/`MUTABLE_FORMAT`
创建参数、双单平面视图格式、plane aspect 与非 disjoint `COLOR_BIT` barrier）。
KOPMS 端到端像素回归 `kopms-vk-nv12-scene` 覆盖 NV12 垂直非对称方向探针、P010
非中性色度在 LEFT/CENTER/TOPLEFT 与有限/全范围下的逐像素 CPU 参考比对以及
P010 HDR10 AB30 输出；`KOPMS_FORCE_MANUAL_YUV=1` 可在支持转换的 GPU（如 NVIDIA）
上强制 P010 走手动路径做跨路径对照。
CUDA 导出回归：`ctest --test-dir build/relwithdebinfo -R '^kopaw-cuda-export$'
--output-on-failure`（合成 CUDA NV12/P010 帧 → 导出 → 同卡 Vulkan 导入回读逐字节
比对，覆盖槽位池、分辨率切换回收、导出器先于在飞帧销毁与 fd 不泄漏；无 NVIDIA
驱动时跳过）。设置 `KOPAW_CUDA_TEST_MEDIA=<H.264/HEVC 文件>` 时追加真实 NVDEC
解码链路，导出结果与 `av_hwframe_transfer_data` 拉回的同一帧比对。
该测试模拟驱动能力以覆盖格式独立性、modifier 查询、过滤回退、描述符计数和
非法帧布局；真实硬解验证使用
`KOPAW_HWACCEL=vaapi ./build/relwithdebinfo/kopaw/kopaw-player <h264-or-hevc-media> --backend vulkan --zero-copy on --no-audio --duration 5`。
在 Intel Iris Xe Mesa iHD + Mesa Vulkan 环境，默认自动选择同卡设备后该路径
已实测走通（无需 `KOPAW_VK_DEVICE`）；`KOPAW_VK_VALIDATION=1` 可用于本地校验层检查。

## 5. 停止与生命周期

- 自然结束：全部汇聚节点各入边收到 EOS → 引擎置 FINISHED → 事件回调通知宿主；
- 主动停止（`--duration`、窗口关闭、Ctrl-C 后续支持）：宿主调 `kopaw_graph_stop` →
  引擎先发节点级 stop 提示（Pa_Abort 等）→ 置 STOPPING 解除全部队列阻塞 → join →
  清点归还滞留帧 → free 时逐节点 `destroy`。
- 契约红线见 `docs/architecture.md` 第 4 节（所有权违规是本 MVP 调试中实际踩过的坑，
  已用单元测试 + 端到端运行双重验证）。

## 6. 已知限制（P1 刻意取舍；P2/P3 已消解项见上文）

- ~~单入边~~：P2 起响应式节点可声明多入边（`send_port`），自驱动节点多端口
  `recv_port` 依旧可用；tee 广播保持不变；
- 帧池对解码输出生效；demuxer 包帧仍为每包分配（体积小）；
- VAAPI 硬解表面可原生导出单对象 NV12/P010 DMA-BUF，直通本地 Vulkan 或
  KOPMS BUS；混合显卡/Mesa 环境按 DRM PCI ID 自动选择同卡 Vulkan 设备。导出失败
  会回退软拷贝，本地 Vulkan 导入失败后也会在下一帧切回 CPU 路径；跨厂商零拷贝
  仍不支持；
- 帧携带 range/matrix/transfer/primaries/HDR 元数据，渲染时按声明的传递函数
  走完整色彩管线（EOTF→色调映射→sRGB）；不再按高度猜矩阵；
- CUDA 原生导出覆盖 NV12/P010：一次显存内拷贝，消费方须与解码同一块 NVIDIA
  GPU；NV12/P010 以外的原生表面格式待按需扩展导出器；
- 图内仍未提供通用编码器节点；编码/封装目前集中在 `kopaw-transcode` 工具。
- 网络输入已在 transcode 路径可用，复杂协议重连策略和生产级 jitter buffer 仍待演进。

## 7. 演进路线

见 `docs/roadmap.md`（P2 已完成：多入边/工作窃取调度、VAAPI 与 CUDA 原生 DMA-BUF 导出和
KOPAW YCbCr 导入；色彩元数据/动态降级已落地，SDR DRM/KMS 直出已在真机 i915 上验证；
KOP Base 第一批模型/队列/时钟与 C ABI 已落地。后续集中于 KOPAW 服务化 daemon/多客户端
设备路由、通用编码/封装/采集/混音节点、HDR10 PQ sink 真机验证、swapchain 流水化与
KOPMS WM 单一事实源收敛）。
