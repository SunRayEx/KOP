//! KOPAW 媒体时钟兼容层：时间推进与单调插值由 KOP 管线基线提供。

/// 媒体时钟：KOPAW 以微秒为单位驱动 A/V 同步。
pub use kop_base::clock::PipelineClock as MediaClock;
