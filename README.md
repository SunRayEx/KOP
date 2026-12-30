# KOP — Kongar Pipe

以通用计算机管线基线（`kopbase`）为共同数据面，整合音视频系统、Wayland 桌面合成器与
安全网络边界：**KOPMS / KOPAW / KOPNET 独立运行，同时运行时通过基线本地链路直连
节点、端口和缓冲，不要求中心 daemon 或统一 broker**。

- **KOP Base**（`kopbase`）— 通用计算机管线基线（不是 daemon，每个系统进程内嵌运行时）：
  通用缓冲/节点/通道模型、有界缓冲队列、单调插值时钟、工作窃取调度器与稳定 C ABI。
- **KOPAW**（Kongar Pipe Audio/Video Wire）— 可嵌入实时音视频图引擎，向 PipeWire 类
  系统服务演进（daemon/多客户端设备路由服务层尚未完成）：
  Rust 媒体图引擎 + C++ 节点（FFmpeg 解复用/解码、Vulkan/OpenGL 渲染、PortAudio 汇聚），
  支持插件 ABI、网络输入、转码封装、硬件解码回退、**VAAPI/CUDA 原生 DMA-BUF 导出**与
  **Vulkan YCbCr 零拷贝渲染**。
- **KOPMS**（Kongar Pipe Monitor Server）— 通用 Wayland/xdg 桌面合成器（Wayland/xdg
  WM 状态是窗口/焦点/剪贴板/输出的唯一事实源）：
  wl_compositor/xdg-shell/wl_shm + linux-dmabuf + explicit synchronization，
  **Vulkan GPU 多窗口合成**、BUS2LAYER 原生帧协议（零拷贝/回压/释放契约）、
  输入事件管线（鼠标/键盘/keymap）、logind + DRM/KMS SDR 物理直出与防护层。
- **KOPNET**（Kongar Pipe Network）— 安全域、边界路由、标准协议兼容适配器与审计；
  本地/可信内部传输收敛为基线 transport/profile，外部协议（RDP/WebRTC/SFTP 等）只在
  受限边界适配器中终止，不进入 KOP 核心进程。已实现隧道/relay/SSH/受限 RTP/重连/
  remote session/SDK；RTC/RDP 适配器待外部安全栈。

技术栈：C/C++/Rust 按模块混编 · FFmpeg 8 · Vulkan 1.3（OpenGL 编译期可选）· PortAudio ·
libxkbcommon · CMake + Corrosion。平台：Linux（Wayland/X11 检测）。
许可证：**GPL-3.0-or-later**（见 [LICENSE](LICENSE)）。三系统边界与依赖图见
[docs/system-boundaries.md](docs/system-boundaries.md)。

```
┌────────────── KOP Base（kopbase，各系统进程内嵌运行时） ──────────────┐
│ 通用缓冲/节点/端口/通道模型 · 有界缓冲队列 · 单调时钟 · 工作窃取调度   │
│ C ABI 1.0：kop_base_abi.h（缓冲所有权/DMA-BUF/信任域/队列/时钟）       │
└──────────────────────────────────────────────────────────────────────┘
        ▲ 本地受保护链路直连（无中心 daemon/broker） ▲
        │                                             │
┌───────┴───────────────────┐             ┌───────────┴─────────────────┐
│ KOPAW（可嵌入 AV 引擎）    │             │ KOPMS（Wayland 合成器）      │
│ demux→decode→filter→sink  │  DMA-BUF    │ Vulkan 多窗口/linux-dmabuf   │
│ PortAudio 音频汇聚（主时钟）│────────────▶│ explicit sync/输入/DRM 直出  │
│ C ABI 5.3                 │ BUS2LAYER   │ Wayland/xdg WM 唯一事实源    │
└───────────────────────────┘             └──────────────────────────────┘
             KOPNET：安全域/边界路由/受限协议适配进程（外部协议不进入核心进程）
```

## 功能状态（详见 docs/roadmap.md）

| 里程碑 | 内容 | 状态 |
|---|---|---|
| KOP Base | 通用缓冲/节点/通道模型、有界队列/时钟、工作窃取调度、`kop_base_abi.h` 1.0、C/C++ ABI 测试 | ✅ |
| M0/P1 | 纵向切片 MVP、帧池化/tee/硬解回退/双渲染后端/letterbox/性能基线 | ✅ |
| P2 | 插件 ABI、多入边/工作窃取调度、网络输入/转码、lavfi、VAAPI 原生 DMA-BUF/YCbCr 导入 | ✅ |
| P3-M1/M2 | Wayland 协议骨架、DRM 资源发现/导入防护/atomic/直出恢复 | ✅ |
| P3-M3 | KOPAW 帧池与零拷贝（DMA-BUF/Vulkan external memory 三类后端、导出/导入、fence 后释放） | ✅ |
| P3-M4 | KOPMS-Wayland 融合（linux-dmabuf、explicit sync、窗口绑定、多窗口 GPU 合成、帧回压） | ✅ |
| 输入管线 | 鼠标/键盘事件投递（QWERTY evdev + xkbcommon keymap）+ 持久压测 | ✅ |
| 应用 SDK | KOP_AppSDK_Interface + KOPAW_Test / KOPMS_Test / KOP_Demo | ✅ |
| 后续 | KOP Base 通用图执行/跨进程本地 transport、KOPAW 服务化 daemon/多客户端路由、KOPMS WM 单一事实源收敛、KOPNET RTC/RDP 与受限适配进程、swapchain 流水化、dmabuf v4 feedback、HDR10 直出 PQ sink 真机验证 | ⬜ |

## 快速开始

```bash
# 0) 依赖体检（FFmpeg/Vulkan/Wayland 系统库；缺失的第三方库由 CMake 自动源码构建）
scripts/check-deps.sh

# 1) 生成测试媒体（10s mpeg4+mp2，需 ffmpeg CLI）
scripts/gen-test-media.sh test_media.mkv 10

# 2) 构建（debug 或 relwithdebinfo 两个预设任选）
cmake --preset relwithdebinfo
cmake --build --preset relwithdebinfo

# 3) 播放（Vulkan 渲染窗口 + 声音；自动探测硬解，失败运行期回退软解）
./build/relwithdebinfo/kopaw/kopaw-player test_media.mkv
./build/relwithdebinfo/kopaw/kopaw-player test_media.mkv --no-video   # 纯音频
./build/relwithdebinfo/kopaw/kopaw-player test_media.mkv --duration 5 # 限时

# 4) 转码/过滤（支持 rtsp:// http(s):// 输入）
./build/relwithdebinfo/kopaw/kopaw-transcode test_media.mkv out.mkv \
  --vc mpeg4 --ac aac --filter video:scale=320:180
```

播放器选项：`--backend vulkan|opengl` · `--width/--height` · `--no-audio` · `--no-video` ·
`--duration SEC` · `--filter video:<链>|audio:<链>` · `--zero-copy on|off|auto` ·
`--kopms-bus NAME`（视频零拷贝上屏）。
环境变量：`KOP_LOG=debug|info|warn|error` · `KOPAW_HWACCEL=auto|none|vaapi|cuda` ·
`KOPAW_ZERO_COPY=0`（强制关闭原生输出）· `KOPAW_STATS=1`（每 5s 性能基线）·
`KOPAW_SCHED=pool`（工作窃取池调度）。音频可用 `--audio-backend auto|alsa|null`、
`--audio-device NAME`；`auto` 保持 PortAudio/系统默认路由，不强制切换 PipeWire，
`null` 仅消费帧且不会产生设备回调。

音频设备和收尾 smoke：
```bash
./build/relwithdebinfo/kopaw/kopaw-player --audio-info
./build/relwithdebinfo/kopaw/kopaw-player --list-audio-devices
KOPAW_AUDIO_BACKEND=auto KOPAW_AUDIO_DURATION=0 \
  KOPAW_AUDIO_REQUIRE_MEDIA_COMPLETE=1 \
  KOPAW_AUDIO_REQUIRE_CALLBACK=1 \
  KOPAW_AUDIO_REQUIRE_NO_XRUN=1 \
  scripts/kopaw-audio-smoke.sh /path/to/audio.m4a
```

smoke 会校验音频流、decoder/sink 计数、EOS 完成和 PortAudio 统计；
`KOPAW_AUDIO_REQUIRE_NO_DROP=1` 仅在禁用视频流也不应产生未连接流丢弃时使用。
`null` 后端预期 `callbacks=0`；设置 `KOPAW_AUDIO_REQUIRE_CALLBACK=1` 会故意将其判为失败，
以避免把无设备消费误当成真实播放。`underflow`、`overflow` 和软件环形缓冲
`underrun` 默认只记录，设置 `KOPAW_AUDIO_REQUIRE_NO_XRUN=1` 才严格失败。

## 用户级测试与 SDK（KOP_AppSDK_Interface）

面向应用/测试开发者的三层交付——SDK facade + 两个全流程测试应用 + 演示应用，
**退出码 = 失败项数**，可直接接入 CI：

```bash
./build/relwithdebinfo/apps/KOPAW_Test               # KOPAW 数据面全流程（无需窗口）
./build/relwithdebinfo/apps/KOPAW_Test --quick       # 快速模式
./build/relwithdebinfo/apps/KOPAW_Test --filter "scale=320:240"

./build/relwithdebinfo/apps/KOPMS_Test               # KOPMS 全流程（需显示环境）
./build/relwithdebinfo/apps/KOPMS_Test --skip-spawn --socket kop-0  # 接管已运行合成器

./build/relwithdebinfo/apps/KOP_Demo                 # SDK 演示：媒体→帧处理→零拷贝合成
./build/relwithdebinfo/apps/KOP_Demo --no-compositor # 纯数据面模式
```

- **KOPAW_Test**：ABI 契约 → 媒体探测 → 管线数据面（帧计数/分辨率/pts/状态收敛）→
  主动停止 → 错误路径 → lavfi 滤镜 → 性能基线。
- **KOPMS_Test**：能力探测 → 合成器生命周期 → BUS2LAYER 握手 → 控制面
  （窗口/焦点/剪贴板/ownership）→ 零拷贝发布全链 → 输入持久压测 → 优雅退出。
- **KOP_Demo**：SDK 活例子（约 150 行）——媒体 → 帧处理（缩放+动态色条）→
  零拷贝上屏 → 实时 FPS/发布/释放统计。实测 162 fps（零拷贝）/ 731 fps（纯数据面）。

SDK 核心 API（详见 [docs/sdk.md](docs/sdk.md) 与 `sdk/include/kop/app_sdk.hpp`）：

```cpp
kop::sdk::Pipeline         // 媒体 → 解码 → 帧回调（纯数据面，无窗口）
kop::sdk::FramePublisher   // CPU 帧 → Vulkan 导出 DMA-BUF → BUS 零拷贝上屏
kop::sdk::TestReport       // PASS/FAIL/SKIP 测试报告（退出码 = 失败数）
```

下游接入：`target_link_libraries(myapp PRIVATE kop::app-sdk)` +
`#include "kop/app_sdk.hpp"`。

## KOPMS 合成器

```bash
# nested 模式（窗口化输出，Wayland/X11 桌面下运行）+ 输入管线 + Vulkan 场景
./build/relwithdebinfo/kopms/kopms-compositor kop-0 60

# 另一个终端运行 Wayland 测试客户端（wl_shm 协议验证路径）
WAYLAND_DISPLAY=kop-0 ./build/relwithdebinfo/kopms/kopms-test-client 5

# 物理直出（logind 授权；kiosk/测试环境可加 --allow-unmanaged-drm）
./build/relwithdebinfo/kopms/kopms-compositor kop-0 60 --direct-drm
```

- BUS socket 自动发布为 `<wayland-socket>.bus`，KOPAW 可经 `--kopms-bus` 或
  SDK `FramePublisher` 零拷贝上屏；
- `--probe-drm` 只读枚举 DRM 资源；`--watch-drm` 监听热插拔；
- 输入：nested 窗口的真实鼠标/键盘经输入管线投递给 Wayland 客户端
  （wl_pointer/wl_keyboard，QWERTY evdev + xkbcommon keymap）；未公布 touch 能力时
  `wl_seat.get_touch` 按协议返回 `MISSING_CAPABILITY` 协议错误，不创建空实现资源。

## 测试体系

```bash
# 用户级全流程（推荐入口）
./build/relwithdebinfo/apps/KOPAW_Test && ./build/relwithdebinfo/apps/KOPMS_Test

# 引擎/基线级
cargo test --manifest-path kopbase/Cargo.toml      # KOP Base 28 项（模型/队列/时钟/调度）
cargo test --manifest-path kopaw/core/Cargo.toml   # KOPAW 图引擎 37 项（所有权/停止/EOS/tee/多入边/池调度）
ctest --test-dir build/relwithdebinfo --output-on-failure   # 33 项 CTest
```

CTest 覆盖：KOP Base C/C++ ABI（缓冲/节点/通道/队列/时钟）、lavfi 节点、插件 ABI（6 种异常 .so）、
KOPMS GPU 模式/帧桥/DRM KMS/DRM buffer/seat/热插拔/直出输出、BUS2LAYER 协议、
**M3/M4 协议异常路径**（malformed FD/重复 release/跨 session handle/fence 超时/异常退出/
能力门控）、**Vulkan DMA-BUF 跨设备像素回环**、**真实 Wayland dmabuf 客户端双轮验证**、
Wayland 协议 smoke（含 `seat_get_touch` 缺能力恶意请求不杀合成器）、
**输入/输出持久压测**（40 点击/104 键入 100% 投递 + fd 泄漏检查）。

零拷贝基准（提交→释放延迟/导入耗时/fence 等待/CPU 占用/回压丢失）：

```bash
./build/relwithdebinfo/kopms/kopms-dmabuf-bench      # JSON 输出
```

## Frequrnal system-space handoff

Frequrnal owns the stable `tools/kop-media` entrypoint and the
`frequrnal.kop.system-service` v1.0 contract. KOP must not shadow that wrapper;
its validator lives at `scripts/validate-frequrnal-handoff.py` and checks the
machine-readable JSON manifest plus the fixed-width C ABI header exported by
Frequrnal.

The validator finds the Frequrnal checkout through `--frequrnal-root`, the
`FREQURNAL_ROOT` environment variable, or a `Frequrnal-Base` directory beside
the KOP checkout (`../Frequrnal-Base`, then `../../Frequrnal-Base`). Pin it at
configure time when it lives elsewhere:

```bash
cmake --preset relwithdebinfo -DFREQURNAL_ROOT=/path/to/Frequrnal-Base
cmake --build --preset relwithdebinfo -j
ctest --test-dir build/relwithdebinfo -R frequrnal-kop-handoff-validate --output-on-failure
python3 scripts/validate-frequrnal-handoff.py \
  --frequrnal-root /path/to/Frequrnal-Base
```

The validator returns `2` with an explanatory message when the Frequrnal root
is unavailable; CTest treats that code as a skip. The guest-side
`/bin/kopprobe` test is run from the Frequrnal checkout with
`bash test_kop_handoff.sh`. This handoff does not change the KOPAW/KOPMS media
or display ABI: user applications receive no direct DRM, audio-device, or DMA
capabilities, and cross-process DMA-BUF transfer remains FD-based.

## 仓库结构

```
docs/                 architecture / system-boundaries / kopaw-design / kopms-design / kopnet-design / roadmap / sdk
common/               C++ 公共库（日志/时间/SPSC 环形缓冲/Vulkan 装置）
kopbase/
  abi/include/        kop_base_abi.h（cbindgen 生成，勿手改；当前 1.0）
  src/                Rust 通用缓冲/节点/通道/队列/时钟/调度（不含媒体/Wayland/协议语义）
  tests/              C ABI 回归测试
kopaw/
  abi/include/        kopaw_abi.h（cbindgen 生成，勿手改；当前 5.3）
  core/               Rust 图引擎（媒体节点/链路/统计；复用基线队列/时钟/调度）
  modules/            C++ 节点（FFmpeg 解复用/解码/滤镜、PortAudio、渲染、
                      Vulkan DMA-BUF 导出器、KOPMS 零拷贝 sink）
  plugins/ tools/     demo 插件、kopaw-player、kopaw-transcode
  tests/              lavfi 节点与插件加载器测试
kopms/
  compositor/         Wayland 合成器（xdg/shm/dmabuf/explicit-sync/输入管线/场景）
  platform/           DRM/KMS 防护、Vulkan 场景（导入/合成/直出呈现）
  protocol/ bus2layer/  KOPMS-S/C BUS2LAYER（握手/双 lane/释放/控制面）
  clients/ tests/     测试客户端、输入反馈客户端、协议/回环/持久压测
kopnet/               三层模型：隧道/relay/remote session/适配器/SDK 入口
sdk/                  KOP_AppSDK_Interface（include/ + src/）
apps/                 KOPAW_Test / KOPMS_Test / KOP_Demo
scripts/ cmake/       依赖体检、测试媒体生成、着色器嵌入
```

## 开发契约（红线，详见 docs/architecture.md）

1. **帧所有权**：引用计数 + 独占释放；`send` 返回 OK 即接管，禁止"先释放再返回非 OK"；
2. **ABI 头只由 cbindgen 生成**（KOPAW 当前 5.3，KOP Base 当前 1.0），禁止手改，函数指针类型必须内联书写；
3. `dma_buf_handle` 不跨进程，跨进程一律走 FD 协议层（BUS2LAYER/SCM_RIGHTS）；
4. 图运行期不改图；EOS 经帧标志在数据面传递；汇聚节点显式 `kopaw_node_sink_done` 记账；
5. KOPMS 帧路径隔离：KOPAW 帧/dmabuf buffer 走 Vulkan 场景，绝不复用 CPU wl_shm 路径；
   场景只在 present/fence（直出为 page-flip）完成后释放帧；
6. **Wayland 请求处理器全覆盖**：NULL 处理器会让 libwayland 终止整个合成器进程；
   未公布能力的对象请求必须返回协议 error（如 `wl_seat.get_touch`）；
7. **KOPMS WM 单一事实源**：BUS2LAYER/远程控制/KOPAW 媒体流不能绕过 WM 维护平行窗口状态；
8. **基线不依赖上层、信任域不越权**：`kopbase` 不引入媒体/Wayland/外部协议语义；
   `FD_PASS`/`ZERO_COPY` 仅限本机受保护 `LOCAL` 域，局域网/VPN/公网默认外部。

## 许可证

本项目以 [GPL-3.0](LICENSE)（GNU General Public License v3）发布。
KOPAW/KOPMS 为可执行程序与动态节点组合，第三方插件通过稳定的 C ABI（`kopaw_plugin.h`）
接入，不构成派生作品的自动传染——插件自身的许可由其作者决定。

## 说明与限制

- FFmpeg v62 头文件无 extern "C"，C++ 包含需自行包裹；
- PortAudio/GLFW/glslang 系统缺失时由 CMake FetchContent 源码构建，首次配置需联网；
- VAAPI 可导出单对象双平面 NV12/P010 DMA-BUF；CUDA（NVDEC）在装有 CUDA 工具包
  头文件时经同卡 Vulkan 分配 + 设备内拷贝导出同类帧，消费方须与解码在同一块
  NVIDIA GPU。KOPAW 播放器按 VAAPI render node 的 PCI ID 自动选择同卡 Vulkan
  设备，混合显卡/Mesa Intel 环境无需手工指定；KOPMS 自动扫描带 connected 输出的
  KMS card，并优先选择同 PCI ID 的 Vulkan GPU。KOPAW Vulkan 后端优先以固定功能
  `VkSamplerYcbcrConversion` 导入；当驱动不为 P010 modifier 提供 YCbCr 转换特性位
  （如 Mesa Intel ANV 的 `0x1d001`）时，KOPAW 与 KOPMS 场景均自动回退到
  PLANE_0/PLANE_1 单平面视图（`R10X6`/`R10X6G10X6`）+ 着色器 YCbCr 重建的手动
  双平面零拷贝路径。导出失败会回退系统内存；本地 Vulkan 导入失败时当前帧丢弃并
  通知解码器，后续帧自动重新走 CPU 路径；
- 帧与 BUS 契约携带完整色彩元数据（range/matrix/transfer/primaries/HDR），
  渲染侧按声明的传递函数走 EOTF → 色调映射 → sRGB，不从分辨率推断；
  KOPAW 与 KOPMS 窗口路径支持 HDR10 swapchain、动态 HDR metadata 和 SDR/WCG 回退；
  KOPMS DRM 直出解析 connector EDID 的 CTA-861 HDR Static Metadata，满足 EDID PQ、
  KMS `HDR_OUTPUT_METADATA` 与 primary-plane AB30 条件时使用 10-bit HDR10 合成目标，
  按内核 32 字节 `hdr_output_metadata` 布局提交 R,G,B 顺序的 PQ 元数据并按名称
  设置 `Colorspace=BT2020_RGB`（SDR/回退时恢复 `Default` 并以 blob ID 0 清除 HDR
  blob）；首次 HDR flip 先 `TEST_ONLY`，扫描被拒时原地降级 SDR 目标避免黑屏，
  条件不满足时安全回退 SDR。跨厂商零拷贝（解码与消费方不在同一块
  GPU）、dmabuf v4 feedback 仍属后续；SDR DRM/KMS 直出已在真机 logind + Intel i915
  上验证 atomic modeset/page-flip，HDR10 直出真机扫描仍需具备 PQ 能力的 sink
  （本机内屏 EDID 仅支持 SDR，且当前桌面会话下 DRM master 归属桌面 compositor）。
