#ifndef KOP_BASE_ABI_H
#define KOP_BASE_ABI_H


// 自动生成（cbindgen），勿手改；重新生成命令见 kopbase/cbindgen.toml。

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct KopBaseClock KopBaseClock;
typedef struct KopBaseBufferQueue KopBaseBufferQueue;


#define KOP_BASE_ABI_MAJOR 1

#define KOP_BASE_ABI_MINOR 0

#define KOP_BASE_ABI_VERSION 65536

/**
 * 缓冲引用计数与独占转移契约。
 */
#define KOP_BASE_CAP_BUFFER_OWNERSHIP 1

/**
 * 节点/端口描述与多入边端口投递模型。
 */
#define KOP_BASE_CAP_NODE_MODEL 2

/**
 * 通道种类、信任域、能力与容量模型。
 */
#define KOP_BASE_CAP_CHANNEL_MODEL 4

/**
 * 通用工作窃取调度器。
 */
#define KOP_BASE_CAP_POOL_SCHEDULER 8

/**
 * DMA-BUF 平面描述与跨进程 FD 所有权。
 */
#define KOP_BASE_CAP_DMABUF 16

/**
 * 非 DMA-BUF 的通用外部内存句柄/平面描述。
 */
#define KOP_BASE_CAP_EXTERNAL_MEMORY 32

/**
 * 通用管线时钟：位置上报与单调插值。
 */
#define KOP_BASE_CAP_CLOCK 64

/**
 * 通用有界缓冲队列：引用计数缓冲的背压搬运与停止回收。
 */
#define KOP_BASE_CAP_BUFFER_QUEUE 128

#define KOP_BASE_ABI_CAPABILITIES (((((((KOP_BASE_CAP_BUFFER_OWNERSHIP | KOP_BASE_CAP_NODE_MODEL) | KOP_BASE_CAP_CHANNEL_MODEL) | KOP_BASE_CAP_POOL_SCHEDULER) | KOP_BASE_CAP_DMABUF) | KOP_BASE_CAP_EXTERNAL_MEMORY) | KOP_BASE_CAP_CLOCK) | KOP_BASE_CAP_BUFFER_QUEUE)

/**
 * 所有基线 ABI 函数共用的状态码。
 */
#define KOP_BASE_OK 0

#define KOP_BASE_E_INVALID 1

#define KOP_BASE_E_UNSUPPORTED 2

#define KOP_BASE_E_STOPPED 3

#define KOP_BASE_E_TIMEOUT 4

#define KOP_BASE_MEMORY_CPU 0

#define KOP_BASE_MEMORY_DMABUF 1

#define KOP_BASE_MEMORY_EXTERNAL 2

#define KOP_BASE_MAX_PLANES 4

/**
 * 缓冲标志：流终结（不携带有效负载的结束标记或最后一块数据）。
 */
#define KOP_BASE_BUFFER_FLAG_EOS (1 << 0)

#define KOP_BASE_SYNC_NONE 0

#define KOP_BASE_SYNC_FD 1

#define KOP_BASE_SYNC_TIMELINE 2

#define KOP_BASE_CHANNEL_KIND_STREAM 0

#define KOP_BASE_CHANNEL_KIND_DATAGRAM 1

/**
 * 本机受保护传输（例如受 peer credentials 约束的 Unix socket/共享内存）。
 */
#define KOP_BASE_CHANNEL_ZONE_LOCAL 0

/**
 * 经过明确认证与能力授权的外部受信域；不能携带主机 FD/共享内存句柄。
 */
#define KOP_BASE_CHANNEL_ZONE_TRUSTED 1

/**
 * 面向外部适配器的边界域；不得直接访问 KOP 内部节点或共享内存。
 */
#define KOP_BASE_CHANNEL_ZONE_EXTERNAL 2

#define KOP_BASE_CHANNEL_FLAG_ORDERED (1 << 0)

#define KOP_BASE_CHANNEL_FLAG_RELIABLE (1 << 1)

/**
 * 允许传递真实主机 FD（仅本机信任域）。
 */
#define KOP_BASE_CHANNEL_FLAG_FD_PASS (1 << 2)

/**
 * 允许引用共享内存/外部内存句柄或零拷贝缓冲（仅本机信任域）。
 */
#define KOP_BASE_CHANNEL_FLAG_ZERO_COPY (1 << 3)

/**
 * 使用端到端 credit/低水位回压。
 */
#define KOP_BASE_CHANNEL_FLAG_CREDIT (1 << 4)

/**
 * 允许通道间独立并行，不因单通道背压阻塞控制面。
 */
#define KOP_BASE_CHANNEL_FLAG_PARALLEL (1 << 5)

#define KOP_BASE_MAX_CHANNEL_FDS 8

#define KOP_BASE_MAX_PORTS 64

/**
 * 汇聚节点（完成状态由节点显式记账）。
 */
#define KOP_BASE_NODE_FLAG_SINK (1 << 0)

/**
 * 自驱动节点：引擎不代为拉取输入，节点在 run 内自行读取端口。
 */
#define KOP_BASE_NODE_FLAG_SELF_DRIVEN (1 << 1)

/**
 * 管线生命周期中停止态（STOPPING）的数值。上层图状态使用相同的 0..4
 * 顺序；队列只观察该阈值。
 */
#define KOP_BASE_QUEUE_STOP_STATE 2

typedef struct KopBaseAbiInfo {
  uint32_t struct_size;
  uint32_t major;
  uint32_t minor;
  /**
   * 宿主/客户端声明或查询的能力位。
   */
  uint64_t capabilities;
} KopBaseAbiInfo;

/**
 * 外部内存平面。FD、offset、stride 和 modifier 的生命周期由缓冲的
 * release 回调管理；消费者不得自行关闭 FD。
 */
typedef struct KopBasePlane {
  int32_t fd;
  uint32_t offset;
  uint32_t stride;
  uint64_t modifier;
} KopBasePlane;

/**
 * 消费缓冲前需要等待的同步对象；FD 同样由 release 管理。
 */
typedef struct KopBaseFence {
  uint32_t kind;
  int32_t fd;
  uint64_t value;
} KopBaseFence;

/**
 * 通用缓冲头。`payload_type` 由上层语义命名空间定义，基线不解释；
 * 共享内存/外部内存的跨进程传递只使用 `planes[]` 中的真实 FD。
 */
typedef struct KopBaseBuffer {
  /**
   * 必须为 `sizeof(KopBaseBuffer)` 或调用方所需的前缀大小。
   */
  uint32_t struct_size;
  /**
   * 上层语义类型；0 保留给无语义字节块。
   */
  uint64_t payload_type;
  uint32_t flags;
  uint32_t memory_type;
  /**
   * CPU 内存的本地地址别名，或设备内存的进程内不透明句柄。
   * 绝不能把这个整数当作跨进程 FD 传递。
   */
  uint64_t memory_handle;
  uintptr_t size;
  uint32_t plane_count;
  struct KopBasePlane planes[KOP_BASE_MAX_PLANES];
  struct KopBaseFence acquire_fence;
  /**
   * 生产者私有上下文，基线不解释。
   */
  void *user_data;
  /**
   * 增加一个引用（tee/广播投递前调用）。
   */
  void (*retain)(struct KopBaseBuffer *buffer);
  /**
   * 引用归零时释放缓冲头、数据/平面 FD 与同步 FD。
   */
  void (*release)(struct KopBaseBuffer *buffer);
} KopBaseBuffer;

typedef struct KopBaseChannelDesc {
  uint32_t struct_size;
  /**
   * `KOP_BASE_CHANNEL_KIND_*`
   */
  uint32_t kind;
  /**
   * `KOP_BASE_CHANNEL_ZONE_*`
   */
  uint32_t zone;
  /**
   * `KOP_BASE_CHANNEL_FLAG_*` 能力位。
   */
  uint32_t flags;
  /**
   * 每个方向的在途消息/缓冲上限（有界队列容量）。
   */
  uint32_t capacity;
  /**
   * 单条消息的最大字节数。
   */
  uint32_t max_payload;
  /**
   * 单条消息最多携带的 FD 数；未声明 FD_PASS 时必须为 0。
   */
  uint32_t max_fds;
  /**
   * 调度优先级：0=控制面，1=交互媒体，2=普通媒体，3=批量/文件。
   */
  uint32_t priority;
} KopBaseChannelDesc;

typedef struct KopBaseOutput {
  uint64_t id;
} KopBaseOutput;

/**
 * 节点实现侧回调（由 C++/Rust 实现）。
 *
 * 所有权约定（send/send_port）：
 * - 返回 `KOP_BASE_OK`：节点接管缓冲，之后自行 release；
 * - 返回非 0：节点未接管，引擎负责 release。
 */
typedef struct KopBaseNodeVTable {
  uint32_t struct_size;
  /**
   * 源节点/自驱动节点的主体循环，返回即视为节点退出。
   */
  int32_t (*run)(void *user);
  /**
   * 响应式节点收到一个缓冲。
   */
  int32_t (*send)(void *user, struct KopBaseBuffer *buffer);
  /**
   * 停止提示：节点应尽快使阻塞点退出。
   */
  void (*stop)(void *user);
  /**
   * 图析构时调用，节点释放自身资源（此时节点线程必然已全部退出）。
   */
  void (*destroy)(void *user);
  /**
   * 图注册后绑定输出端口句柄。
   */
  void (*bind_output)(void *user, uint32_t port, struct KopBaseOutput output);
  /**
   * 多入边响应式节点按端口收缓冲。
   */
  int32_t (*send_port)(void *user, struct KopBaseBuffer *buffer, uint32_t port);
} KopBaseNodeVTable;

typedef struct KopBaseNodeDesc {
  uint32_t struct_size;
  /**
   * 诊断用名称（引擎会拷贝；不得为空）。
   */
  const char *name;
  void *user_data;
  uint32_t outputs;
  uint32_t inputs;
  /**
   * 每条入边的有界队列容量（必须 > 0）。
   */
  uint32_t queue_capacity;
  /**
   * `KOP_BASE_NODE_FLAG_*` 位掩码。
   */
  uint32_t flags;
  const struct KopBaseNodeVTable *vtable;
} KopBaseNodeDesc;

typedef struct KopBaseQueueStats {
  uint64_t enqueued;
  uint64_t dequeued;
  uint64_t max_occ;
  uint64_t wait_ns;
  uint64_t assists;
} KopBaseQueueStats;

/**
 * 返回基线 ABI 身份与能力位。调用方无需先初始化输出结构。
 */
struct KopBaseAbiInfo kop_base_abi_info(void);

/**
 * 校验通用缓冲契约（不解释 payload_type）。
 */
int32_t kop_base_buffer_validate(const struct KopBaseBuffer *buffer);

/**
 * 增加缓冲引用。缺少 retain 回调或契约非法时返回错误且不触碰数据。
 */
int32_t kop_base_buffer_retain(struct KopBaseBuffer *buffer);

/**
 * 释放一个缓冲引用。回调由生产者实现，最后一个引用归零时回收全部资源。
 */
int32_t kop_base_buffer_release(struct KopBaseBuffer *buffer);

/**
 * 校验通道描述，并拒绝把内部 FD/共享内存能力授予外部或受信远程域。
 */
int32_t kop_base_channel_validate(const struct KopBaseChannelDesc *desc);

KopBaseClock *kop_base_clock_create(void);

void kop_base_clock_destroy(KopBaseClock *clock);

int32_t kop_base_clock_set(KopBaseClock *clock, int64_t position);

int64_t kop_base_clock_now_us(const KopBaseClock *clock);

int32_t kop_base_clock_active(const KopBaseClock *clock);

/**
 * 校验节点描述与虚表的结构和回调组合。
 */
int32_t kop_base_node_validate(const struct KopBaseNodeDesc *desc);

KopBaseBufferQueue *kop_base_queue_create(uint32_t capacity);

/**
 * 停止并释放队列及所有滞留缓冲；调用方必须确保发送/接收线程已退出。
 */
void kop_base_queue_destroy(KopBaseBufferQueue *queue);

/**
 * 发送一个缓冲。成功时接管缓冲所有权；停止态下由队列释放缓冲并返回
 * `KOP_BASE_E_STOPPED`；契约非法返回 `KOP_BASE_E_INVALID` 且不接管。
 */
int32_t kop_base_queue_send(KopBaseBufferQueue *queue, struct KopBaseBuffer *buffer);

/**
 * 接收一个缓冲。`timeout_ms < 0` 无限等待，`0` 立即轮询，`>0` 有界等待。
 * 返回 `KOP_BASE_OK` 时 `out_buffer` 写入缓冲所有权；`KOP_BASE_E_TIMEOUT`
 * 时无缓冲；`KOP_BASE_E_STOPPED` 时队列已停止。
 */
int32_t kop_base_queue_recv(KopBaseBufferQueue *queue,
                            int64_t timeout_ms,
                            struct KopBaseBuffer **out_buffer);

/**
 * 将队列置为停止态；在途缓冲由后续 recv/destroy 或 `kop_base_queue_drain` 回收。
 */
void kop_base_queue_stop(KopBaseBufferQueue *queue);

/**
 * 停止后清空并释放全部滞留缓冲（调用方必须确保发送/接收线程已退出）。
 */
void kop_base_queue_drain(KopBaseBufferQueue *queue);

uint32_t kop_base_queue_capacity(const KopBaseBufferQueue *queue);

int32_t kop_base_queue_stats(const KopBaseBufferQueue *queue, struct KopBaseQueueStats *out);

#ifdef __cplusplus
}
#endif

#endif  /* KOP_BASE_ABI_H */
