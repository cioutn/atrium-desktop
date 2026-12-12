#include "warp_harness.h"

#include "bar_edge.h"
#include "render/panel_glass_host.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace {

using atrium::GlassParams;
using atrium::GlassRenderer;
using atrium::Gpu;
using atrium::render_test::BgraImage;
using atrium::render_test::BgraPixel;
using atrium::render_test::MakeBgraTexture;
using atrium::render_test::MakeCheckerBgraTexture;
using atrium::render_test::MakeSolidBgraTexture;
using atrium::render_test::MakeStepEdgeBgraTexture;
using atrium::render_test::PollGlassReadback;
using atrium::render_test::ReadbackBgra;

constexpr int kDefaultW = 256;
constexpr int kDefaultH = 96;
constexpr int kFrameW = 512;
constexpr int kFrameH = 256;

GlassParams MakeDefaultParams()
{
    GlassParams p{};
    p.radius = 18.0f;
    p.edge = 12.0f;
    p.tintA = 1.0f;
    p.shadow = 0.4f;
    p.lightY = -1.0f;
    p.inset = 12.0f;
    return p;
}

BgraImage RenderOffscreen(const Gpu& gpu, GlassRenderer& glass, ID3D11Texture2D* frame, int x, int y, const GlassParams& params)
{
    glass.UpdateBackdrop(frame, x, y);
    EXPECT_TRUE(glass.Present(params, {}));
    return ReadbackBgra(gpu, glass.OffscreenTarget());
}

bool BorderAlphaZero(const BgraImage& img)
{
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            if ((x == 0 || x == img.width - 1 || y == 0 || y == img.height - 1) && img.At(x, y).a != 0)
                return false;
        }
    }
    return true;
}

int MaxAlpha(const BgraImage& img)
{
    int peak = 0;
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x)
            peak = std::max(peak, static_cast<int>(img.At(x, y).a));
    }
    return peak;
}

int GreenRange(const BgraImage& img, int x0, int y0, int x1, int y1)
{
    int lo = 255;
    int hi = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const int g = static_cast<int>(img.At(x, y).g);
            lo = std::min(lo, g);
            hi = std::max(hi, g);
        }
    }
    return hi - lo;
}

int MaxRedBlueDiff(const BgraImage& img, int x0, int y0, int x1, int y1)
{
    int maxDiff = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const BgraPixel p = img.At(x, y);
            maxDiff = std::max(maxDiff, std::abs(static_cast<int>(p.r) - static_cast<int>(p.b)));
        }
    }
    return maxDiff;
}

int MaxChannelSpread(const BgraImage& img)
{
    int maxSpread = 0;
    for (int y = 0; y < img.height; ++y) {
        for (int x = 0; x < img.width; ++x) {
            const BgraPixel p = img.At(x, y);
            const int lo = std::min({static_cast<int>(p.r), static_cast<int>(p.g), static_cast<int>(p.b)});
            const int hi = std::max({static_cast<int>(p.r), static_cast<int>(p.g), static_cast<int>(p.b)});
            maxSpread = std::max(maxSpread, hi - lo);
        }
    }
    return maxSpread;
}

int CountDifferingPixels(const BgraImage& a, const BgraImage& b, int x0, int y0, int x1, int y1, int threshold)
{
    int count = 0;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const BgraPixel pa = a.At(x, y);
            const BgraPixel pb = b.At(x, y);
            const int diff = std::max({std::abs(static_cast<int>(pa.r) - static_cast<int>(pb.r)), std::abs(static_cast<int>(pa.g) - static_cast<int>(pb.g)),
                                       std::abs(static_cast<int>(pa.b) - static_cast<int>(pb.b))});
            if (diff > threshold)
                ++count;
        }
    }
    return count;
}

winrt::com_ptr<ID3D11Texture2D> MakeSolidWithModifiedPixel(const Gpu& gpu, int width, int height, BgraPixel base, int px, int py, BgraPixel changed)
{
    std::vector<uint8_t> bgra(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i] = base.b;
        bgra[i + 1] = base.g;
        bgra[i + 2] = base.r;
        bgra[i + 3] = base.a;
    }
    const size_t idx = (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
    bgra[idx] = changed.b;
    bgra[idx + 1] = changed.g;
    bgra[idx + 2] = changed.r;
    bgra[idx + 3] = changed.a;
    return MakeBgraTexture(gpu, width, height, bgra);
}

uint16_t FloatToHalf(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if ((bits & 0x7FFFFFFFu) == 0)
        return static_cast<uint16_t>(sign);
    if (exp <= 0)
        return static_cast<uint16_t>(sign);
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7BFFu);
    mant >>= 13;
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | mant);
}

float SrgbByteToLinear(uint8_t value)
{
    const float s = static_cast<float>(value) / 255.0f;
    return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

winrt::com_ptr<ID3D11Texture2D> MakeSolidFp16Texture(const Gpu& gpu, int width, int height, float r, float g, float b, float a = 1.0f)
{
    const std::array<uint16_t, 4> px{FloatToHalf(r), FloatToHalf(g), FloatToHalf(b), FloatToHalf(a)};
    std::vector<uint16_t> rgba(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    for (size_t i = 0; i < rgba.size(); i += 4) {
        rgba[i] = px[0];
        rgba[i + 1] = px[1];
        rgba[i + 2] = px[2];
        rgba[i + 3] = px[3];
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(width);
    td.Height = static_cast<UINT>(height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = rgba.data();
    init.SysMemPitch = static_cast<UINT>(width * 8);
    winrt::com_ptr<ID3D11Texture2D> tex;
    winrt::check_hresult(gpu.device->CreateTexture2D(&td, &init, tex.put()));
    return tex;
}

TEST(GlassRenderTest, SolidBackdropOpaqueInteriorAndShadow)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto bg = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {40, 120, 200, 255});
    const GlassParams params = MakeDefaultParams();

    glass.UpdateBackdrop(bg.get(), 64, 64);
    EXPECT_TRUE(glass.Present(params, {}));
    EXPECT_TRUE(glass.HasPresented());

    const BgraImage img = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(img.AllPremultipliedValid());
    const BgraPixel center = img.At(128, 48);
    EXPECT_EQ(center.a, 255);
    EXPECT_EQ(center.b, 40);
    EXPECT_EQ(center.g, 120);
    EXPECT_EQ(center.r, 200);

    const BgraPixel margin = img.At(128, 87);
    EXPECT_EQ(margin.r, 0);
    EXPECT_EQ(margin.g, 0);
    EXPECT_EQ(margin.b, 0);
    EXPECT_GT(margin.a, 0);
    EXPECT_TRUE(BorderAlphaZero(img));
}

TEST(GlassRenderTest, RemoteTaskbarCompositesWithoutWaitingForWallpaper)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    atrium::Settings settings;
    settings.remoteVisible = true;
    settings.transparency = 0.75;
    settings.tint = 0xFF8000;
    settings.highlight = 0;
    const auto bar = atrium::ParamsFor(settings, 1.f, 12.f, atrium::MaterialSurface::Taskbar, true);
    const auto overlay = [](ID2D1DeviceContext2*) {};
    ASSERT_TRUE(glass.Present(bar, overlay));
    EXPECT_TRUE(glass.HasPresented());
    EXPECT_FALSE(glass.HasBackdrop());
    const auto image = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(image.AllPremultipliedValid());
    EXPECT_TRUE(BorderAlphaZero(image));
    const auto center = image.At(128, 48);
    EXPECT_NEAR(center.a, 64, 1);
    EXPECT_NEAR(center.r, 64, 1);
    EXPECT_NEAR(center.g, 32, 1);
    EXPECT_EQ(center.b, 0);
    ASSERT_TRUE(glass.Present(bar, overlay, false));
    EXPECT_FALSE(glass.LastPresentDrewGlass());
}

TEST(GlassRenderTest, OnlyAlphaFallbackIgnoresBackdrop)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto black = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {0, 0, 0, 255});
    const auto white = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {255, 255, 255, 255});
    atrium::Settings settings;
    settings.remoteVisible = true;
    auto bar = atrium::ParamsFor(settings, 1.f, 12.f, atrium::MaterialSurface::Taskbar, true);
    for (const float wave : {0.f, 5.f}) {
        bar.waveHeight = wave; // both PSBasic and PS
        const auto a = RenderOffscreen(gpu, glass, black.get(), 64, 64, bar);
        const auto b = RenderOffscreen(gpu, glass, white.get(), 64, 64, bar);
        EXPECT_TRUE(a.AllPremultipliedValid());
        EXPECT_TRUE(a.pixels == b.pixels);
        EXPECT_LT(a.At(128, 48).a, 255);
    }
    const auto popup = atrium::ParamsFor(settings, 1.f, 12.f, atrium::MaterialSurface::Start, true);
    const auto isolated = atrium::ParamsFor(settings, 1.f, 12.f, atrium::MaterialSurface::Taskbar);
    settings.remoteVisible = false;
    const auto normal = atrium::ParamsFor(settings, 1.f, 12.f, atrium::MaterialSurface::Taskbar);
    for (const auto& p : {popup, normal, isolated}) {
        const auto a = RenderOffscreen(gpu, glass, black.get(), 64, 64, p);
        const auto b = RenderOffscreen(gpu, glass, white.get(), 64, 64, p);
        EXPECT_EQ(a.At(128, 48).a, 255);
        EXPECT_LT(a.At(128, 48).g, b.At(128, 48).g);
    }
}

TEST(GlassRenderTest, FadeScalesPremultipliedOutput)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto bg = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {40, 120, 200, 255});

    GlassParams gone = MakeDefaultParams();
    gone.fade = 1.0f;
    const BgraImage fadedOut = RenderOffscreen(gpu, glass, bg.get(), 64, 64, gone);
    EXPECT_TRUE(fadedOut.AllPremultipliedValid());
    EXPECT_EQ(MaxAlpha(fadedOut), 0);

    GlassParams half = MakeDefaultParams();
    half.fade = 0.5f;
    const BgraImage halfFaded = RenderOffscreen(gpu, glass, bg.get(), 64, 64, half);
    EXPECT_TRUE(halfFaded.AllPremultipliedValid());
    const int centerA = static_cast<int>(halfFaded.At(128, 48).a);
    EXPECT_GE(centerA, 115);
    EXPECT_LE(centerA, 140);
}

TEST(GlassRenderTest, BlurMipsCollapseCheckerVariance)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto checker = MakeCheckerBgraTexture(gpu, kFrameW, kFrameH, 4, {0, 0, 0, 255}, {255, 255, 255, 255});

    GlassParams sharpParams = MakeDefaultParams();
    sharpParams.blurMix = 0.0f;
    const BgraImage sharp = RenderOffscreen(gpu, glass, checker.get(), 64, 64, sharpParams);
    const int sharpRange = GreenRange(sharp, 32, 24, 224, 72);
    EXPECT_GT(sharpRange, 200);

    GlassParams blurParams = sharpParams;
    blurParams.blurMix = 1.0f;
    blurParams.blurLod = 3.0f;
    const BgraImage blurred = RenderOffscreen(gpu, glass, checker.get(), 64, 64, blurParams);
    EXPECT_TRUE(blurred.AllPremultipliedValid());
    const int blurRange = GreenRange(blurred, 32, 24, 224, 72);
    EXPECT_LT(blurRange, 25);
    EXPECT_LT(blurRange * 8, sharpRange);
}

TEST(GlassRenderTest, RefractionAndDispersionSeparateChannels)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    // Place the vertical step edge at window x = 20 inside the left refracting rim [12, 26].
    const auto stepBg = MakeStepEdgeBgraTexture(gpu, kFrameW, kFrameH, 64 + 20, {0, 0, 0, 255}, {255, 255, 255, 255});

    GlassParams dispParams = MakeDefaultParams();
    dispParams.refract = 12.0f;
    dispParams.dispersion = 0.8f;
    dispParams.edge = 14.0f;
    const BgraImage dispersed = RenderOffscreen(gpu, glass, stepBg.get(), 64, 64, dispParams);
    EXPECT_TRUE(dispersed.AllPremultipliedValid());
    EXPECT_GT(MaxRedBlueDiff(dispersed, 12, 30, 28, 66), 10);

    GlassParams monoParams = dispParams;
    monoParams.dispersion = 0.0f;
    const BgraImage mono = RenderOffscreen(gpu, glass, stepBg.get(), 64, 64, monoParams);
    EXPECT_LE(MaxChannelSpread(mono), 1);
}

TEST(GlassRenderTest, TintMixAndDirectionalRimHighlight)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto darkBg = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {40, 40, 40, 255});

    GlassParams params = MakeDefaultParams();
    params.tintMix = 0.7f;
    params.tintR = 1.0f;
    params.tintG = 0.2f;
    params.tintB = 0.1f;
    params.tintA = 1.0f;
    params.highlight = 0.8f;
    params.lightX = 0.0f;
    params.lightY = -1.0f;

    const BgraImage img = RenderOffscreen(gpu, glass, darkBg.get(), 64, 64, params);
    EXPECT_TRUE(img.AllPremultipliedValid());
    const BgraPixel center = img.At(128, 48);
    EXPECT_GT(center.r, center.b);

    const double topRimLuma = img.RegionMeanLuma(60, 12, 196, 16);
    const double bottomRimLuma = img.RegionMeanLuma(60, 80, 196, 84);
    EXPECT_GT(topRimLuma, bottomRimLuma);
}

TEST(GlassRenderTest, MeltedPartsAndCapsulesAndWaves)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto bg = MakeSolidBgraTexture(gpu, kFrameW, kFrameW, {120, 160, 200, 255});

    GlassParams partsParams = MakeDefaultParams();
    partsParams.shadow = 0.0f;
    partsParams.shapeL = 48.0f;
    partsParams.shapeT = 24.0f;
    partsParams.shapeR = 208.0f;
    partsParams.shapeB = 72.0f;
    partsParams.partCount = 2.0f;
    partsParams.parts[0][0] = 48.0f;
    partsParams.parts[0][1] = 24.0f;
    partsParams.parts[0][2] = 124.0f;
    partsParams.parts[0][3] = 72.0f;
    partsParams.parts[1][0] = 132.0f;
    partsParams.parts[1][1] = 24.0f;
    partsParams.parts[1][2] = 208.0f;
    partsParams.parts[1][3] = 72.0f;
    for (int i = 0; i < 2; ++i)
        partsParams.partRadii[i][0] = partsParams.partRadii[i][1] = partsParams.partRadii[i][2] = partsParams.partRadii[i][3] = 12.0f;

    EXPECT_EQ(RenderOffscreen(gpu, glass, bg.get(), 64, 64, partsParams).At(128, 48).a, 0);
    partsParams.melt = 24.0f;
    const BgraImage melted = RenderOffscreen(gpu, glass, bg.get(), 64, 64, partsParams);
    EXPECT_TRUE(melted.AllPremultipliedValid());
    EXPECT_GT(melted.At(128, 48).a, 200);

    GlassParams tailParams = MakeDefaultParams();
    tailParams.shadow = 0.0f;
    tailParams.shapeL = 48.0f;
    tailParams.shapeT = 20.0f;
    tailParams.shapeR = 208.0f;
    tailParams.shapeB = 68.0f;
    tailParams.tailX = 128.0f;
    tailParams.tailHalfWidth = 10.0f;
    tailParams.tailHeight = 14.0f;
    tailParams.tailInset = 4.0f;
    const BgraImage tailed = RenderOffscreen(gpu, glass, bg.get(), 64, 64, tailParams);
    EXPECT_TRUE(tailed.AllPremultipliedValid());
    EXPECT_GT(tailed.At(128, 72).a, 200);

    GlassParams waveParams = MakeDefaultParams();
    waveParams.shadow = 0.0f;
    waveParams.shapeL = 48.0f;
    waveParams.shapeT = 24.0f;
    waveParams.shapeR = 208.0f;
    waveParams.shapeB = 72.0f;
    waveParams.waveX = 128.0f;
    waveParams.waveWidth = 40.0f;
    waveParams.waveHeight = 10.0f;
    const BgraImage waved = RenderOffscreen(gpu, glass, bg.get(), 64, 64, waveParams);
    EXPECT_TRUE(waved.AllPremultipliedValid());
    EXPECT_GT(waved.At(128, 18).a, 200);

    GlassParams rotParams = MakeDefaultParams();
    rotParams.shapeL = 78.0f;
    rotParams.shapeT = 30.0f;
    rotParams.shapeR = 178.0f;
    rotParams.shapeB = 66.0f;
    rotParams.rotate = 0.35f;
    const BgraImage rotated = RenderOffscreen(gpu, glass, bg.get(), 64, 64, rotParams);
    EXPECT_TRUE(rotated.AllPremultipliedValid());
    EXPECT_GT(rotated.At(128 - 35, 48 - 12).a, 200);
    EXPECT_GT(rotated.At(128 + 35, 48 + 12).a, 200);

    GlassRenderer leftGlass(GlassRenderer::Offscreen{}, gpu, kDefaultH, kDefaultW);
    GlassParams areaParams = MakeDefaultParams();
    areaParams.shapeL = 12.0f;
    areaParams.shapeT = 12.0f;
    areaParams.shapeR = 244.0f;
    areaParams.shapeB = 84.0f;
    areaParams.fromArea = atrium::EdgeFrame{atrium::BarEdge::Left, RECT{0, 0, kDefaultH, kDefaultW}}.FromAreaMatrix();
    const BgraImage leftEdge = RenderOffscreen(gpu, leftGlass, bg.get(), 64, 64, areaParams);
    EXPECT_TRUE(leftEdge.AllPremultipliedValid());
    EXPECT_EQ(leftEdge.At(48, 128).a, 255);
}

TEST(GlassRenderTest, PressRippleDisplacesRim)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto checker = MakeCheckerBgraTexture(gpu, kFrameW, kFrameH, 4, {0, 0, 0, 255}, {255, 255, 255, 255});

    GlassParams baseParams = MakeDefaultParams();
    baseParams.refract = 6.0f;
    baseParams.highlight = 0.4f;
    const BgraImage base = RenderOffscreen(gpu, glass, checker.get(), 64, 64, baseParams);

    GlassParams rippleParams = baseParams;
    rippleParams.rippleX = 128.0f;
    rippleParams.rippleY = 48.0f;
    rippleParams.rippleR = 20.0f;
    rippleParams.rippleA = 0.8f;
    const BgraImage rippled = RenderOffscreen(gpu, glass, checker.get(), 64, 64, rippleParams);
    EXPECT_TRUE(rippled.AllPremultipliedValid());
    EXPECT_GT(CountDifferingPixels(base, rippled, 100, 20, 156, 76, 15), 20);
}

TEST(GlassRenderTest, ExtendBackdropEdgesAndAlignedGrid)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const auto blueFrame = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {255, 0, 0, 255});

    GlassParams params = MakeDefaultParams();
    params.blurMix = 1.0f;
    params.blurLod = 3.0f;
    params.refract = 12.0f;
    params.edge = 14.0f;

    const BgraImage topLeft = RenderOffscreen(gpu, glass, blueFrame.get(), -10, -10, params);
    EXPECT_TRUE(topLeft.AllPremultipliedValid());
    const BgraPixel tlPx = topLeft.At(20, 20);
    EXPECT_GE(tlPx.b, 250);
    EXPECT_EQ(tlPx.a, 255);

    const BgraImage bottomRight = RenderOffscreen(gpu, glass, blueFrame.get(), kFrameW - kDefaultW + 10, kFrameH - kDefaultH + 10, params);
    EXPECT_TRUE(bottomRight.AllPremultipliedValid());
    const BgraPixel brPx = bottomRight.At(230, 70);
    EXPECT_GE(brPx.b, 250);
    EXPECT_EQ(brPx.a, 255);

    GlassRenderer aligned(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH, true, true);
    RenderOffscreen(gpu, aligned, blueFrame.get(), 3, 5, params);
    const BgraImage alignedImg = RenderOffscreen(gpu, aligned, blueFrame.get(), 3, 5, params);
    EXPECT_TRUE(alignedImg.AllPremultipliedValid());
    const auto rb = PollGlassReadback(gpu, aligned);
    if (!rb) {
        ADD_FAILURE() << "expected readback";
        return;
    }
    EXPECT_EQ(rb->origin.x, 67);
    EXPECT_EQ(rb->origin.y, 69);
}

TEST(GlassRenderTest, CompareShaderDetectsIdenticalAndChangedBackdrop)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const BgraPixel color{40, 120, 200, 255};
    const auto frameA = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, color);
    const auto frameB = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, color);
    const auto frameChanged = MakeSolidWithModifiedPixel(gpu, kFrameW, kFrameH, color, 64 + kDefaultW / 2, 64 + kDefaultH / 2, {0, 0, 0, 255});
    const GlassParams params = MakeDefaultParams();
    const float expectedLuma = (0.0722f * 40.0f + 0.7152f * 120.0f + 0.2126f * 200.0f) / 255.0f;

    RenderOffscreen(gpu, glass, frameA.get(), 64, 64, params);
    RenderOffscreen(gpu, glass, frameA.get(), 64, 64, params);
    const auto initialRb = PollGlassReadback(gpu, glass);
    EXPECT_TRUE(initialRb.has_value());

    RenderOffscreen(gpu, glass, frameB.get(), 64, 64, params);
    const auto sameRb = PollGlassReadback(gpu, glass);
    if (!sameRb) {
        ADD_FAILURE() << "expected sameRb readback";
        return;
    }
    EXPECT_FALSE(sameRb->changed);
    EXPECT_NEAR(sameRb->RegionLuma(64.0f, 64.0f, 320.0f, 160.0f), expectedLuma, 0.03f);

    RenderOffscreen(gpu, glass, frameChanged.get(), 64, 64, params);
    const auto changedRb = PollGlassReadback(gpu, glass);
    if (!changedRb) {
        ADD_FAILURE() << "expected changedRb readback";
        return;
    }
    EXPECT_TRUE(changedRb->changed);
}

TEST(GlassRenderTest, CompareRingBufferCoalescesBurst)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    const GlassParams params = MakeDefaultParams();

    const auto prime = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {10, 10, 10, 255});
    glass.UpdateBackdrop(prime.get(), 64, 64);
    EXPECT_TRUE(glass.Present(params, {}));

    constexpr std::array<uint8_t, 5> kLevels = {30, 80, 130, 180, 235};
    for (const uint8_t level : kLevels) {
        const auto tex = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {level, level, level, 255});
        glass.UpdateBackdrop(tex.get(), 64, 64);
        EXPECT_TRUE(glass.Present(params, {}));
    }

    std::optional<atrium::Readback> latest;
    for (int i = 0; i < 4; ++i) {
        if (const auto rb = PollGlassReadback(gpu, glass))
            latest = *rb;
        if (!glass.ReadbackPending())
            break;
    }

    if (!latest) {
        ADD_FAILURE() << "expected latest readback";
        return;
    }
    EXPECT_FALSE(glass.ReadbackPending());
    EXPECT_NEAR(latest->RegionLuma(64.0f, 64.0f, 320.0f, 160.0f), 235.0f / 255.0f, 0.03f);
    EXPECT_TRUE(ReadbackBgra(gpu, glass.OffscreenTarget()).AllPremultipliedValid());
}

TEST(GlassRenderTest, GlassCacheMidLayerAndD2dOverlay)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH, true);
    const auto bg = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {180, 20, 20, 255});
    const GlassParams params = MakeDefaultParams();
    glass.UpdateBackdrop(bg.get(), 64, 64);

    auto midLayer = [&](ID3D11RenderTargetView* rtv, int, int) {
        const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        gpu.context->ClearRenderTargetView(rtv, green);
        return true;
    };
    auto overlay = [](ID2D1DeviceContext2* d2d) {
        winrt::com_ptr<ID2D1SolidColorBrush> brush;
        winrt::check_hresult(d2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f), brush.put()));
        d2d->FillRectangle(D2D1::RectF(80.0f, 24.0f, 176.0f, 72.0f), brush.get());
    };

    EXPECT_TRUE(glass.Present(params, overlay, true, midLayer));
    EXPECT_TRUE(glass.LastPresentDrewGlass());

    EXPECT_TRUE(glass.Present(params, overlay, false, midLayer));
    EXPECT_FALSE(glass.LastPresentDrewGlass());

    const BgraImage img = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(img.AllPremultipliedValid());

    const BgraPixel greenPx = img.At(40, 48);
    EXPECT_EQ(greenPx.r, 0);
    EXPECT_EQ(greenPx.g, 255);
    EXPECT_EQ(greenPx.b, 0);
    EXPECT_EQ(greenPx.a, 255);

    const BgraPixel redPx = img.At(128, 48);
    EXPECT_EQ(redPx.r, 255);
    EXPECT_EQ(redPx.g, 0);
    EXPECT_EQ(redPx.b, 0);
    EXPECT_EQ(redPx.a, 255);
}

TEST(GlassRenderTest, ResizeEdgeDimensionsAndReadyPop)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    EXPECT_TRUE(glass.Ready());
    glass.Pop(true, 128.0f, 48.0f);
    glass.Pop(false, 128.0f, 48.0f);
    glass.SetOffset(POINT{10, 20});
    glass.Commit();

    const auto bg = MakeSolidBgraTexture(gpu, 1024, 1024, {80, 140, 200, 255});
    const GlassParams params = MakeDefaultParams();
    constexpr std::array<std::pair<int, int>, 4> kSizes = {{{1, 1}, {64, 64}, {512, 80}, {80, 512}}};

    for (const auto [w, h] : kSizes) {
        glass.Resize(w, h);
        EXPECT_EQ(glass.Width(), w);
        EXPECT_EQ(glass.Height(), h);
        D3D11_TEXTURE2D_DESC td{};
        glass.OffscreenTarget()->GetDesc(&td);
        EXPECT_EQ(td.Width, static_cast<UINT>(w));
        EXPECT_EQ(td.Height, static_cast<UINT>(h));
        EXPECT_TRUE(RenderOffscreen(gpu, glass, bg.get(), 64, 64, params).AllPremultipliedValid());
    }
}

TEST(GlassRenderTest, HdrFp16BackdropNormalizesSdrWhiteWithoutOverexposure)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH);
    // SDR (r=200, g=120, b=40) composited into scRGB at 240 nits (sdrWhiteScale = 3.0).
    constexpr float kWhiteScale = 3.0f;
    const auto fp16Bg = MakeSolidFp16Texture(gpu, kFrameW, kFrameH, SrgbByteToLinear(200) * kWhiteScale, SrgbByteToLinear(120) * kWhiteScale,
                                             SrgbByteToLinear(40) * kWhiteScale);
    const GlassParams params = MakeDefaultParams();

    glass.UpdateBackdrop(fp16Bg.get(), 64, 64, kWhiteScale);
    EXPECT_TRUE(glass.Present(params, {}));
    const BgraImage normalizedImg = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(normalizedImg.AllPremultipliedValid());
    const BgraPixel normalizedCenter = normalizedImg.At(128, 48);
    EXPECT_EQ(normalizedCenter.a, 255);
    EXPECT_NEAR(normalizedCenter.r, 200, 1);
    EXPECT_NEAR(normalizedCenter.g, 120, 1);
    EXPECT_NEAR(normalizedCenter.b, 40, 1);

    // Second UpdateBackdrop after Present queues CompareCS readback for luminance verification.
    glass.UpdateBackdrop(fp16Bg.get(), 64, 64, kWhiteScale);
    const std::optional<atrium::Readback> rb = PollGlassReadback(gpu, glass);
    if (!rb) {
        ADD_FAILURE() << "expected HDR readback";
        return;
    }
    const float regionLuma = rb->RegionLuma(static_cast<float>(GlassRenderer::kPad), static_cast<float>(GlassRenderer::kPad),
                                            static_cast<float>(GlassRenderer::kPad + kDefaultW), static_cast<float>(GlassRenderer::kPad + kDefaultH));
    EXPECT_GT(regionLuma, 0.46f);
    EXPECT_LT(regionLuma, 0.56f);

    // Without white-level normalization (scale = 1.0), the exact same HDR scRGB texture clips far brighter
    // (peak-preserving rolloff lifts green linear 0.188*3=0.563/1.733 -> sRGB ~163 instead of 120).
    glass.UpdateBackdrop(fp16Bg.get(), 64, 64, 1.0f);
    EXPECT_TRUE(glass.Present(params, {}));
    const BgraImage unscaledImg = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_GT(unscaledImg.At(128, 48).g, 155);
    EXPECT_LT(normalizedCenter.g, unscaledImg.At(128, 48).g - 35);
}

TEST(GlassRenderTest, HdrFp16BackdropRollsOffPeakHighlightsAndClampsEdges)
{
    const Gpu gpu = Gpu::ForWarp();
    GlassRenderer glass(GlassRenderer::Offscreen{}, gpu, kDefaultW, kDefaultH, false, true);
    const GlassParams params = MakeDefaultParams();

    // True HDR highlight > sdrWhiteScale (peak = 4.0 after normalization) rolls off while preserving warm hue.
    const auto peakBg = MakeSolidFp16Texture(gpu, kFrameW, kFrameH, 12.0f, 6.0f, 1.5f);
    glass.UpdateBackdrop(peakBg.get(), 64, 64, 3.0f);
    EXPECT_TRUE(glass.Present(params, {}));
    const BgraImage peakImg = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(peakImg.AllPremultipliedValid());
    const BgraPixel peakCenter = peakImg.At(128, 48);
    EXPECT_EQ(peakCenter.a, 255);
    EXPECT_GE(peakCenter.r, 250);
    EXPECT_GT(peakCenter.r, peakCenter.g);
    EXPECT_GT(peakCenter.g, peakCenter.b);
    EXPECT_LT(peakCenter.g, 235);

    // Out-of-gamut negative scRGB values clamp cleanly without NaNs or wraparound.
    const auto wideNegBg = MakeSolidFp16Texture(gpu, kFrameW, kFrameH, -0.2f, 0.5f, 1.0f);
    glass.UpdateBackdrop(wideNegBg.get(), 64, 64, 1.0f);
    EXPECT_TRUE(glass.Present(params, {}));
    const BgraImage wideImg = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_TRUE(wideImg.AllPremultipliedValid());
    const BgraPixel wideCenter = wideImg.At(128, 48);
    EXPECT_EQ(wideCenter.r, 0);
    EXPECT_GT(wideCenter.g, 170);
    EXPECT_GE(wideCenter.b, 253);

    // Off-monitor ROI coordinates clamp safely on FP16 textures, and switching back to SDR BGRA stays coherent.
    const auto sdrScaledFp16 =
        MakeSolidFp16Texture(gpu, kFrameW, kFrameH, SrgbByteToLinear(180) * 2.0f, SrgbByteToLinear(100) * 2.0f, SrgbByteToLinear(50) * 2.0f);
    for (const POINT origin : {POINT{-20, -20}, POINT{kFrameW - 100, kFrameH - 40}, POINT{-400, -400}}) {
        glass.UpdateBackdrop(sdrScaledFp16.get(), origin.x, origin.y, 2.0f);
        EXPECT_TRUE(glass.Present(params, {}));
        const BgraImage edgeImg = ReadbackBgra(gpu, glass.OffscreenTarget());
        EXPECT_TRUE(edgeImg.AllPremultipliedValid());
        EXPECT_NEAR(edgeImg.At(128, 48).r, 180, 1);
        EXPECT_NEAR(edgeImg.At(128, 48).g, 100, 1);
        EXPECT_NEAR(edgeImg.At(128, 48).b, 50, 1);
    }

    const auto sdrBg = MakeSolidBgraTexture(gpu, kFrameW, kFrameH, {40, 120, 200, 255});
    glass.UpdateBackdrop(sdrBg.get(), 64, 64);
    const std::optional<atrium::Readback> rb = PollGlassReadback(gpu, glass);
    if (!rb) {
        ADD_FAILURE() << "expected SDR transition readback";
        return;
    }
    EXPECT_TRUE(rb->changed);
    EXPECT_TRUE(glass.Present(params, {}));
    const BgraImage sdrImg = ReadbackBgra(gpu, glass.OffscreenTarget());
    EXPECT_EQ(sdrImg.At(128, 48).r, 200);
    EXPECT_EQ(sdrImg.At(128, 48).g, 120);
    EXPECT_EQ(sdrImg.At(128, 48).b, 40);
}

} // namespace
