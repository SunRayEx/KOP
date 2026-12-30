//! 管线基线的稳定版本与能力发现。

use std::mem::size_of;

pub const KOP_BASE_ABI_MAJOR: u32 = 1;
pub const KOP_BASE_ABI_MINOR: u32 = 0;
pub const KOP_BASE_ABI_VERSION: u32 = 0x0001_0000;

/// 缓冲引用计数与独占转移契约。
pub const KOP_BASE_CAP_BUFFER_OWNERSHIP: u64 = 0x0001;
/// 节点/端口描述与多入边端口投递模型。
pub const KOP_BASE_CAP_NODE_MODEL: u64 = 0x0002;
/// 通道种类、信任域、能力与容量模型。
pub const KOP_BASE_CAP_CHANNEL_MODEL: u64 = 0x0004;
/// 通用工作窃取调度器。
pub const KOP_BASE_CAP_POOL_SCHEDULER: u64 = 0x0008;
/// DMA-BUF 平面描述与跨进程 FD 所有权。
pub const KOP_BASE_CAP_DMABUF: u64 = 0x0010;
/// 非 DMA-BUF 的通用外部内存句柄/平面描述。
pub const KOP_BASE_CAP_EXTERNAL_MEMORY: u64 = 0x0020;
/// 通用管线时钟：位置上报与单调插值。
pub const KOP_BASE_CAP_CLOCK: u64 = 0x0040;
/// 通用有界缓冲队列：引用计数缓冲的背压搬运与停止回收。
pub const KOP_BASE_CAP_BUFFER_QUEUE: u64 = 0x0080;

pub const KOP_BASE_ABI_CAPABILITIES: u64 = KOP_BASE_CAP_BUFFER_OWNERSHIP
    | KOP_BASE_CAP_NODE_MODEL
    | KOP_BASE_CAP_CHANNEL_MODEL
    | KOP_BASE_CAP_POOL_SCHEDULER
    | KOP_BASE_CAP_DMABUF
    | KOP_BASE_CAP_EXTERNAL_MEMORY
    | KOP_BASE_CAP_CLOCK
    | KOP_BASE_CAP_BUFFER_QUEUE;

/// 所有基线 ABI 函数共用的状态码。
pub const KOP_BASE_OK: i32 = 0;
pub const KOP_BASE_E_INVALID: i32 = 1;
pub const KOP_BASE_E_UNSUPPORTED: i32 = 2;
pub const KOP_BASE_E_STOPPED: i32 = 3;
pub const KOP_BASE_E_TIMEOUT: i32 = 4;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KopBaseAbiInfo {
    pub struct_size: u32,
    pub major: u32,
    pub minor: u32,
    /// 宿主/客户端声明或查询的能力位。
    pub capabilities: u64,
}

/// 返回基线 ABI 身份与能力位。调用方无需先初始化输出结构。
#[no_mangle]
pub unsafe extern "C" fn kop_base_abi_info() -> KopBaseAbiInfo {
    KopBaseAbiInfo {
        struct_size: size_of::<KopBaseAbiInfo>() as u32,
        major: KOP_BASE_ABI_MAJOR,
        minor: KOP_BASE_ABI_MINOR,
        capabilities: KOP_BASE_ABI_CAPABILITIES,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn abi_info_is_self_describing() {
        unsafe {
            let info = kop_base_abi_info();
            assert_eq!(info.struct_size as usize, size_of::<KopBaseAbiInfo>());
            assert_eq!(info.major, KOP_BASE_ABI_MAJOR);
            assert_eq!(info.minor, KOP_BASE_ABI_MINOR);
            assert_eq!(info.capabilities, KOP_BASE_ABI_CAPABILITIES);
            assert_eq!(KOP_BASE_ABI_VERSION, 0x0001_0000);
        }
    }
}
