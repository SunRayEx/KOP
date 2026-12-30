//! KOP 管线基线（KOP Base）：通用计算机管线系统。
//!
//! 基线提供与音视频、显示和网络协议无关的公共模型：
//! - 通用工作窃取调度器（`scheduler`）；
//! - 引用计数缓冲与外部内存/同步契约（`buffer`）；
//! - 节点、端口、虚表与描述校验（`node`）；
//! - 通道种类、信任域、能力与容量模型（`channel`）；
//! - 通用有界缓冲队列与单调插值时钟（`queue`、`clock`）；
//! - 稳定 C ABI 与版本/能力发现（`abi`）。
//!
//! KOP Base 不是常驻服务：KOPAW/KOPMS/KOPNET 各自内嵌所需的运行时实例，
//! 同时运行时通过基线通道直接连接。基线不得反向依赖任一上层系统。
//! 媒体时间戳、编解码格式、色彩元数据等由 KOPAW 以缓冲扩展解释；Wayland
//! 与网络协议分别归 KOPMS/KOPNET，均不进入本 crate。

pub mod abi;
pub mod buffer;
pub mod channel;
pub mod clock;
pub mod node;
pub mod queue;
pub mod scheduler;

pub use abi::{
    KopBaseAbiInfo, KOP_BASE_ABI_CAPABILITIES, KOP_BASE_ABI_MAJOR, KOP_BASE_ABI_MINOR,
    KOP_BASE_E_INVALID, KOP_BASE_E_STOPPED, KOP_BASE_E_TIMEOUT, KOP_BASE_E_UNSUPPORTED,
    KOP_BASE_OK,
};
pub use buffer::{
    KopBaseBuffer, KopBaseFence, KopBasePlane, KOP_BASE_BUFFER_FLAG_EOS, KOP_BASE_MAX_PLANES,
    KOP_BASE_MEMORY_CPU, KOP_BASE_MEMORY_DMABUF, KOP_BASE_MEMORY_EXTERNAL, KOP_BASE_SYNC_FD,
    KOP_BASE_SYNC_NONE, KOP_BASE_SYNC_TIMELINE,
};
pub use channel::{
    KopBaseChannelDesc, KOP_BASE_CHANNEL_FLAG_CREDIT, KOP_BASE_CHANNEL_FLAG_FD_PASS,
    KOP_BASE_CHANNEL_FLAG_ORDERED, KOP_BASE_CHANNEL_FLAG_PARALLEL, KOP_BASE_CHANNEL_FLAG_RELIABLE,
    KOP_BASE_CHANNEL_FLAG_ZERO_COPY, KOP_BASE_CHANNEL_KIND_DATAGRAM, KOP_BASE_CHANNEL_KIND_STREAM,
    KOP_BASE_CHANNEL_ZONE_EXTERNAL, KOP_BASE_CHANNEL_ZONE_LOCAL, KOP_BASE_CHANNEL_ZONE_TRUSTED,
};
pub use node::{
    KopBaseNodeDesc, KopBaseNodeVTable, KopBaseOutput, KOP_BASE_MAX_PORTS,
    KOP_BASE_NODE_FLAG_SELF_DRIVEN, KOP_BASE_NODE_FLAG_SINK,
};
