//! 通用有界队列：跨线程搬运带引用计数缓冲（独占所有权转移）。
//!
//! - 发送：阻塞式背压；收到停止状态后释放滞留缓冲并返回 STOPPED；
//! - 接收：有界超时轮询，保证停止状态能在 1ms 内被观察到；
//! - 停止/析构时残留缓冲由 `drain_release` 统一归还生产者，杜绝泄漏。
//!
//! 队列只依赖 `BufferContract` 的 retain/release 操作；具体语义（媒体帧、
//! 窗口缓冲或数据块）由上层通过 `payload_type` 与扩展结构解释。

use crossbeam_channel::{RecvTimeoutError, TryRecvError, TrySendError};
use std::marker::PhantomData;
use std::sync::atomic::{AtomicU64, AtomicU8, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

use crate::abi::{KOP_BASE_E_INVALID, KOP_BASE_E_STOPPED, KOP_BASE_E_TIMEOUT, KOP_BASE_OK};
use crate::buffer::{kop_base_buffer_validate, KopBaseBuffer};

/// 管线生命周期中停止态（STOPPING）的数值。上层图状态使用相同的 0..4
/// 顺序；队列只观察该阈值。
pub const KOP_BASE_QUEUE_STOP_STATE: u8 = 2;

/// 带引用计数缓冲的最小所有权契约。
pub trait BufferContract {
    /// 增加一个引用（tee/广播投递前调用）。
    ///
    /// # Safety
    /// `buffer` 必须是有效且由生产者初始化的缓冲头。
    unsafe fn retain_buffer(buffer: *mut Self);
    /// 释放一个引用；归零时回收缓冲资源。
    ///
    /// # Safety
    /// `buffer` 必须是有效且当前调用方确实持有的引用。
    unsafe fn release_buffer(buffer: *mut Self);
}

impl BufferContract for KopBaseBuffer {
    unsafe fn retain_buffer(buffer: *mut Self) {
        if buffer.is_null() {
            return;
        }
        if let Some(retain) = (*buffer).retain {
            retain(buffer);
        }
    }

    unsafe fn release_buffer(buffer: *mut Self) {
        if buffer.is_null() {
            return;
        }
        if let Some(release) = (*buffer).release {
            release(buffer);
        }
    }
}

/// 安全地把裸缓冲指针跨线程搬运。
/// 所有权语义由队列/引擎顺序保证：任一时刻至多一处持有。
struct SendBuffer<B>(*mut B);
unsafe impl<B> Send for SendBuffer<B> {}

pub enum RecvResult<B> {
    /// 调用方获得缓冲所有权
    Frame(*mut B),
    Timeout,
    Stopped,
}

pub enum SendResult {
    Ok,
    /// 队列已停止：缓冲已被队列释放，调用方不得再触碰
    Stopped,
}

/// 链路占用统计（无锁计数；max_occ 为近似峰值）
#[derive(Default)]
pub struct QueueStats {
    pub enqueued: AtomicU64,
    pub dequeued: AtomicU64,
    pub max_occ: AtomicU64,
    pub wait_ns: AtomicU64,
    pub assists: AtomicU64,
}

pub struct BufferQueue<B: BufferContract> {
    cap: usize,
    tx: crossbeam_channel::Sender<SendBuffer<B>>,
    rx: crossbeam_channel::Receiver<SendBuffer<B>>,
    state: Arc<AtomicU8>,
    pub stats: QueueStats,
    _marker: PhantomData<fn(*mut B)>,
}

impl<B: BufferContract> BufferQueue<B> {
    pub fn new(cap: u32, state: Arc<AtomicU8>) -> Self {
        let (tx, rx) = crossbeam_channel::bounded(cap.max(1) as usize);
        BufferQueue {
            cap: cap.max(1) as usize,
            tx,
            rx,
            state,
            stats: QueueStats::default(),
            _marker: PhantomData,
        }
    }

    fn note_enqueue(&self) {
        let enq = self
            .stats
            .enqueued
            .fetch_add(1, Ordering::Relaxed)
            .wrapping_add(1);
        // 入队/出队计数独立采样，出队可能先被记录；峰值按容量截断。
        let occ = enq
            .saturating_sub(self.stats.dequeued.load(Ordering::Relaxed))
            .min(self.cap as u64);
        self.stats.max_occ.fetch_max(occ, Ordering::Relaxed);
    }

    fn note_dequeue(&self) {
        self.stats.dequeued.fetch_add(1, Ordering::Relaxed);
    }

    pub fn capacity(&self) -> usize {
        self.cap
    }

    /// 将队列置为停止态；后续 send/recv 会归还或拒绝在途缓冲。
    pub fn stop(&self) {
        self.state
            .store(KOP_BASE_QUEUE_STOP_STATE, Ordering::Release);
    }

    pub fn is_stopped(&self) -> bool {
        self.state.load(Ordering::Acquire) >= KOP_BASE_QUEUE_STOP_STATE
    }

    /// 阻塞发送：队列满时自旋等待，观察停止标志。
    // 所有权契约由调用方保证：buffer 是当前持有的独占缓冲指针。
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    pub fn send(&self, buffer: *mut B) -> SendResult {
        loop {
            if self.is_stopped() {
                unsafe { B::release_buffer(buffer) };
                return SendResult::Stopped;
            }
            match self.tx.try_send(SendBuffer(buffer)) {
                Ok(()) => {
                    self.note_enqueue();
                    return SendResult::Ok;
                }
                Err(TrySendError::Full(_)) => {
                    let start = std::time::Instant::now();
                    thread::sleep(Duration::from_millis(1));
                    self.stats
                        .wait_ns
                        .fetch_add(start.elapsed().as_nanos() as u64, Ordering::Relaxed);
                }
                Err(TrySendError::Disconnected(_)) => {
                    unsafe { B::release_buffer(buffer) };
                    return SendResult::Stopped;
                }
            }
        }
    }

    /// 带超时接收：供响应式消费循环与自驱动节点使用。
    /// `timeout == Duration::ZERO` 表示不设超时，直到有缓冲或停止。
    // 返回的裸指针所有权被完整转移给调用方，内部仅在停止时释放。
    #[allow(clippy::not_unsafe_ptr_arg_deref)]
    pub fn recv(&self, timeout: Duration) -> RecvResult<B> {
        let deadline_poll = Duration::from_millis(1);
        let mut waited = Duration::ZERO;
        let start = std::time::Instant::now();
        loop {
            if self.is_stopped() {
                return RecvResult::Stopped;
            }
            match self.rx.recv_timeout(deadline_poll) {
                Ok(SendBuffer(buffer)) => {
                    self.note_dequeue();
                    // STOPPING takes precedence over a buffer that became
                    // visible concurrently with the state transition. The
                    // receiver must not leak that ownership.
                    if self.is_stopped() {
                        unsafe { B::release_buffer(buffer) };
                        return RecvResult::Stopped;
                    }
                    return RecvResult::Frame(buffer);
                }
                Err(RecvTimeoutError::Timeout) => {
                    waited += deadline_poll;
                    if timeout != Duration::ZERO
                        && (waited >= timeout || start.elapsed() >= timeout)
                    {
                        return RecvResult::Timeout;
                    }
                }
                Err(RecvTimeoutError::Disconnected) => return RecvResult::Stopped,
            }
        }
    }

    /// 立即取走一个缓冲（无等待）；停止态下拒绝并归还已可见缓冲。
    pub fn try_recv_result(&self) -> RecvResult<B> {
        if self.is_stopped() {
            return RecvResult::Stopped;
        }
        match self.rx.try_recv() {
            Ok(SendBuffer(buffer)) => {
                self.note_dequeue();
                if self.is_stopped() {
                    unsafe { B::release_buffer(buffer) };
                    return RecvResult::Stopped;
                }
                RecvResult::Frame(buffer)
            }
            Err(TryRecvError::Empty) => RecvResult::Timeout,
            Err(TryRecvError::Disconnected) => RecvResult::Stopped,
        }
    }

    /// 立即取走一个缓冲（无等待）。
    #[allow(dead_code)]
    pub fn try_recv(&self) -> Option<*mut B> {
        match self.try_recv_result() {
            RecvResult::Frame(buffer) => Some(buffer),
            RecvResult::Timeout | RecvResult::Stopped => None,
        }
    }

    /// 唤醒阻塞在发送上的生产者：crossbeam 通道无显式唤醒原语，
    /// send 的自旋会自行观察 state 标志，此函数仅作语义占位。
    #[allow(dead_code)]
    pub fn wake_senders(&self) {}

    /// 停止后清空并释放全部滞留缓冲（只允许在所有线程退出后调用）。
    pub fn drain_release(&self) {
        while let Ok(SendBuffer(buffer)) = self.rx.try_recv() {
            self.note_dequeue();
            unsafe { B::release_buffer(buffer) };
        }
    }
}

impl<B: BufferContract> std::fmt::Debug for BufferQueue<B> {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "BufferQueue(cap={})", self.cap)
    }
}

/// C ABI 不透明队列句柄；由 `kop_base_queue_create` 分配，必须由
/// `kop_base_queue_destroy` 释放。
#[repr(C)]
pub struct KopBaseBufferQueue {
    inner: BufferQueue<KopBaseBuffer>,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct KopBaseQueueStats {
    pub enqueued: u64,
    pub dequeued: u64,
    pub max_occ: u64,
    pub wait_ns: u64,
    pub assists: u64,
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_create(capacity: u32) -> *mut KopBaseBufferQueue {
    let state = Arc::new(AtomicU8::new(0));
    Box::into_raw(Box::new(KopBaseBufferQueue {
        inner: BufferQueue::new(capacity, state),
    }))
}

/// 停止并释放队列及所有滞留缓冲；调用方必须确保发送/接收线程已退出。
#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_destroy(queue: *mut KopBaseBufferQueue) {
    if queue.is_null() {
        return;
    }
    let queue = unsafe { Box::from_raw(queue) };
    queue.inner.stop();
    queue.inner.drain_release();
}

/// 发送一个缓冲。成功时接管缓冲所有权；停止态下由队列释放缓冲并返回
/// `KOP_BASE_E_STOPPED`；契约非法返回 `KOP_BASE_E_INVALID` 且不接管。
#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_send(
    queue: *mut KopBaseBufferQueue,
    buffer: *mut KopBaseBuffer,
) -> i32 {
    if queue.is_null() || buffer.is_null() {
        return KOP_BASE_E_INVALID;
    }
    if kop_base_buffer_validate(buffer) != KOP_BASE_OK {
        return KOP_BASE_E_INVALID;
    }
    let queue = unsafe { &*queue };
    match queue.inner.send(buffer) {
        SendResult::Ok => KOP_BASE_OK,
        SendResult::Stopped => KOP_BASE_E_STOPPED,
    }
}

/// 接收一个缓冲。`timeout_ms < 0` 无限等待，`0` 立即轮询，`>0` 有界等待。
/// 返回 `KOP_BASE_OK` 时 `out_buffer` 写入缓冲所有权；`KOP_BASE_E_TIMEOUT`
/// 时无缓冲；`KOP_BASE_E_STOPPED` 时队列已停止。
#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_recv(
    queue: *mut KopBaseBufferQueue,
    timeout_ms: i64,
    out_buffer: *mut *mut KopBaseBuffer,
) -> i32 {
    if queue.is_null() || out_buffer.is_null() {
        return KOP_BASE_E_INVALID;
    }
    unsafe { *out_buffer = std::ptr::null_mut() };
    let queue = unsafe { &*queue };
    let result = if timeout_ms < 0 {
        queue.inner.recv(Duration::ZERO)
    } else if timeout_ms == 0 {
        queue.inner.try_recv_result()
    } else {
        queue.inner.recv(Duration::from_millis(timeout_ms as u64))
    };
    match result {
        RecvResult::Frame(buffer) => {
            unsafe { *out_buffer = buffer };
            KOP_BASE_OK
        }
        RecvResult::Timeout => KOP_BASE_E_TIMEOUT,
        RecvResult::Stopped => KOP_BASE_E_STOPPED,
    }
}

/// 将队列置为停止态；在途缓冲由后续 recv/destroy 或 `kop_base_queue_drain` 回收。
#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_stop(queue: *mut KopBaseBufferQueue) {
    if let Some(queue) = unsafe { queue.as_ref() } {
        queue.inner.stop();
    }
}

/// 停止后清空并释放全部滞留缓冲（调用方必须确保发送/接收线程已退出）。
#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_drain(queue: *mut KopBaseBufferQueue) {
    if let Some(queue) = unsafe { queue.as_ref() } {
        queue.inner.drain_release();
    }
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_capacity(queue: *const KopBaseBufferQueue) -> u32 {
    match unsafe { queue.as_ref() } {
        Some(queue) => queue.inner.capacity() as u32,
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_queue_stats(
    queue: *const KopBaseBufferQueue,
    out: *mut KopBaseQueueStats,
) -> i32 {
    if queue.is_null() || out.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let queue = unsafe { &*queue };
    let stats = KopBaseQueueStats {
        enqueued: queue.inner.stats.enqueued.load(Ordering::Relaxed),
        dequeued: queue.inner.stats.dequeued.load(Ordering::Relaxed),
        max_occ: queue.inner.stats.max_occ.load(Ordering::Relaxed),
        wait_ns: queue.inner.stats.wait_ns.load(Ordering::Relaxed),
        assists: queue.inner.stats.assists.load(Ordering::Relaxed),
    };
    unsafe { *out = stats };
    KOP_BASE_OK
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::buffer::{
        kop_base_buffer_release, KopBaseFence, KopBasePlane, KOP_BASE_MAX_PLANES,
        KOP_BASE_MEMORY_CPU, KOP_BASE_SYNC_NONE,
    };
    use std::ffi::c_void;
    use std::mem::size_of;
    use std::sync::atomic::AtomicUsize;

    struct Counter {
        released: AtomicUsize,
    }

    unsafe extern "C" fn test_retain(_buffer: *mut KopBaseBuffer) {}

    unsafe extern "C" fn test_release(buffer: *mut KopBaseBuffer) {
        let counter = &*((*buffer).user_data as *const Counter);
        counter.released.fetch_add(1, Ordering::SeqCst);
    }

    fn buffer(counter: &Counter) -> *mut KopBaseBuffer {
        Box::into_raw(Box::new(KopBaseBuffer {
            struct_size: size_of::<KopBaseBuffer>() as u32,
            payload_type: 0,
            flags: 0,
            memory_type: KOP_BASE_MEMORY_CPU,
            memory_handle: 0x1000,
            size: 16,
            plane_count: 0,
            planes: [KopBasePlane::default(); KOP_BASE_MAX_PLANES as usize],
            acquire_fence: KopBaseFence {
                kind: KOP_BASE_SYNC_NONE,
                fd: -1,
                value: 0,
            },
            user_data: counter as *const _ as *mut c_void,
            retain: Some(test_retain),
            release: Some(test_release),
        }))
    }

    #[test]
    fn enqueue_stats_tolerate_dequeue_recorded_first() {
        let queue = BufferQueue::<KopBaseBuffer>::new(1, Arc::new(AtomicU8::new(0)));
        queue.note_dequeue();
        queue.note_enqueue();
        assert_eq!(queue.stats.max_occ.load(Ordering::Relaxed), 0);
        queue.note_enqueue();
        queue.note_enqueue();
        assert_eq!(queue.stats.max_occ.load(Ordering::Relaxed), 1);
        queue.stats.enqueued.store(u64::MAX, Ordering::Relaxed);
        queue.note_enqueue();
        assert_eq!(queue.stats.enqueued.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn try_recv_counts_successful_dequeues() {
        let counter = Counter {
            released: AtomicUsize::new(0),
        };
        let q = BufferQueue::<KopBaseBuffer>::new(1, Arc::new(AtomicU8::new(0)));
        assert!(q.try_recv().is_none());
        assert!(matches!(q.send(buffer(&counter)), SendResult::Ok));
        let received = q.try_recv().unwrap();
        assert_eq!(q.stats.enqueued.load(Ordering::SeqCst), 1);
        assert_eq!(q.stats.dequeued.load(Ordering::SeqCst), 1);
        unsafe { <KopBaseBuffer as BufferContract>::release_buffer(received) };
        assert_eq!(counter.released.load(Ordering::SeqCst), 1);
        unsafe { drop(Box::from_raw(received)) };
    }

    #[test]
    fn timeout_is_bounded_and_stop_releases_queued_buffers() {
        let state = Arc::new(AtomicU8::new(0));
        let counter = Counter {
            released: AtomicUsize::new(0),
        };
        let q = BufferQueue::<KopBaseBuffer>::new(2, state.clone());
        let t0 = std::time::Instant::now();
        assert!(matches!(
            q.recv(Duration::from_millis(5)),
            RecvResult::Timeout
        ));
        assert!(t0.elapsed() < Duration::from_millis(100));
        let first = buffer(&counter);
        let second = buffer(&counter);
        assert!(matches!(q.send(first), SendResult::Ok));
        state.store(KOP_BASE_QUEUE_STOP_STATE, Ordering::Release);
        assert!(matches!(
            q.recv(Duration::from_millis(1)),
            RecvResult::Stopped
        ));
        assert!(matches!(q.send(second), SendResult::Stopped));
        q.drain_release();
        unsafe {
            drop(Box::from_raw(first));
            drop(Box::from_raw(second));
        }
        assert_eq!(counter.released.load(Ordering::SeqCst), 2);
    }

    #[test]
    fn c_abi_queue_moves_ownership_and_rejects_invalid_buffers() {
        unsafe {
            let counter = Counter {
                released: AtomicUsize::new(0),
            };
            let queue = kop_base_queue_create(1);
            assert!(!queue.is_null());
            assert_eq!(kop_base_queue_capacity(queue), 1);
            assert_eq!(
                kop_base_queue_send(queue, std::ptr::null_mut()),
                KOP_BASE_E_INVALID
            );
            let invalid = Box::into_raw(Box::new(KopBaseBuffer {
                struct_size: 4,
                ..std::mem::zeroed()
            }));
            assert_eq!(kop_base_queue_send(queue, invalid), KOP_BASE_E_INVALID);
            drop(Box::from_raw(invalid));

            let first = buffer(&counter);
            assert_eq!(kop_base_queue_send(queue, first), KOP_BASE_OK);
            let mut out: *mut KopBaseBuffer = std::ptr::null_mut();
            assert_eq!(kop_base_queue_recv(queue, 0, &mut out), KOP_BASE_OK);
            assert_eq!(out, first);
            assert_eq!(kop_base_queue_recv(queue, 0, &mut out), KOP_BASE_E_TIMEOUT);
            assert_eq!(kop_base_buffer_release(first), KOP_BASE_OK);
            assert_eq!(counter.released.load(Ordering::SeqCst), 1);
            drop(Box::from_raw(first));

            let second = buffer(&counter);
            assert_eq!(kop_base_queue_send(queue, second), KOP_BASE_OK);
            kop_base_queue_stop(queue);
            assert_eq!(kop_base_queue_recv(queue, 1, &mut out), KOP_BASE_E_STOPPED);
            let third = buffer(&counter);
            assert_eq!(kop_base_queue_send(queue, third), KOP_BASE_E_STOPPED);
            let mut stats = KopBaseQueueStats::default();
            assert_eq!(kop_base_queue_stats(queue, &mut stats), KOP_BASE_OK);
            assert_eq!(stats.enqueued, 2);
            assert_eq!(stats.dequeued, 1);
            kop_base_queue_destroy(queue);
            assert_eq!(counter.released.load(Ordering::SeqCst), 3);
            drop(Box::from_raw(second));
            drop(Box::from_raw(third));
        }
    }
}
