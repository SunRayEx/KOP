// KOP BASE C ABI 的纯 C 编译/链接回归：头文件必须可被 C（而非仅 C++）包含。
#include "kop_base_abi.h"

int main(void) {
    const KopBaseAbiInfo info = kop_base_abi_info();
    if (info.major != KOP_BASE_ABI_MAJOR || info.minor != KOP_BASE_ABI_MINOR) {
        return 1;
    }
    if (kop_base_buffer_validate(NULL) != KOP_BASE_E_INVALID) {
        return 2;
    }

    KopBaseClock* clock = kop_base_clock_create();
    if (!clock) {
        return 3;
    }
    if (kop_base_clock_set(clock, 10) != KOP_BASE_OK) {
        kop_base_clock_destroy(clock);
        return 4;
    }
    if (kop_base_clock_now_us(clock) < 10) {
        kop_base_clock_destroy(clock);
        return 5;
    }
    kop_base_clock_destroy(clock);

    KopBaseBufferQueue* queue = kop_base_queue_create(1);
    if (!queue) {
        return 6;
    }
    if (kop_base_queue_capacity(queue) != 1) {
        kop_base_queue_destroy(queue);
        return 7;
    }
    kop_base_queue_destroy(queue);
    return 0;
}