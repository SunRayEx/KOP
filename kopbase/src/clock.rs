//! 通用管线时钟：上报当前位置，并在两次上报之间单调插值。
//!
//! 基线只提供时间推进与激活语义，不解释单位或媒体同步策略；KOPAW 以微秒
//! 媒体时间使用该时钟，其他系统可用作渲染/网络会话时钟。

use std::sync::Mutex;
use std::time::Instant;

use crate::abi::{KOP_BASE_E_INVALID, KOP_BASE_OK};

struct ClockState {
    /// 最近一次上报的位置
    position: i64,
    /// 上报发生时的单调时刻
    at: Instant,
    started: bool,
}

impl Default for ClockState {
    fn default() -> Self {
        ClockState {
            position: 0,
            at: Instant::now(),
            started: false,
        }
    }
}

/// 免毒化访问：任何线程上的 panic 都不会让时钟永久失效。
fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    match m.lock() {
        Ok(g) => g,
        Err(p) => p.into_inner(),
    }
}

#[derive(Default)]
pub struct PipelineClock {
    st: Mutex<ClockState>,
}

impl PipelineClock {
    /// 上报当前位置（单位由使用方定义）。重复上报会推进插值基点。
    pub fn set(&self, position: i64) {
        let mut g = lock(&self.st);
        g.position = position;
        g.at = Instant::now();
        g.started = true;
    }

    /// 当前插值位置：上次上报值 + 上报以来经过的微秒数。
    pub fn now_us(&self) -> i64 {
        let g = lock(&self.st);
        if !g.started {
            return 0;
        }
        g.position + g.at.elapsed().as_micros() as i64
    }

    pub fn active(&self) -> bool {
        lock(&self.st).started
    }
}

/// C ABI 不透明时钟句柄；由 `kop_base_clock_create` 分配，
/// `kop_base_clock_destroy` 释放。
#[repr(C)]
pub struct KopBaseClock {
    inner: PipelineClock,
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_clock_create() -> *mut KopBaseClock {
    Box::into_raw(Box::new(KopBaseClock {
        inner: PipelineClock::default(),
    }))
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_clock_destroy(clock: *mut KopBaseClock) {
    if !clock.is_null() {
        unsafe { drop(Box::from_raw(clock)) };
    }
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_clock_set(clock: *mut KopBaseClock, position: i64) -> i32 {
    match unsafe { clock.as_ref() } {
        Some(clock) => {
            clock.inner.set(position);
            KOP_BASE_OK
        }
        None => KOP_BASE_E_INVALID,
    }
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_clock_now_us(clock: *const KopBaseClock) -> i64 {
    match unsafe { clock.as_ref() } {
        Some(clock) => clock.inner.now_us(),
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn kop_base_clock_active(clock: *const KopBaseClock) -> i32 {
    match unsafe { clock.as_ref() } {
        Some(clock) if clock.inner.active() => 1,
        _ => 0,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::thread;
    use std::time::Duration;

    #[test]
    fn inactive_clock_reads_zero() {
        let c = PipelineClock::default();
        assert!(!c.active());
        assert_eq!(c.now_us(), 0);
    }

    #[test]
    fn interpolates_between_reports() {
        let c = PipelineClock::default();
        c.set(1_000_000);
        thread::sleep(Duration::from_millis(30));
        let t = c.now_us();
        // 30ms 插值 + 调度余量；保证随时间单调推进
        assert!(t >= 1_000_000 + 25_000, "clock did not advance: {t}");
        // 上报后基点前移，不再累计旧插值
        c.set(2_000_000);
        let t2 = c.now_us();
        assert!((2_000_000..2_100_000).contains(&t2));
    }

    #[test]
    fn c_abi_clock_handles_lifecycle_and_null() {
        unsafe {
            assert_eq!(
                kop_base_clock_set(std::ptr::null_mut(), 1),
                KOP_BASE_E_INVALID
            );
            assert_eq!(kop_base_clock_now_us(std::ptr::null()), 0);
            assert_eq!(kop_base_clock_active(std::ptr::null()), 0);
            let c = kop_base_clock_create();
            assert!(!c.is_null());
            assert_eq!(kop_base_clock_active(c), 0);
            assert_eq!(kop_base_clock_now_us(c), 0);
            assert_eq!(kop_base_clock_set(c, 42), KOP_BASE_OK);
            assert_eq!(kop_base_clock_active(c), 1);
            assert!(kop_base_clock_now_us(c) >= 42);
            kop_base_clock_destroy(c);
            kop_base_clock_destroy(std::ptr::null_mut());
        }
    }
}
