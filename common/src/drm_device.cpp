#include "kop/drm_device.hpp"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>

namespace kop {
namespace {

bool read_sysfs_hex(const std::string& path, uint32_t* value) {
    std::ifstream stream(path);
    if (!stream) return false;
    unsigned long parsed = 0;
    stream >> std::hex >> parsed;
    if (!stream || parsed > std::numeric_limits<uint32_t>::max()) return false;
    *value = static_cast<uint32_t>(parsed);
    return true;
}

std::string drm_node_basename(const std::string& device_path) {
    char resolved[PATH_MAX];
    const std::string source =
        realpath(device_path.c_str(), resolved) ? std::string(resolved)
                                                 : device_path;
    const size_t slash = source.find_last_of('/');
    return slash == std::string::npos ? source : source.substr(slash + 1);
}

}  // namespace

bool read_drm_pci_ids(const std::string& device_path, DrmPciIds* out) {
    if (!out || device_path.empty()) return false;
    const std::string node = drm_node_basename(device_path);
    if (node.empty()) return false;
    const std::string base = "/sys/class/drm/" + node + "/device/";
    DrmPciIds ids;
    if (!read_sysfs_hex(base + "vendor", &ids.vendor_id) ||
        !read_sysfs_hex(base + "device", &ids.device_id)) {
        return false;
    }
    if (!ids.valid()) return false;
    *out = ids;
    return true;
}

}  // namespace kop
