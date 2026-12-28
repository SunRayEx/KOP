// Linux DRM 设备节点到 PCI vendor/device 的只读映射。
//
// VAAPI 解码节点与 Vulkan 物理设备通常用不同的标识体系；直通 DMA-BUF
// 要求消费方与解码器位于同一张物理 GPU。通过 /sys/class/drm 下节点的
// device/vendor 与 device/device 读取 PCI ID，可在不引入 libdrm 依赖的
// 情况下完成跨后端的同卡偏好匹配。
#pragma once

#include <cstdint>
#include <string>

namespace kop {

struct DrmPciIds {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;

    bool valid() const noexcept { return vendor_id != 0; }
};

// device_path 可为 /dev/dri/cardN、/dev/dri/renderDN 或指向它们的符号链接。
// 读取失败时返回 false 且不修改 *out。
bool read_drm_pci_ids(const std::string& device_path, DrmPciIds* out);

}  // namespace kop
