//! kopaw-core：KOPAW（Kongar Pipe Audio/Video Wire）音视频图引擎。
//!
//! KOPAW 是建立在 KOP 管线基线（`kop-base`）之上的音视频系统服务核心：
//! 通用工作窃取调度由基线提供，本 crate 负责媒体图、AV 队列背压、媒体时钟
//! 和 C++ 节点 ABI。跨系统共用的缓冲/节点/通道模型定义在 `kop-base`，不得
//! 把 `KopawFrame` 或媒体语义反向下沉到基线。

pub mod clock;
pub mod ffi;
pub mod graph;
pub mod queue;
pub mod scheduler {
    //! 兼容重导出：调度器实现位于 KOP 管线基线。
    pub use kop_base::scheduler::*;
}
