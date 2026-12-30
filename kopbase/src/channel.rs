//! 通用通道模型：逻辑流/数据报、信任域、能力与容量。
//!
//! 通道只定义“如何安全、有序、有界地搬运字节/FD/缓冲引用”的契约，
//! 具体传输由 KOPNET 的本地传输绑定或上层适配器提供。外部网络协议不
//! 直接实现本模型；边界适配器在通过认证/授权后，才把会话翻译成内部通道。

use std::mem::size_of;

use crate::abi::{KOP_BASE_E_INVALID, KOP_BASE_OK};

pub const KOP_BASE_CHANNEL_KIND_STREAM: u32 = 0;
pub const KOP_BASE_CHANNEL_KIND_DATAGRAM: u32 = 1;

/// 本机受保护传输（例如受 peer credentials 约束的 Unix socket/共享内存）。
pub const KOP_BASE_CHANNEL_ZONE_LOCAL: u32 = 0;
/// 经过明确认证与能力授权的外部受信域；不能携带主机 FD/共享内存句柄。
pub const KOP_BASE_CHANNEL_ZONE_TRUSTED: u32 = 1;
/// 面向外部适配器的边界域；不得直接访问 KOP 内部节点或共享内存。
pub const KOP_BASE_CHANNEL_ZONE_EXTERNAL: u32 = 2;

pub const KOP_BASE_CHANNEL_FLAG_ORDERED: u32 = 1 << 0;
pub const KOP_BASE_CHANNEL_FLAG_RELIABLE: u32 = 1 << 1;
/// 允许传递真实主机 FD（仅本机信任域）。
pub const KOP_BASE_CHANNEL_FLAG_FD_PASS: u32 = 1 << 2;
/// 允许引用共享内存/外部内存句柄或零拷贝缓冲（仅本机信任域）。
pub const KOP_BASE_CHANNEL_FLAG_ZERO_COPY: u32 = 1 << 3;
/// 使用端到端 credit/低水位回压。
pub const KOP_BASE_CHANNEL_FLAG_CREDIT: u32 = 1 << 4;
/// 允许通道间独立并行，不因单通道背压阻塞控制面。
pub const KOP_BASE_CHANNEL_FLAG_PARALLEL: u32 = 1 << 5;

pub const KOP_BASE_MAX_CHANNEL_FDS: u32 = 8;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KopBaseChannelDesc {
    pub struct_size: u32,
    /// `KOP_BASE_CHANNEL_KIND_*`
    pub kind: u32,
    /// `KOP_BASE_CHANNEL_ZONE_*`
    pub zone: u32,
    /// `KOP_BASE_CHANNEL_FLAG_*` 能力位。
    pub flags: u32,
    /// 每个方向的在途消息/缓冲上限（有界队列容量）。
    pub capacity: u32,
    /// 单条消息的最大字节数。
    pub max_payload: u32,
    /// 单条消息最多携带的 FD 数；未声明 FD_PASS 时必须为 0。
    pub max_fds: u32,
    /// 调度优先级：0=控制面，1=交互媒体，2=普通媒体，3=批量/文件。
    pub priority: u32,
}

/// 校验通道描述，并拒绝把内部 FD/共享内存能力授予外部或受信远程域。
#[no_mangle]
pub unsafe extern "C" fn kop_base_channel_validate(desc: *const KopBaseChannelDesc) -> i32 {
    if desc.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let desc = unsafe { &*desc };
    if (desc.struct_size as usize) < size_of::<KopBaseChannelDesc>() {
        return KOP_BASE_E_INVALID;
    }
    if desc.kind != KOP_BASE_CHANNEL_KIND_STREAM && desc.kind != KOP_BASE_CHANNEL_KIND_DATAGRAM {
        return KOP_BASE_E_INVALID;
    }
    if desc.zone > KOP_BASE_CHANNEL_ZONE_EXTERNAL {
        return KOP_BASE_E_INVALID;
    }
    if desc.capacity == 0 || desc.max_payload == 0 {
        return KOP_BASE_E_INVALID;
    }
    if desc.max_fds > KOP_BASE_MAX_CHANNEL_FDS || desc.priority > 3 {
        return KOP_BASE_E_INVALID;
    }
    let flags = desc.flags;
    if flags
        & !(KOP_BASE_CHANNEL_FLAG_ORDERED
            | KOP_BASE_CHANNEL_FLAG_RELIABLE
            | KOP_BASE_CHANNEL_FLAG_FD_PASS
            | KOP_BASE_CHANNEL_FLAG_ZERO_COPY
            | KOP_BASE_CHANNEL_FLAG_CREDIT
            | KOP_BASE_CHANNEL_FLAG_PARALLEL)
        != 0
    {
        return KOP_BASE_E_INVALID;
    }
    if desc.kind == KOP_BASE_CHANNEL_KIND_STREAM
        && (flags & (KOP_BASE_CHANNEL_FLAG_ORDERED | KOP_BASE_CHANNEL_FLAG_RELIABLE))
            != (KOP_BASE_CHANNEL_FLAG_ORDERED | KOP_BASE_CHANNEL_FLAG_RELIABLE)
    {
        return KOP_BASE_E_INVALID;
    }
    let local_only = flags & (KOP_BASE_CHANNEL_FLAG_FD_PASS | KOP_BASE_CHANNEL_FLAG_ZERO_COPY);
    if local_only != 0 && desc.zone != KOP_BASE_CHANNEL_ZONE_LOCAL {
        return KOP_BASE_E_INVALID;
    }
    let passes_fds = flags & KOP_BASE_CHANNEL_FLAG_FD_PASS != 0;
    if passes_fds != (desc.max_fds > 0) {
        return KOP_BASE_E_INVALID;
    }
    KOP_BASE_OK
}

#[cfg(test)]
mod tests {
    use super::*;

    fn stream_local() -> KopBaseChannelDesc {
        KopBaseChannelDesc {
            struct_size: size_of::<KopBaseChannelDesc>() as u32,
            kind: KOP_BASE_CHANNEL_KIND_STREAM,
            zone: KOP_BASE_CHANNEL_ZONE_LOCAL,
            flags: KOP_BASE_CHANNEL_FLAG_ORDERED
                | KOP_BASE_CHANNEL_FLAG_RELIABLE
                | KOP_BASE_CHANNEL_FLAG_FD_PASS
                | KOP_BASE_CHANNEL_FLAG_PARALLEL,
            capacity: 16,
            max_payload: 1 << 20,
            max_fds: 4,
            priority: 1,
        }
    }

    #[test]
    fn local_stream_can_pass_fds() {
        unsafe {
            let desc = stream_local();
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_OK);
        }
    }

    #[test]
    fn remote_or_external_zones_cannot_claim_fd_or_zero_copy() {
        unsafe {
            let mut desc = stream_local();
            desc.zone = KOP_BASE_CHANNEL_ZONE_TRUSTED;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_E_INVALID);
            desc.zone = KOP_BASE_CHANNEL_ZONE_EXTERNAL;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_E_INVALID);
            desc.flags &= !(KOP_BASE_CHANNEL_FLAG_FD_PASS | KOP_BASE_CHANNEL_FLAG_ZERO_COPY);
            desc.max_fds = 0;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_OK);
        }
    }

    #[test]
    fn stream_requires_ordered_reliable_and_fd_flag_matches_limit() {
        unsafe {
            let mut desc = stream_local();
            desc.flags &= !KOP_BASE_CHANNEL_FLAG_ORDERED;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_E_INVALID);
            let mut desc = stream_local();
            desc.max_fds = 2;
            desc.flags &= !KOP_BASE_CHANNEL_FLAG_FD_PASS;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_E_INVALID);
            let mut desc = stream_local();
            desc.priority = 4;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_E_INVALID);
        }
    }

    #[test]
    fn datagram_does_not_require_ordering() {
        unsafe {
            let mut desc = stream_local();
            desc.kind = KOP_BASE_CHANNEL_KIND_DATAGRAM;
            desc.zone = KOP_BASE_CHANNEL_ZONE_EXTERNAL;
            desc.flags = KOP_BASE_CHANNEL_FLAG_PARALLEL;
            desc.max_fds = 0;
            assert_eq!(kop_base_channel_validate(&desc), KOP_BASE_OK);
        }
    }
}
