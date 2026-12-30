//! 通用缓冲契约：引用计数、外部内存平面与同步栅栏。
//!
//! 该模型只描述“一块可跨节点/跨进程传递的缓冲”，不包含音视频尺寸、时间戳
//! 或色彩字段。上层系统通过 `payload_type` 赋予语义（例如 KOPAW 媒体帧、
//! KOPMS 窗口帧或 KOPNET 数据块），并把媒体专属扩展放在自己的封装层中。
//!
//! 所有权约定与管线图一致：
//! - 生产者创建时引用计数为 1；
//! - 队列/链路只搬运指针，不改变所有权；
//! - 成功交接（send/emit）后由接收方负责 `release`；
//! - 多消费者场景在投递前调用 `retain`，每个消费者各自释放一次。

use std::ffi::c_void;
use std::mem::size_of;

use crate::abi::{KOP_BASE_E_INVALID, KOP_BASE_OK};

pub const KOP_BASE_MEMORY_CPU: u32 = 0;
pub const KOP_BASE_MEMORY_DMABUF: u32 = 1;
pub const KOP_BASE_MEMORY_EXTERNAL: u32 = 2;

pub const KOP_BASE_MAX_PLANES: u32 = 4;

/// 缓冲标志：流终结（不携带有效负载的结束标记或最后一块数据）。
pub const KOP_BASE_BUFFER_FLAG_EOS: u32 = 1 << 0;

pub const KOP_BASE_SYNC_NONE: u32 = 0;
pub const KOP_BASE_SYNC_FD: u32 = 1;
pub const KOP_BASE_SYNC_TIMELINE: u32 = 2;

/// 外部内存平面。FD、offset、stride 和 modifier 的生命周期由缓冲的
/// release 回调管理；消费者不得自行关闭 FD。
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct KopBasePlane {
    pub fd: i32,
    pub offset: u32,
    pub stride: u32,
    pub modifier: u64,
}

/// 消费缓冲前需要等待的同步对象；FD 同样由 release 管理。
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct KopBaseFence {
    pub kind: u32,
    pub fd: i32,
    pub value: u64,
}

/// 通用缓冲头。`payload_type` 由上层语义命名空间定义，基线不解释；
/// 共享内存/外部内存的跨进程传递只使用 `planes[]` 中的真实 FD。
#[repr(C)]
pub struct KopBaseBuffer {
    /// 必须为 `sizeof(KopBaseBuffer)` 或调用方所需的前缀大小。
    pub struct_size: u32,
    /// 上层语义类型；0 保留给无语义字节块。
    pub payload_type: u64,
    pub flags: u32,
    pub memory_type: u32,
    /// CPU 内存的本地地址别名，或设备内存的进程内不透明句柄。
    /// 绝不能把这个整数当作跨进程 FD 传递。
    pub memory_handle: u64,
    pub size: usize,
    pub plane_count: u32,
    pub planes: [KopBasePlane; KOP_BASE_MAX_PLANES as usize],
    pub acquire_fence: KopBaseFence,
    /// 生产者私有上下文，基线不解释。
    pub user_data: *mut c_void,
    /// 增加一个引用（tee/广播投递前调用）。
    pub retain: Option<unsafe extern "C" fn(buffer: *mut KopBaseBuffer)>,
    /// 引用归零时释放缓冲头、数据/平面 FD 与同步 FD。
    pub release: Option<unsafe extern "C" fn(buffer: *mut KopBaseBuffer)>,
}

unsafe impl Send for KopBaseBuffer {}
unsafe impl Sync for KopBaseBuffer {}

fn validate_buffer_ref(buffer: &KopBaseBuffer) -> i32 {
    if (buffer.struct_size as usize) < size_of::<KopBaseBuffer>() {
        return KOP_BASE_E_INVALID;
    }
    if buffer.retain.is_none() || buffer.release.is_none() {
        return KOP_BASE_E_INVALID;
    }
    if buffer.flags & !KOP_BASE_BUFFER_FLAG_EOS != 0 {
        return KOP_BASE_E_INVALID;
    }
    let is_eos = buffer.flags & KOP_BASE_BUFFER_FLAG_EOS != 0;
    match buffer.memory_type {
        KOP_BASE_MEMORY_CPU => {
            if buffer.plane_count != 0 {
                return KOP_BASE_E_INVALID;
            }
            if buffer.size > 0 && buffer.memory_handle == 0 {
                return KOP_BASE_E_INVALID;
            }
        }
        KOP_BASE_MEMORY_DMABUF | KOP_BASE_MEMORY_EXTERNAL => {
            if buffer.plane_count == 0 || buffer.plane_count > KOP_BASE_MAX_PLANES {
                return KOP_BASE_E_INVALID;
            }
            for plane in &buffer.planes[..buffer.plane_count as usize] {
                if plane.fd < 0 {
                    return KOP_BASE_E_INVALID;
                }
                if buffer.memory_type == KOP_BASE_MEMORY_DMABUF && plane.stride == 0 {
                    return KOP_BASE_E_INVALID;
                }
            }
        }
        _ => return KOP_BASE_E_INVALID,
    }
    if is_eos {
        // EOS 可以带最后一块有效数据，也可以是空标记；无需额外约束。
    }
    match buffer.acquire_fence.kind {
        KOP_BASE_SYNC_NONE => {
            if buffer.acquire_fence.fd >= 0 {
                return KOP_BASE_E_INVALID;
            }
        }
        KOP_BASE_SYNC_FD | KOP_BASE_SYNC_TIMELINE => {
            if buffer.acquire_fence.fd < 0 {
                return KOP_BASE_E_INVALID;
            }
        }
        _ => return KOP_BASE_E_INVALID,
    }
    KOP_BASE_OK
}

/// 校验通用缓冲契约（不解释 payload_type）。
#[no_mangle]
pub unsafe extern "C" fn kop_base_buffer_validate(buffer: *const KopBaseBuffer) -> i32 {
    if buffer.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let buffer = unsafe { &*buffer };
    validate_buffer_ref(buffer)
}

/// 增加缓冲引用。缺少 retain 回调或契约非法时返回错误且不触碰数据。
#[no_mangle]
pub unsafe extern "C" fn kop_base_buffer_retain(buffer: *mut KopBaseBuffer) -> i32 {
    if buffer.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let rc = validate_buffer_ref(unsafe { &*buffer });
    if rc != KOP_BASE_OK {
        return rc;
    }
    if let Some(retain) = unsafe { (*buffer).retain } {
        unsafe { retain(buffer) };
    }
    KOP_BASE_OK
}

/// 释放一个缓冲引用。回调由生产者实现，最后一个引用归零时回收全部资源。
#[no_mangle]
pub unsafe extern "C" fn kop_base_buffer_release(buffer: *mut KopBaseBuffer) -> i32 {
    if buffer.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let rc = validate_buffer_ref(unsafe { &*buffer });
    if rc != KOP_BASE_OK {
        return rc;
    }
    if let Some(release) = unsafe { (*buffer).release } {
        unsafe { release(buffer) };
    }
    KOP_BASE_OK
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::sync::Arc;

    struct Counter {
        retained: AtomicUsize,
        released: AtomicUsize,
    }

    unsafe extern "C" fn test_retain(buffer: *mut KopBaseBuffer) {
        let counter = &*((*buffer).user_data as *const Counter);
        counter.retained.fetch_add(1, Ordering::SeqCst);
    }

    unsafe extern "C" fn test_release(buffer: *mut KopBaseBuffer) {
        let counter = &*((*buffer).user_data as *const Counter);
        counter.released.fetch_add(1, Ordering::SeqCst);
    }

    fn cpu_buffer(counter: &Arc<Counter>) -> KopBaseBuffer {
        KopBaseBuffer {
            struct_size: size_of::<KopBaseBuffer>() as u32,
            payload_type: 0x1234,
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
            user_data: Arc::as_ptr(counter) as *mut c_void,
            retain: Some(test_retain),
            release: Some(test_release),
        }
    }

    #[test]
    fn retain_and_release_follow_callbacks() {
        unsafe {
            let counter = Arc::new(Counter {
                retained: AtomicUsize::new(0),
                released: AtomicUsize::new(0),
            });
            let mut buffer = cpu_buffer(&counter);
            let ptr = &mut buffer as *mut KopBaseBuffer;
            assert_eq!(kop_base_buffer_validate(ptr), KOP_BASE_OK);
            assert_eq!(kop_base_buffer_retain(ptr), KOP_BASE_OK);
            assert_eq!(kop_base_buffer_release(ptr), KOP_BASE_OK);
            assert_eq!(counter.retained.load(Ordering::SeqCst), 1);
            assert_eq!(counter.released.load(Ordering::SeqCst), 1);
        }
    }

    #[test]
    fn dmabuf_requires_planes_and_valid_fence() {
        unsafe {
            let counter = Arc::new(Counter {
                retained: AtomicUsize::new(0),
                released: AtomicUsize::new(0),
            });
            let mut buffer = cpu_buffer(&counter);
            buffer.memory_type = KOP_BASE_MEMORY_DMABUF;
            buffer.plane_count = 0;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_E_INVALID);

            buffer.plane_count = 1;
            buffer.planes[0] = KopBasePlane {
                fd: 7,
                offset: 0,
                stride: 320,
                modifier: 0,
            };
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_OK);
            buffer.acquire_fence.kind = KOP_BASE_SYNC_FD;
            buffer.acquire_fence.fd = -1;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_E_INVALID);
            buffer.acquire_fence.fd = 9;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_OK);
        }
    }

    #[test]
    fn cpu_buffer_rejects_planes_and_wrong_size() {
        unsafe {
            let counter = Arc::new(Counter {
                retained: AtomicUsize::new(0),
                released: AtomicUsize::new(0),
            });
            let mut buffer = cpu_buffer(&counter);
            buffer.plane_count = 1;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_E_INVALID);
            buffer.plane_count = 0;
            buffer.struct_size = 4;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_E_INVALID);
            buffer.struct_size = size_of::<KopBaseBuffer>() as u32;
            buffer.retain = None;
            assert_eq!(kop_base_buffer_validate(&buffer), KOP_BASE_E_INVALID);
        }
    }
}
