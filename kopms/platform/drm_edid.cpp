#include "drm_edid.hpp"

#include <cstring>

namespace kopms {
namespace {

constexpr uint8_t kEdidHeader[8] = {0x00, 0xff, 0xff, 0xff,
                                    0xff, 0xff, 0xff, 0x00};
constexpr uint8_t kCtaExtensionTag = 0x02;
constexpr uint8_t kHdrStaticMetadataExtendedTag = 0x06;

bool checksum_valid(const uint8_t* block, size_t length) {
    uint8_t sum = 0;
    for (size_t i = 0; i < length; ++i) sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0;
}

void parse_cta_extension(const uint8_t* extension, EdidHdrCapabilities* caps) {
    // CTA revision 3+ defines extended tag data blocks. Byte 3 is the offset
    // from the start of the extension to the data block collection.
    const uint8_t revision = extension[1];
    const uint8_t dtd_offset = extension[2];
    if (revision < 3 || dtd_offset < 4 || dtd_offset > 127) return;
    if (!checksum_valid(extension, 128)) return;

    size_t offset = 4;
    while (offset < dtd_offset) {
        const uint8_t header = extension[offset++];
        const uint8_t tag = static_cast<uint8_t>(header >> 5);
        const size_t length = static_cast<size_t>(header & 0x1f);
        if (offset + length > dtd_offset) return;
        const uint8_t* payload = extension + offset;
        offset += length;
        if (tag != 7 || length < 2) continue;  // extended tag block needs tag byte
        if (payload[0] != kHdrStaticMetadataExtendedTag) continue;
        // HDR Static Metadata payload after the extended tag is:
        // [EOTF flags, static metadata descriptor flags, max/avg/min luminance].
        if (length < 6) continue;
        const uint8_t eotf = payload[1];
        const uint8_t descriptor = payload[2];
        if (eotf & 0x04) caps->hdr10 = true;  // SMPTE ST 2084 (PQ)
        if (eotf & 0x08) caps->hlg = true;    // BT.2100 HLG
        if (descriptor & 0x01) caps->static_metadata_type1 = true;
    }
}

}  // namespace

bool parse_edid_hdr_capabilities(const uint8_t* edid, size_t size,
                                 EdidHdrCapabilities* out) {
    if (!out) return false;
    *out = {};
    if (!edid || size < 128 || std::memcmp(edid, kEdidHeader, sizeof(kEdidHeader)) != 0) {
        return false;
    }
    if (!checksum_valid(edid, 128)) return false;

    size_t offset = 128;
    size_t remaining = size - 128;
    while (remaining >= 128 && offset + 128 <= size) {
        const uint8_t* extension = edid + offset;
        if (extension[0] == kCtaExtensionTag) {
            parse_cta_extension(extension, out);
        }
        offset += 128;
        remaining -= 128;
    }
    return true;
}

}  // namespace kopms
