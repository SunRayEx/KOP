#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>

#include "ffmpeg.hpp"
#include "color_metadata.hpp"
#include "hwaccel.hpp"

namespace {

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
        std::exit(1);
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)

void set_env(const char* name, const char* value) {
    CHECK(::setenv(name, value, 1) == 0);
}

void unset_env(const char* name) {
    CHECK(::unsetenv(name) == 0);
}

void test_default_color_metadata() {
    AVFrame* frame = av_frame_alloc();
    CHECK(frame != nullptr);
    const KopawColorMetadata color =
        kopaw::color_metadata_from_av_frame(frame);
    CHECK(color.range == KOPAW_COLOR_RANGE_LIMITED);
    CHECK(color.matrix == KOPAW_COLOR_MATRIX_BT709);
    CHECK(color.chroma_location == KOPAW_CHROMA_LOCATION_CENTER);
    CHECK(color.transfer == KOPAW_COLOR_TRANSFER_UNKNOWN);
    CHECK(color.primaries == KOPAW_COLOR_PRIMARIES_UNKNOWN);
    av_frame_free(&frame);
}

void test_explicit_color_metadata() {
    AVFrame* frame = av_frame_alloc();
    CHECK(frame != nullptr);
    frame->color_range = AVCOL_RANGE_JPEG;
    frame->colorspace = AVCOL_SPC_BT2020_NCL;
    frame->color_trc = AVCOL_TRC_SMPTE2084;
    frame->color_primaries = AVCOL_PRI_BT2020;
    frame->chroma_location = AVCHROMA_LOC_LEFT;
    const KopawColorMetadata color =
        kopaw::color_metadata_from_av_frame(frame);
    CHECK(color.range == KOPAW_COLOR_RANGE_FULL);
    CHECK(color.matrix == KOPAW_COLOR_MATRIX_BT2020_NCL);
    CHECK(color.transfer == KOPAW_COLOR_TRANSFER_PQ);
    CHECK(color.primaries == KOPAW_COLOR_PRIMARIES_BT2020);
    CHECK(color.chroma_location == KOPAW_CHROMA_LOCATION_LEFT);
    av_frame_free(&frame);
}

void attach_hdr_side_data(AVFrame* frame, bool has_primaries, bool has_luminance,
                          bool attach_cll) {
    AVFrameSideData* mdcv = av_frame_new_side_data(
        frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA,
        sizeof(AVMasteringDisplayMetadata));
    CHECK(mdcv != nullptr);
    auto* m = reinterpret_cast<AVMasteringDisplayMetadata*>(mdcv->data);
    std::memset(m, 0, sizeof(*m));
    m->has_primaries = has_primaries ? 1 : 0;
    // 刻意使用互不相同的非默认值，防止 R/G 顺序或整组拷贝错误被掩盖。
    m->display_primaries[0][0] = {71, 100};  // R
    m->display_primaries[0][1] = {29, 100};
    m->display_primaries[1][0] = {17, 100};  // G
    m->display_primaries[1][1] = {797, 1000};
    m->display_primaries[2][0] = {131, 1000};  // B
    m->display_primaries[2][1] = {23, 500};
    m->white_point[0] = {3127, 10000};
    m->white_point[1] = {329, 1000};
    m->has_luminance = has_luminance ? 1 : 0;
    m->max_luminance = {1000, 1};
    m->min_luminance = {1, 200};  // 0.005 cd/m² → 5 milli-nits

    if (attach_cll) {
        AVFrameSideData* cll = av_frame_new_side_data(
            frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL,
            sizeof(AVContentLightMetadata));
        CHECK(cll != nullptr);
        auto* c = reinterpret_cast<AVContentLightMetadata*>(cll->data);
        c->MaxCLL = 1500;
        c->MaxFALL = 650;
    }
}

void test_hdr10_side_data() {
    // 完整 MDCV + CLL：验证 ABI 单位（原色 0.00001、亮度 milli-cd/m²、CLL cd/m²）
    // 与 KOPAW display_primaries R, G, B 排列。
    AVFrame* frame = av_frame_alloc();
    CHECK(frame != nullptr);
    attach_hdr_side_data(frame, true, true, true);
    KopawColorMetadata color = kopaw::color_metadata_from_av_frame(frame);
    CHECK(color.hdr.flags == (KOPAW_HDR_FLAG_MASTERING_DISPLAY |
                              KOPAW_HDR_FLAG_CONTENT_LIGHT));
    CHECK(color.hdr.display_primaries[0] == 71000 &&
          color.hdr.display_primaries[1] == 29000);
    CHECK(color.hdr.display_primaries[2] == 17000 &&
          color.hdr.display_primaries[3] == 79700);
    CHECK(color.hdr.display_primaries[4] == 13100 &&
          color.hdr.display_primaries[5] == 4600);
    CHECK(color.hdr.white_point[0] == 31270 &&
          color.hdr.white_point[1] == 32900);
    CHECK(color.hdr.max_luminance == 1000000 && color.hdr.min_luminance == 5);
    CHECK(color.hdr.max_cll == 1500 && color.hdr.max_fall == 650);
    av_frame_free(&frame);

    // 只有原色没有亮度：不得把 luminance 写成非零垃圾或误清已有 primaries。
    frame = av_frame_alloc();
    CHECK(frame != nullptr);
    attach_hdr_side_data(frame, true, false, false);
    color = kopaw::color_metadata_from_av_frame(frame);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY) != 0);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) == 0);
    CHECK(color.hdr.display_primaries[0] == 71000);
    CHECK(color.hdr.white_point[0] == 31270);
    CHECK(color.hdr.max_luminance == 0 && color.hdr.min_luminance == 0);
    av_frame_free(&frame);

    // 只有亮度没有原色：primaries/white_point 必须保持 0（由下游回退默认原色），
    // 不能写入未初始化的 AV 有理数，也不污染 InfoFrame 原色坐标。
    frame = av_frame_alloc();
    CHECK(frame != nullptr);
    attach_hdr_side_data(frame, false, true, true);
    color = kopaw::color_metadata_from_av_frame(frame);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY) != 0);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) != 0);
    for (uint32_t v : color.hdr.display_primaries) CHECK(v == 0);
    CHECK(color.hdr.white_point[0] == 0 && color.hdr.white_point[1] == 0);
    CHECK(color.hdr.max_luminance == 1000000 && color.hdr.min_luminance == 5);
    CHECK(color.hdr.max_cll == 1500 && color.hdr.max_fall == 650);
    av_frame_free(&frame);

    // x265 默认发出的 MaxCLL=0 占位 SEI：不应置 CONTENT_LIGHT 有效标志。
    frame = av_frame_alloc();
    CHECK(frame != nullptr);
    attach_hdr_side_data(frame, true, true, true);
    auto* c = reinterpret_cast<AVContentLightMetadata*>(
        av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)->data);
    c->MaxCLL = 0;
    color = kopaw::color_metadata_from_av_frame(frame);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_CONTENT_LIGHT) == 0);
    CHECK((color.hdr.flags & KOPAW_HDR_FLAG_MASTERING_DISPLAY) != 0);
    av_frame_free(&frame);
}

void test_hw_probe_modes() {
    unset_env("KOPAW_CUDA_DEVICE");
    set_env("KOPAW_HWACCEL", "none");
    kopaw::HwAccelConfig config;
    CHECK(!kopaw::hw_probe(AV_CODEC_ID_H264, &config));
    CHECK(!config.active);
    CHECK(config.type == AV_HWDEVICE_TYPE_NONE);

    set_env("KOPAW_HWACCEL", "cuda");
    CHECK(!kopaw::hw_probe(AV_CODEC_ID_NONE, &config));
    CHECK(!config.active);
    CHECK(config.type == AV_HWDEVICE_TYPE_NONE);

    unset_env("KOPAW_HWACCEL");
}

}  // namespace

int main() {
    test_default_color_metadata();
    test_explicit_color_metadata();
    test_hdr10_side_data();
    test_hw_probe_modes();
    return 0;
}
