# KOP 基线、三系统边界与依赖图

本文是 [architecture.md](architecture.md) 的边界细化：记录 KOP 管线基线（`kopbase`）与
KOPMS / KOPAW / KOPNET 的职责、依赖方向、运行时连接方式、信任域和当前实现差距。

## 1. 角色定位

| 组成 | 定位 | 是否常驻 / 服务 | 不承担 |
|---|---|---|---|
| **KOP Base**（`kopbase`） | 通用计算机管线基线：缓冲、节点/端口、通道、调度、队列、时钟和稳定 C ABI | **不是 daemon**；每个系统在自己的进程内嵌基线运行时 | 媒体时间戳/编解码/色彩语义（属 KOPAW）；Wayland/WM 语义（属 KOPMS）；外部网络协议解析（属边界适配器）；权限策略与系统服务会话 |
| **KOPMS** | 通用 Wayland 桌面合成器，基于基线机制 | 可执行合成器进程；管理显示/输入/窗口状态 | 不充当音视频设备/路由服务；不解析外部远程协议 |
| **KOPAW** | 音视频系统服务方向（PipeWire 类），当前是可嵌入的实时音视频图引擎 | **当前不是完整常驻服务**：设备管理、多客户端路由、会话/权限和 IPC 服务层尚未建成 | 不依赖 KOPMS 即可独立运行；不解析外部网络协议 |
| **KOPNET** | 安全域、边界路由、兼容适配器与审计；本地内部传输是基线的一种 transport/profile | 传输库/中继/边界适配组件 | 不维护第二套内部消息语义；不把 RDP/WebRTC/SFTP 等外部协议解析放入 KOP 核心进程 |

### 目标依赖方向（静态）

```
                    ┌────────────────┐   ┌────────────────┐   ┌────────────────┐
                    │     KOPMS      │   │     KOPAW      │   │     KOPNET     │
                    │ Wayland 合成器 │   │ 可嵌入 AV 引擎 │   │ 安全域/边界    │
                    └───────┬────────┘   └───────┬────────┘   └───────┬────────┘
                            │                    │                    │
                            └──────────┬─────────┴──────────┬─────────┘
                                       ▼                    ▼
                         ┌────────────────────────────────────────────┐
                         │ KOP Base（`kopbase`，进程内嵌运行时）       │
                         │ 缓冲/节点/通道/队列/时钟/调度 · C ABI 1.0   │
                         └────────────────────────────────────────────┘
                                       ▲
                                       │ 可达基线本地链路时直连
                                       │（无中心 daemon / 统一 broker）
                    ┌────────────────────────────────────────────┐
                    │ 外部网络 / 标准协议（RDP/WebRTC/VNC/SFTP/…）│
                    │   → KOPNET 受限边界适配进程 → 通过认证/策略   │
                    │   → 内部逻辑 Channel（基线 local transport）  │
                    └────────────────────────────────────────────┘
```

当前落地进度：**KOPAW core 已静态依赖 `kopbase`**（并复用调度器/有界队列/时钟）；
KOPMS 与 KOPNET 尚未链接 `kopbase`，仍经 `kopaw_abi.h`/BUS2LAYER/自身传输兼容层对接，
属于后续批次向图中目标边收敛的范围。

| 组成 | 当前静态实现依赖（据 CMake/Cargo） | 说明 |
|---|---|---|
| `kopbase` | 仅 `crossbeam-deque`/`crossbeam-channel` | 不依赖 KOPAW/KOPMS/KOPNET；无 FFmpeg/Wayland/DRM/网络协议头 |
| KOPMS | `kop-common`、`kopms-wire/platform/protocol`、Wayland/Vulkan/DRM/logind；当前还引用 `kopaw/abi/include/kopaw_abi.h` 与 `kopaw/modules/render/shaders`（编译期源共享） | 不链接 `kopaw_core`，不要求 KOPAW 服务运行；对 `kopaw_abi.h`/shader 的静态引用是待迁移的技术债 |
| KOPAW | `kopaw-core -> kop-base`；`kopaw-modules` 用 `kopaw_abi.h`/common/FFmpeg/PortAudio；可选的 `kopaw-kopms-sink` 链接 `kopms-protocol`（BUS 客户端） | 不链接 KOPMS compositor，不要求 KOPMS 服务运行；BUS 客户端是可选出边 |
| KOPNET | `kopnet -> kop-common`；`kopnet-remote -> kopms-wire`（仅线协议编解码，非 compositor）；`kopnet-nodes` 依赖 `kopaw_abi.h`/`frame.hpp`，测试链接 `kopaw_core`；SDK 聚合各库 | 不要求 KOPMS/KOPAW 服务运行；当前仍经 `kopaw_abi.h` 帧信封，尚未接入 `kop_base` 通道模型 |
| SDK/apps | 聚合 `kopaw-modules`、`kopaw_core`、`kopms-protocol`、`kopnet` | 仅应用层聚合，不代表系统运行期互相依赖 |

硬性约束：

1. `kopbase` 不得依赖 KOPAW、KOPMS 或 KOPNET；当前只依赖通用并发 crate
   （`crossbeam-deque` / `crossbeam-channel`），不引入 FFmpeg、Wayland、DRM 或网络协议头。
2. **KOPMS 不依赖 KOPAW 服务**：KOPAW 不运行时合成器仍可独立启动、显示 Wayland 客户端、
   处理输入与 DRM 直出。媒体帧经 Wayland `linux-dmabuf` 或基线本地通道进入合成器。
3. **KOPAW 不依赖 KOPMS**：可独立跑媒体图、转码、音频和本地渲染；KOPMS 只是可选输出端。
4. 同时运行时，KOPMS/KOPAW/KOPNET 通过基线本地链路直接连接节点、端口和缓冲；
   不要求中心 daemon 或统一 broker。
5. 跨系统不得借基线把上层专属语义下沉或反向依赖：`KopawFrame` 不进入 `kopbase`；
   `kopbase` 只定义 `KopBaseBuffer` + `payload_type` 扩展位，媒体语义由 KOPAW 解释。

## 2. 运行时数据面与本地链路

- 基线本地链路用于同机受保护 IPC：受 `SO_PEERCRED`/对端凭据约束的 Unix socket
  + `SCM_RIGHTS`，或经策略许可的共享内存/外部内存句柄。它属于 `KOP_BASE_CHANNEL_ZONE_LOCAL`。
- 当前仓库中的 BUS2LAYER（KOPMS-S/C）和 KOPNET Unix 隧道是这一本地链路的**过渡性兼容
  实现**；内部消息语义逐步收敛为基线通道模型，KOPNET 不再维护第二套逻辑 Channel 语义，
  其主要职责收敛为安全域/边界路由/兼容适配器和审计。
- 当前 KOPNET 隧道没有内建身份认证/加密；`TRUSTED` 需要显式认证和策略授权，不是
  “内网/VPN 即默认可信”。
- 本地传输只是基线的一种 transport/profile；节点、端口、有界队列和缓冲所有权是基线
  公共模型，不由 KOPNET 重新定义。

### 信任域定义

| 信任域 | 默认范围 | 能力 | 说明 |
|---|---|---|---|
| `LOCAL` | 同一台机器上的受保护 IPC | 可传真实主机 FD、共享内存/外部内存、零拷贝 | 仅当传输有对端认证/约束且策略允许时默认“内部”；不是“同机即天然可信” |
| `TRUSTED` | 经显式认证与授权的外部网络对端 | 不能传主机 FD/共享内存句柄/零拷贝 | 局域网、VPN、公网**默认**属于外部，除非明确完成认证与策略授权才可进入 |
| `EXTERNAL` | 标准协议/边界适配器会话 | 不得直接访问内部节点或共享内存 | 外部协议到内部通道的翻译必须发生在受限边界进程中 |

`kopbase::channel` 的校验已经锁定：`FD_PASS` / `ZERO_COPY` 只能出现在 `LOCAL` 域；
Stream 必须声明有序+可靠；外部/受信域不得声明主机 FD 或零拷贝能力。

### 远程控制与非本地文件的边界

- 远程控制（RDP/WebRTC/VNC 等）和非本地文件收发（SFTP/SMB/WebDAV 等）在 KOPNET
  边界层终止标准协议，经认证/策略/能力授权后映射为内部逻辑通道。
- **外部协议解析不得进入 KOP 核心进程**。外部兼容适配器虽随 KOPNET 分发，建议运行在
  受限独立进程中，只获得当前会话所需的通道能力，不获得合成器/管线的任意内部访问权。
- 这是安全架构要求；当前实现中适配器还未统一进程隔离，详见第 4 节差距。

## 3. 各系统的唯一事实源

### KOPMS：Wayland/xdg 的 WM 状态是唯一事实源

- 通用 Wayland/xdg 语义（surface、xdg_toplevel/popup、seat/输入焦点、窗口几何、
  剪贴板所有者、输出配置）必须由 KOPMS 的 WM 状态机唯一裁决。
- BUS2LAYER、KOPNET `RemoteSession`、KOPAW 媒体流以及未来控制适配器**不得绕过 WM**：
  - 控制请求必须作为 WM 策略/状态机的输入，并返回该状态机生成的 ACK/generation；
  - 媒体帧只能提交到由 WM 拥有生命周期的 surface/窗口，不能自行创建、移动、定焦或
    改变窗口树；
  - 不允许与 Wayland 状态并行的“第二份权威窗口状态”。
- 当前 BUS2LAYER `CONTROL_COMMAND` 是历史兼容控制通道，已有窗口/焦点/剪贴板/ownership
  语义；它必须逐步收敛到同一 WM 状态机，不得再新增绕过路径。

### KOPAW：媒体语义归 KOPAW，服务层是演进目标

- 音频/视频图、媒体格式、时间戳、颜色/HDR、设备与路由策略归 KOPAW；`kopaw-core`
  的图执行、媒体队列背压、媒体时钟和 `KopawFrame` C ABI 建立在基线之上。
- 当前 `kopaw-core` 已复用基线的调度器、有界队列和时钟（通过兼容包装保持既有 ABI/测试）。
- 完整 PipeWire 类系统服务还需要 daemon/IPC、多客户端图、设备管理、会话与权限、
  采集/混音/编码封装节点；在这些落地前，文档和接口不宣称 KOPAW 已是完整服务。

### KOPNET：边界安全与适配器

- KOPNET 保留安全域定义、边界路由、认证/策略接入、标准协议适配器和审计。
- 本地/可信内部传输收敛为基线 transport/profile；内部逻辑通道语义不重复维护。
- 当前已实现 TCP/UDP/Unix/relay/SSH 与受限 RTP 适配、隧道多路复用/credit/FD 透传、
  会话重连和 `sdk::NetTunnel`；RTC/RDP 适配器仍未实现，RTP 不是完整 RTSP/SDP/SRTP。

## 4. 当前实现差距（诚实边界）

| 系统 | 已具备 | 仍缺 / 风险 |
|---|---|---|
| KOP Base | 缓冲/平面/栅栏模型与校验、节点/端口虚表校验、通道信任域校验、工作窃取调度、通用有界缓冲队列、单调插值时钟、C ABI 1.0（`kop_base_abi.h`）与 C/C++ ABI 测试 | 通用图执行运行时、跨进程本地 transport 实现、节点生命周期引擎仍在后续批次；目前 KOPAW 图引擎仍承担媒体图 |
| KOPMS | Wayland/xdg-shell/wl_shm/linux-dmabuf/explicit-sync/输入管线；Vulkan 合成、BUS2LAYER 零拷贝、logind + DRM/KMS SDR 直出 page-flip；`seat_get_touch` 缺能力显式协议错误 | Wayland 与 BUS2LAYER/CONTROL 双轨状态尚未收敛为单一 WM 事实源；surface region/transform、xdg move/resize/popup 语义不完整；HDR10 直出缺 PQ sink 真机验证 |
| KOPAW | 可嵌入实时 AV 图引擎、插件 ABI、FFmpeg/PortAudio/Vulkan/零拷贝、转码/网络输入、C ABI 5.3 | 服务化 daemon/IPC、多客户端设备与路由、会话/权限、采集源、通用编码/封装节点、音频混音/路由尚未完成 |
| KOPNET | 三层模型、通道多路复用/credit/FD 透传、relay/SSH/RTP、重连故障转移、KOPMS remote session、SDK NetTunnel | 隧道无内建身份认证/加密（依赖 SSH/外部安全）；RTP 非完整 RTSP/SDP/RTCP/SRTP；RTC/RDP 未实现；remote session 缺输入注入、剪贴板数据通道、远程音频、文件传输、动态分辨率/多显示器；适配器进程隔离与审计未统一完成 |

## 5. 相关文档

- [architecture.md](architecture.md)：仓库总架构、构建与跨模块红线
- [kopaw-design.md](kopaw-design.md)：KOPAW 图引擎与 ABI
- [kopms-design.md](kopms-design.md)：KOPMS 合成器、BUS2LAYER 与 DRM 输出
- [kopnet-design.md](kopnet-design.md)：KOPNET 隧道、适配器与远程会话
- [roadmap.md](roadmap.md)：里程碑状态与后续路线
