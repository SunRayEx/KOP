// KOP BASE C ABI 回归测试：不依赖 GPU/显示/网络设备。
//
// 锁定基线版本的稳定边界：
//   - ABI 身份与能力位自描述；
//   - 通用缓冲契约校验、引用计数回调与外部内存平面校验；
//   - 节点描述/虚表组合校验；
//   - 通道信任域不得冒领 FD/零拷贝能力；
//   - 通用时钟与有界缓冲队列的真实运行时语义（停止/所有权/统计）。
#include <cstdio>
#include <cstring>

#include "kop_base_abi.h"

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "kop-base ABI test: %s\n", message);
        ++failures;
    }
}

struct Counter {
    int retained = 0;
    int released = 0;
};

extern "C" void test_retain(KopBaseBuffer* buffer) {
    static_cast<Counter*>(buffer->user_data)->retained++;
}

extern "C" void test_release(KopBaseBuffer* buffer) {
    static_cast<Counter*>(buffer->user_data)->released++;
}

extern "C" int32_t dummy_run(void*) { return KOP_BASE_OK; }
extern "C" int32_t dummy_send(void*, KopBaseBuffer*) { return KOP_BASE_OK; }

KopBaseBuffer make_cpu_buffer(Counter* counter) {
    KopBaseBuffer buffer;
    std::memset(&buffer, 0, sizeof(buffer));
    buffer.struct_size = sizeof(buffer);
    buffer.payload_type = 0x1234;
    buffer.memory_type = KOP_BASE_MEMORY_CPU;
    buffer.memory_handle = 0x1000;
    buffer.size = 16;
    buffer.plane_count = 0;
    buffer.acquire_fence.kind = KOP_BASE_SYNC_NONE;
    buffer.acquire_fence.fd = -1;
    buffer.user_data = counter;
    buffer.retain = &test_retain;
    buffer.release = &test_release;
    return buffer;
}

void test_abi_and_buffer() {
    const KopBaseAbiInfo info = kop_base_abi_info();
    check(info.struct_size == sizeof(KopBaseAbiInfo), "ABI info size mismatch");
    check(info.major == KOP_BASE_ABI_MAJOR, "ABI major mismatch");
    check(info.minor == KOP_BASE_ABI_MINOR, "ABI minor mismatch");
    const uint64_t required = KOP_BASE_CAP_BUFFER_OWNERSHIP | KOP_BASE_CAP_NODE_MODEL |
                              KOP_BASE_CAP_CHANNEL_MODEL | KOP_BASE_CAP_POOL_SCHEDULER |
                              KOP_BASE_CAP_DMABUF | KOP_BASE_CAP_CLOCK |
                              KOP_BASE_CAP_BUFFER_QUEUE;
    check((info.capabilities & required) == required, "advertised capabilities incomplete");

    Counter counter;
    KopBaseBuffer buffer = make_cpu_buffer(&counter);
    check(kop_base_buffer_validate(&buffer) == KOP_BASE_OK, "valid CPU buffer rejected");
    check(kop_base_buffer_validate(nullptr) == KOP_BASE_E_INVALID, "null buffer accepted");
    check(kop_base_buffer_retain(&buffer) == KOP_BASE_OK, "buffer retain failed");
    check(counter.retained == 1, "retain callback not invoked");
    check(kop_base_buffer_release(&buffer) == KOP_BASE_OK, "buffer release failed");
    check(counter.released == 1, "release callback not invoked");

    KopBaseBuffer invalid = buffer;
    invalid.struct_size = 4;
    check(kop_base_buffer_validate(&invalid) == KOP_BASE_E_INVALID,
          "truncated buffer accepted");
    invalid = buffer;
    invalid.retain = nullptr;
    check(kop_base_buffer_validate(&invalid) == KOP_BASE_E_INVALID,
          "buffer without retain callback accepted");

    KopBaseBuffer dmabuf = buffer;
    dmabuf.memory_type = KOP_BASE_MEMORY_DMABUF;
    dmabuf.plane_count = 1;
    dmabuf.planes[0].fd = 7;
    dmabuf.planes[0].stride = 320;
    check(kop_base_buffer_validate(&dmabuf) == KOP_BASE_OK, "valid DMA-BUF rejected");
    dmabuf.acquire_fence.kind = KOP_BASE_SYNC_FD;
    dmabuf.acquire_fence.fd = -1;
    check(kop_base_buffer_validate(&dmabuf) == KOP_BASE_E_INVALID,
          "fence FD missing from valid DMA-BUF");
}

void test_node_and_channel() {
    KopBaseNodeVTable vtable;
    std::memset(&vtable, 0, sizeof(vtable));
    vtable.struct_size = sizeof(vtable);
    vtable.run = &dummy_run;
    vtable.send = &dummy_send;
    KopBaseNodeDesc desc;
    std::memset(&desc, 0, sizeof(desc));
    desc.struct_size = sizeof(desc);
    desc.name = "test-node";
    desc.outputs = 1;
    desc.inputs = 1;
    desc.queue_capacity = 4;
    desc.vtable = &vtable;
    check(kop_base_node_validate(&desc) == KOP_BASE_OK, "valid node rejected");
    desc.inputs = 2;
    check(kop_base_node_validate(&desc) == KOP_BASE_E_INVALID,
          "multi-input node without send_port accepted");

    KopBaseChannelDesc channel;
    std::memset(&channel, 0, sizeof(channel));
    channel.struct_size = sizeof(channel);
    channel.kind = KOP_BASE_CHANNEL_KIND_STREAM;
    channel.zone = KOP_BASE_CHANNEL_ZONE_LOCAL;
    channel.flags = KOP_BASE_CHANNEL_FLAG_ORDERED | KOP_BASE_CHANNEL_FLAG_RELIABLE |
                    KOP_BASE_CHANNEL_FLAG_FD_PASS;
    channel.capacity = 8;
    channel.max_payload = 4096;
    channel.max_fds = 2;
    channel.priority = 1;
    check(kop_base_channel_validate(&channel) == KOP_BASE_OK, "valid local channel rejected");
    channel.zone = KOP_BASE_CHANNEL_ZONE_TRUSTED;
    check(kop_base_channel_validate(&channel) == KOP_BASE_E_INVALID,
          "remote trusted channel granted FD pass");
}

void test_clock() {
    KopBaseClock* clock = kop_base_clock_create();
    check(clock != nullptr, "clock allocation failed");
    check(kop_base_clock_set(nullptr, 1) == KOP_BASE_E_INVALID, "null clock set accepted");
    check(kop_base_clock_active(clock) == 0, "new clock is active");
    check(kop_base_clock_now_us(clock) == 0, "inactive clock is non-zero");
    check(kop_base_clock_set(clock, 42) == KOP_BASE_OK, "clock set failed");
    check(kop_base_clock_active(clock) == 1, "clock set did not activate");
    check(kop_base_clock_now_us(clock) >= 42, "clock did not interpolate from position");
    kop_base_clock_destroy(clock);
}

void test_queue() {
    KopBaseBufferQueue* queue = kop_base_queue_create(2);
    check(queue != nullptr, "queue allocation failed");
    check(kop_base_queue_capacity(queue) == 2, "queue capacity mismatch");

    Counter counter;
    KopBaseBuffer first = make_cpu_buffer(&counter);
    KopBaseBuffer second = make_cpu_buffer(&counter);
    KopBaseBuffer third = make_cpu_buffer(&counter);

    check(kop_base_queue_send(queue, nullptr) == KOP_BASE_E_INVALID,
          "null buffer enqueued");
    KopBaseBuffer invalid = first;
    invalid.struct_size = 4;
    check(kop_base_queue_send(queue, &invalid) == KOP_BASE_E_INVALID,
          "invalid buffer enqueued");
    check(kop_base_queue_send(queue, &first) == KOP_BASE_OK, "queue send failed");

    KopBaseBuffer* received = nullptr;
    check(kop_base_queue_recv(queue, 0, &received) == KOP_BASE_OK,
          "queue poll failed");
    check(received == &first, "queue returned wrong buffer");
    check(kop_base_queue_recv(queue, 0, &received) == KOP_BASE_E_TIMEOUT,
          "empty queue poll did not time out");
    check(kop_base_buffer_release(&first) == KOP_BASE_OK, "released received buffer");

    check(kop_base_queue_send(queue, &second) == KOP_BASE_OK, "second send failed");
    kop_base_queue_stop(queue);
    check(kop_base_queue_recv(queue, 1, &received) == KOP_BASE_E_STOPPED,
          "stopped queue returned a buffer");
    check(kop_base_queue_send(queue, &third) == KOP_BASE_E_STOPPED,
          "send after stop accepted");
    check(counter.released == 2, "stopped send did not release caller buffer");

    KopBaseQueueStats stats;
    check(kop_base_queue_stats(queue, &stats) == KOP_BASE_OK, "queue stats failed");
    check(stats.enqueued == 2, "queue enqueue count mismatch");
    check(stats.dequeued == 1, "queue dequeue count mismatch");
    check(stats.max_occ == 1, "queue max occupancy mismatch");

    kop_base_queue_destroy(queue);
    check(counter.released == 3, "queue destroy leaked buffered item");
}

}  // namespace

int main() {
    test_abi_and_buffer();
    test_node_and_channel();
    test_clock();
    test_queue();
    if (failures != 0) {
        std::fprintf(stderr, "kop-base ABI test: %d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
