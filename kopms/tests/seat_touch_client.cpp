// 恶意/异常客户端回归：seat 未公布 touch 能力时调用 get_touch 必须收到
// WL_SEAT_ERROR_MISSING_CAPABILITY 协议错误，且不得把合成器进程打崩。
#include <cstdio>
#include <cstring>

#include <algorithm>

#include "wayland-client.h"

namespace {

void registry_global(void* data, wl_registry* registry, uint32_t name,
                     const char* interface, uint32_t version) {
    auto* seat = static_cast<wl_seat**>(data);
    if (std::strcmp(interface, wl_seat_interface.name) == 0 && *seat == nullptr) {
        *seat = static_cast<wl_seat*>(wl_registry_bind(
            registry, name, &wl_seat_interface, std::min<uint32_t>(version, 5)));
    }
}

void registry_global_remove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

}  // namespace

int main() {
    wl_display* display = wl_display_connect(nullptr);
    if (!display) {
        std::fprintf(stderr, "seat-touch-client: cannot connect to Wayland display\n");
        return 1;
    }

    wl_seat* seat = nullptr;
    wl_registry* registry = wl_display_get_registry(display);
    if (!registry) {
        std::fprintf(stderr, "seat-touch-client: registry unavailable\n");
        wl_display_disconnect(display);
        return 1;
    }
    wl_registry_add_listener(registry, &registry_listener, &seat);
    if (wl_display_roundtrip(display) < 0) {
        std::fprintf(stderr, "seat-touch-client: initial roundtrip failed\n");
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        return 1;
    }
    if (!seat) {
        wl_registry_destroy(registry);
        wl_display_disconnect(display);
        std::fprintf(stderr, "SKIP: compositor did not advertise wl_seat\n");
        return 77;
    }

    // 故意请求未公布的 touch 对象；服务端应回协议错误并断开本客户端。
    wl_touch* touch = wl_seat_get_touch(seat);
    (void)touch;
    const int rc = wl_display_roundtrip(display);
    if (rc >= 0) {
        std::fprintf(stderr, "seat-touch-client: get_touch unexpectedly succeeded\n");
        wl_display_disconnect(display);
        return 1;
    }

    const wl_interface* error_interface = nullptr;
    uint32_t error_id = 0;
    const uint32_t error_code =
        wl_display_get_protocol_error(display, &error_interface, &error_id);
    if (error_interface != &wl_seat_interface ||
        error_code != WL_SEAT_ERROR_MISSING_CAPABILITY) {
        std::fprintf(stderr,
                     "seat-touch-client: wrong protocol error (iface=%s code=%u)\n",
                     error_interface ? error_interface->name : "<null>", error_code);
        wl_display_disconnect(display);
        return 1;
    }

    wl_display_disconnect(display);
    return 0;
}
