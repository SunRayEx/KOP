#include <cstdlib>
#include <cstdio>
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
    test_hw_probe_modes();
    return 0;
}
