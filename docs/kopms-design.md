# KOPMS 设计（Kongar Pipe Monitor Server）

> **状态：P3-M1/M2.4 已完成；M3/M4 零拷贝与 Wayland 融合已落地。**
> M1 的 nested `wl_shm` 路径只用于协议验证，KOPAW 帧与 dmabuf wl_buffer 走
> Vulkan GPU 场景，两条路径永不交叉。
>
> KOPMS 是通用 Wayland/xdg 桌面合成器：**Wayland/xdg 的 WM 状态（窗口、焦点、剪贴板、
> 输出）应为唯一事实源**；BUS2LAYER/CONTROL、KOPNET remote session 与 KOPAW 媒体流
> 只能作为 WM 输入或向 WM 委托提交，不得绕过 WM 维护平行权威状态。KOPMS 不依赖
> KOPAW 服务即可独立启动，KOPAW 也不依赖 KOPMS；两者仅在同时运行时经基线本地链路
> （当前过渡为 BUS2LAYER/SCM_RIGHTS）直连数据面。

## 路线决策

**Wayland 兼容合成器**：KOPMS 实现 Wayland 协议服务端（合成器），现有 Linux 图形应用
直接连接运行，生态兼容最好；对标 wlroots/weston 的分层，而不是另起炉灶的自有协议
（自有协议再兼容的生态成本已被 Wayland 历史证明不合理）。

## 架构草图

```
┌──────────────────────────────────────────────────────────────┐
│ KOPMS 合成器进程                                               │
│  Wayland 协议层：wayland-server + xdg-shell/wl_shm/seat        │
│    + linux-dmabuf + explicit-sync（WM 状态唯一事实源）          │
│  会话/输入层：libinput 保护 + seat/logind 会话与设备授权         │
│  KOPMS-S/C BUS2LAYER：CONTROL 控制面 + MEDIA 原生帧零拷贝       │
│  合成核心：Vulkan vk_scene（RGBA/NV12/P010 导入、色彩/HDR 管线） │
│  输出：nested 窗口 / DRM/KMS atomic modeset + page-flip 直出     │
├──────────────────────────────────────────────────────────────┤
│ 系统库：Wayland / Vulkan / DRM / libinput / systemd-logind      │
└──────────────────────────────────────────────────────────────┘
```

## KOPMS-S/C 与 BUS2LAYER

KOPMS-S 和 KOPMS-C 使用独立于 Wayland 的本地 `AF_UNIX/SOCK_SEQPACKET` socket。
它们共享 compositor 的 `wl_event_loop`，因此 KOPAW 帧提交不需要额外通信线程：

```
KOPAW producer
    │ KopmsFrameDescriptor（DMABUF planes + acquire fence）
    ▼
KOPMS-C API ── BUS2LAYER: seqpacket + SCM_RIGHTS ──► KOPMS-S session
                                                        │
                                                        ▼
                                             compositor frame sink
Wayland client ── Wayland protocol ────────────────────┘
```

BUS 层固定 32 字节 little-endian 消息头，包含 magic、主/次版本、类型、flags、
方向序列号、payload 字节数和 ancillary FD 数量。当前协议 minor 为 1.2：
HELLO/HELLO_ACK 协商能力位与上限；FRAME_SUBMIT 只传帧元数据，平面和 acquire fence
通过 FD 索引引用，禁止把 raw 指针或 CPU `wl_shm` 内容塞入 BUS。基础
FRAME_SUBMIT 前缀为 160 字节，1.2 对端协商
`KOPMS_PROTOCOL_CAP_COLOR_METADATA` 后可追加 80 字节色彩/HDR tail（总计 240
字节）；旧 1.1 对端仍可只发送基础前缀。KOPMS-S 在校验结构体大小、媒体类型、
平面/FD 索引、modifier 和 fence 后发送 FRAME_RELEASE。

KOPMS-C 在提交前 retain descriptor，在收到 release 后调用 descriptor 的 release；
KOPMS-S 负责收到的 FD，直到同步 release 或 session 关闭才释放。服务端 handler
可以选择立即 Release 或 Retain，后者通过 `release_frame(session_id, frame_id)`
完成显式所有权转移。

### BUS2LAYER 双流

KOPMS 把控制状态和媒体帧放在同一可靠的 BUS 连接上，但在协议头中分为两个 lane，避免
窗口管理事件和高带宽帧提交共享一套语义：

```
D-Bus / desktop control producer
        │ 可替换的 KOP 控制适配器
        ▼
KOPMS-C CONTROL_COMMAND ── CONTROL lane ──► KOPMS-S
        │                                      │
KOPAW/GPU producer ── FRAME_SUBMIT ─ MEDIA ───┘
                                               │
                                  window tree / focus /
                                  clipboard / ownership
```

`CONTROL_COMMAND` 使用有界的结构化 payload，当前支持窗口创建/销毁、父子关系、输入焦点、
剪贴板所有者、ownership 状态和窗口 attach，并以 `CONTROL_ACK` 返回请求序列、状态码和
generation。控制状态在 session 关闭时清理；父级循环、越权操作和带活动子窗口的销毁会
返回冲突或权限错误。当前仓库只提供 KOP 控制适配边界，不把 libdbus 作为硬运行时依赖；
D-Bus 方法到该 payload 的映射由上层适配器负责。

> **事实源约束（现状与目标）**：当前 BUS2LAYER `CONTROL_COMMAND` 与 Wayland/xdg
> 状态机尚未完全收敛为单一权威窗口状态，属于过渡兼容控制通道；后续控制请求必须进入
> 同一个 WM 状态机并以其 ACK/generation 为准。不得新增与 Wayland 并行的第二份权威窗口
> 状态，媒体帧只能提交到由 WM 拥有生命周期的 surface/窗口，不能自行创建、移动、定焦
> 或改变窗口树。

`FRAME_SUBMIT`/`FRAME_RELEASE` 始终使用 MEDIA lane。两条 lane 共享单调递增的端点序列号、
HELLO 能力协商和 `SCM_RIGHTS` 传输，但控制 payload 不携带 FD，媒体 payload 只通过 FD 索引
引用 DMA-BUF/fence。这使 KOPMS-Wayland 可以继续在同一 `wl_event_loop` 中服务 Wayland 客户端，
同时让 KOPAW 的 native frame sink 走独立的 GPU 帧生命周期。

媒体帧不在 BUS 中传裸指针。`KopawFrame` 和 `KopmsFrameDescriptor` 使用
`uint64_t dma_buf_handle`：SINGLE 的 CPU 句柄只是当前进程地址别名；HYBRID 的句柄
在服务端读取 `SCM_RIGHTS` 后由本地 DMA-BUF FD 物化。客户端的数字 FD 不能跨进程复用，
服务端只在保持对应 FD 生命周期期间暴露该句柄。

### KOPMS 显示输出配置接口

KOPMS 提供 `kopms::DisplayConfig`（`platform/display_config.hpp`）作为输出配置
边界，统一描述高分辨率、窗口缩放、HDR 和输出色域：

- `width` / `height`：输出像素分辨率；
- `scale`：逻辑窗口到输出像素的缩放因子，范围为 `(0, 8]`；
- `hdr`：`off`、`auto`、`hdr10`、`hlg`；
- `color_space`：`srgb`、`dci-p3`、`wgc`、`rec.709`、`rec.2020`、`ntsc`、
  `display-p3`、`aces`；
- `sdr_white_nits` / `peak_nits`：SDR 参考白和输出峰值亮度。

compositor 命令行和环境变量入口：

```text
--resolution 3840x2160
--scale 2.0
--colorspace display-p3
--hdr auto
KOPMS_COLORSPACE=rec.2020 KOPMS_HDR=hdr10
```

未显式指定 `--drm-device`/`KOPMS_DRM_DEVICE` 时，compositor 扫描 `/dev/dri/cardN`
并选择第一个具备 connected 输出链路的 KMS card（混合显卡上不会固定落到无显示
输出的 card0）；Vulkan 场景通过 `/sys/class/drm` 的 PCI vendor/device 优先选择
同卡 GPU。`KOPMS_VULKAN_DEVICE_NAME` 仍可按设备名覆盖。

Vulkan 合成器将输入帧的 transfer/primaries 转换到配置的输出模式；SDR 输出使用
sRGB OETF，HDR10/auto 使用 PQ 输出路径。DCI-P3、WGC、NTSC 和 ACES 的名称与能力
可被配置和协商，其中当前 Vulkan shader 使用最接近的标准原色矩阵（P3 或
Rec.2020）作为落地映射，不会宣称显示器 EDID 已支持这些色域。

DRM 直出读取 connector 的 EDID blob，解析 CTA-861 HDR Static Metadata Data Block
（PQ/HLG/Static Metadata Type 1），并检查 `hdr_metadata_ready()`（`HDR_OUTPUT_METADATA`
property 就绪）与 primary plane 的 `'AB30'`（`0x30334241`）支持；合成目标为
`VK_FORMAT_A2B10G10R10_UNORM_PACK32`，SDR 为 `'AR24'`（`0x34325241`）/
`B8G8R8A8_UNORM`。满足条件且请求 Auto/HDR10/HLG 时启用 10-bit PQ 合成目标，每次
page-flip 同步提交 `Colorspace` 与 `HDR_OUTPUT_METADATA`（SDR 帧也会清回 SDR）：

- **32 字节 blob 与字段顺序**：`HDR_OUTPUT_METADATA` 的内核 UAPI 类型是
  `struct hdr_output_metadata`（`uint32_t metadata_type` + 26 字节
  `hdmi_metadata_type1` + 2 字节对齐填充 = **32 字节**），不是裸的 26 字节
  infoframe；长度不符会被 `drm_property_replace_blob_from_id` 以 `-EINVAL`
  拒绝。`HdrOutputMetadataBlob` 用 `static_assert` 锁定 32 字节及各字段相对
  `drm_mode.h` 的偏移（`metadata_type=0` 在 0，`eotf=2`（ST2084）在 4，
  descriptor 在 5，primaries 在 6..17，白点在 18..21，mastering 亮度在 22..25，
  `max_cll`/`max_fall` 在 26..29，填充 30..31）。`display_primaries` 顺序是 DRM /
  HDMI InfoFrame 的 **R, G, B**（注意 HEVC MDCV SEI 与 VAAPI `VAHdrMetaDataHDR10`
  是 G, B, R，KOPAW ABI `KopawHdrMetadata` 与 FFmpeg `AVMasteringDisplayMetadata`
  已是 R, G, B）。单位：色度坐标 `0.00002`，mastering max 为 `1 cd/m²`（ABI
  milli-cd/m² `/1000`），mastering min 为 `0.0001 cd/m²`（ABI milli-cd/m² `×10`
  并截断到 `uint16_t`），MaxCLL/MaxFALL 为 `1 cd/m²`。把 `HDR_OUTPUT_METADATA`
  属性值设为 **blob ID `0`** 即清除 blob（内核将属性清为 NULL）。
- **Colorspace 枚举按名称取值**：DRM 枚举属性的枚举下标不等于 UAPI 枚举值
  （如 i915 的 `BT2020_RGB` 下标为 8、`.value` 为 9，`Default` 值为 0），必须遍历
  `property->enums[i]` 按 `name` 取 `enums[i].value`
  （`colorspace_enum_value_from_list` / `property_enum_value`），找不到时回退
  `Default=0` / `BT2020_RGB=9`。
- **元数据跨项/跨字段合并**：`kop::merge_frame_hdr_metadata`（共享头
  `common/include/kop/hdr_metadata.hpp`，`kopms::merge_frame_hdr_metadata` 为
  包装）按 MDCV 原色组（要求白点非零）、MDCV 亮度（要求 `max_luminance > 0`）
  和 CLL（要求 `max_cll > 0`）三个独立块合并到场景累计的 `hdr_content_color`。
  不携带 HDR side data 的 SDR 层（如 OSD 窗口）不会覆盖视频的 mastering 元数据，
  只带 CLL 或只带亮度的部分 MDCV 也不会把另一组清零。DRM 直出与窗口
  `vkSetHdrMetadataEXT` 共用 `kop::build_hdr10_metadata`：缺失块回退
  Rec.2020/D65、`display.peak_nits`、mastering min 0.005 cd/m²，未声明或为 0 的
  MaxCLL/MaxFALL 回退 mastering max。窗口路径在交换链创建/重建时即使尚无带 HDR
  side data 的帧也提交默认元数据；每帧合并完全部窗口项后至多调用一次
  `vkSetHdrMetadataEXT`（CLL-only、亮度-only MDCV 与无 side data 帧均覆盖），
  `switch_to_sdr` 清空累计值。`kopms-hdr-metadata-test` 与 `kopaw-vk-hdr-test`
  覆盖默认值、字段块合并、单位换算与 `VkHdrMetadataEXT` 映射。
- **安全上线与原地 SDR 降级**：首个 HDR10 flip 先 `DRM_MODE_ATOMIC_TEST_ONLY`
  （失败则再测 `TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET`，若后者通过则后续
  HDR commit 均带 `ALLOW_MODESET`），通过后才真正 `NONBLOCK | PAGE_FLIP_EVENT`
  提交。直出 `page_flip` 非 pending 失败或合成结果导入失败时，若仍处于 HDR 模式，
  compositor 调用 `VulkanScene::downgrade_hdr_to_sdr`（内部 `switch_to_sdr`）
  原地重建 `B8G8R8A8` 目标、render pass 与全部输出管线（保留 DSL/sampler、
  pending Item 的描述符和帧释放契约），清空退避计时立即按 SDR 重新呈现，避免
  HDR 扫描被内核拒绝后无限退避黑屏。SDR 或 bootstrap modeset 一律提交
  `Colorspace=Default` 与 `HDR_OUTPUT_METADATA=0`，消除前一 DRM master（如桌面
  合成器）残留的 HDR 信号。`composite_modifier()`（LINEAR=0 或
  `kDrmFormatModInvalid`）随合成结果传给 `DrmDmabufImportRequest`。
- 当前直出只有 HDR10/PQ 编码路径，HLG 配置也仅在 sink 声明 PQ 时走 HDR10，否则回退
  SDR。窗口 swapchain 路径仍以 surface 报告的格式/色彩空间能力协商 HDR10。

### 帧色彩契约（KOPAW ABI 5.3 / BUS minor 1.2）

`KopawFrame`、`KopmsFrameDescriptor` 和 BUS `FRAME_SUBMIT` 使用同一份
`KopawColorMetadata`：

- `range` 明确 limited/full；`matrix` 明确 BT.601、BT.709、BT.2020 NCL（以及
  可被识别但当前拒绝的 BT.2020 constant-luminance）；
- `transfer`、`primaries` 和 `chroma_location`（center/left/top/topleft 等）
  随帧保留；
- `hdr` 可携带 mastering-display 与 content-light（MaxCLL/MaxFALL）数据，
  由 `flags` 标记是否存在。

色彩字段是结构体尾部扩展，读取前必须检查 `struct_size`；BUS 只有在 HELLO
交集包含 `KOPMS_PROTOCOL_CAP_COLOR_METADATA`（0x80）时才发送/接受 tail。
因此 1.1 或不支持该能力的 peer 仍可使用 160 字节前缀，但 YUV 原生帧不能
用缺省值补齐色彩信息。任何渲染器都不得根据宽高（例如“≥720 行就是 BT.709”）
推断矩阵或范围。

KOPMS Vulkan 场景目前对双平面 NV12/P010 接受 limited/full、BT.601/709/2020
NCL，以及 center/left/top/topleft 色度位置；unknown 色度位置按 center 处理。
未知 range/matrix、BT.2020 constant-luminance、bottom/bottom-left 色度位置会
拒收该原生帧并返回 `FRAME_RELEASE_REJECTED`，生产端随后切换 CPU 路径。传递
函数、原色和 HDR side data 会原样保留；默认合成目标是 SDR（sRGB 编码的 8-bit
UNORM 缓冲），片段着色器按帧声明的 transfer 走完整色彩管线：EOTF 线性化 →
（PQ/HLG 时以内容声明峰值为锚做色调映射）→ sRGB OETF 编码。DRM 直出启用 HDR10
后目标改为 A2B10G10R10 并以 PQ 输出，应用侧不做色调映射；SDR 目标遇到 PQ/HLG
帧会记录一次告警，说明只做了 SDR 色调映射、不是完整 HDR 输出链。transfer 未声明
（UNKNOWN）时整条管线直通，不做任何推断。

compositor 默认发布 `<wayland-socket>.bus`，也可以用 `--bus-socket NAME` 或
`KOPMS_BUS_SOCKET` 指定。M3/M4 handler 会把 BUS 帧交给 Vulkan 场景，导入时校验
实际 format/modifier、内存类型和 acquire fence；场景导入失败立即回 `REJECTED`，
回压则回 `DROPPED`，不会把失败帧误送到 nested `wl_shm`。Wayland 客户端的
`wl_shm` 仍是独立的协议验证路径，linux-dmabuf 则与 BUS 共用 Vulkan 场景。

`KOPMS_GPU_MODE=SINGLE|HYBRID` 在 compositor 启动时解析。缺省为 SINGLE，非法值
回退并记录警告；模式只改变句柄解释和校验策略，不改变 BUS2LAYER 的消息头、ring 或 FD
索引编码。M2.1 完成只读资源发现：KOPMS 复制 connector、encoder、CRTC、mode 和
primary plane 元数据，并用兼容性算法选出一个 connected output。M2.4 的 direct-DRM
模式在授权 fd 上创建黑色 dumb bootstrap buffer，完成 atomic `TEST_ONLY` 后执行初始
modeset；M3 之后合成结果另经 `DrmDirectOutput::present_dmabuf()` 走
AddFB2 + atomic page-flip，flip 完成事件到达后场景才释放参与合成的帧。
当前 compositor 将 DRM fd 纳入 Wayland event loop；当前扫描帧与 pending 帧
分离，page-flip event 到达后才转移 framebuffer 并释放场景帧。

与 KOPAW 的协同点（也是混编架构的收益）：

1. **共享渲染后端**：KOPAW 的 `IRenderBackend`（Vulkan 优先）即 KOPMS 的场景渲染基座；
2. **共享缓冲语义**：KOPAW 帧池化后引入 DMA-BUF 导出，KOPMS 合成器可零拷贝合成
   管线帧（录像、画中画等场景）；
3. **时钟体系复用**：KOPAW 的媒体时钟与合成器的呈现时钟统一在 vkQueuePresent 节拍上。

## P3-M1 已实现

- `kopms-compositor` 发布 `wl_compositor`、`wl_shm`、`wl_output`、`wl_seat` 和
  `xdg_wm_base` 的最小可用集合；嵌套输出使用 GLFW + OpenGL 3.3。
- `KOPMS-Wayland` 与 KOPMS-S 共用 compositor 事件循环：Wayland 兼容面负责协议对象和
  `wl_shm` 验证，KOPMS-S/C 负责 BUS2LAYER 的控制与 native 媒体面；两者不共享 CPU buffer
  的所有权契约。
- `xdg_surface.configure` 使用服务端生成的 serial，客户端必须先
  `ack_configure`；无效 serial 会触发协议错误。
- 客户端提交的 `ARGB8888/XRGB8888` `wl_shm` 内容在 compositor 内同步复制到纹理，
  复制完成后发送 `wl_buffer.release` 并完成 `wl_surface.frame` callback。
- 客户端退出触发正常断连日志，不把连接关闭误报为 compositor 错误。
- `kopms-test-client` 和 `kopms-protocol-smoke` 覆盖握手、提交、callback 和断连；
  `kopms-bus-test` 覆盖 lane、控制 ACK、窗口层级冲突和媒体帧 release；
  `kopms-dmabuf-client-test` 用真实 Wayland 客户端进程跨 socket 验证
  dmabuf→场景→release/explicit-sync 全链（双轮、fenced release）。
- `wl_seat` 公布 pointer+keyboard 能力：`get_pointer`/`get_keyboard` 返回真实资源对象；
  未公布 touch 能力时 `get_touch` 按协议返回 `WL_SEAT_ERROR_MISSING_CAPABILITY`
  协议错误并断开该客户端，不创建空实现资源（空实现会让客户端请求/释放时触发
  libwayland-server abort；见 `kopms-seat-touch-client` 回归）。
- **输入事件管线**（`compositor/input_state.cpp`）：nested 输出的 GLFW 真实输入
  （光标/鼠标按键/键盘）与 soak 自驱动共用同一管线，按 wl_pointer/wl_keyboard
  协议投递（enter→motion→button→frame；键盘 keymap（xkbcommon evdev/us）→
  modifiers→key，v5+ 指针每批事件带 frame）。指针聚焦 = 最近提交内容的 xdg 主
  surface 的 1:1 内容矩形；键盘焦点跟随点击。键码映射为真实 QWERTY evdev 布局
  （`keymap_table.hpp`，与反馈客户端共享——字母键码非字母表序）。
- **输入/输出持久压测**（`kopms-input-soak`）：合成器以 KOPMS_INPUT_SOAK 自驱动
  多轮"移动扫掠+点击+键入"脚本 → `kopms-input-client` 渲染点击标记/键入字符
  （GUI 反馈回路闭合）→ 测试核对注入/接收计数（实测 8 轮 40 点击/104 键入/
  103 移动 100% 投递）与合成器 fd 稳定性（无泄漏）。
- 真实客户端可达的全部请求必须有处理器（xdg_toplevel 状态类、wl_surface 的
  region/scale/transform、wl_region.add/subtract、wl_pointer.set_cursor、
  xdg_popup/xdg_positioner、各 destroy）：NULL 处理器触发 libwayland
  `wl_abort`，整个合成器进程终止——见 architecture.md 关键约定第 10 条。
- 兼容性实测：`wayland-info`、`kopms-test-client`（232 帧动画）、GTK3 demo
  ——真实第三方应用连接、xdg 握手、ARGB8888 shm 内容连续提交渲染、buffer
  release 与 frame callback 全链稳定。keyboard keymap 已落地并通过输入管线
  验证；GL 加速（EGL dmabuf v4 feedback）仍属后续里程碑。

## P3-M2.1 资源发现与防护边界

- `DrmKmsGuard::discover()` 只打开指定 primary node，复制 connector/encoder/CRTC/plane
  值快照，并选择完整的 connector → encoder → CRTC → primary-plane 链路；`--probe-drm` 或
  `KOPMS_PROBE_DRM=1` 不会取得 DRM master、修改 connector 或执行 modeset。
- 已连接 connector 优先于 unknown connection；首选 mode 优先；没有兼容 primary plane
  时拒绝选择，避免把错误延迟到 DMA-BUF 导入阶段。
- 快照不携带 libdrm 资源指针或 fd，方便后续加入 session/seat 生命周期，也让选择逻辑可
  在无 GPU 的 CI 中测试。
- `LibinputGuard` 通过 `--enable-input` 或 `KOPMS_ENABLE_INPUT=1` 明确启用，
  绑定 `seat0`（可用 `--seat`/`KOPMS_SEAT` 覆盖），当前只排空事件，不向客户端注入输入。
- 缺少 libdrm/libinput 时仍可编译，启动路径会记录降级原因并保持 nested 输出。

## P3-M2.2 DMA-BUF 导入边界

- `DrmKmsSession` 将 DRM fd 的 open、显式 `acquire_master`、`drop_master` 和 close 分开；
  打开 session 不会隐式抢占 DRM master，调用方必须先获得 seat/logind/seatd 授权。
- session 在自己的 DRM file description 上单独启用 atomic client capability；不能把另一个
  fd 的 capability 快照当作当前 session 的状态。
- `DrmDmabufImportRequest` 只借用输入 DMA-BUF/fence fd；`import_dmabuf_frame()` 先校验
  media type、尺寸、plane、primary-plane 格式、stride、modifier 和 fence，再执行
  `PRIME_FD_TO_HANDLE` 与 `drmModeAddFB2*`。GEM handle 和 framebuffer 由
  `DrmImportedBuffer` 按引用生命周期释放。
- explicit sync_file fence 使用有界 `poll()` 等待；timeline fence 暂不伪装成已支持。
  importer 不关闭借用 fd，server 必须在 frame release 前保持它们有效。
- 该模块目前是可测试的导入防护层；Vulkan 场景负责 GPU 合成导入，物理直出仍先
  通过 bootstrap buffer 和 TEST_ONLY 验证输出生命周期，不把未经合成的 KOPAW
  DMA-BUF 直接提交到物理输出。
- `DrmKmsSession::test_modeset()` 使用 `DRM_MODE_ATOMIC_TEST_ONLY`；只有显式调用
  `modeset()` 后通常才调用 `page_flip()`；后者通过 DRM event fd 等待完成回调，并阻止
  在 event 未完成时释放 master。

## P3-M2.3 Atomic transaction 边界

- 资源快照会复制 connector 的 `CRTC_ID`、CRTC 的 `ACTIVE/MODE_ID` 和 primary plane
  的 framebuffer、CRTC/source geometry property id；缺少任一必需 property 时不会生成
  可提交的 atomic output。
- `DrmKmsSession::test_modeset()` 生成 mode blob 并使用 `DRM_MODE_ATOMIC_TEST_ONLY`；
  `modeset()` 使用 `ALLOW_MODESET`，`disable_output()` 先关闭 CRTC/plane 再释放
  framebuffer。`page_flip()` 除更新 primary plane 的 `FB_ID` 外，还显式提交
  CRTC/source geometry（destination 填满选中 mode，source 按 framebuffer 尺寸以
  16.16 表达，`compute_plane_geometry()` 统一校验），避免继承 bootstrap 或不同尺寸
  帧遗留的 plane 矩形。每次 flip 同步提交 `HDR_OUTPUT_METADATA`（HDR 为 32 字节新
  blob，SDR 为 `0`）与 `Colorspace`（按枚举名解析出的 `BT2020_RGB` 或 `Default`），
  并通过 `drmHandleEvent()` 转发完成回调；HDR 首次提交前先做 `TEST_ONLY`（必要时带
  `ALLOW_MODESET`）验证。
- 所有提交 API 都只由显式 direct-DRM 启动路径调用，默认 nested compositor 不会取得
  master。`acquire_master()` 先检测 `drmIsMaster(fd)`：logind `TakeDevice` 返回的 fd
  已由 logind 设为 master，直接采用且不会再次调用 `drmSetMaster()`（否则因 fd 属于
  logind 而 `EACCES`），暂停/关闭时也由 logind 释放；只有 unmanaged 路径自行
  `drmSetMaster()` 并在关闭时 `drmDropMaster()`。本机 Intel i915 内屏
  （3200x2000@90Hz，active TTY + logind 授权）已验证 SDR atomic modeset、持续
  page-flip 与事件回收；EDID 仅声明 SDR（无 PQ），HDR10 真机扫描仍待具备 PQ 能力的
  sink。

## P3-M2.4 物理直出与会话恢复

- `SeatSession` 优先绑定当前进程的 systemd-logind session，校验 requested seat 和 active
  状态；在同一个 D-Bus 连接上先 `TakeControl(false)` 再 `TakeDevice(major, minor)` 获取
  授权 DRM fd。停止时按 `ReleaseDevice` → `ReleaseControl` 顺序释放；`PauseDevice`
  先同步通知输出撤销/暂停（等待在途 page-flip、disable atomic 输出并关闭 DRM fd），
  随后才关闭 seat lease fd 并发送 `PauseDeviceComplete`；`gone`/`force` 不发送
  `PauseDeviceComplete`，`ResumeDevice` 接管新 fd 后恢复。
- `DrmKmsSession::open_fd()` 接管授权 fd，`DrmKmsGuard::discover_fd()` 在同一个 file
  description 上读取资源和 atomic property，避免重新按路径打开一个未经 seat 授权的节点。
- `DrmDirectOutput` 是 compositor 的显式直出入口。只有 seat active、DRM/KMS 资源完整、
  atomic property 完整、bootstrap framebuffer 创建成功且 `TEST_ONLY` 通过后才执行 modeset。
  bootstrap buffer 是内部黑色 dumb buffer，不来自 Wayland `wl_shm`，也不承载 KOPAW 帧。
  `close_drm()` 在撤销/暂停/停止前先等待在途 page-flip（有界 100ms）再 disable 输出并
  关闭 fd；关闭 fd 同时取消 KMS 引用，避免在 logind 确认暂停后仍扫描旧 framebuffer。
- direct 模式场景渲染分辨率跟随选中 KMS mode（默认 1280x720 请求在 3200x2000 输出上
  自动改为 native 尺寸）；事件循环在 page-flip pending 期间暂停新的 render/export，
  合成失败时不会提交 page-flip；flip 完成事件才调用 `complete_direct_present()` 释放
  该帧。
- 直出呈现按 `VulkanScene::composite_serial()` 串行化：只有场景实际提交新合成且无
  pending flip 时才导出/翻页，空闲不重复提交同一 framebuffer；DRM event source 在
  启动、seat 状态切换和热插拔恢复后按当前 DRM fd 重新挂接 Wayland event loop，避免
  lease/fd 更换后丢失 page-flip 事件。非 pending 的呈现失败把已合成窗口项退回 pending
  并在退避后重绘（HDR10→SDR 原地降级沿用同一路径），同窗口已有更新帧时旧帧按契约触发
  release。
- `--direct-smoke` 用于硬件/集成快速验证：直出激活后主动合成一帧纯背景，完整走
  导出 DMA-BUF → AddFB2 → atomic page-flip → event 路径，首帧完成后正常退出；失败
  返回非零。无外部客户端时也能单独验证直出首帧链路。
- 默认启动不打开 direct DRM。`--direct-drm`/`KOPMS_DIRECT_DRM=1` 才启用；没有 logind
  session 时必须额外指定 `--allow-unmanaged-drm` 或 `KOPMS_ALLOW_UNMANAGED_DRM=1`，否则
  保持 nested 输出。该退化选项只适用于明确管理的 kiosk/test 环境。
- logind `PauseDevice`、`ResumeDevice`、`gone` 和 udev DRM add/change/remove 会驱动物理
  输出状态机。暂停、撤销、资源重新枚举失败或运行期 DRM 错误都会先关闭旧 framebuffer/
  master，再切换到 nested；设备重新出现后重新走授权、资源发现和 TEST_ONLY 流程。
- udev 监听通过 `--watch-drm`/`KOPMS_DRM_HOTPLUG` 启用；direct 模式默认启用。缺少
  libudev/systemd/libdrm 时构建仍成功，并记录原因后回退。

## P3-M3 帧接口边界（设计约束，实现见下节）

- 帧池化 + 外部内存（DMA-BUF）导入导出；
- Vulkan 渲染抽象里补齐 DRM/KMS swapchain 路径（目前仅窗口系统 surface）；
- Rust 侧合成核心的并发模型验证（可从 kopaw-core 的调度器演进）。

`kopms/platform/frame_bridge.h` 定义独立于 `wl_shm` 的 `KopmsFrameDescriptor`：

- `struct_size`/`version` 为扩展入口（当前 descriptor version=2）；`dma_buf_handle` 是
  唯一的媒体内存标识。DMA-BUF 描述包含每平面的 fd、offset、stride 和 modifier；同步
  对象包含 fence 类型、fd 和 timeline value。
- descriptor 的尾部可携带 `pts`/`dts` 以及 `KopawColorMetadata`；消费者必须按
  `struct_size` 判断尾部是否存在。色彩 tail 与 BUS 1.2 的 80 字节 tail 字段布局一致，
  覆盖 range、matrix、transfer、primaries、chroma location 和可选 HDR side data。
- descriptor 通过 `retain`/`release` 管理引用，`FrameLease` 提供 RAII 转移；消费者不得
  自行关闭 DMA-BUF 或 fence fd。
- descriptor 的 CPU 地址别名只服务于 SINGLE 进程内 ABI 校验和未来工具，M1 compositor
  不读取它们；M3/M4 的 Vulkan → 合成器路径必须使用 HYBRID DMA-BUF/同步栅栏接口，不能
  复用当前 CPU `wl_shm`。

## P3-M3/M4 零拷贝合成（已实现）

数据面（两条入口，同一 GPU 场景）：

```
KOPAW 管线（kopms_sink 节点）
    CPU RGBA → VulkanDmabufExporter（vk_dma_export）
        导出 VkImage：LINEAR modifier DMA-BUF + sync-fence（KOPAW_MEMORY_VULKAN）
    VAAPI 原生解码帧（NV12/P010）
        → 直接复用 DMA-BUF planes（无需 RGBA 中转或二次导出）
    BUS2LAYER FRAME_SUBMIT（planes/fence 经 SCM_RIGHTS）
        → KOPMS-S handler：窗口绑定（WINDOW_ATTACH 或隐式窗口）
        → VulkanScene::submit（vkImportMemoryFdKHR + fence 有界等待）
Wayland 客户端
    linux-dmabuf params → wl_buffer → commit
        → DmabufBridge::buffer_view → 同一 VulkanScene::submit
        → explicit sync：set_acquire_fence 消费 / get_release 回送
VulkanScene::render（每帧）
    窗口树布局（CONTROL 快照 + 焦点置顶 + 网格 letterbox）
    → 合成 → present（windowed）或 render fence（offscreen）
    → GPU 完成后才逐帧释放（BUS FRAME_RELEASE / wl_buffer.release）
DRM 直出模式
    render 不等待不释放 → export_composite_dmabuf（等 fence）→ AddFB2
    → atomic page-flip → flip 完成事件 → complete_direct_present() 释放
```

生命周期与回压契约：

- 每个场景窗口同时在飞一帧；上一帧未呈现前新帧被拒收，handler 以
  `KOPMS_FRAME_RELEASE_DROPPED` 立即释放（帧回压信号，生产端减速或丢帧）。
- BUS 帧：handler 返回 Retain，服务端持有 fd；场景在 present/fence 完成后回调
  `release_frame(session, frame_id)`，服务端此刻才关闭 fd 并发 FRAME_RELEASE。
- Wayland buffer：场景释放回调发送 `wl_buffer.release`，explicit-sync 的
  `get_release` 请求按最近一次合成 fence 回 `fenced_release`（合成未发生则
  `immediate_release`）。
- **合成 fence 的 payload 只能导出一次**：`vkGetFenceFdKHR`（SYNC_FD）把已 signal
  的 fence payload 转移到 fd，fence 随即回到未 signal 状态；且按 Vulkan 语义，对未
  signal 的 fence 调用该接口在 Mesa/ANV 上会**阻塞等待**（`DRM_IOCTL_SYNCOBJ_WAIT`）。
  因此 `cache_release_fence()` 只能在 `wait_composite_fence()` 真正等待成功之后执行，
  并用 `fence_signalled_` 标记“当前持有可导出 payload”，导出后清零、`vkResetFences`
  后清零。早先以“曾经合成过”（`composite_count_ > 0`）为门限，会在连续两次无新内容的
  `render()` 之间对已转移过 payload 的 fence 重复导出 → 合成器永久卡在 syncobj 等待，
  客户端的 `wl_buffer.release` / 帧回调再也无法到达（`kopms-dmabuf-client` 表现为
  CTest 60 秒超时）。
- KOPAW 侧 `KopmsSinkNode`（`--kopms-bus`）：导出图像池上限即在飞上限，send 阻塞
  泵 FRAME_RELEASE 形成生产端背压；CPU RGBA 使用导出器，带 `drm_fourcc` 的
  `KOPAW_MEMORY_DMABUF` 帧直接封装提交；有界 500ms 超时防止图停止时挂死。

**多平面 YUV 导入（P2）**

- `VulkanScene::submit` 支持单对象、双平面 NV12（8-bit）和 P010（10-bit）DMA-BUF；
  描述符当前要求两个平面 fd 相同。格式、planes、offset、stride 和 modifier 仍经
  `KopmsFrameDescriptor`/Wayland dmabuf 的原有入口传递。
- YUV 导入优先走 Vulkan YCbCr conversion（`RGB_IDENTITY` 模型，硬件只做平面提取
  与色度上采样，不做 YCbCr→RGB，也不做范围扩展；采样返回格式通道原序，对
  `G8_B8R8`/`G10X6_B10X6R10X6` 即 `texture().rgb == (Cr, Y, Cb)`），由
  `nv12.frag` 取 `y_raw=s.g`、`u_raw=s.b`（Cb）、`v_raw=s.r`（Cr）后按显式
  `matrix/range` 重建。`nv12.frag` 与手动回退 `quad_yuv_manual.frag` 共用同一套
  精确 KDF 数学：窄范围 `y=(y_raw*q-yb)/ys`、`u=(cb_raw*q-cz)/(2*cs)`（10bit
  `yb=64, ys=876, cz=512, cs=448`，8bit `16/219/128/112`），全范围 `y=y_raw`、
  `u=cb_raw - 2^(n-1)/(2^n-1)`（注意全范围中点是 `512/1023` 或 `128/255`，不是
  精确 `0.5`），矩阵用 `2(1-Kr)`/`2(1-Kb)`/`kg` 标准系数（BT.601
  `Kr=0.299,Kb=0.114`；BT.709 `0.2126,0.0722`；BT.2020 NCL `0.2627,0.0593`），
  最后经 `clamp(kopaw_apply_color_out(...), 0, 1)` 输出（修复了旧版色度二次
  放大与全范围中点偏差）。矩阵和 range 从不按高度猜测。
- **P010 按 modifier 能力门控与手动双平面回退**：以 `VK_IMAGE_TILING_DRM_FORMAT_
  MODIFIER_EXT` 创建的图像必须检查 `VkDrmFormatModifierPropertiesEXT::
  drmFormatModifierTilingFeatures`，不能只看 `optimalTilingFeatures`
  （`modifier_supports_conversion` 逐 modifier 核对 `SAMPLED_IMAGE`、对应
  chroma variant 的 MIDPOINT/COSITED 位，以及 `create_ycbcr` 选 LINEAR chromaFilter
  时该 modifier 的 `SAMPLED_IMAGE_FILTER_LINEAR`）。当转换路径不满足而格式为
  P010 时（典型如 Intel ANV 的 P010 modifier 只有 `0x1d001` 特性位），
  `submit` 在 `vkCreateImage` 前选定 `item.yuv_manual`：创建 `MUTABLE_FORMAT` +
  `VkImageFormatListCreateInfo`（`R10X6_UNORM_PACK16`、`R10X6G10X6_UNORM_2PACK16`），
  建 PLANE_0 / PLANE_1 两个单平面视图（非 YCbCr 格式、不挂 conversion，符合规范
  且不需要 `VkSamplerYcbcrConversion`），写入 `dsl_yuv_manual` 的 2 个非 immutable
  描述符（binding 0 = Y NEAREST；binding 1 = UV，按 `query_p010_manual_support`
  选择 `manual_sampler_uv_linear` 或 `manual_sampler_uv_nearest`），以
  `VK_IMAGE_LAYOUT_GENERAL` 采样（`COLOR_BIT` aspect 做 `UNDEFINED→GENERAL`
  转换），绘制绑定 `pipeline_yuv_manual` 并 push 40 字节
  `YuvManualPushConstants`（`chroma_dx/dy` 由 `kXChromaSites`/`kYChromaSites`
  与源 `item.w/item.h` 计算）。`KOPMS_FORCE_MANUAL_YUV=1` 环境变量可强制 P010
  绕过转换路径，便于在 NVIDIA 等转换正常的 GPU 上做跨路径对照和现场排障。
- `chroma_location` 支持 center（variant 0，mid/mid）、left（variant 1，
  cosited/mid）、top（variant 2，mid/cosited）、topleft（variant 3，
  cosited/cosited）；unknown 位置保持 midpoint。bottom/bottom-left 色度位置及
  BT.2020 constant-luminance 尚无对应重建 shader，会拒收原生帧并触发 CPU
  fallback。转换路径走 4 变体 immutable sampler，手动路径的相位偏移统一在
  着色器按 variant 精确处理。
- YUV 导入需要场景设备具备 DMA-BUF / DRM modifier 导入能力；转换路径额外要求
  `ctx.sampler_ycbcr_conversion`（`vk_util` 已在 `VkDeviceCreateInfo.pNext` 链中
  启用该 feature）以及对应 modifier 的转换特性位，P010 可回退到手动双平面。
  导入前会把 image requirements 与 `vkGetMemoryFdPropertiesKHR` 的
  memoryTypeBits 取交集；任何 Vulkan 创建、分配、绑定或视图失败都视为该帧原生
  导入失败。acquire sync-fence 在导入前有界等待；VAAPI 导出帧已由生产端
  `vaSyncSurface` 同步，因此携带 `KOPAW_SYNC_FENCE_NONE`。

能力协商（协议 minor 1.2，32 字节头/双 lane/SCM_RIGHTS 不变）：

- `KOPMS_PROTOCOL_CAP_DMABUF`：允许媒体帧通过 DMA-BUF 平面提交；
- `KOPMS_PROTOCOL_CAP_FRAME_RELEASE`：服务端在场景完成或拒收后回送释放状态；
- `KOPMS_PROTOCOL_CAP_HANDLE_FRAMES`：KOPAW_MEMORY_VULKAN 帧端到端可用；
- `KOPMS_PROTOCOL_CAP_MODIFIERS`：实际 DRM format/modifier 必须协商并在导入时
  再验证（不能把声明支持当作所有 modifier 都可用）；
- `KOPMS_PROTOCOL_CAP_EXPLICIT_SYNC`：acquire fence 可通过 FD 索引传递并有界等待；
- `KOPMS_PROTOCOL_CAP_COLOR_METADATA`：允许 FRAME_SUBMIT 的 80 字节色彩/HDR tail；
- `KOPMS_CONTROL_WINDOW_ATTACH`（operation 7）：owner 会话把窗口绑定为自己的
  native 帧目标，会话断开自动解绑。

启动时能力交集决定是否打开原生输出：KOPAW Vulkan backend 仅在实际具备
YCbCr 转换或 P010 手动双平面采样、DMA-BUF、DRM modifier 和 fd-properties 能力
时报告对应 NV12/P010 mask；
`KopmsSinkNode` 还要求 BUS 协商 DMABUF、FRAME_RELEASE、MODIFIERS 和 COLOR_METADATA。
每一帧仍会检查具体 modifier、平面布局和色彩值，不能把启动 mask 当作导入成功保证。
如果本地 Vulkan 导入失败，RenderNode 丢弃失败帧并通知 VideoDecoderNode 关闭
native output，后续帧回到 CPU；如果 KOPMS 场景拒绝 BUS 原生帧，则以
`FRAME_RELEASE_REJECTED` 通知 sink，sink 执行同一回退。回压拒收使用
`FRAME_RELEASE_DROPPED`，不应误判为设备导入失败。

补充的资源/返回值一致性约定：`create_target` / `create_render_pass` /
`create_pipeline` / `create_descriptor_layouts` 均为 `true` = 失败（
`create_target` 早期中间错误误写 `return false` 已修正）；`build_pipeline`
返回 `true` = 成功，`create_ycbcr` 返回 `bool available`。共享的 DSL、非
immutable 采样器与 `VkSamplerYcbcrConversion` 在 `init` 时经
`create_descriptor_layouts` 只建一次；与输出像素格式绑定的 pipeline/layout
由 `destroy_output_pipelines()` 统一销毁，供 `switch_to_sdr`、窗口
swapchain 格式不兼容重建（同时修复了旧代码只销毁 `s.pipeline` 导致 YUV 管线
泄漏及 `!create_render_pass` 反转判断的问题）和 `shutdown` 复用，避免二次销毁。

已知边界：多平面图像目前只接受单对象双平面 NV12/P010；NV12 在缺少对应 modifier
转换特性位时暂不使用手动路径（手动回退当前仅覆盖 P010）。VAAPI 以外的原生表面
格式需新增 exporter 和能力位后才能直通。CUDA/CUVID 当前不伪造 DMA-BUF 能力，
原生导出需要 CUDA-EGL/DMA-BUF interop，暂时走 CPU 软拷贝。Wayland
`linux-dmabuf` bridge 当前公布 RGBA 格式；它没有色彩管理 tail，YUV 原生帧应从
BUS 入口提交。窗口模式 swapchain 为串行呈现（M4 验证基线）。DRM 直出已在真实
active TTY + logind 会话 + Intel i915 `card1-eDP-1` 3200x2000@90Hz 上验证 SDR
atomic modeset、持续 page-flip/page-flip event、BUS2LAYER 帧提交与干净退出；
`card1-eDP-1` EDID 仅声明 SDR（无 PQ），因此 HDR10 直出的真机扫描以及 HDR↔SDR
InfoFrame 切换仍待具备 PQ 能力的 sink 或 vkms，当前 HDR 直出验证限于真实 EDID/
属性只读探测、离屏 AB30 像素回读与 SDR 降级单元测试。

## 验证

```bash
cmake --preset relwithdebinfo
cmake --build --preset relwithdebinfo
ctest --test-dir build/relwithdebinfo --output-on-failure
```

BUS2LAYER 与 M3/M4 协议自测不依赖 X11/GPU（Vulkan 回环测试无 DMA-BUF 能力时
以 77 跳过）：

```bash
./build/relwithdebinfo/kopms/kopms-bus-test
./build/relwithdebinfo/kopms/kopms-m34-protocol-test
./build/relwithdebinfo/kopms/kopms-vk-dmabuf-test
./build/relwithdebinfo/kopms/kopms-vk-nv12-scene-test
```

`kopms-vk-nv12-scene-test` 在真实 Vulkan 设备（经独立 producer/reader 设备导出
与回读）上覆盖：

1. 实际 LINEAR NV12 DMA-BUF 经 `VulkanScene` 导入/合成的 BT.601 limited SDR
   四探针（暗/亮）与 BT.2020 PQ→SDR 色调映射两探针，以及离屏 HDR10 AB30 合成
   像素回读（与 `nv12.frag` 同公式的 CPU 参考逐像素比对，容差内校验 PQ 编码与
   alpha=3）、mastering/CLL 元数据合并和 SDR 原地降级；
2. NV12 上下半屏非对称色块测试，专门捕获 `quad.vert` / 色度站点导致的上下颠倒；
3. 非中性色度 P010 源（`PLANE_0`/`PLANE_1` 拷贝填充）覆盖 BT.2020 limited PQ
   `LEFT` / `CENTER` 和 BT.2020 full BT.709 `TOPLEFT` 三组 SDR 全屏渲染的
   多内点 CPU 参考比对（含双线性 UV 与色度相位偏移），以及 P010 HDR10 AB30
   直出回读和 `max_cll/max_fall` 元数据透传。

无 DMA-BUF/DRM modifier 基础能力的驱动以退出码 77 跳过。在混合显卡机器上可用
`VK_DRIVER_FILES=/usr/share/vulkan/icd.d/intel_icd.x86_64.json` 强制走 Intel
ANV（自然触发 `path=manual-2plane`），或在 NVIDIA 上加 `KOPMS_FORCE_MANUAL_YUV=1`
交叉验证手动路径。

零拷贝基准（五项指标，JSON 输出）：

```bash
./build/relwithdebinfo/kopms/kopms-dmabuf-bench [frames]
```

在 X11 nested 环境手工运行（KOPAW 帧 → Vulkan 场景零拷贝合成，`--scene-window`
弹出场景呈现窗口）：

```bash
env -u WAYLAND_DISPLAY DISPLAY=:0 \
  ./build/relwithdebinfo/kopms/kopms-compositor kop-0 30 --scene-window
./build/relwithdebinfo/kopaw/kopaw-player test_media.mkv \
  --no-audio --kopms-bus kop-0.bus --duration 8
```

在 X11 nested 环境手工运行（M1 wl_shm 协议验证路径，保持不变）：

```bash
env -u WAYLAND_DISPLAY DISPLAY=:0 \
  ./build/relwithdebinfo/kopms/kopms-compositor kop-0 15
WAYLAND_DISPLAY=kop-0 ./build/relwithdebinfo/kopms/kopms-test-client 5
```

## 后续里程碑

- 扩展更多原生 surface 格式与 modifier：新增 exporter、Vulkan 导入验证和对应
  HELLO format mask 后再启用，不能把未实现的格式标记为支持；CUDA/CUVID
  原生导出需先落地 CUDA-EGL/DMA-BUF interop；
- 窗口模式 swapchain 流水化（多帧 in-flight）与 presentation-time 反馈；
- HDR 输出链路的剩余部分（HDR swapchain、display capabilities、per-window
  EOTF 协商）；当前 PQ/HLG 帧已按内容声明峰值色调映射到 SDR 目标，但不是
  完整 HDR 输出链；
- DRM 直出 HDR10 真机扫描验证（需具备 PQ 能力的 sink 或 vkms）与双显卡 PRIME 验证；
- KOPMS-S/C 的 descriptor 与 release 契约保持为 Vulkan/DRM 的上游边界。
