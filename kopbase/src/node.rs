//! 通用节点/端口模型：节点虚表、输入输出端口和响应式投递约定。
//!
//! 这里不定义任何媒体格式。回调收到/交接的是 `KopBaseBuffer`，其
//! `payload_type` 与上层扩展由具体系统解释。模型只规定所有系统共有的生命周期、
//! 端口与所有权边界，执行图和跨进程链路在后续基线阶段落地。

use std::ffi::c_void;
use std::mem::size_of;
use std::os::raw::c_char;

use crate::abi::{KOP_BASE_E_INVALID, KOP_BASE_OK};
use crate::buffer::KopBaseBuffer;

pub const KOP_BASE_MAX_PORTS: u32 = 64;

/// 汇聚节点（完成状态由节点显式记账）。
pub const KOP_BASE_NODE_FLAG_SINK: u32 = 1 << 0;
/// 自驱动节点：引擎不代为拉取输入，节点在 run 内自行读取端口。
pub const KOP_BASE_NODE_FLAG_SELF_DRIVEN: u32 = 1 << 1;

#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct KopBaseOutput {
    pub id: u64,
}

/// 节点实现侧回调（由 C++/Rust 实现）。
///
/// 所有权约定（send/send_port）：
/// - 返回 `KOP_BASE_OK`：节点接管缓冲，之后自行 release；
/// - 返回非 0：节点未接管，引擎负责 release。
#[repr(C)]
#[derive(Clone, Copy)]
pub struct KopBaseNodeVTable {
    pub struct_size: u32,
    /// 源节点/自驱动节点的主体循环，返回即视为节点退出。
    pub run: Option<unsafe extern "C" fn(user: *mut c_void) -> i32>,
    /// 响应式节点收到一个缓冲。
    pub send: Option<unsafe extern "C" fn(user: *mut c_void, buffer: *mut KopBaseBuffer) -> i32>,
    /// 停止提示：节点应尽快使阻塞点退出。
    pub stop: Option<unsafe extern "C" fn(user: *mut c_void)>,
    /// 图析构时调用，节点释放自身资源（此时节点线程必然已全部退出）。
    pub destroy: Option<unsafe extern "C" fn(user: *mut c_void)>,
    /// 图注册后绑定输出端口句柄。
    pub bind_output:
        Option<unsafe extern "C" fn(user: *mut c_void, port: u32, output: KopBaseOutput)>,
    /// 多入边响应式节点按端口收缓冲。
    pub send_port: Option<
        unsafe extern "C" fn(user: *mut c_void, buffer: *mut KopBaseBuffer, port: u32) -> i32,
    >,
}

#[repr(C)]
pub struct KopBaseNodeDesc {
    pub struct_size: u32,
    /// 诊断用名称（引擎会拷贝；不得为空）。
    pub name: *const c_char,
    pub user_data: *mut c_void,
    pub outputs: u32,
    pub inputs: u32,
    /// 每条入边的有界队列容量（必须 > 0）。
    pub queue_capacity: u32,
    /// `KOP_BASE_NODE_FLAG_*` 位掩码。
    pub flags: u32,
    pub vtable: *const KopBaseNodeVTable,
}

/// 校验节点描述与虚表的结构和回调组合。
#[no_mangle]
pub unsafe extern "C" fn kop_base_node_validate(desc: *const KopBaseNodeDesc) -> i32 {
    if desc.is_null() {
        return KOP_BASE_E_INVALID;
    }
    let desc = unsafe { &*desc };
    if (desc.struct_size as usize) < size_of::<KopBaseNodeDesc>() {
        return KOP_BASE_E_INVALID;
    }
    if desc.name.is_null() || desc.vtable.is_null() {
        return KOP_BASE_E_INVALID;
    }
    if desc.outputs > KOP_BASE_MAX_PORTS
        || desc.inputs > KOP_BASE_MAX_PORTS
        || desc.queue_capacity == 0
    {
        return KOP_BASE_E_INVALID;
    }
    if desc.flags & !(KOP_BASE_NODE_FLAG_SINK | KOP_BASE_NODE_FLAG_SELF_DRIVEN) != 0 {
        return KOP_BASE_E_INVALID;
    }
    let vt = unsafe { &*desc.vtable };
    if (vt.struct_size as usize) < size_of::<KopBaseNodeVTable>() {
        return KOP_BASE_E_INVALID;
    }
    let self_driven = desc.flags & KOP_BASE_NODE_FLAG_SELF_DRIVEN != 0;
    if self_driven && vt.run.is_none() {
        return KOP_BASE_E_INVALID;
    }
    if !self_driven {
        if desc.inputs == 0 {
            if vt.run.is_none() {
                return KOP_BASE_E_INVALID;
            }
        } else {
            if desc.inputs > 1 && vt.send_port.is_none() {
                return KOP_BASE_E_INVALID;
            }
            if desc.inputs == 1 && vt.send.is_none() && vt.send_port.is_none() {
                return KOP_BASE_E_INVALID;
            }
        }
    }
    KOP_BASE_OK
}

#[cfg(test)]
mod tests {
    use super::*;

    unsafe extern "C" fn dummy_send(_user: *mut c_void, _buffer: *mut KopBaseBuffer) -> i32 {
        KOP_BASE_OK
    }

    unsafe extern "C" fn dummy_run(_user: *mut c_void) -> i32 {
        KOP_BASE_OK
    }

    fn vtable() -> KopBaseNodeVTable {
        KopBaseNodeVTable {
            struct_size: size_of::<KopBaseNodeVTable>() as u32,
            run: Some(dummy_run),
            send: Some(dummy_send),
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        }
    }

    fn desc(vt: &KopBaseNodeVTable) -> KopBaseNodeDesc {
        KopBaseNodeDesc {
            struct_size: size_of::<KopBaseNodeDesc>() as u32,
            name: c"node".as_ptr(),
            user_data: std::ptr::null_mut(),
            outputs: 1,
            inputs: 1,
            queue_capacity: 4,
            flags: 0,
            vtable: vt,
        }
    }

    unsafe extern "C" fn dummy_send_port(
        _user: *mut c_void,
        _buffer: *mut KopBaseBuffer,
        _port: u32,
    ) -> i32 {
        KOP_BASE_OK
    }

    #[test]
    fn multi_input_reactive_requires_send_port() {
        unsafe {
            let vt = vtable();
            let mut d = desc(&vt);
            d.inputs = 2;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
            let mut vt2 = vt;
            vt2.send_port = Some(dummy_send_port);
            d.vtable = &vt2;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_OK);
        }
    }

    #[test]
    fn source_and_self_driven_require_run() {
        unsafe {
            let mut vt = vtable();
            vt.run = None;
            let mut d = desc(&vt);
            d.inputs = 0;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
            d.flags = KOP_BASE_NODE_FLAG_SELF_DRIVEN;
            d.inputs = 1;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
            vt.run = Some(dummy_run);
            d.vtable = &vt;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_OK);
        }
    }

    #[test]
    fn malformed_descriptor_is_rejected() {
        unsafe {
            let vt = vtable();
            let mut d = desc(&vt);
            d.struct_size = 4;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
            d.struct_size = size_of::<KopBaseNodeDesc>() as u32;
            d.queue_capacity = 0;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
            d.queue_capacity = 1;
            d.flags = 1 << 30;
            assert_eq!(kop_base_node_validate(&d), KOP_BASE_E_INVALID);
        }
    }
}
