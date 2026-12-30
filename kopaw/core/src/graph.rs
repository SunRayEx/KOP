//! 图引擎：节点注册、链路连接、线程调度、EOS 记账与停止/析构语义。
//!
//! 并发模型（MVP，为后续工作窃取调度预留演进空间）：
//! - 每节点至多一线程；三种节点形态：
//!   · 源节点（无入边）：线程运行 `vtable.run`，主动生产；
//!   · 响应式节点（有入边且非自驱动）：引擎线程循环从入边队列取帧调 `vtable.send`；
//!   · 自驱动节点（self_driven）：线程运行 `vtable.run`，节点用 kopaw_node_recv 拉取；
//! - 所有队列统一观察图状态：STOPPING 及之后一切终态都会解除阻塞；
//! - 线程全部退出后，队列滞留帧统一归还生产者，再调用节点 destroy。
//!
//! 安全说明：GraphCore 的内部可变性全部处于 Mutex/Atomic 之后；节点 user
//! 指针的生命周期由 ABI 契约保证（graph_free 返回前 C++ 不得释放节点对象）。
//! 因此这里手动实现 Send/Sync 是有依据的。

use crate::clock::MediaClock;
use crate::ffi::{self, KopawEventFn, KopawEventType, KopawFrame, KopawNodeVTable, KopawOutput};
use crate::queue::{release_frame, retain_frame, FrameQueue, RecvResult, SendResult};
use kop_base::scheduler::Scheduler;
use std::cell::Cell;
use std::collections::{HashMap, HashSet, VecDeque};
use std::os::raw::c_void;
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicU8, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

thread_local! {
    static EVENT_CALLBACK_DEPTH: Cell<u32> = const { Cell::new(0) };
    static STOP_CALLBACK_DEPTH: Cell<u32> = const { Cell::new(0) };
    static ENGINE_THREAD_DEPTH: Cell<u32> = const { Cell::new(0) };
}

struct EventCallbackGuard;
impl EventCallbackGuard {
    fn enter() -> Self {
        EVENT_CALLBACK_DEPTH.with(|depth| depth.set(depth.get() + 1));
        Self
    }
}
impl Drop for EventCallbackGuard {
    fn drop(&mut self) {
        EVENT_CALLBACK_DEPTH.with(|depth| depth.set(depth.get() - 1));
    }
}

struct StopCallbackGuard;
impl StopCallbackGuard {
    fn enter() -> Self {
        STOP_CALLBACK_DEPTH.with(|depth| depth.set(depth.get() + 1));
        Self
    }
}
impl Drop for StopCallbackGuard {
    fn drop(&mut self) {
        STOP_CALLBACK_DEPTH.with(|depth| depth.set(depth.get() - 1));
    }
}

struct EngineThreadGuard;
impl EngineThreadGuard {
    fn enter() -> Self {
        ENGINE_THREAD_DEPTH.with(|depth| depth.set(depth.get() + 1));
        Self
    }
}
impl Drop for EngineThreadGuard {
    fn drop(&mut self) {
        ENGINE_THREAD_DEPTH.with(|depth| depth.set(depth.get() - 1));
    }
}

pub(crate) fn in_reentrant_callback_or_engine_thread() -> bool {
    EVENT_CALLBACK_DEPTH.with(|depth| depth.get() != 0)
        || STOP_CALLBACK_DEPTH.with(|depth| depth.get() != 0)
        || ENGINE_THREAD_DEPTH.with(|depth| depth.get() != 0)
}

/// 每节点统计（性能基线）
#[derive(Default)]
pub(crate) struct NodeStat {
    /// 引擎交付给该节点的帧数（send/recv 合计）
    pub delivered: AtomicU64,
    /// 响应式节点 send 处理累计耗时（µs；自驱动节点不统计）
    pub busy_us: AtomicU64,
    /// 单帧最大处理耗时（µs）
    pub busy_max_us: AtomicU64,
}

pub(crate) struct GraphCore {
    inner: Mutex<Inner>,
    state: Arc<AtomicU8>,
    pub(crate) clock: MediaClock,
    event: Mutex<EventSlot>,
    threads: Mutex<Vec<std::thread::JoinHandle<()>>>,
    /// Serialize stop/teardown. In particular, only one caller may drain and
    /// join the node threads while another caller is shutting down the worker
    /// scheduler.
    stop_lock: Mutex<()>,
    stop_hints_done: AtomicBool,
    /// 每节点统计（下标 = node_id - 1；仅在构建期追加）
    stats: Mutex<Vec<Arc<NodeStat>>>,
    /// emit 总次数（至少一条出边被投递）
    emitted_total: AtomicU64,
    /// 因输出未连接而被丢弃的帧数
    dropped_unconnected: AtomicU64,
    /// 池模式下响应式节点的执行体
    execs: Mutex<Vec<Arc<NodeExec>>>,
    sched: Mutex<Option<Arc<Scheduler>>>,
}

/// 免毒化互斥锁访问：锁中毒时直接取回内部数据继续工作。
fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    match m.lock() {
        Ok(g) => g,
        Err(p) => p.into_inner(),
    }
}

struct EventSlot {
    cb: Option<KopawEventFn>,
    user: *mut c_void,
}

struct NodeSlot {
    name: String,
    user: *mut c_void,
    vt: KopawNodeVTable,
    /// 输出端口 → 出边链路 id 列表（P1：允许多条出边 = tee 广播）
    outputs: Vec<Vec<u64>>,
    /// 输入端口 → 入边链路 id（P2：自驱动节点可多入边；响应式节点固定 1）
    inputs: Vec<Option<u64>>,
    is_sink: bool,
    self_driven: bool,
    /// 声明的每条入边默认队列容量（connect 传 cap=0 时采用）
    queue_cap: u32,
    /// 节点统计（线程共享）
    stat: Arc<NodeStat>,
}

/// 队列、调度器票据和回调执行权在同一把锁下交接。协助消费时，两者可同时存在。
#[derive(Default)]
struct ExecQueue {
    frames: VecDeque<*mut KopawFrame>,
    scheduled: bool,
    running: bool,
}

/// 池调度模式下响应式节点的执行体：有界待处理队列 + 串行认领。
pub(crate) struct NodeExec {
    node_id: u32,
    name: String,
    user: *mut c_void,
    vt: KopawNodeVTable,
    stat: Arc<NodeStat>,
    mx: Mutex<ExecQueue>,
    cv: Condvar,
    // Pool delivery bypasses the channel but shares its capacity and counters.
    link: Arc<FrameQueue>,
    /// 停止后不再接收
    stopped: AtomicBool,
}

// user 指向的 C++ 节点按 ABI 契约在 graph_free 前有效且可跨线程调用；
// 其余字段为原子量/锁保护队列。Arc<NodeExec> 随任务跨线程移动是安全的。
unsafe impl Send for NodeExec {}
unsafe impl Sync for NodeExec {}

impl NodeExec {
    /// Count accepted frames once, whether dispatched or discarded during teardown.
    fn take_pending(&self, st: &mut ExecQueue) -> VecDeque<*mut KopawFrame> {
        self.link
            .stats
            .dequeued
            .fetch_add(st.frames.len() as u64, Ordering::Relaxed);
        std::mem::take(&mut st.frames)
    }
}

struct Link {
    src_node: u32,
    src_port: u32,
    dst_node: u32,
    queue: Arc<FrameQueue>,
}

struct Inner {
    next_node_id: u32,
    link_seq: u64,
    nodes: HashMap<u32, NodeSlot>,
    links: HashMap<u64, Link>,
    /// 输出端口 id → 出边链路 id 列表
    out_to_link: HashMap<u64, Vec<u64>>,
    /// 与拓扑一起在启动时冻结；0 表示每节点一线程。
    workers: u32,
    started: bool,
    destroyed: bool,
    sink_total: usize,
    sink_done: usize,
    /// 已完成记账的汇聚节点，避免重复 sink_done 提前结束图。
    sink_done_nodes: HashSet<u32>,
}

unsafe impl Send for GraphCore {}
unsafe impl Sync for GraphCore {}

impl GraphCore {
    pub fn new() -> Self {
        GraphCore {
            inner: Mutex::new(Inner {
                next_node_id: 1,
                link_seq: 0,
                nodes: HashMap::new(),
                links: HashMap::new(),
                out_to_link: HashMap::new(),
                workers: 0,
                started: false,
                destroyed: false,
                sink_total: 0,
                sink_done: 0,
                sink_done_nodes: HashSet::new(),
            }),
            state: Arc::new(AtomicU8::new(ffi::KOPAW_STATE_IDLE as u8)),
            clock: MediaClock::default(),
            event: Mutex::new(EventSlot {
                cb: None,
                user: std::ptr::null_mut(),
            }),
            threads: Mutex::new(Vec::new()),
            stop_lock: Mutex::new(()),
            stop_hints_done: AtomicBool::new(false),
            stats: Mutex::new(Vec::new()),
            emitted_total: AtomicU64::new(0),
            dropped_unconnected: AtomicU64::new(0),
            execs: Mutex::new(Vec::new()),
            sched: Mutex::new(None),
        }
    }

    pub fn add_node(
        &self,
        name: String,
        user: *mut c_void,
        vt: &KopawNodeVTable,
        outputs: u32,
        inputs: u32,
        queue_capacity: u32,
        is_sink: bool,
        self_driven: bool,
    ) -> Result<u32, i32> {
        if outputs > 64
            || queue_capacity == 0
            || (vt.struct_size as usize) < ffi::KOPAW_NODE_VTABLE_BASE_SIZE
        {
            return Err(ffi::KOPAW_E_INVALID);
        }
        // 响应式节点：单入边走 send；多入边（P2）必须提供 send_port 由引擎
        // 按端口投递；0 入边的源节点合法（run 主动生产）。
        if !self_driven && inputs > 1 && vt.send_port.is_none() {
            return Err(ffi::KOPAW_E_INVALID);
        }
        let mut g = lock(&self.inner);
        if g.started {
            return Err(ffi::KOPAW_E_INVALID); // 运行期不允许改图
        }
        let id = g.next_node_id;
        g.next_node_id += 1;
        let stat = Arc::new(NodeStat::default());
        g.nodes.insert(
            id,
            NodeSlot {
                name,
                user,
                vt: *vt,
                outputs: vec![Vec::new(); outputs as usize],
                inputs: vec![None; inputs as usize],
                is_sink,
                self_driven,
                queue_cap: queue_capacity,
                stat: stat.clone(),
            },
        );
        lock(&self.stats).push(stat);
        Ok(id)
    }

    /// P2：设置池调度 worker 数（0 = 每节点一线程）；仅构建期有效。
    pub fn set_workers(&self, workers: u32) -> u32 {
        let mut g = lock(&self.inner);
        if !g.started && self.state() == ffi::KOPAW_STATE_IDLE {
            g.workers = workers;
        }
        g.workers
    }

    fn output_id(node: u32, port: u32) -> u64 {
        ((node as u64) << 32) | (port as u64)
    }

    pub fn node_output(&self, node: u32, port: u32) -> Option<KopawOutput> {
        let g = lock(&self.inner);
        let n = g.nodes.get(&node)?;
        if port as usize >= n.outputs.len() {
            return None;
        }
        Some(KopawOutput {
            id: Self::output_id(node, port),
        })
    }

    pub fn connect(&self, src: KopawOutput, dst: u32, dst_port: u32, cap: u32) -> i32 {
        let mut g = lock(&self.inner);
        if g.started {
            return ffi::KOPAW_E_INVALID;
        }
        let (src_node, src_port) = ((src.id >> 32) as u32, (src.id & 0xFFFF_FFFF) as u32);
        if src_node == dst {
            return ffi::KOPAW_E_INVALID; // 自环禁止
        }
        {
            let sn = match g.nodes.get(&src_node) {
                Some(n) => n,
                None => return ffi::KOPAW_E_INVALID,
            };
            if src_port as usize >= sn.outputs.len() {
                return ffi::KOPAW_E_INVALID;
            }
            // P1：同一输出端口允许多条出边（tee 广播），不再拒绝
        }
        let dn = match g.nodes.get_mut(&dst) {
            Some(n) => n,
            None => return ffi::KOPAW_E_INVALID,
        };
        if dst_port as usize >= dn.inputs.len() || dn.inputs[dst_port as usize].is_some() {
            return ffi::KOPAW_E_INVALID; // 每个输入端口至多一条入边
        }

        let link_id = {
            g.link_seq += 1;
            let lid = g.link_seq;
            // cap == 0 → 采用目标节点声明的默认容量
            let cap = if cap == 0 {
                g.nodes.get(&dst).map(|n| n.queue_cap).unwrap_or(4)
            } else {
                cap
            };
            g.links.insert(
                lid,
                Link {
                    src_node,
                    src_port,
                    dst_node: dst,
                    queue: Arc::new(FrameQueue::new(cap, self.state.clone())),
                },
            );
            lid
        };
        g.nodes.get_mut(&dst).unwrap().inputs[dst_port as usize] = Some(link_id);
        g.nodes.get_mut(&src_node).unwrap().outputs[src_port as usize].push(link_id);
        g.out_to_link.entry(src.id).or_default().push(link_id);
        ffi::KOPAW_OK
    }

    pub fn start(&self) -> i32 {
        // A graph may only be started once. Keep this check before spawning
        // threads so a repeated start cannot mutate the lifecycle state.
        // Start and stop must not interleave. Without this guard a concurrent
        // stop could observe an empty thread list, return, and then start could
        // publish newly spawned threads after teardown had already completed.
        let stop_guard = lock(&self.stop_lock);
        let mut jobs = Vec::new();
        let mut execs = Vec::new();
        let workers;
        {
            let mut g = lock(&self.inner);
            if g.started || self.state.load(Ordering::Acquire) != ffi::KOPAW_STATE_IDLE as u8 {
                return ffi::KOPAW_E_INVALID;
            }
            g.started = true;
            g.sink_total = g.nodes.values().filter(|n| n.is_sink).count();
            g.sink_done = 0;
            g.sink_done_nodes.clear();
            workers = g.workers;
            // 先确定全部投递目标，再允许任何生产者运行。多输入节点即使
            // 只连接了一个端口，也必须通过 send_port 保留原始端口号。
            for (&id, n) in &g.nodes {
                let kind = match (n.self_driven, n.inputs.as_slice()) {
                    (true, _) => NodeKind::Run,
                    (false, [Some(lid)]) if workers > 0 => {
                        execs.push(Arc::new(NodeExec {
                            node_id: id,
                            name: n.name.clone(),
                            user: n.user,
                            vt: n.vt,
                            stat: n.stat.clone(),
                            mx: Mutex::new(ExecQueue::default()),
                            cv: Condvar::new(),
                            link: g.links[lid].queue.clone(),
                            stopped: AtomicBool::new(false),
                        }));
                        continue;
                    }
                    (false, [Some(lid)]) => NodeKind::Reactive(g.links[lid].queue.clone()),
                    (false, inputs) if inputs.iter().any(Option::is_some) => {
                        NodeKind::MultiReactive(
                            inputs
                                .iter()
                                .map(|lid| lid.map(|l| g.links[&l].queue.clone()))
                                .collect(),
                        )
                    }
                    _ => NodeKind::Run,
                };
                jobs.push((
                    kind,
                    NodeJob {
                        user: n.user,
                        vt: n.vt,
                        is_sink: n.is_sink,
                        name: n.name.clone(),
                        stat: n.stat.clone(),
                    },
                ));
            }
        }

        if workers > 0 {
            let scheduler = Scheduler::new(workers as usize);
            if scheduler.worker_count() == 0 {
                scheduler.shutdown();
                lock(&self.inner).started = false;
                return ffi::KOPAW_E_GENERIC;
            }
            *lock(&self.sched) = Some(scheduler);
            *lock(&self.execs) = execs;
        }

        // 宿主可能观察到 RUNNING 后立即 emit，不能先发布状态再逐个安装执行体。
        if self
            .state
            .compare_exchange(
                ffi::KOPAW_STATE_IDLE as u8,
                ffi::KOPAW_STATE_RUNNING as u8,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            drop(stop_guard);
            self.stop();
            return ffi::KOPAW_E_STOPPED;
        }

        let mut handles = Vec::with_capacity(jobs.len());
        let mut spawn_failed = false;
        for (kind, job) in jobs {
            let this = GraphRef(self);
            let h = std::thread::Builder::new()
                .name(format!("kopaw:{}", job.name))
                .spawn(move || match kind {
                    NodeKind::Reactive(q) => Self::reactive_loop(&this, &job, &q),
                    NodeKind::MultiReactive(queues) => {
                        Self::reactive_multi_loop(&this, &job, &queues)
                    }
                    NodeKind::Run => {
                        if let Some(run) = job.vt.run {
                            let _engine = EngineThreadGuard::enter();
                            let rc = unsafe { run(job.user) };
                            if rc != ffi::KOPAW_OK {
                                unsafe { this.report_error(&job.name, rc) };
                            }
                        }
                    }
                });
            if let Ok(h) = h {
                handles.push(h);
            } else {
                spawn_failed = true;
                break;
            }
        }
        lock(&self.threads).extend(handles);
        if spawn_failed {
            drop(stop_guard);
            self.stop();
            return ffi::KOPAW_E_GENERIC;
        }
        let interrupted = self.state.load(Ordering::Acquire) as i32 == ffi::KOPAW_STATE_STOPPING;
        drop(stop_guard);
        if interrupted {
            // A concurrent stop can only set STOPPING while start owns the
            // lifecycle lock. Finish that request after releasing the lock so
            // no thread or pool task survives a start/stop race.
            self.stop();
            return ffi::KOPAW_E_STOPPED;
        }
        ffi::KOPAW_OK
    }

    /// 响应式消费循环：引擎代为拉取并调用节点的 send，同时记录节点耗时统计。
    fn reactive_loop(this: &GraphRef, job: &NodeJob, queue: &Arc<FrameQueue>) {
        let _engine = EngineThreadGuard::enter();
        loop {
            match queue.recv(Duration::from_millis(2)) {
                RecvResult::Stopped => break,
                RecvResult::Timeout => continue,
                RecvResult::Frame(f) => {
                    let had_eos = unsafe { (*f).flags & ffi::KOPAW_FRAME_FLAG_EOS != 0 };
                    let t0 = Instant::now();
                    let rc = match job.vt.send {
                        Some(send) => {
                            let _engine = EngineThreadGuard::enter();
                            unsafe { send(job.user, f) }
                        }
                        None => ffi::KOPAW_E_GENERIC,
                    };
                    let us = t0.elapsed().as_micros() as u64;
                    job.stat.delivered.fetch_add(1, Ordering::Relaxed);
                    job.stat.busy_us.fetch_add(us, Ordering::Relaxed);
                    job.stat.busy_max_us.fetch_max(us, Ordering::Relaxed);
                    if rc == ffi::KOPAW_OK {
                        if had_eos && job.is_sink {
                            // EOS is consumed by this sink callback. The sink
                            // may still call sink_done later for delayed
                            // hardware drain, but the engine loop must stop
                            // accepting frames immediately.
                            break;
                        }
                        // 非汇聚节点：EOS 由 C++ 侧经 emit 向下游转发
                    } else {
                        // 节点未接管帧，引擎归还生产者
                        unsafe { release_frame(f) };
                        unsafe { this.report_error(&job.name, rc) };
                        break;
                    }
                }
            }
        }
    }

    /// P2 多入边响应式消费循环：轮询各输入端口队列，按端口调用 send_port。
    /// 每端口收到 EOS 后标记完成，全部端口完成（或图停止）时退出；端口队列
    /// 的 Stopped 全局一致（STOPPING/FINISHED 后所有端口同步解除阻塞）。
    /// EOS 转发契约与单入边一致：非汇聚节点自行 emit 下游，汇聚节点在自身
    /// 全部输入完成后经 kopaw_node_sink_done 记账。
    fn reactive_multi_loop(this: &GraphRef, job: &NodeJob, queues: &[Option<Arc<FrameQueue>>]) {
        let _engine = EngineThreadGuard::enter();
        let send_port = match job.vt.send_port {
            Some(f) => f,
            None => return, // add_node 已校验；此处仅防御
        };
        let n = queues.len();
        let mut done = vec![false; n];
        let mut turn = 0usize;
        loop {
            if done.iter().all(|d| *d) {
                return;
            }
            let p = turn % n;
            turn = turn.wrapping_add(1);
            if done[p] {
                continue;
            }
            let queue = match &queues[p] {
                Some(q) => q,
                None => {
                    done[p] = true; // 未连接端口视为终结
                    continue;
                }
            };
            match queue.recv(Duration::from_millis(2)) {
                RecvResult::Stopped => return,
                RecvResult::Timeout => continue,
                RecvResult::Frame(f) => {
                    let had_eos = unsafe { (*f).flags & ffi::KOPAW_FRAME_FLAG_EOS != 0 };
                    let t0 = Instant::now();
                    let rc = {
                        let _engine = EngineThreadGuard::enter();
                        unsafe { send_port(job.user, f, p as u32) }
                    };
                    let us = t0.elapsed().as_micros() as u64;
                    job.stat.delivered.fetch_add(1, Ordering::Relaxed);
                    job.stat.busy_us.fetch_add(us, Ordering::Relaxed);
                    job.stat.busy_max_us.fetch_max(us, Ordering::Relaxed);
                    if rc == ffi::KOPAW_OK {
                        if had_eos {
                            done[p] = true;
                        }
                    } else {
                        // 节点未接管帧，引擎归还生产者
                        unsafe { release_frame(f) };
                        unsafe { this.report_error(&job.name, rc) };
                        return;
                    }
                }
            }
        }
    }

    fn request_stop_signal(&self) {
        // 1) 状态推进到 STOPPING（不回退既有终态）
        let mut cur = self.state.load(Ordering::Acquire);
        while (cur as i32) < ffi::KOPAW_STATE_STOPPING {
            match self.state.compare_exchange_weak(
                cur,
                ffi::KOPAW_STATE_STOPPING as u8,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => break,
                Err(actual) => cur = actual,
            }
        }
        // 2) 唤醒池模式执行体（等待中的 push/drain 立即退出）
        for e in lock(&self.execs).iter() {
            e.stopped.store(true, Ordering::Release);
            e.cv.notify_all();
        }
        if let Some(s) = lock(&self.sched).clone() {
            s.request_stop();
        }
    }

    pub fn stop(&self) -> i32 {
        // A graph that has already been freed must not invoke stop callbacks
        // or touch node users again. This also makes repeated FFI stop/free
        // calls deterministic after teardown.
        if lock(&self.inner).destroyed {
            return ffi::KOPAW_OK;
        }
        // Stop is an idempotent public API, but the teardown itself is not
        // safely parallel: one caller must not shut down the scheduler while
        // another caller is still joining a node that can submit work. A
        // callback or graph-owned worker cannot join itself, so it only
        // publishes the stop signal; an external caller performs the join.
        if in_reentrant_callback_or_engine_thread() {
            self.request_stop_signal();
            return ffi::KOPAW_OK;
        }
        let _stop_guard = lock(&self.stop_lock);

        // 1/2) Publish STOPPING and wake pool execution bodies.
        self.request_stop_signal();
        // 3) 一次性发送节点级停止提示。不要在持有 inner 锁时调用节点
        // 回调：PortAudio stop 可能等待回调线程，而回调线程的 sink_done
        // 又需要获取同一把锁，持锁调用会形成死锁。
        if !self.stop_hints_done.swap(true, Ordering::AcqRel) {
            let hints: Vec<_> = {
                let g = lock(&self.inner);
                g.nodes
                    .values()
                    .filter_map(|n| n.vt.stop.map(|stop| (stop, n.user)))
                    .collect()
            };
            for (stop, user) in hints {
                let _callback = StopCallbackGuard::enter();
                unsafe { stop(user) };
            }
        }
        // 4) 等待全部节点线程退出。Node and pool callbacks are marked
        // above, so this path is only entered by an external teardown caller.
        let handles: Vec<_> = lock(&self.threads).drain(..).collect();
        for h in handles {
            let _ = h.join();
        }
        // A worker handing off its next batch may still need sched. Release
        // the slot lock before joining it, even after admission has closed.
        let scheduler = lock(&self.sched).take();
        if let Some(s) = scheduler {
            s.shutdown();
        }
        // A callback may have requested stop while a scheduler job was still
        // running. The scheduler is now fully joined, so no graph-owned job
        // can access node users after this point.
        // 5) 回收滞留帧。执行体入队、任务提交与最终清空均由 mx 串行化。
        let queues: Vec<_> = {
            let g = lock(&self.inner);
            g.links.values().map(|l| l.queue.clone()).collect()
        };
        let _callback = StopCallbackGuard::enter();
        for queue in queues {
            queue.drain_release();
        }
        let execs = lock(&self.execs).clone();
        for e in execs {
            let frames = {
                let mut st = lock(&e.mx);
                e.take_pending(&mut st)
            };
            for f in frames {
                unsafe { release_frame(f) };
            }
            e.cv.notify_all();
        }
        ffi::KOPAW_OK
    }

    /// free 路径：停止 → 回收 → 逐节点 destroy。
    pub fn shutdown(&self) {
        // A callback or engine thread may request stop, but it must not destroy
        // the node user currently executing on that same stack. The external
        // teardown caller will retry shutdown after the callback returns.
        if in_reentrant_callback_or_engine_thread() {
            self.request_stop_signal();
            return;
        }
        self.stop();
        // Never call foreign destroy callbacks while holding inner: destroy
        // implementations may inspect graph statistics or re-enter the FFI.
        let destroys = {
            let mut g = lock(&self.inner);
            if g.destroyed {
                Vec::new()
            } else {
                g.destroyed = true;
                g.nodes
                    .values()
                    .filter_map(|n| n.vt.destroy.map(|destroy| (destroy, n.user)))
                    .collect::<Vec<_>>()
            }
        };
        for (destroy, user) in destroys {
            unsafe { destroy(user) };
        }
    }

    #[cfg(test)]
    pub(crate) fn thread_count(&self) -> usize {
        lock(&self.threads).len()
    }

    pub fn set_event_cb(&self, cb: Option<KopawEventFn>, user: *mut c_void) {
        let mut e = lock(&self.event);
        e.cb = cb;
        e.user = user;
    }

    #[cfg(test)]
    #[allow(dead_code)]
    pub fn reset_for_test(&self) -> i32 {
        let _stop_guard = lock(&self.stop_lock);
        let mut g = lock(&self.inner);
        if g.started || !g.destroyed {
            return ffi::KOPAW_E_INVALID;
        }
        g.destroyed = false;
        g.started = false;
        self.stop_hints_done.store(false, Ordering::Release);
        self.state
            .store(ffi::KOPAW_STATE_IDLE as u8, Ordering::Release);
        ffi::KOPAW_OK
    }

    pub(crate) fn is_destroyed(&self) -> bool {
        lock(&self.inner).destroyed
    }

    pub fn state(&self) -> i32 {
        self.state.load(Ordering::Acquire) as i32
    }

    /// P1 多出边：向端口的全部出边广播（阻塞式背压，慢消费者拖住整体节奏）。
    /// 帧经引用计数共享：投递给第 i 条边（i>0）前先 retain；
    /// 图停止时由 queue.send 归还当前引用并返回 STOPPED。
    pub fn emit(&self, out: KopawOutput, frame: *mut KopawFrame) -> i32 {
        // 解析出边目标：池模式下响应式目标走 NodeExec，其余走有界队列
        enum Target {
            Queue(Arc<FrameQueue>),
            Exec(Arc<NodeExec>),
        }
        let targets: Vec<Target> = {
            let g = lock(&self.inner);
            let execs = lock(&self.execs);
            match g.out_to_link.get(&out.id) {
                Some(lids) if !lids.is_empty() => lids
                    .iter()
                    .map(|lid| {
                        let l = &g.links[lid];
                        if let Some(e) = execs.iter().find(|e| e.node_id == l.dst_node) {
                            return Target::Exec(e.clone());
                        }
                        Target::Queue(l.queue.clone())
                    })
                    .collect(),
                _ => Vec::new(),
            }
        };
        if targets.is_empty() {
            self.dropped_unconnected.fetch_add(1, Ordering::Relaxed);
            unsafe { release_frame(frame) };
            return ffi::KOPAW_OK;
        }
        // tee 前提：帧必须支持引用计数
        if targets.len() > 1 && unsafe { (*frame).retain.is_none() } {
            self.dropped_unconnected.fetch_add(1, Ordering::Relaxed);
            unsafe { release_frame(frame) };
            return ffi::KOPAW_E_INVALID;
        }
        self.emitted_total.fetch_add(1, Ordering::Relaxed);

        // Reserve every tee reference before the first target can consume the
        // frame. A fast consumer may release its reference immediately; doing
        // retain lazily inside the send loop would then race with that release.
        for _ in 1..targets.len() {
            unsafe { retain_frame(frame) };
        }

        let mut last = ffi::KOPAW_OK;
        for (i, t) in targets.iter().enumerate() {
            let rc = match t {
                Target::Queue(q) => match q.send(frame) {
                    SendResult::Ok => ffi::KOPAW_OK,
                    SendResult::Stopped => ffi::KOPAW_E_STOPPED,
                },
                Target::Exec(e) => self.exec_push(e, frame),
            };
            if rc != ffi::KOPAW_OK {
                // The current reference was returned by the target. Release
                // references reserved for targets that were not reached.
                for _ in (i + 1)..targets.len() {
                    unsafe { release_frame(frame) };
                }
                last = rc;
                break;
            }
        }
        last
    }

    /// 池模式：向执行体推帧（有界 + 条件变量背压），并唤醒 drain 任务。
    fn exec_push(&self, exec: &Arc<NodeExec>, frame: *mut KopawFrame) -> i32 {
        let stats = &exec.link.stats;
        let mut st = lock(&exec.mx);
        loop {
            if exec.stopped.load(Ordering::Acquire) || self.state() >= ffi::KOPAW_STATE_STOPPING {
                drop(st);
                unsafe { release_frame(frame) };
                return ffi::KOPAW_E_STOPPED;
            }
            if st.frames.len() < exec.link.capacity() {
                break;
            }
            // A worker waiting for space can be the only thread able to run
            // this downstream job. Claim only that node, never an arbitrary
            // queued callback. External producers retain normal backpressure.
            if st.scheduled
                && !st.running
                && lock(&self.sched)
                    .as_ref()
                    .is_some_and(|s| s.is_worker_thread(std::thread::current().id()))
            {
                st.running = true;
                stats.assists.fetch_add(1, Ordering::Relaxed);
                drop(st);
                self.drain_claimed(exec);
                st = lock(&exec.mx);
            } else {
                let start = Instant::now();
                (st, _) = exec
                    .cv
                    .wait_timeout(st, Duration::from_millis(5))
                    .unwrap_or_else(|p| p.into_inner());
                stats
                    .wait_ns
                    .fetch_add(start.elapsed().as_nanos() as u64, Ordering::Relaxed);
            }
        }
        st.frames.push_back(frame);
        if st.running || st.scheduled || self.schedule_drain(exec, &mut st) {
            // Admission has succeeded and no consumer can remove the frame yet.
            stats.enqueued.fetch_add(1, Ordering::Relaxed);
            stats
                .max_occ
                .fetch_max(st.frames.len() as u64, Ordering::Relaxed);
            return ffi::KOPAW_OK;
        }
        exec.stopped.store(true, Ordering::Release);
        let rejected = std::mem::take(&mut st.frames);
        drop(st);
        exec.cv.notify_all();
        for f in rejected {
            unsafe { release_frame(f) };
        }
        ffi::KOPAW_E_STOPPED
    }

    /// Called under mx. The job must acquire mx before it can consume the ticket.
    fn schedule_drain(&self, exec: &Arc<NodeExec>, st: &mut ExecQueue) -> bool {
        let scheduler = lock(&self.sched).clone();
        if let Some(s) = scheduler {
            let this = GraphRef(self);
            let e = exec.clone();
            st.scheduled = s.submit(Box::new(move || this.drain_job(&e)));
        }
        st.scheduled
    }

    /// 自驱动节点按端口拉取：从指定输入端口队列取一帧，所有权转移给调用方。
    pub fn recv_port(
        &self,
        node: u32,
        port: u32,
        out_frame: &mut *mut KopawFrame,
        timeout_ms: u32,
    ) -> i32 {
        let queue = {
            let g = lock(&self.inner);
            let n = match g.nodes.get(&node) {
                Some(n) => n,
                None => return ffi::KOPAW_E_INVALID,
            };
            match n.inputs.get(port as usize).copied().flatten() {
                Some(lid) => g.links[&lid].queue.clone(),
                None => return ffi::KOPAW_E_INVALID,
            }
        };
        let timeout = if timeout_ms == 0 {
            Duration::ZERO
        } else {
            Duration::from_millis(timeout_ms as u64)
        };
        match queue.recv(timeout) {
            RecvResult::Frame(f) => {
                if let Some(st) = self.stat_of(node) {
                    st.delivered.fetch_add(1, Ordering::Relaxed);
                }
                *out_frame = f; // 所有权转移给调用方（含 EOS 帧）
                ffi::KOPAW_OK
            }
            RecvResult::Timeout => ffi::KOPAW_E_TIMEOUT,
            RecvResult::Stopped => ffi::KOPAW_E_STOPPED,
        }
    }

    /// 调度器任务只消费自己的票据。若已有协助者，它会接手后续帧。
    fn drain_job(&self, exec: &Arc<NodeExec>) {
        let mut st = lock(&exec.mx);
        st.scheduled = false;
        if st.running || st.frames.is_empty() {
            return;
        }
        st.running = true;
        drop(st);
        self.drain_claimed(exec);
    }

    /// 持有该节点的唯一执行权；调用外部回调时不持锁。
    fn drain_claimed(&self, exec: &Arc<NodeExec>) {
        let _engine = EngineThreadGuard::enter();
        loop {
            let mut batch = {
                let mut st = lock(&exec.mx);
                exec.take_pending(&mut st)
            };
            // Draining frees all queue capacity at once. Wake producers here
            // rather than making them wait for the periodic timeout.
            exec.cv.notify_all();
            while let Some(f) = batch.pop_front() {
                if (self.state.load(Ordering::Acquire) as i32) >= ffi::KOPAW_STATE_STOPPING {
                    unsafe { release_frame(f) };
                    continue;
                }
                let t0 = Instant::now();
                let rc = match exec.vt.send {
                    Some(send) => unsafe { send(exec.user, f) },
                    None => ffi::KOPAW_E_GENERIC,
                };
                let us = t0.elapsed().as_micros() as u64;
                exec.stat.delivered.fetch_add(1, Ordering::Relaxed);
                exec.stat.busy_us.fetch_add(us, Ordering::Relaxed);
                exec.stat.busy_max_us.fetch_max(us, Ordering::Relaxed);
                if rc != ffi::KOPAW_OK {
                    // 节点未接管帧；释放当前批次剩余帧和队列残余，
                    // 然后停用该执行体。
                    unsafe { release_frame(f) };
                    for r in batch {
                        unsafe { release_frame(r) };
                    }
                    unsafe { self.report_error(&exec.name, rc) };
                    let queued = {
                        let mut st = lock(&exec.mx);
                        exec.stopped.store(true, Ordering::Release);
                        st.running = false;
                        exec.take_pending(&mut st)
                    };
                    exec.cv.notify_all();
                    for r in queued {
                        unsafe { release_frame(r) };
                    }
                    return;
                }
            }
            // Yield after one bounded batch so a hot source cannot monopolize
            // the pool. Reuse a pending ticket, including during assistance.
            let mut st = lock(&exec.mx);
            if st.frames.is_empty() || st.scheduled || self.schedule_drain(exec, &mut st) {
                st.running = false;
                exec.cv.notify_all();
                return;
            }
            // Shutdown closed admission. Keep ownership and release the tail.
        }
    }

    fn stat_of(&self, node: u32) -> Option<Arc<NodeStat>> {
        let g = lock(&self.inner);
        g.nodes.get(&node).map(|n| n.stat.clone())
    }

    /// 汇聚节点完成记账（延迟记账协议；可从任一节点线程/PA 回调线程调用）。
    /// 全部汇聚节点完成 → 图自然结束（FINISHED，仅触发一次）。
    #[cfg(test)]
    pub(crate) fn note_sink_input_done(&self) {
        let finished = {
            let mut g = lock(&self.inner);
            if g.sink_done < g.sink_total {
                g.sink_done += 1;
            }
            g.sink_done == g.sink_total && g.sink_total > 0
        };
        self.publish_finished(finished);
    }

    fn publish_finished(&self, finished: bool) {
        if finished {
            let expected = ffi::KOPAW_STATE_RUNNING as u8;
            if self
                .state
                .compare_exchange(
                    expected,
                    ffi::KOPAW_STATE_FINISHED as u8,
                    Ordering::AcqRel,
                    Ordering::Acquire,
                )
                .is_ok()
            {
                self.fire_event(
                    ffi::KOPAW_EVENT_FINISHED,
                    ffi::KOPAW_OK,
                    b"all sinks done\0",
                );
            }
            // FINISHED(3) >= STOPPING(2)：所有阻塞发送/接收随之解除
        }
    }

    /// kopaw_node_sink_done：带节点校验且可重复调用的记账入口。
    pub fn sink_done(&self, node: u32) -> i32 {
        let finished = {
            let mut g = lock(&self.inner);
            match g.nodes.get(&node) {
                Some(n) if n.is_sink => {}
                _ => return ffi::KOPAW_E_INVALID,
            }
            if !g.sink_done_nodes.insert(node) {
                return ffi::KOPAW_OK;
            }
            if g.sink_done < g.sink_total {
                g.sink_done += 1;
            }
            g.sink_done == g.sink_total && g.sink_total > 0
        };
        self.publish_finished(finished);
        ffi::KOPAW_OK
    }

    /// 性能基线：JSON 摘要（节点统计 + 链路占用 + 图级计数）
    pub fn stats_json(&self) -> String {
        let g = lock(&self.inner);
        let mut s = String::with_capacity(1024);
        s.push_str("{\"nodes\":[");
        let mut nodes: Vec<_> = g.nodes.iter().collect();
        nodes.sort_by_key(|(id, _)| **id);
        let mut first = true;
        for (id, n) in &nodes {
            if !first {
                s.push(',');
            }
            first = false;
            let st = &n.stat;
            let esc = n.name.replace('\\', "\\\\").replace('"', "\\\"");
            use std::fmt::Write as _;
            let _ = write!(
                s,
                "{{\"id\":{},\"name\":\"{}\",\"delivered\":{},\"busy_us\":{},\"busy_max_us\":{}}}",
                id,
                esc,
                st.delivered.load(Ordering::Relaxed),
                st.busy_us.load(Ordering::Relaxed),
                st.busy_max_us.load(Ordering::Relaxed),
            );
        }
        s.push_str("],\"links\":[");
        let mut links: Vec<_> = g.links.iter().collect();
        links.sort_by_key(|(id, _)| **id);
        let mut first = true;
        for (lid, l) in &links {
            if !first {
                s.push(',');
            }
            first = false;
            let (from, to) = (
                g.nodes
                    .get(&l.src_node)
                    .map(|n| n.name.as_str())
                    .unwrap_or("?"),
                g.nodes
                    .get(&l.dst_node)
                    .map(|n| n.name.as_str())
                    .unwrap_or("?"),
            );
            use std::fmt::Write as _;
            let _ = write!(
                s,
                "{{\"id\":{},\"from\":\"{}.{}\",\"to\":\"{}\",\"enqueued\":{},\"dequeued\":{},\"max_occ\":{},\"cap\":{},\"wait_us\":{},\"assists\":{}}}",
                lid,
                from,
                l.src_port,
                to,
                l.queue.stats.enqueued.load(Ordering::Relaxed),
                l.queue.stats.dequeued.load(Ordering::Relaxed),
                l.queue.stats.max_occ.load(Ordering::Relaxed),
                l.queue.capacity(),
                l.queue.stats.wait_ns.load(Ordering::Relaxed) / 1000,
                l.queue.stats.assists.load(Ordering::Relaxed),
            );
        }
        use std::fmt::Write as _;
        let _ = write!(
            s,
            "],\"emitted\":{},\"dropped\":{},\"state\":\"{}\"}}",
            self.emitted_total.load(Ordering::Relaxed),
            self.dropped_unconnected.load(Ordering::Relaxed),
            self.state(),
        );
        s
    }

    fn fire_event(&self, ev: KopawEventType, code: i32, msg: &'static [u8]) {
        // Do not invoke foreign code while holding the event mutex. Event
        // handlers are allowed to inspect/reconfigure the graph, and a
        // handler calling set_event_cb() would otherwise deadlock.
        let callback = {
            let e = lock(&self.event);
            e.cb.map(|cb| (cb, e.user))
        };
        if let Some((cb, user)) = callback {
            let _callback = EventCallbackGuard::enter();
            unsafe { cb(user, ev, code, msg.as_ptr() as *const _) };
        }
    }

    unsafe fn report_error(&self, _node: &str, code: i32) {
        if self
            .state
            .compare_exchange(
                ffi::KOPAW_STATE_RUNNING as u8,
                ffi::KOPAW_STATE_ERROR as u8,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_ok()
        {
            self.fire_event(ffi::KOPAW_EVENT_ERROR, code, b"node error\0");
        }
        // 诊断细节留给日志系统（MVP 不打印）
    }
}

// ---------------------------------------------------------------------------
// 内部辅助类型
// ---------------------------------------------------------------------------

enum NodeKind {
    /// 源节点或自驱动节点。
    Run,
    Reactive(Arc<FrameQueue>),
    /// 按声明的端口号索引，未连接端口保留空位。
    MultiReactive(Vec<Option<Arc<FrameQueue>>>),
}

struct NodeJob {
    user: *mut c_void,
    vt: KopawNodeVTable,
    is_sink: bool,
    name: String,
    stat: Arc<NodeStat>,
}

// 跨线程移交 NodeJob 是安全的：user 指向的 C++ 节点对象按 ABI 契约
// 在 graph_free（join 完成后）前保持有效且可从任意线程触碰；
// 其余字段为拷贝语义的函数指针、布尔量、Arc。
unsafe impl Send for NodeJob {}

struct GraphRef(*const GraphCore);
unsafe impl Send for GraphRef {}
unsafe impl Sync for GraphRef {}

impl GraphRef {
    unsafe fn report_error(&self, name: &str, code: i32) {
        (*self.0).report_error(name, code);
    }
    fn drain_job(&self, e: &Arc<NodeExec>) {
        unsafe { (*self.0).drain_job(e) }
    }
}

// ---------------------------------------------------------------------------
// 单元测试：用 Rust 模拟 C++ 节点，验证所有权/停止/EOS/自然结束语义
// ---------------------------------------------------------------------------
#[cfg(test)]
mod tests {
    use super::*;
    use crate::ffi::{
        KOPAW_EVENT_ERROR, KOPAW_EVENT_FINISHED, KOPAW_E_STOPPED, KOPAW_E_TIMEOUT,
        KOPAW_FRAME_FLAG_EOS, KOPAW_MEDIA_VIDEO, KOPAW_OK, KOPAW_STATE_FINISHED,
        KOPAW_STATE_STOPPING,
    };
    use std::mem::size_of;
    use std::sync::atomic::AtomicI32;
    use std::sync::atomic::AtomicU32;
    use std::sync::atomic::AtomicUsize;
    use std::sync::Barrier;

    /// 每测试独立的泄漏计数与引用计数头：帧的 dma_buf_handle 指向 MockHdr
    /// （mock 帧不承载媒体数据，引擎永不解码该句柄，借用它是安全的）。
    struct MockHdr {
        refs: AtomicU32,
        ctr: *const AtomicUsize,
    }

    unsafe extern "C" fn mock_retain(f: *mut KopawFrame) {
        let h = (*f).dma_buf_handle as usize as *const MockHdr;
        (*h).refs.fetch_add(1, Ordering::SeqCst);
    }

    unsafe extern "C" fn mock_release(f: *mut KopawFrame) {
        let h = (*f).dma_buf_handle as usize as *const MockHdr;
        if (*h).refs.fetch_sub(1, Ordering::SeqCst) == 1 {
            (*(*h).ctr).fetch_sub(1, Ordering::SeqCst);
            drop(Box::from_raw(h as *mut MockHdr));
            drop(Box::from_raw(f));
        }
    }

    unsafe fn make_frame(ctr: &AtomicUsize, pts: i64, eos: bool) -> *mut KopawFrame {
        ctr.fetch_add(1, Ordering::SeqCst); // 计入一个“块”
        let hdr = Box::into_raw(Box::new(MockHdr {
            refs: AtomicU32::new(1),
            ctr: ctr as *const AtomicUsize,
        }));
        Box::into_raw(Box::new(KopawFrame {
            struct_size: std::mem::size_of::<KopawFrame>() as u32,
            media_type: KOPAW_MEDIA_VIDEO,
            flags: if eos { KOPAW_FRAME_FLAG_EOS } else { 0 },
            pts,
            dts: pts,
            format: std::mem::zeroed(),
            dma_buf_handle: hdr as usize as u64,
            size: 0,
            stride: 0,
            memory_type: 0,
            dma_fd: -1,
            plane_count: 0,
            planes: [std::mem::zeroed(); 4],
            acquire_fence: crate::ffi::KopawSyncFence {
                kind: crate::ffi::KOPAW_SYNC_FENCE_NONE,
                fd: -1,
                value: 0,
            },
            user_data: std::ptr::null_mut(),
            retain: Some(mock_retain),
            release: Some(mock_release),
            drm_fourcc: 0,
            color: crate::ffi::KopawColorMetadata::default(),
        }))
    }

    struct SinkState {
        g: *const GraphCore,
        got: AtomicUsize,
        finished: AtomicUsize,
        errors: AtomicUsize,
    }

    unsafe extern "C" fn sink_send(user: *mut c_void, f: *mut KopawFrame) -> i32 {
        let st = &*(user as *const SinkState);
        st.got.fetch_add(1, Ordering::SeqCst);
        let eos = (*f).flags & KOPAW_FRAME_FLAG_EOS != 0;
        release_frame(f);
        if eos {
            // P1 延迟记账协议：汇聚节点自行记账
            (*st.g).note_sink_input_done();
        }
        KOPAW_OK
    }

    /// 慢速汇聚：每帧 5ms，制造积压以测试运行中停止
    unsafe extern "C" fn slow_sink_send(user: *mut c_void, f: *mut KopawFrame) -> i32 {
        let st = &*(user as *const SinkState);
        std::thread::sleep(Duration::from_millis(5));
        st.got.fetch_add(1, Ordering::SeqCst);
        release_frame(f);
        KOPAW_OK
    }

    unsafe extern "C" fn sink_destroy(user: *mut c_void) {
        let _ = Box::from_raw(user as *mut SinkState);
    }

    /// 透传节点的宿主状态
    struct PassState {
        out: KopawOutput,
        g: *const GraphCore,
    }

    unsafe extern "C" fn pass_destroy(user: *mut c_void) {
        let _ = Box::from_raw(user as *mut PassState);
    }

    unsafe extern "C" fn event_cb(
        user: *mut c_void,
        ev: KopawEventType,
        _code: i32,
        _m: *const i8,
    ) {
        let st = &*(user as *const SinkState);
        match ev {
            KOPAW_EVENT_FINISHED => st.finished.fetch_add(1, Ordering::SeqCst),
            KOPAW_EVENT_ERROR => st.errors.fetch_add(1, Ordering::SeqCst),
            _ => 0,
        };
    }

    fn add_named_node(
        g: &GraphCore,
        name: &str,
        user: *mut c_void,
        vt: KopawNodeVTable,
        outputs: u32,
        is_sink: bool,
        self_driven: bool,
    ) -> u32 {
        g.add_node(
            name.to_string(),
            user,
            &vt,
            outputs,
            1,
            4,
            is_sink,
            self_driven,
        )
        .expect("add_node failed")
    }

    #[test]
    fn event_callback_can_reenter_graph_api() {
        unsafe extern "C" fn callback(
            user: *mut c_void,
            _ev: KopawEventType,
            _code: i32,
            _msg: *const i8,
        ) {
            let g = &*(user as *const GraphCore);
            let _ = g.state();
            g.set_event_cb(None, std::ptr::null_mut());
        }
        let g = GraphCore::new();
        g.set_event_cb(Some(callback), &g as *const _ as *mut _);
        g.fire_event(ffi::KOPAW_EVENT_ERROR, ffi::KOPAW_E_GENERIC, b"reentrant\0");
        assert!(g.state() == ffi::KOPAW_STATE_IDLE);
    }

    #[test]
    fn worker_configuration_freezes_at_start() {
        let g = GraphCore::new();
        assert_eq!(g.set_workers(2), 2);
        assert_eq!(g.set_workers(0), 0);
        assert_eq!(g.start(), KOPAW_OK);
        let pooled = lock(&g.sched).is_some();
        let workers = g.set_workers(3);
        g.shutdown();
        assert!(!pooled);
        assert_eq!(workers, 0);
    }

    #[test]
    fn repeated_start_and_stop_are_safe() {
        let g = GraphCore::new();
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        };
        g.add_node(
            "sink".into(),
            std::ptr::null_mut(),
            &vt,
            0,
            0,
            4,
            true,
            false,
        )
        .unwrap();
        assert_eq!(g.start(), KOPAW_OK);
        assert_eq!(g.start(), ffi::KOPAW_E_INVALID);
        assert_eq!(g.stop(), KOPAW_OK);
        assert_eq!(g.stop(), KOPAW_OK);
        assert_eq!(g.thread_count(), 0);
        g.shutdown();
    }

    #[test]
    fn concurrent_start_only_one_call_succeeds() {
        let g = GraphCore::new();
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        };
        g.add_node(
            "sink".into(),
            std::ptr::null_mut(),
            &vt,
            0,
            0,
            4,
            true,
            false,
        )
        .unwrap();

        const N: usize = 8;
        let barrier = Arc::new(Barrier::new(N));
        let graph = &g;
        let results = (0..N)
            .map(|_| Arc::new(AtomicI32::new(-1)))
            .collect::<Vec<_>>();
        std::thread::scope(|scope| {
            for result in &results {
                let barrier = barrier.clone();
                let result = result.clone();
                scope.spawn(move || {
                    barrier.wait();
                    result.store(graph.start(), Ordering::SeqCst);
                });
            }
        });
        assert_eq!(
            results
                .iter()
                .filter(|result| result.load(Ordering::SeqCst) == KOPAW_OK)
                .count(),
            1
        );
        assert_eq!(g.stop(), KOPAW_OK);
        assert_eq!(g.thread_count(), 0);
        g.shutdown();
    }

    #[test]
    fn concurrent_stop_calls_are_idempotent() {
        let g = GraphCore::new();
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        };
        g.add_node(
            "sink".into(),
            std::ptr::null_mut(),
            &vt,
            0,
            0,
            4,
            true,
            false,
        )
        .unwrap();
        assert_eq!(g.start(), KOPAW_OK);

        const N: usize = 8;
        let barrier = Arc::new(Barrier::new(N));
        let graph = &g;
        std::thread::scope(|scope| {
            for _ in 0..N {
                let barrier = barrier.clone();
                scope.spawn(move || {
                    barrier.wait();
                    assert_eq!(graph.stop(), KOPAW_OK);
                });
            }
        });
        assert_eq!(g.thread_count(), 0);
        g.shutdown();
    }

    #[test]
    fn pooled_start_stop_cycles_are_reclaimable() {
        for _ in 0..32 {
            let g = GraphCore::new();
            assert_eq!(g.set_workers(2), 2);
            let vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            g.add_node(
                "sink".into(),
                std::ptr::null_mut(),
                &vt,
                0,
                0,
                4,
                true,
                false,
            )
            .unwrap();
            assert_eq!(g.start(), KOPAW_OK);
            std::thread::scope(|scope| {
                for _ in 0..4 {
                    scope.spawn(|| assert_eq!(g.stop(), KOPAW_OK));
                }
            });
            assert_eq!(g.thread_count(), 0);
            assert_eq!(g.state(), KOPAW_STATE_STOPPING);
            g.shutdown();
        }
    }

    #[test]
    fn shutdown_from_engine_thread_defers_destroy() {
        struct ShutdownState {
            graph: *const GraphCore,
            called: Arc<AtomicBool>,
            destroyed: Arc<AtomicBool>,
        }
        unsafe extern "C" fn run(user: *mut c_void) -> i32 {
            let state = &*(user as *const ShutdownState);
            (*state.graph).shutdown();
            state.called.store(true, Ordering::SeqCst);
            KOPAW_OK
        }
        unsafe extern "C" fn destroy(user: *mut c_void) {
            let state = Box::from_raw(user as *mut ShutdownState);
            state.destroyed.store(true, Ordering::SeqCst);
        }

        let g = GraphCore::new();
        let called = Arc::new(AtomicBool::new(false));
        let destroyed = Arc::new(AtomicBool::new(false));
        let state = Box::into_raw(Box::new(ShutdownState {
            graph: &g as *const _,
            called: called.clone(),
            destroyed: destroyed.clone(),
        }));
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: Some(run),
            send: None,
            stop: None,
            destroy: Some(destroy),
            bind_output: None,
            send_port: None,
        };
        g.add_node("source".into(), state as _, &vt, 0, 0, 4, false, false)
            .unwrap();
        let start_rc = g.start();
        assert!(start_rc == KOPAW_OK || start_rc == ffi::KOPAW_E_STOPPED);
        for _ in 0..100 {
            if called.load(Ordering::SeqCst) {
                break;
            }
            std::thread::sleep(Duration::from_millis(1));
        }
        assert!(called.load(Ordering::SeqCst));
        assert!(!destroyed.load(Ordering::SeqCst));
        g.shutdown();
        assert!(destroyed.load(Ordering::SeqCst));
    }

    #[test]
    fn stop_from_engine_thread_does_not_self_join() {
        struct StopState {
            graph: *const GraphCore,
            called: Arc<AtomicBool>,
        }
        unsafe extern "C" fn run(user: *mut c_void) -> i32 {
            let state = &*(user as *const StopState);
            (*state.graph).stop();
            state.called.store(true, Ordering::SeqCst);
            KOPAW_OK
        }
        unsafe extern "C" fn destroy(user: *mut c_void) {
            drop(Box::from_raw(user as *mut StopState));
        }

        let g = GraphCore::new();
        let called = Arc::new(AtomicBool::new(false));
        let state = Box::into_raw(Box::new(StopState {
            graph: &g as *const _,
            called: called.clone(),
        }));
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: Some(run),
            send: None,
            stop: None,
            destroy: Some(destroy),
            bind_output: None,
            send_port: None,
        };
        g.add_node("source".into(), state as _, &vt, 0, 0, 4, false, false)
            .unwrap();
        let start_rc = g.start();
        assert!(start_rc == KOPAW_OK || start_rc == ffi::KOPAW_E_STOPPED);
        for _ in 0..100 {
            if called.load(Ordering::SeqCst) {
                break;
            }
            std::thread::sleep(Duration::from_millis(1));
        }
        assert!(called.load(Ordering::SeqCst));
        assert_eq!(g.stop(), KOPAW_OK);
        assert_eq!(g.thread_count(), 0);
        g.shutdown();
    }

    #[test]
    fn stop_does_not_hold_scheduler_lock_while_joining_worker() {
        let graph = Arc::new(GraphCore::new());
        graph
            .state
            .store(ffi::KOPAW_STATE_RUNNING as u8, Ordering::Release);
        let scheduler = Scheduler::new(1);
        *lock(&graph.sched) = Some(scheduler.clone());
        let (ready_tx, ready_rx) = std::sync::mpsc::channel();
        let (result_tx, result_rx) = std::sync::mpsc::channel();
        let worker_graph = graph.clone();
        assert!(scheduler.submit(Box::new(move || {
            ready_tx.send(()).unwrap();
            let deadline = Instant::now() + Duration::from_secs(2);
            let mut unlocked = false;
            while Instant::now() < deadline {
                if let Ok(sched) = worker_graph.sched.try_lock() {
                    if sched.is_none() {
                        unlocked = true;
                        break;
                    }
                }
                std::thread::yield_now();
            }
            result_tx.send(unlocked).unwrap();
        })));
        ready_rx.recv_timeout(Duration::from_secs(2)).unwrap();
        let stop_graph = graph.clone();
        let stopper = std::thread::spawn(move || stop_graph.stop());
        let unlocked = result_rx.recv_timeout(Duration::from_secs(3)).unwrap();
        assert_eq!(stopper.join().unwrap(), KOPAW_OK);
        assert!(unlocked, "scheduler lock was held while joining worker");
    }

    #[test]
    fn stop_from_pool_worker_does_not_self_join() {
        struct StopSendState {
            graph: *const GraphCore,
            called: Arc<AtomicBool>,
        }
        unsafe extern "C" fn send(user: *mut c_void, frame: *mut KopawFrame) -> i32 {
            let state = &*(user as *const StopSendState);
            release_frame(frame);
            (*state.graph).stop();
            state.called.store(true, Ordering::SeqCst);
            KOPAW_OK
        }
        unsafe extern "C" fn destroy(user: *mut c_void) {
            drop(Box::from_raw(user as *mut StopSendState));
        }

        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            assert_eq!(g.set_workers(2), 2);
            let source = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 1,
            }));
            let called = Arc::new(AtomicBool::new(false));
            let sink = Box::into_raw(Box::new(StopSendState {
                graph: &g as *const _,
                called: called.clone(),
            }));
            let source_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(send),
                stop: None,
                destroy: Some(destroy),
                bind_output: None,
                send_port: None,
            };
            let source_id = add_named_node(&g, "source", source as _, source_vt, 1, false, false);
            let sink_id = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            (*source).out = g.node_output(source_id, 0).unwrap();
            assert_eq!(
                g.connect(g.node_output(source_id, 0).unwrap(), sink_id, 0, 4),
                KOPAW_OK
            );
            assert_eq!(g.start(), KOPAW_OK);
            for _ in 0..1000 {
                if called.load(Ordering::SeqCst) {
                    break;
                }
                std::thread::sleep(Duration::from_millis(1));
            }
            assert!(called.load(Ordering::SeqCst));
            assert_eq!(g.stop(), KOPAW_OK);
            assert_eq!(g.thread_count(), 0);
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0);
            let _ = Box::from_raw(source);
        }
    }

    #[test]
    fn start_and_stop_race_is_safe() {
        for _ in 0..64 {
            let g = GraphCore::new();
            let vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            g.add_node(
                "sink".into(),
                std::ptr::null_mut(),
                &vt,
                0,
                0,
                4,
                true,
                false,
            )
            .unwrap();
            let graph = &g;
            std::thread::scope(|scope| {
                let barrier = Arc::new(Barrier::new(2));
                let start_barrier = barrier.clone();
                scope.spawn(move || {
                    start_barrier.wait();
                    let rc = graph.start();
                    assert!(rc == KOPAW_OK || rc == ffi::KOPAW_E_INVALID);
                });
                let stop_barrier = barrier;
                scope.spawn(move || {
                    stop_barrier.wait();
                    assert_eq!(graph.stop(), KOPAW_OK);
                });
            });
            assert_eq!(g.stop(), KOPAW_OK);
            assert_eq!(g.thread_count(), 0);
            g.shutdown();
        }
    }

    #[test]
    fn stop_callback_can_reenter_graph_api() {
        struct StopState {
            graph: *const GraphCore,
            called: Arc<AtomicBool>,
        }
        unsafe extern "C" fn stop(user: *mut c_void) {
            let state = &*(user as *const StopState);
            let _ = (*state.graph).state();
            (*state.graph).stop();
            state.called.store(true, Ordering::SeqCst);
        }
        unsafe extern "C" fn destroy(user: *mut c_void) {
            drop(Box::from_raw(user as *mut StopState));
        }

        let g = GraphCore::new();
        let called = Arc::new(AtomicBool::new(false));
        let state = Box::into_raw(Box::new(StopState {
            graph: &g as *const _,
            called: called.clone(),
        }));
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: Some(stop),
            destroy: Some(destroy),
            bind_output: None,
            send_port: None,
        };
        g.add_node("sink".into(), state as _, &vt, 0, 0, 4, true, false)
            .unwrap();
        assert_eq!(g.start(), KOPAW_OK);
        assert_eq!(g.stop(), KOPAW_OK);
        assert!(called.load(Ordering::SeqCst));
        g.shutdown();
    }

    #[test]
    fn destroy_callback_can_reenter_graph_api() {
        struct DestroyState {
            graph: *const GraphCore,
            called: Arc<AtomicBool>,
        }
        unsafe extern "C" fn destroy(user: *mut c_void) {
            let state = &*(user as *const DestroyState);
            let _ = (*state.graph).state();
            (*state.graph).set_event_cb(None, std::ptr::null_mut());
            state.called.store(true, Ordering::SeqCst);
            drop(Box::from_raw(user as *mut DestroyState));
        }

        let g = GraphCore::new();
        let called = Arc::new(AtomicBool::new(false));
        let state = Box::into_raw(Box::new(DestroyState {
            graph: &g as *const _,
            called: called.clone(),
        }));
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: None,
            destroy: Some(destroy),
            bind_output: None,
            send_port: None,
        };
        g.add_node("sink".into(), state as _, &vt, 0, 0, 4, true, false)
            .unwrap();
        g.shutdown();
        assert!(called.load(Ordering::SeqCst));
        assert_eq!(g.shutdown(), ());
    }

    #[test]
    fn sink_done_is_idempotent_per_node() {
        let g = GraphCore::new();
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: None,
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        };
        let first = g
            .add_node(
                "sink0".into(),
                std::ptr::null_mut(),
                &vt,
                0,
                0,
                4,
                true,
                false,
            )
            .unwrap();
        let second = g
            .add_node(
                "sink1".into(),
                std::ptr::null_mut(),
                &vt,
                0,
                0,
                4,
                true,
                false,
            )
            .unwrap();
        assert_eq!(g.start(), ffi::KOPAW_OK);
        assert_eq!(g.sink_done(first), ffi::KOPAW_OK);
        assert_eq!(g.sink_done(first), ffi::KOPAW_OK);
        assert_eq!(g.state(), ffi::KOPAW_STATE_RUNNING);
        assert_eq!(g.sink_done(second), ffi::KOPAW_OK);
        assert_eq!(g.state(), ffi::KOPAW_STATE_FINISHED);
        g.shutdown();
    }

    /// 源节点：发 n 帧数据 + 1 帧 EOS 后返回
    struct SrcState {
        out: KopawOutput,
        g: *const GraphCore,
        leak: *const AtomicUsize,
        n: i64,
    }

    unsafe extern "C" fn source_run(user: *mut c_void) -> i32 {
        let s = &*(user as *const SrcState);
        for i in 0..s.n {
            let f = make_frame(&*s.leak, i, false);
            if (*s.g).emit(s.out, f) != KOPAW_OK {
                return KOPAW_OK; // 停止时 emit 已归还当前引用
            }
        }
        let eos = make_frame(&*s.leak, s.n, true);
        (*s.g).emit(s.out, eos);
        KOPAW_OK
    }

    /// 透传节点：把收到的帧原样 emit 下游（emit 接管当前引用，不再 release）
    unsafe extern "C" fn pass_send(user: *mut c_void, f: *mut KopawFrame) -> i32 {
        let s = &*(user as *const PassState);
        // emit consumes this reference even when a concurrent stop rejects it.
        (*s.g).emit(s.out, f);
        KOPAW_OK
    }

    #[test]
    fn source_pass_sink_natural_finish_no_leak() {
        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 10,
            }));
            let pass = Box::into_raw(Box::new(PassState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
            }));
            let sink = Box::into_raw(Box::new(SinkState {
                g: &g as *const _,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let pass_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(pass_send),
                stop: None,
                destroy: Some(pass_destroy),
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };

            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_pass = add_named_node(&g, "pass", pass as _, pass_vt, 1, false, false);
            let n_sink = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            // 注册后回填真实输出句柄
            (*src).out = g.node_output(n_src, 0).unwrap();
            (*pass).out = g.node_output(n_pass, 0).unwrap();

            let o_src = g.node_output(n_src, 0).unwrap();
            let o_pass = g.node_output(n_pass, 0).unwrap();
            assert_eq!(g.connect(o_src, n_pass, 0, 4), KOPAW_OK);
            assert_eq!(g.connect(o_pass, n_sink, 0, 4), KOPAW_OK);

            g.set_event_cb(Some(event_cb), sink as *mut c_void);
            assert_eq!(g.start(), KOPAW_OK);

            // 自然结束：等待 FINISHED（源发完即走，透传即时）
            for _ in 0..500 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            assert_eq!((*sink).got.load(Ordering::SeqCst), 11); // 10 数据 + 1 EOS
            assert_eq!((*sink).finished.load(Ordering::SeqCst), 1);

            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0, "frames leaked");
            // shutdown 已调用 destroy；避免双重释放
            let _ = Box::from_raw(src);
        }
    }

    #[test]
    fn pool_scheduler_stop_mid_stream_no_leak() {
        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            assert_eq!(g.set_workers(2), 2);
            // 慢速汇聚：每帧 5ms，制造队列积压与阻塞发送
            let sink = Box::into_raw(Box::new(SinkState {
                g: &g as *const _,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            }));
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 1_000_000,
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(slow_sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };
            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_sink = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            (*src).out = g.node_output(n_src, 0).unwrap();
            let o = g.node_output(n_src, 0).unwrap();
            assert_eq!(g.connect(o, n_sink, 0, 1), KOPAW_OK);
            assert_eq!(g.start(), KOPAW_OK);

            let deadline = Instant::now() + Duration::from_secs(3);
            let link = lock(&g.inner).links.values().next().unwrap().queue.clone();
            while link.stats.wait_ns.load(Ordering::Relaxed) < 1000 && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(1));
            }
            assert_eq!(g.stop(), KOPAW_OK);
            assert_eq!(g.state(), KOPAW_STATE_STOPPING);
            g.shutdown();
            let json = g.stats_json();
            assert!(
                json.contains("\"wait_us\":") && !json.contains("\"wait_us\":0,"),
                "{json}"
            );
            assert!(json.contains("\"assists\":0}"), "{json}");
            assert_eq!(leak.load(Ordering::SeqCst), 0, "frames leaked on stop");
            let _ = Box::from_raw(src);
        }
    }

    #[test]
    fn self_driven_sink_recv_eos() {
        unsafe {
            static GOT: AtomicUsize = AtomicUsize::new(0);

            unsafe extern "C" fn driven_run(user: *mut c_void) -> i32 {
                let st = &*(user as *const DrvState);
                loop {
                    let mut f: *mut KopawFrame = std::ptr::null_mut();
                    match (*st.g).recv_port(st.node, 0, &mut f, 10) {
                        KOPAW_OK => {
                            GOT.fetch_add(1, Ordering::SeqCst);
                            let eos = (*f).flags & KOPAW_FRAME_FLAG_EOS != 0;
                            release_frame(f);
                            if eos {
                                // 延迟记账：自驱动汇聚自行记账
                                (*st.g).note_sink_input_done();
                                return KOPAW_OK;
                            }
                        }
                        KOPAW_E_TIMEOUT => continue,
                        KOPAW_E_STOPPED => return KOPAW_OK,
                        _ => return 9,
                    }
                }
            }

            struct DrvState {
                g: *const GraphCore,
                node: u32,
            }

            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 5,
            }));
            let drv = Box::into_raw(Box::new(DrvState {
                g: &g as *const _,
                node: 0,
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let drv_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(driven_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_drv = add_named_node(&g, "drv", drv as _, drv_vt, 0, true, true);
            // 注册后回填自身节点 id，供 run 内的 recv 使用
            (*drv).node = n_drv;
            (*src).out = g.node_output(n_src, 0).unwrap();
            let o = g.node_output(n_src, 0).unwrap();
            assert_eq!(g.connect(o, n_drv, 0, 4), KOPAW_OK);
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            assert_eq!(GOT.load(Ordering::SeqCst), 6);
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0);
            let _ = Box::from_raw(src);
            let _ = Box::from_raw(drv);
        }
    }

    #[test]
    fn unconnected_output_drops_frames() {
        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 }, // 未连接
                g: &g as *const _,
                leak: &leak,
                n: 3,
            }));
            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            // 无汇聚节点：不会自然结束，靠 run 自己返回
            add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            assert_eq!(g.start(), KOPAW_OK);
            std::thread::sleep(Duration::from_millis(30));
            g.shutdown();
            assert_eq!(
                leak.load(Ordering::SeqCst),
                0,
                "unconnected frames must be released"
            );
            assert_eq!(g.dropped_unconnected.load(Ordering::SeqCst), 4);
            let _ = Box::from_raw(src);
        }
    }

    /// P1 tee 广播：同一输出连两个汇聚节点，帧经 retain 共享，
    /// 两个汇聚都记账后才 FINISHED，引用计数归零无泄漏。
    #[test]
    fn tee_broadcast_two_sinks_no_leak() {
        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 8,
            }));
            let mk_sink = |g: *const GraphCore| {
                Box::into_raw(Box::new(SinkState {
                    g,
                    got: AtomicUsize::new(0),
                    finished: AtomicUsize::new(0),
                    errors: AtomicUsize::new(0),
                }))
            };
            let sink0 = mk_sink(&g as *const _);
            let sink1 = mk_sink(&g as *const _);

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };
            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_s0 = add_named_node(&g, "sink0", sink0 as _, sink_vt, 0, true, false);
            let n_s1 = add_named_node(&g, "sink1", sink1 as _, sink_vt, 0, true, false);
            (*src).out = g.node_output(n_src, 0).unwrap();

            let o = g.node_output(n_src, 0).unwrap();
            // 同一输出端口连两条边（tee）
            assert_eq!(g.connect(o, n_s0, 0, 4), KOPAW_OK);
            assert_eq!(g.connect(o, n_s1, 0, 4), KOPAW_OK);

            g.set_event_cb(Some(event_cb), sink0 as *mut c_void);
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(
                g.state(),
                KOPAW_STATE_FINISHED,
                "两个汇聚都记账后才 FINISHED"
            );
            assert_eq!((*sink0).got.load(Ordering::SeqCst), 9); // 8 数据 + 1 EOS
            assert_eq!((*sink1).got.load(Ordering::SeqCst), 9);
            assert_eq!((*sink0).finished.load(Ordering::SeqCst), 1);

            // 统计 JSON 应包含两个汇聚与统计字段
            let j = g.stats_json();
            assert!(j.contains("\"name\":\"src\"") && j.contains("\"name\":\"sink0\""));
            assert!(j.contains("\"emitted\":9"));

            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0, "tee 引用计数必须归零");
            let _ = Box::from_raw(src);
        }
    }

    #[test]
    fn stop_releases_queued_frames_outside_inner_lock() {
        unsafe extern "C" fn check_release(frame: *mut KopawFrame) {
            let graph = &*((*frame).user_data as *const GraphCore);
            if let Ok(_guard) = graph.inner.try_lock() {
                graph.dropped_unconnected.fetch_add(1, Ordering::SeqCst);
            }
            if in_reentrant_callback_or_engine_thread() && graph.stop() == KOPAW_OK {
                graph.dropped_unconnected.fetch_add(1, Ordering::SeqCst);
            }
            mock_release(frame);
        }

        let g = GraphCore::new();
        let queue = Arc::new(FrameQueue::new(1, g.state.clone()));
        let leak = AtomicUsize::new(0);
        let frame = unsafe { make_frame(&leak, 0, false) };
        unsafe {
            (*frame).user_data = &g as *const _ as *mut c_void;
            (*frame).release = Some(check_release);
        }
        assert!(matches!(queue.send(frame), SendResult::Ok));
        lock(&g.inner).links.insert(
            0,
            Link {
                src_node: 0,
                src_port: 0,
                dst_node: 0,
                queue,
            },
        );
        assert_eq!(g.stop(), KOPAW_OK);
        assert_eq!(g.dropped_unconnected.load(Ordering::SeqCst), 2);
        assert_eq!(leak.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn unconnected_emit_releases_outside_graph_locks() {
        unsafe extern "C" fn check_release(frame: *mut KopawFrame) {
            let graph = &*((*frame).user_data as *const GraphCore);
            if graph.inner.try_lock().is_ok() && graph.execs.try_lock().is_ok() {
                graph.emitted_total.fetch_add(1, Ordering::SeqCst);
            }
            mock_release(frame);
        }

        let g = GraphCore::new();
        let leak = AtomicUsize::new(0);
        let frame = unsafe { make_frame(&leak, 0, false) };
        unsafe {
            (*frame).user_data = &g as *const _ as *mut c_void;
            (*frame).release = Some(check_release);
        }
        assert_eq!(g.emit(KopawOutput { id: 0 }, frame), KOPAW_OK);
        assert_eq!(g.emitted_total.load(Ordering::SeqCst), 1);
        assert_eq!(leak.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn rejected_pool_frame_release_runs_outside_locks() {
        unsafe extern "C" fn check_release(frame: *mut KopawFrame) {
            let exec = &*((*frame).user_data as *const NodeExec);
            let queue = exec.mx.try_lock();
            if queue.is_ok() {
                exec.stat.delivered.fetch_add(1, Ordering::SeqCst);
            }
            mock_release(frame);
        }

        let g = GraphCore::new();
        g.state
            .store(ffi::KOPAW_STATE_RUNNING as u8, Ordering::Release);
        let exec = Arc::new(NodeExec {
            node_id: 0,
            name: "test".into(),
            user: std::ptr::null_mut(),
            vt: KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            },
            stat: Arc::new(NodeStat::default()),
            mx: Mutex::new(ExecQueue::default()),
            cv: Condvar::new(),
            link: Arc::new(FrameQueue::new(1, g.state.clone())),
            stopped: AtomicBool::new(true),
        });
        let leak = AtomicUsize::new(0);
        for stopped in [true, false] {
            exec.stopped.store(stopped, Ordering::SeqCst);
            let frame = unsafe { make_frame(&leak, 0, false) };
            unsafe {
                (*frame).user_data = Arc::as_ptr(&exec) as *mut c_void;
                (*frame).release = Some(check_release);
            }
            assert_eq!(g.exec_push(&exec, frame), ffi::KOPAW_E_STOPPED);
        }
        assert_eq!(exec.stat.delivered.load(Ordering::SeqCst), 2);
        assert_eq!(leak.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn pool_send_error_releases_batch_and_queue_outside_lock() {
        struct Context {
            exec: *const NodeExec,
            queued: *mut KopawFrame,
            unlocked: AtomicUsize,
            engine_context: AtomicUsize,
        }
        unsafe extern "C" fn fail_send(user: *mut c_void, _: *mut KopawFrame) -> i32 {
            let ctx = &*(user as *const Context);
            lock(&(*ctx.exec).mx).frames.push_back(ctx.queued);
            ffi::KOPAW_E_GENERIC
        }
        unsafe extern "C" fn check_release(frame: *mut KopawFrame) {
            let ctx = &*((*frame).user_data as *const Context);
            if (*ctx.exec).mx.try_lock().is_ok() {
                ctx.unlocked.fetch_add(1, Ordering::SeqCst);
            }
            if in_reentrant_callback_or_engine_thread() {
                ctx.engine_context.fetch_add(1, Ordering::SeqCst);
            }
            mock_release(frame);
        }

        let g = GraphCore::new();
        g.state
            .store(ffi::KOPAW_STATE_RUNNING as u8, Ordering::Release);
        let mut exec = Arc::new(NodeExec {
            node_id: 0,
            name: "fail".into(),
            user: std::ptr::null_mut(),
            vt: KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(fail_send),
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            },
            stat: Arc::new(NodeStat::default()),
            mx: Mutex::new(ExecQueue::default()),
            cv: Condvar::new(),
            link: Arc::new(FrameQueue::new(3, g.state.clone())),
            stopped: AtomicBool::new(false),
        });
        let leak = AtomicUsize::new(0);
        let frames: Vec<_> = (0..3)
            .map(|i| unsafe { make_frame(&leak, i, false) })
            .collect();
        let mut ctx = Context {
            exec: Arc::as_ptr(&exec),
            queued: frames[2],
            unlocked: AtomicUsize::new(0),
            engine_context: AtomicUsize::new(0),
        };
        Arc::get_mut(&mut exec).unwrap().user = &mut ctx as *mut _ as *mut c_void;
        for &frame in &frames {
            unsafe {
                (*frame).user_data = &mut ctx as *mut _ as *mut c_void;
                (*frame).release = Some(check_release);
            }
        }
        lock(&exec.mx).frames.extend(frames[..2].iter().copied());
        g.drain_job(&exec);
        assert_eq!(ctx.unlocked.load(Ordering::SeqCst), 3);
        assert_eq!(ctx.engine_context.load(Ordering::SeqCst), 3);
        assert_eq!(leak.load(Ordering::SeqCst), 0);
        assert!(exec.stopped.load(Ordering::SeqCst));
        assert!(!lock(&exec.mx).running);
    }

    /// P2 池调度：与 source_pass_sink 相同的图，用 worker 池代替每节点一线程。
    /// 验证 send 失败后执行体停止且不会遗留 worker 认领状态。
    #[test]
    fn pool_scheduler_send_error_stops_exec_without_stale_worker() {
        unsafe {
            struct ErrorState {
                calls: AtomicUsize,
            }
            unsafe extern "C" fn fail_send(user: *mut c_void, frame: *mut KopawFrame) -> i32 {
                let state = &*(user as *const ErrorState);
                state.calls.fetch_add(1, Ordering::SeqCst);
                let _ = frame;
                ffi::KOPAW_E_GENERIC
            }
            unsafe extern "C" fn destroy_error(user: *mut c_void) {
                let _ = Box::from_raw(user as *mut ErrorState);
            }

            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            assert_eq!(g.set_workers(1), 1);
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 2,
            }));
            let sink = Box::into_raw(Box::new(ErrorState {
                calls: AtomicUsize::new(0),
            }));
            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(fail_send),
                stop: None,
                destroy: Some(destroy_error),
                bind_output: None,
                send_port: None,
            };
            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_sink = add_named_node(&g, "fail", sink as _, sink_vt, 0, true, false);
            (*src).out = g.node_output(n_src, 0).unwrap();
            assert_eq!(
                g.connect(g.node_output(n_src, 0).unwrap(), n_sink, 0, 4),
                KOPAW_OK
            );
            assert_eq!(g.start(), KOPAW_OK);
            for _ in 0..200 {
                if (*sink).calls.load(Ordering::SeqCst) != 0 {
                    break;
                }
                std::thread::sleep(Duration::from_millis(1));
            }
            let calls = (*sink).calls.load(Ordering::SeqCst);
            g.shutdown();
            assert_eq!(calls, 1);
            assert!(lock(&g.execs).iter().all(|e| {
                let st = lock(&e.mx);
                !st.running
                    && !st.scheduled
                    && st.frames.is_empty()
                    && e.stopped.load(Ordering::SeqCst)
            }));
            assert_eq!(leak.load(Ordering::SeqCst), 0, "error path leaked frames");
            let _ = Box::from_raw(src);
        }
    }

    #[test]
    fn pool_backpressure_preserves_fifo_and_ownership() {
        // Model a decoder producing multiple frames per input. Yielding at
        // callback boundaries alone cannot resolve this capacity-one chain.
        unsafe extern "C" fn expand(user: *mut c_void, f: *mut KopawFrame) -> i32 {
            let pass = &*(user as *const PassState);
            let header = (*f).dma_buf_handle as usize as *const MockHdr;
            let leak = &*(*header).ctr;
            let pts = (*f).pts * 8;
            let eos = (*f).flags & KOPAW_FRAME_FLAG_EOS != 0;
            release_frame(f);
            for i in 0..if eos { 1 } else { 8 } {
                if (*pass.g).emit(pass.out, make_frame(leak, pts + i, eos)) != KOPAW_OK {
                    break;
                }
            }
            KOPAW_OK
        }
        #[derive(Clone, Copy)]
        enum End {
            Eos,
            Stop,
            Error,
        }
        struct OrderedSink {
            graph: *const GraphCore,
            next: AtomicUsize,
            active: AtomicBool,
            invalid: AtomicBool,
            end: End,
        }
        unsafe extern "C" fn receive(user: *mut c_void, f: *mut KopawFrame) -> i32 {
            let sink = &*(user as *const OrderedSink);
            let overlap = sink.active.swap(true, Ordering::SeqCst);
            let index = sink.next.fetch_add(1, Ordering::SeqCst);
            let eos = (*f).flags & KOPAW_FRAME_FLAG_EOS != 0;
            if overlap || (*f).pts != index as i64 || eos != (index == 128) {
                sink.invalid.store(true, Ordering::SeqCst);
            }
            if index == 7 && matches!(sink.end, End::Error) {
                sink.active.store(false, Ordering::SeqCst);
                return ffi::KOPAW_E_GENERIC; // engine still owns this frame
            }
            release_frame(f);
            if index == 7 && matches!(sink.end, End::Stop) {
                (*sink.graph).stop();
            } else if eos {
                (*sink.graph).note_sink_input_done();
            }
            sink.active.store(false, Ordering::SeqCst);
            KOPAW_OK
        }

        for (workers, end) in [
            (1, End::Eos),
            (2, End::Eos),
            (1, End::Stop),
            (1, End::Error),
        ] {
            let g = GraphCore::new();
            g.set_workers(workers);
            let leak = AtomicUsize::new(0);
            let mut src = SrcState {
                out: KopawOutput { id: 0 },
                g: &g,
                leak: &leak,
                n: 16,
            };
            let mut sink = OrderedSink {
                graph: &g,
                next: AtomicUsize::new(0),
                active: AtomicBool::new(false),
                invalid: AtomicBool::new(false),
                end,
            };
            let vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let id = add_named_node(
                &g,
                "src",
                std::ptr::addr_of_mut!(src).cast(),
                vt,
                1,
                false,
                false,
            );
            src.out = g.node_output(id, 0).unwrap();
            let mut out = src.out;
            for stage in 0..3 {
                let pass = Box::into_raw(Box::new(PassState {
                    out: KopawOutput { id: 0 },
                    g: &g,
                }));
                let pass_vt = KopawNodeVTable {
                    run: None,
                    send: Some(if stage == 0 { expand } else { pass_send }),
                    destroy: Some(pass_destroy),
                    ..vt
                };
                let id = add_named_node(&g, "pass", pass.cast(), pass_vt, 1, false, false);
                assert_eq!(g.connect(out, id, 0, 1), KOPAW_OK);
                out = g.node_output(id, 0).unwrap();
                unsafe { (*pass).out = out };
            }
            let sink_vt = KopawNodeVTable {
                run: None,
                send: Some(receive),
                ..vt
            };
            let id = add_named_node(
                &g,
                "sink",
                std::ptr::addr_of_mut!(sink).cast(),
                sink_vt,
                0,
                true,
                false,
            );
            assert_eq!(g.connect(out, id, 0, 1), KOPAW_OK);
            let rc = g.start();
            let deadline = Instant::now() + Duration::from_secs(3);
            while g.state() == ffi::KOPAW_STATE_RUNNING && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(1));
            }
            let state = g.state();
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0);
            assert!(!sink.invalid.load(Ordering::SeqCst));
            assert!(rc == KOPAW_OK || (matches!(end, End::Stop) && rc == KOPAW_E_STOPPED));
            let (expected_state, count) = match end {
                End::Eos => (KOPAW_STATE_FINISHED, 129),
                End::Stop => (KOPAW_STATE_STOPPING, 8),
                End::Error => (ffi::KOPAW_STATE_ERROR, 8),
            };
            assert_eq!(state, expected_state, "workers={workers}");
            assert_eq!(sink.next.load(Ordering::SeqCst), count);
            let json = g.stats_json();
            if matches!(end, End::Eos) {
                for (n, links) in [(17, 1), (129, 3)] {
                    let pattern =
                        format!("\"enqueued\":{n},\"dequeued\":{n},\"max_occ\":1,\"cap\":1");
                    assert_eq!(json.matches(&pattern).count(), links, "{json}");
                }
            }
            let inner = lock(&g.inner);
            if workers == 1 {
                assert!(
                    inner.links.values().any(|link| link
                        .queue
                        .stats
                        .assists
                        .load(Ordering::Relaxed)
                        > 0),
                    "{json}"
                );
            }
            for link in inner.links.values() {
                let stats = &link.queue.stats;
                assert_eq!(
                    stats.enqueued.load(Ordering::Relaxed),
                    stats.dequeued.load(Ordering::Relaxed),
                    "{json}"
                );
            }
        }
    }

    #[test]
    fn pool_scheduler_source_pass_sink_no_leak() {
        unsafe {
            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            assert_eq!(g.set_workers(4), 4);
            let src = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 50,
            }));
            let pass = Box::into_raw(Box::new(PassState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
            }));
            let sink = Box::into_raw(Box::new(SinkState {
                g: &g as *const _,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            }));
            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let pass_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(pass_send),
                stop: None,
                destroy: Some(pass_destroy),
                bind_output: None,
                send_port: None,
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };
            let n_src = add_named_node(&g, "src", src as _, src_vt, 1, false, false);
            let n_pass = add_named_node(&g, "pass", pass as _, pass_vt, 1, false, false);
            let n_sink = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            (*src).out = g.node_output(n_src, 0).unwrap();
            (*pass).out = g.node_output(n_pass, 0).unwrap();
            let o_src = g.node_output(n_src, 0).unwrap();
            let o_pass = g.node_output(n_pass, 0).unwrap();
            assert_eq!(g.connect(o_src, n_pass, 0, 4), KOPAW_OK);
            assert_eq!(g.connect(o_pass, n_sink, 0, 4), KOPAW_OK);
            g.set_event_cb(Some(event_cb), sink as *mut c_void);
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            assert_eq!((*sink).got.load(Ordering::SeqCst), 51);
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0, "pool mode frames leaked");
            let _ = Box::from_raw(src);
        }
    }

    #[test]
    fn first_frame_after_running_reaches_pooled_sink() {
        let g = GraphCore::new();
        g.set_workers(2);
        let leak = AtomicUsize::new(0);
        let mut sink = SinkState {
            g: &g,
            got: AtomicUsize::new(0),
            finished: AtomicUsize::new(0),
            errors: AtomicUsize::new(0),
        };
        let vt = KopawNodeVTable {
            struct_size: size_of::<KopawNodeVTable>() as u32,
            run: None,
            send: Some(sink_send),
            stop: None,
            destroy: None,
            bind_output: None,
            send_port: None,
        };
        let src = add_named_node(&g, "external", std::ptr::null_mut(), vt, 1, false, false);
        let dst = add_named_node(
            &g,
            "sink",
            std::ptr::addr_of_mut!(sink).cast(),
            vt,
            0,
            true,
            false,
        );
        let out = g.node_output(src, 0).unwrap();
        assert_eq!(g.connect(out, dst, 0, 1), KOPAW_OK);

        // A host producer may observe RUNNING before start() returns. A single
        // EOS must suffice; there is no later emit to trigger another drain.
        let deadline = Instant::now() + Duration::from_secs(2);
        let (started, sent) = std::thread::scope(|scope| {
            let starter = scope.spawn(|| g.start());
            while g.state() == ffi::KOPAW_STATE_IDLE && Instant::now() < deadline {
                std::thread::yield_now();
            }
            let sent = g.emit(out, unsafe { make_frame(&leak, 0, true) });
            (starter.join().unwrap(), sent)
        });
        while g.state() == ffi::KOPAW_STATE_RUNNING && Instant::now() < deadline {
            std::thread::yield_now();
        }
        g.shutdown();
        assert_eq!((started, sent), (KOPAW_OK, KOPAW_OK));
        assert_eq!(g.state(), KOPAW_STATE_FINISHED);
        assert_eq!(sink.got.load(Ordering::SeqCst), 1);
        assert_eq!(leak.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn sparse_multi_input_keeps_declared_port_in_both_modes() {
        unsafe extern "C" fn send_port(
            user: *mut c_void,
            frame: *mut KopawFrame,
            port: u32,
        ) -> i32 {
            if port != 1 {
                return ffi::KOPAW_E_INVALID;
            }
            sink_send(user, frame)
        }
        for workers in [2, 0] {
            let g = GraphCore::new();
            g.set_workers(workers);
            let leak = AtomicUsize::new(0);
            let mut source = SrcState {
                out: KopawOutput { id: 0 },
                g: &g,
                leak: &leak,
                n: 2,
            };
            let mut sink = SinkState {
                g: &g,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            };
            let vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let src = add_named_node(
                &g,
                "source",
                std::ptr::addr_of_mut!(source).cast(),
                vt,
                1,
                false,
                false,
            );
            let dst = g
                .add_node(
                    "merge".into(),
                    std::ptr::addr_of_mut!(sink).cast(),
                    &KopawNodeVTable {
                        run: None,
                        send_port: Some(send_port),
                        ..vt
                    },
                    0,
                    3,
                    1,
                    true,
                    false,
                )
                .unwrap();
            source.out = g.node_output(src, 0).unwrap();
            assert_eq!(g.connect(source.out, dst, 1, 1), KOPAW_OK);
            assert_eq!(g.start(), KOPAW_OK);
            let deadline = Instant::now() + Duration::from_secs(2);
            while g.state() == ffi::KOPAW_STATE_RUNNING && Instant::now() < deadline {
                std::thread::yield_now();
            }
            g.shutdown();
            assert_eq!(g.state(), KOPAW_STATE_FINISHED, "workers={workers}");
            assert_eq!(sink.got.load(Ordering::SeqCst), 3);
            assert_eq!(leak.load(Ordering::SeqCst), 0);
        }
    }

    /// P2 多入边（响应式 + send_port）：两个源 → 合流节点（inputs=2）→ 汇聚。
    /// 合流节点逐帧透传，两个端口各收到 EOS 后才向下游发一帧 EOS。
    #[test]
    fn multi_input_reactive_merge_no_leak() {
        unsafe {
            struct MergeState {
                g: *const GraphCore,
                out: KopawOutput,
                leak: *const AtomicUsize,
                eos: [bool; 2],
            }

            unsafe extern "C" fn merge_send_port(
                user: *mut c_void,
                f: *mut KopawFrame,
                port: u32,
            ) -> i32 {
                let st = &mut *(user as *mut MergeState);
                if (*f).flags & KOPAW_FRAME_FLAG_EOS == 0 {
                    // 数据帧透传（emit 接管当前引用）
                    return (*st.g).emit(st.out, f);
                }
                release_frame(f);
                let p = port as usize;
                if !st.eos[p] {
                    st.eos[p] = true;
                    if st.eos[0] && st.eos[1] {
                        // 两路全部终结：向下游发一帧 EOS
                        let e = make_frame(&*st.leak, 0, true);
                        return (*st.g).emit(st.out, e);
                    }
                }
                KOPAW_OK
            }

            unsafe extern "C" fn merge_destroy(user: *mut c_void) {
                let _ = Box::from_raw(user as *mut MergeState);
            }

            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let mk_src = |out: KopawOutput, g: *const GraphCore, leak: *const AtomicUsize| {
                Box::into_raw(Box::new(SrcState { out, g, leak, n: 6 }))
            };
            let src0 = mk_src(KopawOutput { id: 0 }, &g as *const _, &leak);
            let src1 = mk_src(KopawOutput { id: 0 }, &g as *const _, &leak);
            let merge = Box::into_raw(Box::new(MergeState {
                g: &g as *const _,
                out: KopawOutput { id: 0 },
                leak: &leak,
                eos: [false, false],
            }));
            let sink = Box::into_raw(Box::new(SinkState {
                g: &g as *const _,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let merge_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: None,
                stop: None,
                destroy: Some(merge_destroy),
                bind_output: None,
                send_port: Some(merge_send_port),
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };

            let n_s0 = add_named_node(&g, "src0", src0 as _, src_vt, 1, false, false);
            let n_s1 = add_named_node(&g, "src1", src1 as _, src_vt, 1, false, false);
            // 多入边响应式节点：inputs=2，引擎要求 send_port（非自驱动）
            let n_merge = g
                .add_node(
                    "merge".to_string(),
                    merge as _,
                    &merge_vt,
                    1,
                    2,
                    4,
                    false,
                    false,
                )
                .expect("multi-input reactive node rejected");
            let n_sink = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            (*src0).out = g.node_output(n_s0, 0).unwrap();
            (*src1).out = g.node_output(n_s1, 0).unwrap();
            (*merge).out = g.node_output(n_merge, 0).unwrap();

            assert_eq!(
                g.connect(g.node_output(n_s0, 0).unwrap(), n_merge, 0, 4),
                KOPAW_OK
            );
            assert_eq!(
                g.connect(g.node_output(n_s1, 0).unwrap(), n_merge, 1, 4),
                KOPAW_OK
            );
            assert_eq!(
                g.connect(g.node_output(n_merge, 0).unwrap(), n_sink, 0, 4),
                KOPAW_OK
            );

            g.set_event_cb(Some(event_cb), sink as *mut c_void);
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED && (*sink).finished.load(Ordering::SeqCst) == 1
                {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            // 两路各 6 数据帧 + 合并后的 1 帧 EOS
            assert_eq!((*sink).got.load(Ordering::SeqCst), 13);
            assert_eq!((*sink).finished.load(Ordering::SeqCst), 1);

            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0, "multi-input frames leaked");
            let _ = Box::from_raw(src0);
            let _ = Box::from_raw(src1);
        }
    }

    /// P2 多入边 + 池调度：多入边响应式节点在池模式下回退专线程，
    /// 上游/下游不受影响，FINISHED 与零泄漏保持。
    #[test]
    fn pool_scheduler_multi_input_merge_no_leak() {
        unsafe {
            struct MergeState {
                g: *const GraphCore,
                out: KopawOutput,
                leak: *const AtomicUsize,
                eos: [bool; 2],
            }
            unsafe extern "C" fn merge_send_port2(
                user: *mut c_void,
                f: *mut KopawFrame,
                port: u32,
            ) -> i32 {
                let st = &mut *(user as *mut MergeState);
                if (*f).flags & KOPAW_FRAME_FLAG_EOS == 0 {
                    return (*st.g).emit(st.out, f);
                }
                release_frame(f);
                let p = port as usize;
                if !st.eos[p] {
                    st.eos[p] = true;
                    if st.eos[0] && st.eos[1] {
                        let e = make_frame(&*st.leak, 0, true);
                        return (*st.g).emit(st.out, e);
                    }
                }
                KOPAW_OK
            }
            unsafe extern "C" fn merge_destroy2(user: *mut c_void) {
                let _ = Box::from_raw(user as *mut MergeState);
            }

            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            assert_eq!(g.set_workers(4), 4);
            let src0 = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 6,
            }));
            let src1 = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 6,
            }));
            let merge = Box::into_raw(Box::new(MergeState {
                g: &g as *const _,
                out: KopawOutput { id: 0 },
                leak: &leak,
                eos: [false, false],
            }));
            let sink = Box::into_raw(Box::new(SinkState {
                g: &g as *const _,
                got: AtomicUsize::new(0),
                finished: AtomicUsize::new(0),
                errors: AtomicUsize::new(0),
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let merge_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: None,
                stop: None,
                destroy: Some(merge_destroy2),
                bind_output: None,
                send_port: Some(merge_send_port2),
            };
            let sink_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: None,
                send: Some(sink_send),
                stop: None,
                destroy: Some(sink_destroy),
                bind_output: None,
                send_port: None,
            };

            let n_s0 = add_named_node(&g, "src0", src0 as _, src_vt, 1, false, false);
            let n_s1 = add_named_node(&g, "src1", src1 as _, src_vt, 1, false, false);
            let n_merge = g
                .add_node(
                    "merge".to_string(),
                    merge as _,
                    &merge_vt,
                    1,
                    2,
                    4,
                    false,
                    false,
                )
                .expect("multi-input reactive node rejected");
            let n_sink = add_named_node(&g, "sink", sink as _, sink_vt, 0, true, false);
            (*src0).out = g.node_output(n_s0, 0).unwrap();
            (*src1).out = g.node_output(n_s1, 0).unwrap();
            (*merge).out = g.node_output(n_merge, 0).unwrap();

            assert_eq!(
                g.connect(g.node_output(n_s0, 0).unwrap(), n_merge, 0, 4),
                KOPAW_OK
            );
            assert_eq!(
                g.connect(g.node_output(n_s1, 0).unwrap(), n_merge, 1, 4),
                KOPAW_OK
            );
            assert_eq!(
                g.connect(g.node_output(n_merge, 0).unwrap(), n_sink, 0, 4),
                KOPAW_OK
            );

            g.set_event_cb(Some(event_cb), sink as *mut c_void);
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            assert_eq!((*sink).got.load(Ordering::SeqCst), 13);
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0, "pool + multi-input leaked");
            let _ = Box::from_raw(src0);
            let _ = Box::from_raw(src1);
        }
    }

    /// P2 多入边自驱动节点：双端口 recv_port 交替拉取，两端 EOS 后记账。
    #[test]
    fn self_driven_multi_input_recv_port() {
        unsafe {
            static GOT: AtomicUsize = AtomicUsize::new(0);

            struct Drv2State {
                g: *const GraphCore,
                node: u32,
                eos: [bool; 2],
            }

            unsafe extern "C" fn drv2_run(user: *mut c_void) -> i32 {
                let st = &mut *(user as *mut Drv2State);
                let mut turn = 0u32;
                loop {
                    if st.eos[0] && st.eos[1] {
                        // 两路终结：延迟记账（自驱动汇聚）
                        (*st.g).note_sink_input_done();
                        return KOPAW_OK;
                    }
                    let p = turn % 2;
                    turn = turn.wrapping_add(1);
                    let mut f: *mut KopawFrame = std::ptr::null_mut();
                    match (*st.g).recv_port(st.node, p, &mut f, 10) {
                        KOPAW_OK => {
                            GOT.fetch_add(1, Ordering::SeqCst);
                            if (*f).flags & KOPAW_FRAME_FLAG_EOS != 0 {
                                st.eos[p as usize] = true;
                            }
                            release_frame(f);
                        }
                        KOPAW_E_TIMEOUT => continue,
                        KOPAW_E_STOPPED => return KOPAW_OK,
                        _ => return 9,
                    }
                }
            }

            let leak = AtomicUsize::new(0);
            let g = GraphCore::new();
            let src0 = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 5,
            }));
            let src1 = Box::into_raw(Box::new(SrcState {
                out: KopawOutput { id: 0 },
                g: &g as *const _,
                leak: &leak,
                n: 5,
            }));
            let drv_state = Box::into_raw(Box::new(Drv2State {
                g: &g as *const _,
                node: 0,
                eos: [false, false],
            }));

            let src_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(source_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };
            let drv_vt = KopawNodeVTable {
                struct_size: size_of::<KopawNodeVTable>() as u32,
                run: Some(drv2_run),
                send: None,
                stop: None,
                destroy: None,
                bind_output: None,
                send_port: None,
            };

            let n_s0 = add_named_node(&g, "src0", src0 as _, src_vt, 1, false, false);
            let n_s1 = add_named_node(&g, "src1", src1 as _, src_vt, 1, false, false);
            let n_drv = g
                .add_node(
                    "drv2".to_string(),
                    drv_state as _,
                    &drv_vt,
                    0,
                    2,
                    4,
                    true,
                    true,
                )
                .expect("self-driven multi-input node rejected");
            (*drv_state).node = n_drv;
            (*src0).out = g.node_output(n_s0, 0).unwrap();
            (*src1).out = g.node_output(n_s1, 0).unwrap();

            assert_eq!(
                g.connect(g.node_output(n_s0, 0).unwrap(), n_drv, 0, 4),
                KOPAW_OK
            );
            assert_eq!(
                g.connect(g.node_output(n_s1, 0).unwrap(), n_drv, 1, 4),
                KOPAW_OK
            );
            assert_eq!(g.start(), KOPAW_OK);

            for _ in 0..1000 {
                if g.state() == KOPAW_STATE_FINISHED {
                    break;
                }
                std::thread::sleep(Duration::from_millis(2));
            }
            assert_eq!(g.state(), KOPAW_STATE_FINISHED);
            // 两路各 5 数据 + 1 EOS
            assert_eq!(GOT.load(Ordering::SeqCst), 12);
            g.shutdown();
            assert_eq!(leak.load(Ordering::SeqCst), 0);
            let _ = Box::from_raw(src0);
            let _ = Box::from_raw(src1);
            let _ = Box::from_raw(drv_state);
        }
    }
}
