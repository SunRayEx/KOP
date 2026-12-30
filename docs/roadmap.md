# KOP 路线图

## 现状（2026-12）：KOP Base 第一批 ✅ + M0/P1/P2 ✅ + P3-M1/M2.4/M3/M4 ✅

- ✅ 仓库骨架：CMake 超构建 + Corrosion + FetchContent 自包含依赖 + CI 友好预设
- ✅ **KOP 管线基线 `kopbase`（第一批，ABI 1.0）**：通用缓冲/节点/通道模型与校验、
  工作窃取调度器（Rust 公共 API，KOPAW 复用）、通用有界缓冲队列、单调插值时钟，
  cbindgen 生成 `kop_base_abi.h` 与 C++ ABI 回归测试；三系统边界/信任域/依赖图见
  [system-boundaries.md](system-boundaries.md)
- ✅ kopaw-core（Rust）：媒体图/有界帧队列/媒体时钟/池调度器，队列/时钟/调度由
  `kop-base` 兼容包装提供，单元测试（所有权/停止/EOS/tee/多入边/池调度全覆盖）
- ✅ KOPAW C ABI：cbindgen 生成 kopaw_abi.h（当前 v5.3：在 5.2 的版本/能力位、Handle
  媒体地址、插件输出绑定、引用计数、DMA-BUF 字段、Vulkan external memory 帧类型、
  send_port 多入边虚表、drm_fourcc、sink-done 之上新增显式色彩元数据与可选 HDR，
  能力位 `KOPAW_CAP_COLOR_METADATA`）
- ✅ C++ 节点：FFmpeg 解复用/解码/重采样，PortAudio 汇聚（主时钟），Vulkan 渲染
- ✅ kopaw-player：CLI 播放器，A/V 同步，`--kopms-bus` 零拷贝输出到 KOPMS 合成器
- ✅ KOPMS M1：Wayland/xdg-shell 最小服务端、nested OpenGL、wl_shm 生命周期和测试客户端
- ✅ KOPMS M3/M4：Vulkan GPU 场景合成、linux-dmabuf、explicit sync、帧回压（见下）

## P1：KOPAW 品质化 ✅（2026-08 完成）

- ✅ 帧池化：全局 FramePool（按 media_type+容量分桶，稳态解码输出零 malloc）；
  KopawFrame 引用计数（retain/release），媒体内存使用 `dma_buf_handle`，DMA-BUF
  fd 生命周期由最后一个 release 关闭
- ✅ tee 与多出边：同一输出端口可连多条边，引擎逐边 retain 广播、慢消费者整体背压；
  单入边约束保留（多入边混音属 P2 拉取式调度范畴）
- ✅ 硬解码：KOPAW_HWACCEL=auto|none|vaapi|cuda；探测 → 尝试 → 运行期优雅回退
  （get_format 二次协商返回软格式时动态切软解）。实测：HEVC 走 VAAPI 真硬解
  零回退；mpeg4 在 FFmpeg8 上运行期回退软解不中断播放
- ✅ OpenGL 后端：GL 3.3 core（glvnd 直链，无加载器依赖），双缓冲纹理 +
  letterbox + 垂直同步；`--backend opengl` / `KOPAW_BUILD_OPENGL=ON`
- ✅ letterbox + 窗口缩放：两后端统一 compute_letterbox；Vulkan 帧缓冲尺寸
  检测触发 swapchain/管线重建，最小化恢复
- ✅ 音频尾部修复：汇聚节点 EOS 记账改显式协议（kopaw_node_sink_done），
  音频在 ring 排空、全部样本真正播出后才触发 FINISHED
- ✅ 性能基线：每节点 delivered/busy_us/busy_max_us + 每链路 enqueued/dequeued/
  max_occ；kopaw_graph_stats_json 导出，player 退出时打印，
  KOPAW_STATS=1 时每 5s 周期打印

## P2：KOPAW 平台化 ✅（2026-09 完成）

- [x] P2.1 插件化节点：.so 动态加载、ABI 主/次版本与能力位协商、结构体校验、demo 节点和卸载测试
- [x] 多入边与 pull 式节点、工作窃取调度：ABI 5.2 增补 `send_port` 虚表与
  `KOPAW_CAP_MULTI_INPUT`；响应式节点可声明多入边（引擎单线程轮询各端口队列、
  按端口投递，EOS 逐端口终结）；自驱动节点多端口 `recv_port` 拉取补测试；
  工作窃取池调度（`KOPAW_SCHED=pool`）与多入边组合验证零泄漏
- [x] 硬解零拷贝：hw frames → DMA-BUF 导出 → Vulkan/KOPMS 导入。VAAPI 表面经
  `vaExportSurfaceHandle(DRM_PRIME_2)` 导出单对象双平面 NV12/P010
  （COMPOSED_LAYERS），帧携带 `drm_fourcc`/planes/引用计数，release 归还解码表面池；
  KOPAW Vulkan 后端按实际 format/modifier 建外部图像，优先用
  `VkSamplerYcbcrConversion`（BT.601/709/2020 模型）配合 `quad.frag`，在驱动不
  暴露 P010 转换特性位（如 Mesa Intel ANV 的 `0x1d001`）时自动回退 P010 手动
  双平面单平面视图采样（`path=manual-2plane` + `quad_yuv_manual.frag`）；
  `KopmsSinkNode` 可将原生 DMA-BUF 直接提交 BUS。 `--zero-copy on|off|auto`
  的 VAAPI 导出失败会回退系统内存路径；本地渲染端导入失败后下一帧回退 CPU。
  CUDA（CUVID）原生导出依赖 EGL 互操作，留待后续
- [x] P2.3 网络输入与转码：RTSP/HTTP(S)、超时/断连处理、过滤、编码、封装和文件输出
- [x] P2.4 lavfi 桥接：视频/音频过滤器节点、player `--filter` 和 transcode 过滤链

## P3：KOPMS 启动（见 docs/kopms-design.md）

- [x] M1 协议骨架：wayland-server + xdg-shell + wl_shm，握手/提交/callback/断连有 smoke test
- [x] M2.1 资源发现：DRM connector/encoder/CRTC/primary-plane 选择和能力快照（只读）
- [x] M2 防护骨架：DRM/KMS、seat/session 与 libinput 绑定保护（输入注入仍禁用）
- [x] M2.2 导入防护：显式 DRM session、PRIME FD→GEM、framebuffer RAII、modifier/fence 校验
- [x] M2.3 atomic 边界：property 快照、TEST_ONLY/modeset/page-flip API 和事件等待
- [x] M2.4 物理直出启动骨架：logind TakeDevice、DRM fd 接管、atomic TEST_ONLY、nested 回退和 udev 恢复
- [x] KOPMS-S/KOPMS-C BUS2LAYER：版本/能力协商、CONTROL/MEDIA 双 lane、窗口状态 ACK、
  seqpacket + SCM_RIGHTS、帧 release 和事件循环接入
- [x] M3 KOPAW 帧池与零拷贝（2026-09）：
  - KopawFrame v5.2 统一生命周期接口：CPU / DMA-BUF / Vulkan external memory 三类后端，
    `drm_fourcc`、固定 plane 元数据、acquire fence、引用计数与 release 回调
    （OwnedFrame 新增 external_release 资源归还钩子）；
  - `vk_dma_export`：Vulkan 图像导出 DMA-BUF（LINEAR modifier，跨设备可导入）+
    sync-fence acquire fence；图像池随帧引用归零回收；
  - KOPMS `vk_scene`：vkImportMemoryFdKHR 导入 RGBA 与单对象双平面 NV12/P010、
    多窗口 GPU 合成、每窗口一帧回压、present/fence 完成后才释放。YUV 路径用
    RGB identity 的 YCbCr 采样提取平面，采样返回格式通道原序 (Cr, Y, Cb)，
    由 `nv12.frag` 重排后应用有限范围 BT.601/709 矩阵；DRM 直出模式由
    page-flip 完成事件驱动释放；
  - 全部路径不复用 M1 CPU wl_shm。
- [x] M4 KOPMS-Wayland 融合（2026-09）：
  - zwp_linux_dmabuf_v1（v1-v3）：格式/modifier 协商、params → wl_buffer；
  - wl_buffer → KOPMS Handle：dmabuf wl_buffer 直接进入与 BUS 帧同一 Vulkan 场景；
  - linux-explicit-synchronization（unstable v1）：set_acquire_fence 有界等待 +
    get_release fenced/immediate 回送；
  - CONTROL WINDOW_ATTACH 把窗口树/焦点/剪贴板/ownership 与 native DMA-BUF 帧绑定，
    焦点窗口置顶、场景网格布局；
  - 多窗口 GPU 合成与帧回压（每窗口一帧，超出即 DROPPED）。

### P3-M3/M4 协议与验证

- HELLO 新增能力位：Handle（0x10）、modifier（0x20）、explicit-sync（0x40）；
  32 字节消息头、MEDIA/CONTROL 双 lane、SCM_RIGHTS 机制不变（协议 minor 1.1）。
- 测试：`kopms-m34-protocol`（malformed FD、重复 release、跨 session handle、
  fence 超时、异常退出、WINDOW_ATTACH、能力门控）与 `kopms-vk-dmabuf-roundtrip`
  （Vulkan 导出 → 跨设备导入 → 像素逐一比对；无 DMA-BUF 能力时跳过），以及
  `kopms-vk-nv12-scene`（LINEAR NV12 DMA-BUF 导入 → 合成 → 回读有限范围
  BT.601 结果；无 DMA-BUF 能力时跳过）。
- 输入/输出持久压测 `kopms-input-soak`：输入管线（nested GLFW 真实输入 + soak
  自驱动脚本）→ 反馈客户端渲染点击标记/键入字符；实测 8 轮 40 点击/104 键入/
  103 移动 100% 投递，合成器 fd 无泄漏。
- 验证环境：Mesa llvmpipe（软件渲染）、Intel Iris Xe + NVIDIA MX450 双显卡
  （导出/导入/合成实测在 MX450 上通过）；vkms 路径经 drm_buffer 导入防护层覆盖，
  真机 KMS 直出需 logind 会话（`--direct-drm`）。
- 基准：`kopms-dmabuf-bench`（提交→释放端到端延迟、wire+导入耗时、fence 等待、
  CPU 占用、回压丢失）。实测（320x240，MX450，offscreen）：
  submit→release 平均 2.2ms / p99 5.9ms，wire+导入 0.49ms，导出上传 0.42ms，
  CPU 84.7%，回压 20 dropped / 20 accepted。

## 后续

- [ ] **KOP Base 后续批次**：通用图执行运行时、节点生命周期引擎、本地跨进程
      transport/profile（受保护同机 IPC 与策略约束）、以及 KOPAW 媒体图向基线图模型迁移；
      当前基线只提供模型/C ABI 与调度、队列、时钟运行时，KOPAW 图引擎仍承担媒体图执行。
- [ ] **KOPAW 服务化**（PipeWire 类系统服务方向）：常驻 daemon/IPC、多客户端设备与路由、
      会话/权限、采集源、通用编码/封装节点、音频混音/路由；当前 KOPAW 是可嵌入实时 AV
      图引擎，尚无完整服务层，且不依赖 KOPMS 运行。
- [ ] **KOPMS WM 单一事实源**：Wayland/xdg 的窗口/焦点/剪贴板/输出状态唯一裁决；
      BUS2LAYER/CONTROL、KOPNET remote session、KOPAW 媒体流收敛为 WM 状态机输入或
      委托提交，去除平行权威状态；补齐 xdg move/resize/popup 与 surface region/transform 语义。
- [ ] **KOPNET 边界安全收敛**：受限独立进程的标准协议适配器、隧道内建认证/加密策略、
      外部协议不进入 KOP 核心进程；remote session 补齐输入注入、剪贴板数据、远程音频、
      文件传输与动态分辨率/多显示器；本地内部传输收敛为基线 transport/profile，
      不维护第二套内部 Channel 语义。
- [x] **Frequrnal 系统空间服务交接 v1.0**：通过独立的固定宽度 C ABI、JSON
      合同、`SYS_KOP_INFO` 探针和 `/bin/kopprobe` 建立能力/版本发现；KOP
      侧 `scripts/validate-frequrnal-handoff.py` 校验 ABI 布局、所需 syscall、
      安全策略与 `tools/kop-media` 入口归属，并接入 CTest。该阶段不改动
      KOPAW/KOPMS 媒体/显示 ABI，也不在未具备 capability-gated RPC 前宣称
      共享帧/音频环已可用。
- [x] **KOPNET 透明远程控制层**（见 docs/kopnet-design.md）：三层模型
      （应用 → Tunnel → ProtocolAdapter → Transport）已落地，隧道多路复用 /
      credit 回压 / SCM_RIGHTS fd 透传 / kopnet-relay（含 --stdio SSH 伙伴模式）/
      KOPMS remote_session（HELLO 协商、帧提交与 Retain/release 回路、
      控制请求/ack、错误 lane）均已通过 `ctest -R kopnet` 全套与端到端冒烟；
      net 节点帧信封（pts/宽高/stride/fourcc/modifier/色彩元数据 + 平面 fd）
      已完成 DMA-BUF 透传端到端验证；会话韧性层（断线自动重连 + Endpoint
      列表故障转移，逻辑通道跨重连保持）已落地并接入 net 节点与 KOPMS
      remote_session（服务端主动 GOODBYE / 断开时在途帧回放 DROPPED，重连后
      由应用重新协商继续提交）；RTP 适配器（RFC 3550 报文分帧、会话化 UDP、
      回绕序号丢包/重复统计、RTCP 复用跳过、MTU 守卫）已落地，`rtp://` URI
      支持 pt/clock/ts_step/fps/ssrc 参数；隧道协议 version 2 已将 channel ID
      扩展为 16bit；SDK 已将 KOPNET 定义为网络传输管线入口，支持主/备用 URI、
      自动故障转移、按 kind 的 Stream/Datagram 通道和发送/接收字节统计；剩余
      RTC/RDP 适配器需 DTLS-SRTP/ICE 栈，离线环境不可引入
- [x] KOPMS 显示输出配置接口：支持高分辨率、缩放、HDR 模式及 sRGB、DCI-P3、
      WGC、Rec.709、Rec.2020、NTSC、Display-P3、ACES 色域名称和输出映射配置；
      window/Vulkan 路径已完成 HDR10 swapchain、可选 HDR metadata 与 SDR 回退。
      KMS backend 已补齐 connector EDID/CTA-861 HDR Static Metadata 解析、混合显卡
      自动选择带 connected 输出的 DRM card，以及直出 HDR10 能力协商（EDID PQ、
      `HDR_OUTPUT_METADATA` property、primary plane AB30、Vulkan 10-bit 目标）。
      直出合成目标支持 A2B10G10R10/PQ，KMS blob 修正为与内核 `hdr_output_metadata`
      完全同构的 32 字节布局（`R,G,B` 原色序、`eotf=2`、SDR 提交 blob ID `0` 清除
      残留 HDR），`Colorspace` 按枚举名解析 `enums[i].value`（兼容 i915 下标≠值），
      每次 flip 同步 `Colorspace` 与 `HDR_OUTPUT_METADATA`；首次 HDR flip 先
      `TEST_ONLY`（回退带 `ALLOW_MODESET`），非 pending 呈现失败时原地降级 SDR
      目标继续显示；元数据按字段块跨项合并（SDR overlay 不覆盖视频元数据，
      `MaxCLL=0` 与缺白点的部分 MDCV 不污染有效值）。`AddFB2` 导入区分
      `LINEAR=0` 与 `INVALID=0x00ffffffffffffff`（后者绝不传给
      `AddFB2WithModifiers`，未指定 modifier 时回退 legacy `AddFB2`）。
      `kopms-hdr-metadata`、`kopms-drm-kms-test`、`kopms-drm-buffer-test` 与
      扩展后的 `kopms-vk-nv12-scene` 覆盖 EDID/回退/blob 字节布局/Colorspace 解析/
      10-bit 直出像素回读/原地降级，真实 HDR 显示器上的 page-flip 验证仍待具备
      PQ 能力的设备（本机内屏 EDID 仅 SDR）
- [x] Mesa/混合显卡同卡零拷贝与 P010 手动双平面回退：VAAPI render node 的 DRM
  PCI ID 传入播放器 Vulkan 后端优先选择同卡 GPU；KOPMS 自动选中第一个具备
  connected 输出链路的 KMS card 并选择同 PCI ID 的 Vulkan 设备。Intel Iris Xe
  Mesa iHD + Mesa Vulkan 实测 VAAPI H.264 零拷贝播放及 `--kopms-bus` 181 帧提交
  0 丢弃/拒绝；针对 ANV P010 `drmFormatModifierTilingFeatures=0x1d001` 不支持
  `VkSamplerYcbcrConversion` 视图的问题，KOPAW 与 KOPMS 均实现 `MUTABLE_FORMAT` +
  `VkImageFormatListCreateInfo` + PLANE_0 `R10X6_UNORM_PACK16` / PLANE_1
  `R10X6G10X6_UNORM_2PACK16` 单平面视图的手动采样路径（KDF 逆矩阵 + 色度站点相位
  UV 偏移在 `quad_yuv_manual.frag` 内完成），并修复所有 Vulkan 设备创建时未启用
  `samplerYcbcrConversion` feature、`COLOR_BIT` 多平面 barrier 与 `quad.vert`
  `uv = pos` 上下颠倒问题。Intel ANV 实测 HEVC 10-bit P010 HDR10 VAAPI 零拷贝播放
  121 帧 0 丢弃（`path=manual-2plane`），`kopms-vk-nv12-scene-test` 在 ANV 手动路径
  与 NVIDIA 转换路径的像素误差均 < 2/255（HDR10 < 3/1023）
- [x] 硬解零拷贝跨后端：CUDA（NVDEC）原生导出已实现——同卡 Vulkan 分配
  `OPAQUE_FD|DMA_BUF` 双句柄的 LINEAR NV12/P010 显存，CUDA 导入后设备内
  拷贝（不经系统内存），消费方经 DMA-BUF 导入。要求消费方与解码同一块
  NVIDIA GPU（实测 Intel 导入 NVIDIA DMA-BUF 触发 device lost，跨厂商不受
  支持）。GeForce MX450 + 驱动 620 上合成 CUDA 帧导出经同卡 Vulkan 回读
  逐字节一致（`kopaw-cuda-export`）；该驱动未开放此 GPU 的 NVDEC，真实
  解码端到端链路待在具备 NVDEC 的环境验证
- [x] CUDA/CUVID 硬件解码路径：按 FFmpeg codec 配置探测、CUDA device 初始化、
  硬件帧下载与软件转换已实现；外部 NVIDIA RTX 5060 环境实测可用。
  该验证不代表所有 GPU、codec/profile 均支持；原生 DMA-BUF 导出见上一条
- [ ] NV12/P010 之外的原生表面格式按需扩展导出器
- [x] 播放器本地 Vulkan 导入失败时动态回退 CPU 路径：RenderNode 丢弃失败的
  外部帧并通知 VideoDecoderNode 关闭原生输出，后续帧走系统内存
- [x] 色彩管线：range/matrix/transfer/primaries/HDR 元数据已纳入帧与 BUS 契约，
  渲染侧按声明的传递函数走 EOTF → HDR 色调映射 → sRGB OETF；PQ/HLG 以内容
  声明峰值（MaxCLL/mastering）为锚映射到 SDR 目标。KOPMS `nv12.frag` 修正为
  精确 KDF `2(1-Kr)/2(1-Kb)` 系数、`2*cs` 色度分母与 `2^(n-1)/(2^n-1)` 全范围
  中点；`kopms-vk-nv12-scene` 除 BT.709/PQ 探针外，新增垂直非对称方向探针与
  非中性色度 P010 多色度站点/范围的逐像素 CPU 参考校验
- [x] HDR10 交换链与显示能力协商：KOPAW 与 KOPMS window Vulkan 路径在表面提供
      A2B10G10R10+ST.2084 且 swapchain colorspace 扩展可用时启用 HDR10，设备支持时
      动态提交 mastering/MaxCLL/MaxFALL metadata；不支持或创建失败时安全回退 SDR。
      HDR10 输出统一到绝对亮度 cd/m² 后过原色矩阵（BT.709/Display-P3→Rec.2020，
      从色度坐标推导验证）再 ST.2084 PQ 编码，应用侧不做色调映射。窗口静态元数据
      由共享头 `kop/hdr_metadata.hpp` 统一生成与按字段块合并：默认 Rec.2020/D65、
      peak_nits（KOPAW 1000）、mastering min 0.005 cd/m²，缺失的 MaxCLL/MaxFALL
      回退 mastering max；交换链创建/重建（Auto 升级、缩放、OUT_OF_DATE）后重新
      提交 `vkSetHdrMetadataEXT`，KOPMS 每帧合并全部窗口项后至多提交一次，覆盖
      CLL-only、亮度-only MDCV 与无 side data 帧。Intel ANV 实测 HEVC P010 HDR10
      窗口播放 61 帧 0 丢弃（HDR10 交换链）与 `--hdr on` SDR 内容输出路径
- [x] KOPMS DRM 直出合成结果真机 page-flip 验证（logind + Intel i915）：
  TTY4 上以真实 active session 通过 `TakeControl`/`TakeDevice` 取得已为 master 的
  授权 fd，3200x2000@90Hz 内屏完成 atomic modeset、持续 SDR page-flip/page-flip
  event（625 次/5s 级）、BUS2LAYER 帧链路与干净退出；同时修复默认 1280x720 场景在
  3200x2000 mode 上 page-flip `ENOSPC`（场景分辨率跟随 mode，且 page-flip 显式提交
  destination/source plane geometry），关闭/暂停前有界等待 pending flip 后 disable
  输出并关闭 fd，再确认 `PauseDeviceComplete`。`kopms-drm-kms-test` 覆盖
  `compute_plane_geometry()` 的 native/scaled/非法尺寸边界。直出呈现按
  `composite_serial()` 串行化且失败时把窗口项退回 pending；DRM event source 随
  fd/状态切换重新挂接；`--direct-smoke` 已在真实 i915 直出链路上验证首帧
  page-flip，BUS2LAYER 多帧直出验证 901 帧交付 0 丢弃；`kopms-vk-nv12-scene-test`
  覆盖合成串行化、requeue 释放契约和纯背景合成。
- [ ] KOPMS HDR10 直出真机验证（需具备 PQ 能力的 sink 或 vkms）：已完成 DRM fd
  接入 Wayland event loop、pending framebuffer 生命周期隔离、默认 KMS card 扫描、
  10-bit HDR 合成目标、32 字节 `HDR_OUTPUT_METADATA` blob 与 Colorspace 每次 flip
  同步、首次 HDR `TEST_ONLY` 与原地 SDR 降级；仍需验证 HDR format/modifier/stride、
  HDR InfoFrame 实际呈现以及 HDR↔SDR 切换时显示器状态。
