//! KOPAW 有界帧队列兼容层：通用队列运行时位于 `kop-base`。
//!
//! 这里只把 `KopawFrame` 的 retain/release 回调适配为基线 `BufferContract`，
//! 帧所有权、背压、停止回收和统计全部复用基线实现，避免语义分叉。

use crate::ffi::KopawFrame;
use kop_base::queue::{BufferContract, BufferQueue};

/// 归还一帧给其生产者（调用 release 回调；引用计数减一，归零才真正释放）。
/// 引擎与队列在所有非消费路径上都通过它释放帧。
pub(crate) unsafe fn release_frame(f: *mut KopawFrame) {
    if f.is_null() {
        return;
    }
    if let Some(rel) = (*f).release {
        rel(f);
    }
}

/// 增加一个引用（tee/多出边向后续链路投递时调用）。
pub(crate) unsafe fn retain_frame(f: *mut KopawFrame) {
    if f.is_null() {
        return;
    }
    if let Some(ret) = (*f).retain {
        ret(f);
    }
}

impl BufferContract for KopawFrame {
    unsafe fn retain_buffer(buffer: *mut Self) {
        retain_frame(buffer);
    }

    unsafe fn release_buffer(buffer: *mut Self) {
        release_frame(buffer);
    }
}

/// KOPAW 媒体帧队列：基线有界队列以 `KopawFrame` 为负载的实例。
pub(crate) type FrameQueue = BufferQueue<KopawFrame>;
pub(crate) type RecvResult = kop_base::queue::RecvResult<KopawFrame>;
pub(crate) use kop_base::queue::SendResult;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::{KopawColorMetadata, KopawSyncFence};
    use std::sync::atomic::{AtomicU8, AtomicUsize, Ordering};
    use std::sync::Arc;
    use std::time::Duration;

    struct Counter {
        released: AtomicUsize,
    }

    unsafe extern "C" fn release(f: *mut KopawFrame) {
        let counter = (*f).user_data as *const Counter;
        (*counter).released.fetch_add(1, Ordering::SeqCst);
        drop(Box::from_raw(f));
    }

    fn frame(counter: &Counter) -> *mut KopawFrame {
        Box::into_raw(Box::new(KopawFrame {
            struct_size: std::mem::size_of::<KopawFrame>() as u32,
            media_type: 0,
            flags: 0,
            pts: 0,
            dts: 0,
            format: unsafe { std::mem::zeroed() },
            dma_buf_handle: 0,
            size: 0,
            stride: 0,
            memory_type: 0,
            dma_fd: -1,
            plane_count: 0,
            planes: unsafe { std::mem::zeroed() },
            acquire_fence: KopawSyncFence {
                kind: 0,
                fd: -1,
                value: 0,
            },
            user_data: counter as *const _ as *mut _,
            retain: None,
            release: Some(release),
            drm_fourcc: 0,
            color: KopawColorMetadata::default(),
        }))
    }

    #[test]
    fn try_recv_counts_successful_dequeues() {
        let counter = Counter {
            released: AtomicUsize::new(0),
        };
        let q = FrameQueue::new(1, Arc::new(AtomicU8::new(0)));
        assert!(q.try_recv().is_none());
        assert!(matches!(q.send(frame(&counter)), SendResult::Ok));
        let received = q.try_recv().unwrap();
        assert_eq!(q.stats.enqueued.load(Ordering::SeqCst), 1);
        assert_eq!(q.stats.dequeued.load(Ordering::SeqCst), 1);
        unsafe { release_frame(received) };
        assert_eq!(counter.released.load(Ordering::SeqCst), 1);
    }

    #[test]
    fn timeout_is_bounded_and_stop_releases_queued_frames() {
        let state = Arc::new(AtomicU8::new(0));
        let counter = Counter {
            released: AtomicUsize::new(0),
        };
        let q = FrameQueue::new(2, state.clone());
        let t0 = std::time::Instant::now();
        assert!(matches!(
            q.recv(Duration::from_millis(5)),
            RecvResult::Timeout
        ));
        assert!(t0.elapsed() < Duration::from_millis(100));
        assert!(matches!(q.send(frame(&counter)), SendResult::Ok));
        state.store(2, Ordering::Release);
        assert!(matches!(
            q.recv(Duration::from_millis(1)),
            RecvResult::Stopped
        ));
        assert!(matches!(q.send(frame(&counter)), SendResult::Stopped));
        q.drain_release();
        assert_eq!(counter.released.load(Ordering::SeqCst), 2);
    }
}
