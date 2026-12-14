#include "screen_layout.h"
#include "stereo_layout_bits.h"
#include "video_crop.h"
#include "video_layer.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using vrplayer::ComputeEyeCrop;
using vrplayer::ComputeVideoCropUv;
using vrplayer::UnpackVideoCrop;
using vrplayer::VideoCropRect;
using vrplayer::VideoCropUv;
using vrplayer::VideoLayerLayout;

namespace {

// media_logic::crop::pack_crop.
uint64_t Pack(uint32_t left, uint32_t top, uint32_t right, uint32_t bottom) {
    return (uint64_t{left} << 48) | (uint64_t{top} << 32) | (uint64_t{right} << 16) | uint64_t{bottom};
}

bool Near(float a, float b) {
    return std::fabs(a - b) < 1e-6f;
}

void TestUnpackReadsTheBridgeWord() {
    const VideoCropRect crop = UnpackVideoCrop(Pack(8, 4, 1912, 1084), 1920, 1088);
    assert((crop == VideoCropRect{8, 4, 1912, 1084}));
    assert(crop.Width() == 1904 && crop.Height() == 1080);
}

void TestNoCropOrABadCropIsTheWholeBuffer() {
    const VideoCropRect full{0, 0, 1920, 1088};
    assert(UnpackVideoCrop(0, 1920, 1088) == full);
    assert(UnpackVideoCrop(Pack(0, 0, 1921, 1080), 1920, 1088) == full);
    assert(UnpackVideoCrop(Pack(100, 0, 50, 1080), 1920, 1088) == full);
}

// H.264 1080p: the decoder pads 1080 rows to 1088. Only the vertical axis is cut, and it gives up one texel on each
// side so bilinear 4:2:0 chroma never reaches row 1080.
void TestPaddedH264SamplesOnlyThePicture() {
    const VideoCropUv uv = ComputeVideoCropUv({0, 0, 1920, 1080}, 1920, 1088);
    assert(Near(uv.offsetU, 0.0f) && Near(uv.scaleU, 1.0f));
    assert(Near(uv.offsetV, 1.0f / 1088.0f));
    assert(Near(uv.offsetV + uv.scaleV, 1079.0f / 1088.0f));
}

// A buffer without padding (HEVC 2160p) must sample exactly as before the crop existed.
void TestUnpaddedBufferKeepsTheIdentity() {
    assert((ComputeVideoCropUv({0, 0, 3840, 2160}, 3840, 2160) == VideoCropUv{}));
    assert((ComputeVideoCropUv({0, 0, 0, 0}, 0, 0) == VideoCropUv{}));
}

// The screen takes the visible area's aspect, not the padded buffer's 1.765.
void TestAspectComesFromTheVisibleArea() {
    const VideoCropRect crop = UnpackVideoCrop(Pack(0, 0, 1920, 1080), 1920, 1088);
    const float aspect = vrplayer::CalculateContentAspectRatio(crop.Width(), crop.Height(), ScreenMode::Flat2D);
    assert(Near(aspect, 1920.0f / 1080.0f));
}

// Full OU 1080p per eye in a padded 1920x2176 buffer: the eyes split the 2160 visible rows, so the boundary stays at
// row 1080 instead of moving to the buffer's middle (row 1088).
void TestStereoSplitHappensInsideTheCrop() {
    const VideoCropUv frame = ComputeVideoCropUv({0, 0, 1920, 2160}, 1920, 2176);
    const auto top = ComputeEyeCrop(VideoLayerLayout::OverUnder, 0, false, frame);
    const auto bottom = ComputeEyeCrop(VideoLayerLayout::OverUnder, 1, false, frame);
    assert(Near(top.offsetV + top.scaleV, 1080.0f / 2176.0f));
    assert(Near(bottom.offsetV, 1080.0f / 2176.0f));
    assert(Near(bottom.offsetV + bottom.scaleV, 2159.0f / 2176.0f));
    assert(Near(top.offsetU, 0.0f) && Near(top.scaleU, 1.0f));
}

void TestStereoLayoutBitsRoundTrip() {
    for (int eye = 0; eye <= 1; eye++) {
        for (int swap = 0; swap <= 1; swap++) {
            for (int layout = 0; layout <= 2; layout++) {
                for (int cubemap = 0; cubemap <= 3; cubemap++) {
                    for (int projection = 0; projection <= 1; projection++) {
                        const int bits = EncodeStereoLayoutBits(eye, swap, layout, cubemap, projection);
                        assert(DecodeEyeIndex(bits) == eye);
                        assert(DecodeSwapEyes(bits) == swap);
                        assert(DecodeStereoLayout(bits) == layout);
                        assert(DecodeCubemapLayout(bits) == cubemap);
                        assert(DecodeProjectionType(bits) == projection);
                    }
                }
            }
        }
    }
}

} // namespace

int main() {
    TestUnpackReadsTheBridgeWord();
    TestNoCropOrABadCropIsTheWholeBuffer();
    TestPaddedH264SamplesOnlyThePicture();
    TestUnpaddedBufferKeepsTheIdentity();
    TestAspectComesFromTheVisibleArea();
    TestStereoSplitHappensInsideTheCrop();
    TestStereoLayoutBitsRoundTrip();
    std::printf("[PASS] test_video_crop\n");
    return 0;
}
