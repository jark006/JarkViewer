#include <atomic>
#include "GpuCanvasRenderer.h"

#include "GpuVideoFrame.h"
#include "HdrImage.h"
#include "jarkUtils.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>

#pragma comment(lib, "d3dcompiler.lib")

namespace jark {
namespace {

using Microsoft::WRL::ComPtr;

// 像素中心坐标与 imageGeometry 的整数原点一致，100% 时精确读原像素。
constexpr char kShader[] = R"hlsl(
cbuffer Canvas : register(b0) {
    float4 imageRect;
    float4 sourceRegion;
    float4 sampling; // source width/height, rotation, filter (0 point, 1 mip-linear, 2 Lanczos2)
    float4 background;
    float4 gridDark;
    float4 gridLight;
    float4 options; // mip level, border, inverse rotation cos/sin
};
cbuffer HdrParams : register(b1) {
    float4 gainMapMin;     // xyz = gainMapMin (log2), w = hdrMode (0=SDR, 1=GainMap, 2=LinearFloat, 3=PQ)
    float4 gainMapMax;     // xyz = gainMapMax (log2), w = weight (W)
    float4 gainMapGamma;   // xyz = 1/gamma, w = sdrWhiteScale (sdrWhiteNits / 80)
    float4 offsetSdr;      // xyz = offsetSdr, w = outputScRgb (0/1)
    float4 offsetHdr;      // xyz = offsetHdr, w = gainMapSingleChannel (0/1)
    float4 colorMatrix0;   // xyz = row 0 of baseLinear -> Rec.709 linear, w = displayHeadroom
    float4 colorMatrix1;   // xyz = row 1
    float4 colorMatrix2;   // xyz = row 2
};
Texture2D image : register(t0);
Texture2D gainMapTex : register(t1);
SamplerState pointSampler : register(s0);
SamplerState linearSampler : register(s1);
float3 srgbToLinear(float3 c) {
    c = max(c, 0.0);
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float sinc(float x) {
    x = abs(x);
    return x < 0.0001 ? 1 : sin(3.14159265359 * x) / (3.14159265359 * x);
}
float lanczos(float x) { return abs(x) < 2 ? sinc(x) * sinc(x / 2) : 0; }
float4 filtered(float2 uv) {
    if (sampling.w < 0.5)
        return image.SampleLevel(pointSampler, uv, 0);
    if (sampling.w < 1.5)
        return image.SampleLevel(linearSampler, uv, options.x);
    float2 p = uv * sampling.xy - 0.5;
    float2 base = floor(p);
    float4 value = 0;
    float weights = 0;
    [unroll] for (int y = -1; y <= 2; ++y) {
        [unroll] for (int x = -1; x <= 2; ++x) {
            float2 at = base + float2(x, y);
            float weight = lanczos(p.x - at.x) * lanczos(p.y - at.y);
            value += image.SampleLevel(pointSampler, (at + 0.5) / sampling.xy, 0) * weight;
            weights += weight;
        }
    }
    // 预乘分量不能大于 alpha，Lanczos 的负瓣须夹取，避免透明边缘出亮/暗光环。
    // LinearFloat 模式下高光可超过 1.0，不进行 saturate 上限裁切。
    value /= max(weights, 0.00001);
    if (gainMapMin.w < 1.5) {
        value = saturate(value);
        value.rgb = min(value.rgb, value.a);
    } else {
        if (gainMapMin.w > 2.5)
            value.rgb = max(value.rgb, 0.0);
        value.a = saturate(value.a);
    }
    return value;
}
float4 ps(float4 position : SV_Position) : SV_Target {
    float2 canvasPosition = position.xy;
    // 只在动画阶段改变采样坐标；最终0角偏移保持原来的逐像素精确坐标计算。
    if (abs(options.w) > 0.00001 || options.z < 0.99999) {
        float2 center = imageRect.xy + imageRect.zw * 0.5;
        float2 offset = canvasPosition - center;
        canvasPosition = center + float2(options.z * offset.x - options.w * offset.y,
            options.w * offset.x + options.z * offset.y);
    }
    float2 q = (canvasPosition - imageRect.xy) / max(imageRect.zw, float2(1.0, 1.0));
    if (!all(q >= 0 && q < 1)) {
        float2 b = canvasPosition - imageRect.xy;
        float4 bg = background;
        if (options.y > 0.5 && all(b >= -1) && all(b < imageRect.zw + 1))
            bg = float4(0.5019608, 0.5019608, 0.5019608, 1);
        if (offsetSdr.w > 0.5)
            return float4(srgbToLinear(bg.rgb) * gainMapGamma.w, 1);
        return bg;
    }
    // 保存整幅归一化坐标：当 imageTex 为裁剪子区域（sourceRegion != (0,0,1,1)）时，
    // 全图尺寸的 gainMapTex 必须按整幅坐标采样而非子区域局部 uv。
    float2 fullQ = q;
    q = (q - sourceRegion.xy) / max(sourceRegion.zw, float2(1e-6, 1e-6));
    if (!all(q >= 0 && q <= 1)) {
        if (offsetSdr.w > 0.5)
            return float4(srgbToLinear(background.rgb) * gainMapGamma.w, 1);
        return background;
    }
    float2 uv = q;
    float2 gainUv = fullQ;
    if (sampling.z > 2.5) { uv = float2(q.y, 1 - q.x); gainUv = float2(fullQ.y, 1 - fullQ.x); }
    else if (sampling.z > 1.5) { uv = 1 - q; gainUv = 1 - fullQ; }
    else if (sampling.z > 0.5) { uv = float2(1 - q.y, q.x); gainUv = float2(1 - fullQ.y, fullQ.x); }
    float4 color = filtered(uv);
    float4 grid = (((uint(position.x) / 16 + uint(position.y) / 16) & 1) != 0) ? gridDark : gridLight;
    if (offsetSdr.w < 0.5)
        return float4(color.rgb + grid.rgb * (1 - color.a), 1);
    float3 gridLin = srgbToLinear(grid.rgb) * gainMapGamma.w;
    if (gainMapMin.w > 1.5) {
        float3 linRgb = float3(dot(colorMatrix0.xyz, color.rgb), dot(colorMatrix1.xyz, color.rgb),
            dot(colorMatrix2.xyz, color.rgb));
        // PQ 已按绝对亮度产生 scRGB，只有相对线性源需要乘 SDR 白点。
        float scale = gainMapMin.w > 2.5 ? 1.0 : gainMapGamma.w;
        return float4(linRgb * scale + gridLin * (1 - color.a), 1);
    }
    if (gainMapMin.w > 0.5) {
        float3 baseSrgb = color.a > 0.0001 ? saturate(color.rgb / color.a) : float3(0, 0, 0);
        float3 baseLin = srgbToLinear(baseSrgb);
        float3 gSample = gainMapTex.SampleLevel(linearSampler, gainUv, 0).rgb;
        if (offsetHdr.w > 0.5)
            gSample = gSample.rrr;
        float3 gPow = pow(saturate(gSample), gainMapGamma.rgb);
        float3 logBoost = lerp(gainMapMin.rgb, gainMapMax.rgb, gPow);
        float3 hdrBaseLin = (baseLin + offsetSdr.rgb) * exp2(logBoost * gainMapMax.w) - offsetHdr.rgb;
        float3 hdrRec709 = float3(
            dot(colorMatrix0.xyz, hdrBaseLin),
            dot(colorMatrix1.xyz, hdrBaseLin),
            dot(colorMatrix2.xyz, hdrBaseLin));
        return float4(hdrRec709 * gainMapGamma.w * color.a + gridLin * (1 - color.a), 1);
    }
    float3 sdrRgb = color.a > 0.0001 ? saturate(color.rgb / color.a) : float3(0, 0, 0);
    return float4(srgbToLinear(sdrRgb) * gainMapGamma.w * color.a + gridLin * (1 - color.a), 1);
}
)hlsl";

// HDR 模式下把离屏 SDR ImGui 浮层转线性 scRGB 并按 SDR 白点亮度叠加到主后缓冲。
constexpr char kOverlayCompositeShader[] = R"hlsl(
cbuffer OverlayParams : register(b0) {
    float4 params; // x = sdrWhiteScale
};
Texture2D overlayTex : register(t0);
float3 srgbToLinear(float3 c) {
    c = max(c, 0.0);
    return (c <= 0.04045) ? (c / 12.92) : pow((c + 0.055) / 1.055, 2.4);
}
float4 ps(float4 position : SV_Position) : SV_Target {
    float4 ui = overlayTex.Load(int3(int2(position.xy), 0));
    if (ui.a <= 0.0001)
        discard;
    float3 srgb = saturate(ui.rgb / ui.a);
    float3 scrgb = srgbToLinear(srgb) * params.x;
    return float4(scrgb, ui.a);
}
)hlsl";

// 两张 GPU 画布快照按屏幕坐标滑动；不下采样或回读 CPU，五次线性采样保留轻量运动模糊。
constexpr char kTransitionShader[] = R"hlsl(
cbuffer Canvas : register(b0) {
    float4 frame; // width, height, eased progress, direction
    float4 effect; // vertical, blur radius in pixels, unused, unused
};
Texture2D previousImage : register(t0);
Texture2D nextImage : register(t1);
SamplerState linearSampler : register(s0);
float4 slideSample(float2 uv) {
    float2 axis = effect.x > 0.5 ? float2(0, 1) : float2(1, 0);
    uv = saturate(uv);
    float2 oldUV = uv + axis * frame.w * frame.z;
    if (all(oldUV >= 0) && all(oldUV < 1))
        return previousImage.SampleLevel(linearSampler, oldUV, 0);
    float2 newUV = uv - axis * frame.w * (1 - frame.z);
    return nextImage.SampleLevel(linearSampler, newUV, 0);
}
float4 ps(float4 position : SV_Position) : SV_Target {
    float2 uv = position.xy / frame.xy;
    float2 step = effect.x > 0.5 ? float2(0, effect.y / frame.y) : float2(effect.y / frame.x, 0);
    float4 result = 0;
    [unroll] for (int i = -2; i <= 2; ++i)
        result += slideSample(uv + step * (i * 0.5));
    return result / 5;
}
)hlsl";

struct Constants {
    std::array<float, 4> imageRect{};
    std::array<float, 4> sourceRegion{};
    std::array<float, 4> sampling{};
    std::array<float, 4> background{};
    std::array<float, 4> gridDark{};
    std::array<float, 4> gridLight{};
    std::array<float, 4> options{};
};

struct HdrConstants {
    std::array<float, 4> gainMapMin{};
    std::array<float, 4> gainMapMax{};
    std::array<float, 4> gainMapGamma{};
    std::array<float, 4> offsetSdr{};
    std::array<float, 4> offsetHdr{};
    std::array<float, 4> colorMatrix0{};
    std::array<float, 4> colorMatrix1{};
    std::array<float, 4> colorMatrix2{};
};

struct OverlayConstants {
    std::array<float, 4> params{};
};

uint16_t floatToHalf(float value) noexcept {
    return DirectX::PackedVector::XMConvertFloatToHalf(
        std::isfinite(value) ? std::clamp(value, -65504.0f, 65504.0f) : 0.0f);
}

std::array<float, 4> colorVector(uint32_t color) {
    return { ((color >> 16) & 255) / 255.0f, ((color >> 8) & 255) / 255.0f,
        (color & 255) / 255.0f, 1.0f };
}

// 全不透明 BGRA 复用原图；透明图按行并行预乘，不修改调用方像素。
cv::Mat premultipliedBgra(const cv::Mat& source) {
    std::atomic<bool> opaque{ true };
    cv::parallel_for_(cv::Range(0, source.rows), [&](const cv::Range& rows) {
        for (int y = rows.start; y < rows.end && opaque.load(std::memory_order_relaxed); ++y) {
            const auto* pixels = source.ptr<cv::Vec4b>(y);
            for (int x = 0; x < source.cols; ++x) {
                if (pixels[x][3] != 255) {
                    opaque.store(false, std::memory_order_relaxed);
                    return;
                }
            }
        }
    });
    if (opaque.load(std::memory_order_relaxed))
        return source;
    cv::Mat bgra = source.clone();
    cv::parallel_for_(cv::Range(0, bgra.rows), [&](const cv::Range& rows) {
        for (int y = rows.start; y < rows.end; ++y) {
            auto* pixels = bgra.ptr<cv::Vec4b>(y);
            for (int x = 0; x < bgra.cols; ++x)
                for (int channel = 0; channel < 3; ++channel)
                    pixels[x][channel] = static_cast<uchar>((pixels[x][channel] * pixels[x][3] + 127) / 255);
        }
    });
    return bgra;
}

} // namespace

struct GpuCanvasRenderer::Impl {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11PixelShader> transitionShader;
    ComPtr<ID3D11PixelShader> overlayShader;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Buffer> hdrConstants;
    ComPtr<ID3D11Buffer> overlayConstants;
    ComPtr<ID3D11SamplerState> pointSampler;
    ComPtr<ID3D11SamplerState> linearSampler;
    ComPtr<ID3D11RasterizerState> rasterizer;
    ComPtr<ID3D11BlendState> blend;
    ComPtr<ID3D11BlendState> overlayBlend;
    ComPtr<ID3D11DepthStencilState> depth;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> imageView;
    ComPtr<ID3D11Texture2D> gainMapTexture;
    ComPtr<ID3D11ShaderResourceView> gainMapView;
    DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT gainMapFormat = DXGI_FORMAT_UNKNOWN;
    int gainMapWidth = 0, gainMapHeight = 0;
    HdrDisplayParams hdrDisplay;
    int hdrMode = 0; // 对应 HdrKind
    GainMapMetadata hdrMeta;
    std::array<float, 9> baseToRec709{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    bool gainMapSingleChannel = true;
    cv::Mat retainedGainMap;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> videoEnumerator;
    ComPtr<ID3D11VideoProcessor> videoProcessor;
    ComPtr<ID3D11VideoProcessorOutputView> videoOutput;
    cv::Mat retainedSource;
    uint64_t sourceToken = 0;
    uint64_t imageUploads = 0;
    ViewState view;
    GpuVideoFrame retainedVideo;
    int width = 0, height = 0;
    int videoRotation = 0;
    bool video = false;
    bool mipReady = false;
    bool videoLogged = false;
    bool dirty = true;
    ComPtr<ID3D11Texture2D> previousSnapshot, nextSnapshot;
    ComPtr<ID3D11ShaderResourceView> previousSnapshotView, nextSnapshotView;
    ComPtr<ID3D11RenderTargetView> nextSnapshotTarget;
    cv::Size transitionSize;
    std::chrono::steady_clock::time_point transitionStart{};
    int transitionDirection = 1;
    bool transitionVertical = false;
    bool transitionNewReady = false;
    bool rotationActive = false;
    float rotationFrom = 0.0f;
    cv::Point2d rotationFromCenter;
    std::chrono::steady_clock::time_point rotationStart{};

    float rotationRemaining() const {
        const float time = static_cast<float>(std::clamp(std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - rotationStart).count() / 180.0, 0.0, 1.0));
        return (1.0f - time) * (1.0f - time) * (1.0f - time);
    }

    bool createSnapshot(cv::Size size, ComPtr<ID3D11Texture2D>& image,
        ComPtr<ID3D11ShaderResourceView>& view, ComPtr<ID3D11RenderTargetView>& target) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = size.width;
        description.Height = size.height;
        description.MipLevels = description.ArraySize = 1;
        description.Format = hdrDisplay.outputScRgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        return SUCCEEDED(device->CreateTexture2D(&description, nullptr, &image)) &&
            SUCCEEDED(device->CreateShaderResourceView(image.Get(), nullptr, &view)) &&
            SUCCEEDED(device->CreateRenderTargetView(image.Get(), nullptr, &target));
    }

    bool prepareImage(int newWidth, int newHeight, DXGI_FORMAT format,
        ComPtr<ID3D11Texture2D>& outTexture, ComPtr<ID3D11ShaderResourceView>& outView, bool& reused) const {
        // 超出设备纹理限制交给可视块 CPU 兜底，不删减源图或破坏巨大扫描件支持。
        const int limit = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? 16384 : 8192;
        if (newWidth <= 0 || newHeight <= 0 || newWidth > limit || newHeight > limit)
            return false;
        if (texture && width == newWidth && height == newHeight && textureFormat == format) {
            outTexture = texture;
            outView = imageView;
            reused = true;
            return true;
        }
        reused = false;
        D3D11_TEXTURE2D_DESC description{};
        description.Width = newWidth;
        description.Height = newHeight;
        description.MipLevels = 0;
        description.ArraySize = 1;
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        description.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        return SUCCEEDED(device->CreateTexture2D(&description, nullptr, &outTexture)) &&
            SUCCEEDED(device->CreateShaderResourceView(outTexture.Get(), nullptr, &outView));
    }

    bool prepareGainMap(int newWidth, int newHeight, DXGI_FORMAT format,
        ComPtr<ID3D11Texture2D>& outTexture, ComPtr<ID3D11ShaderResourceView>& outView) const {
        const int limit = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? 16384 : 8192;
        if (newWidth <= 0 || newHeight <= 0 || newWidth > limit || newHeight > limit)
            return false;
        if (gainMapTexture && gainMapWidth == newWidth && gainMapHeight == newHeight && gainMapFormat == format) {
            outTexture = gainMapTexture;
            outView = gainMapView;
            return true;
        }
        D3D11_TEXTURE2D_DESC description{};
        description.Width = newWidth;
        description.Height = newHeight;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        return SUCCEEDED(device->CreateTexture2D(&description, nullptr, &outTexture)) &&
            SUCCEEDED(device->CreateShaderResourceView(outTexture.Get(), nullptr, &outView));
    }

    bool allocateImage(int newWidth, int newHeight, DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM) {
        ComPtr<ID3D11Texture2D> nextTexture;
        ComPtr<ID3D11ShaderResourceView> nextView;
        bool reused = false;
        if (!prepareImage(newWidth, newHeight, format, nextTexture, nextView, reused))
            return false;
        if (!reused) {
            texture = std::move(nextTexture);
            imageView = std::move(nextView);
            videoOutput.Reset();
            width = newWidth;
            height = newHeight;
            textureFormat = format;
            mipReady = false;
        }
        return true;
    }
};

GpuCanvasRenderer::GpuCanvasRenderer() : impl_(std::make_unique<Impl>()) {}
GpuCanvasRenderer::~GpuCanvasRenderer() = default;

bool GpuCanvasRenderer::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context || device->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_0)
        return false;
    auto& state = *impl_;
    state.device = device;
    state.context = context;
    ComPtr<ID3DBlob> vertexCode, pixelCode, errors;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    HRESULT result = D3DCompile(kShader, sizeof(kShader), nullptr, nullptr, nullptr, "vs", "vs_4_0", flags, 0, &vertexCode, &errors);
    if (SUCCEEDED(result))
        result = D3DCompile(kShader, sizeof(kShader), nullptr, nullptr, nullptr, "ps", "ps_4_0", flags, 0, &pixelCode, &errors);
    if (FAILED(result)) {
        JARK_LOG("GPU 画布着色器失败：{}", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "unknown");
        return false;
    }
    if (FAILED(device->CreateVertexShader(vertexCode->GetBufferPointer(), vertexCode->GetBufferSize(), nullptr, &state.vertexShader)) ||
        FAILED(device->CreatePixelShader(pixelCode->GetBufferPointer(), pixelCode->GetBufferSize(), nullptr, &state.pixelShader)))
        return false;
    ComPtr<ID3DBlob> transitionCode;
    if (SUCCEEDED(D3DCompile(kTransitionShader, sizeof(kTransitionShader), nullptr, nullptr, nullptr,
        "ps", "ps_4_0", flags, 0, &transitionCode, &errors)))
        device->CreatePixelShader(transitionCode->GetBufferPointer(), transitionCode->GetBufferSize(), nullptr, &state.transitionShader);
    ComPtr<ID3DBlob> overlayCode;
    if (SUCCEEDED(D3DCompile(kOverlayCompositeShader, sizeof(kOverlayCompositeShader), nullptr, nullptr, nullptr,
        "ps", "ps_4_0", flags, 0, &overlayCode, &errors)))
        device->CreatePixelShader(overlayCode->GetBufferPointer(), overlayCode->GetBufferSize(), nullptr, &state.overlayShader);
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(Constants);
    buffer.Usage = D3D11_USAGE_DYNAMIC;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &state.constants)))
        return false;
    buffer.ByteWidth = sizeof(HdrConstants);
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &state.hdrConstants)))
        return false;
    buffer.ByteWidth = sizeof(OverlayConstants);
    if (FAILED(device->CreateBuffer(&buffer, nullptr, &state.overlayConstants)))
        return false;
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampler, &state.pointSampler))) return false;
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(device->CreateSamplerState(&sampler, &state.linearSampler))) return false;
    D3D11_RASTERIZER_DESC raster{};
    raster.FillMode = D3D11_FILL_SOLID;
    raster.CullMode = D3D11_CULL_NONE;
    raster.DepthClipEnable = true;
    if (FAILED(device->CreateRasterizerState(&raster, &state.rasterizer))) return false;
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&blend, &state.blend))) return false;
    D3D11_BLEND_DESC overlayBlend{};
    overlayBlend.RenderTarget[0].BlendEnable = TRUE;
    overlayBlend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    overlayBlend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    overlayBlend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    overlayBlend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    overlayBlend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    overlayBlend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    overlayBlend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&overlayBlend, &state.overlayBlend))) return false;
    D3D11_DEPTH_STENCIL_DESC depth{};
    if (FAILED(device->CreateDepthStencilState(&depth, &state.depth))) return false;
    return true;
}

void GpuCanvasRenderer::setHdrDisplay(const HdrDisplayParams& params) {
    auto& state = *impl_;
    const bool outputFormatChanged = state.hdrDisplay.outputScRgb != params.outputScRgb;
    if (outputFormatChanged ||
        std::abs(state.hdrDisplay.headroom - params.headroom) > 1e-4f ||
        std::abs(state.hdrDisplay.sdrWhiteScale - params.sdrWhiteScale) > 1e-4f) {
        state.hdrDisplay = params;
        // 切换 SDR/scRGB 输出格式时取消在途过渡，避免不同色彩空间快照混采出现发白/过亮闪帧。
        if (outputFormatChanged)
            cancelTransition();
        state.dirty = true;
    }
}

bool GpuCanvasRenderer::setImage(const cv::Mat& source, const ViewState& view, uint64_t sourceToken) {
    auto& state = *impl_;
    if (!state.pixelShader || source.empty() || source.depth() != CV_8U ||
        (source.channels() != 1 && source.channels() != 3 && source.channels() != 4))
        return false;
    if (!state.video && state.hdrMode == 0 && state.imageView && source.data == state.retainedSource.data &&
        source.size() == state.retainedSource.size() && source.type() == state.retainedSource.type() &&
        sourceToken == state.sourceToken) {
        state.dirty = state.dirty || !(state.view == view);
        state.view = view;
        if (state.previousSnapshot) state.transitionNewReady = true;
        return true;
    }
    if (!state.allocateImage(source.cols, source.rows, DXGI_FORMAT_B8G8R8A8_UNORM)) return false;
    cv::Mat bgra;
    if (source.channels() == 4) {
        bgra = premultipliedBgra(source);
    }
    else cv::cvtColor(source, bgra, source.channels() == 3 ? cv::COLOR_BGR2BGRA : cv::COLOR_GRAY2BGRA);
    state.context->UpdateSubresource(state.texture.Get(), 0, nullptr, bgra.data, static_cast<UINT>(bgra.step), 0);
    state.mipReady = false; // 缩小时由 drawImage 按需生成
    state.retainedSource = source; // 保持源生命周期，地址复用不会命中旧纹理。
    state.retainedGainMap.release();
    state.sourceToken = sourceToken;
    state.retainedVideo = {};
    state.view = view;
    state.video = false;
    state.hdrMode = 0;
    state.videoRotation = 0;
    state.dirty = true;
    if (state.previousSnapshot) state.transitionNewReady = true;
    if (++state.imageUploads == 1 || state.imageUploads % 120 == 0)
        JARK_LOG("GPU 画布：上传源图 {}x{}，视图变化复用纹理", source.cols, source.rows);
    return true;
}

bool GpuCanvasRenderer::setHdrImage(const HdrImageData& hdr, const cv::Mat& source,
    const ViewState& view, uint64_t sourceToken) {
    auto& state = *impl_;
    if (!state.pixelShader || !hdr.isValid())
        return false;
    const int targetMode = static_cast<int>(hdr.kind);
    // GainMap 模式实际上传的是 hdr.baseImage，缓存命中比较与生命周期持有必须对齐到同一矩阵。
    const cv::Mat& uploadedSource = (hdr.kind == HdrKind::GainMap) ? hdr.baseImage : source;
    if (!state.video && state.hdrMode == targetMode && state.imageView &&
        uploadedSource.data == state.retainedSource.data && uploadedSource.size() == state.retainedSource.size() &&
        uploadedSource.type() == state.retainedSource.type() && sourceToken == state.sourceToken &&
        (targetMode != 1 || hdr.gainMap.data == state.retainedGainMap.data)) {
        state.dirty = state.dirty || !(state.view == view);
        state.view = view;
        if (state.previousSnapshot) state.transitionNewReady = true;
        return true;
    }

    // 先把所有 GPU 纹理分配与像素准备做完，全部成功后再原子提交 state，避免失败留下半破坏状态。
    ComPtr<ID3D11Texture2D> nextTexture;
    ComPtr<ID3D11ShaderResourceView> nextView;
    ComPtr<ID3D11Texture2D> nextGainMapTexture;
    ComPtr<ID3D11ShaderResourceView> nextGainMapView;
    bool reusedImage = false;
    int nextWidth = 0, nextHeight = 0;
    DXGI_FORMAT nextFormat = DXGI_FORMAT_UNKNOWN;
    int nextGmWidth = 0, nextGmHeight = 0;
    DXGI_FORMAT nextGmFormat = DXGI_FORMAT_UNKNOWN;
    bool nextGmSingleChannel = state.gainMapSingleChannel;

    if (hdr.kind == HdrKind::GainMap) {
        const cv::Mat& base = hdr.baseImage;
        const cv::Mat& gm = hdr.gainMap;
        if (base.depth() != CV_8U || (base.channels() != 1 && base.channels() != 3 && base.channels() != 4))
            return false;
        if (gm.empty() || gm.depth() != CV_8U || (gm.channels() != 1 && gm.channels() != 3))
            return false;

        nextWidth = base.cols;
        nextHeight = base.rows;
        nextFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        nextGmWidth = gm.cols;
        nextGmHeight = gm.rows;
        nextGmSingleChannel = (gm.channels() == 1);
        nextGmFormat = nextGmSingleChannel ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

        if (!state.prepareImage(nextWidth, nextHeight, nextFormat, nextTexture, nextView, reusedImage) ||
            !state.prepareGainMap(nextGmWidth, nextGmHeight, nextGmFormat, nextGainMapTexture, nextGainMapView))
            return false;

        cv::Mat bgra;
        if (base.channels() == 4) {
            bgra = premultipliedBgra(base);
        }
        else {
            cv::cvtColor(base, bgra, base.channels() == 3 ? cv::COLOR_BGR2BGRA : cv::COLOR_GRAY2BGRA);
        }

        cv::Mat gmUpload;
        if (nextGmSingleChannel) {
            gmUpload = gm.isContinuous() ? gm : gm.clone();
        }
        else {
            cv::cvtColor(gm, gmUpload, cv::COLOR_BGR2BGRA);
        }

        state.context->UpdateSubresource(nextTexture.Get(), 0, nullptr, bgra.data, static_cast<UINT>(bgra.step), 0);
        state.context->UpdateSubresource(nextGainMapTexture.Get(), 0, nullptr, gmUpload.data, static_cast<UINT>(gmUpload.step), 0);

        state.gainMapTexture = std::move(nextGainMapTexture);
        state.gainMapView = std::move(nextGainMapView);
        state.gainMapWidth = nextGmWidth;
        state.gainMapHeight = nextGmHeight;
        state.gainMapFormat = nextGmFormat;
        state.gainMapSingleChannel = nextGmSingleChannel;
        state.hdrMeta = hdr.gainMapMetadata;
        state.retainedGainMap = gm;
        JARK_LOG("GPU HDR 画布：上传 Ultra HDR 基础图 {}x{} + 增益图 {}x{} ({}ch)",
            base.cols, base.rows, gm.cols, gm.rows, gm.channels());
    }
    else {
        const cv::Mat& src = source;
        if (src.empty() || src.depth() != CV_32F || (src.channels() != 3 && src.channels() != 4))
            return false;
        nextWidth = src.cols;
        nextHeight = src.rows;
        nextFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (!state.prepareImage(nextWidth, nextHeight, nextFormat, nextTexture, nextView, reusedImage))
            return false;

        std::vector<uint16_t> halfRgba(static_cast<size_t>(src.cols) * src.rows * 4);
        const int channels = src.channels();
        cv::parallel_for_(cv::Range(0, src.rows), [&](const cv::Range& rows) {
            for (int y = rows.start; y < rows.end; ++y) {
                const float* row = src.ptr<float>(y);
                uint16_t* dst = halfRgba.data() + static_cast<size_t>(y) * src.cols * 4;
                for (int x = 0; x < src.cols; ++x, row += channels, dst += 4) {
                    dst[0] = floatToHalf(row[2]);
                    dst[1] = floatToHalf(row[1]);
                    dst[2] = floatToHalf(row[0]);
                    dst[3] = floatToHalf(channels == 4 ? row[3] : 1.0f);
                }
            }
        });
        state.context->UpdateSubresource(nextTexture.Get(), 0, nullptr, halfRgba.data(),
            static_cast<UINT>(src.cols * 4 * sizeof(uint16_t)), 0);
        state.retainedGainMap.release();
        JARK_LOG("GPU HDR 画布：上传 {} {}x{}", hdr.description, src.cols, src.rows);
    }

    if (!reusedImage) {
        state.texture = std::move(nextTexture);
        state.imageView = std::move(nextView);
        state.videoOutput.Reset();
        state.width = nextWidth;
        state.height = nextHeight;
        state.textureFormat = nextFormat;
    }
    state.baseToRec709 = hdr.baseToRec709;
    state.mipReady = false;
    state.retainedSource = uploadedSource;
    state.sourceToken = sourceToken;
    state.retainedVideo = {};
    state.view = view;
    state.video = false;
    state.hdrMode = targetMode;
    state.videoRotation = 0;
    state.dirty = true;
    if (state.previousSnapshot) state.transitionNewReady = true;
    return true;
}

bool GpuCanvasRenderer::setVideoFrame(const GpuVideoFrame& frame, const ViewState& view) {
    auto& state = *impl_;
    if (!state.pixelShader || !frame.texture || !frame.owner) return false;
    if (state.video && state.retainedVideo.owner == frame.owner) {
        state.dirty = state.dirty || !(state.view == view);
        state.view = view;
        if (state.previousSnapshot) state.transitionNewReady = true;
        return true;
    }
    D3D11_TEXTURE2D_DESC inputDescription{};
    frame.texture->GetDesc(&inputDescription);
    if ((inputDescription.Format != DXGI_FORMAT_NV12 && inputDescription.Format != DXGI_FORMAT_P010) ||
        frame.arraySlice >= inputDescription.ArraySize || frame.width <= 0 || frame.height <= 0)
        return false;
    ComPtr<ID3D11Device> inputDevice;
    frame.texture->GetDevice(&inputDevice);
    if (inputDevice.Get() != state.device.Get()) return false;
    if (!state.videoDevice && FAILED(state.device.As(&state.videoDevice))) return false;
    if (!state.videoContext && FAILED(state.context.As(&state.videoContext))) return false;

    // 全部资源在局部变量准备并完成 VideoProcessorBlt 后再原子提交到 state，避免中途失败破坏当前帧状态。
    ComPtr<ID3D11VideoProcessorEnumerator> nextEnumerator = state.videoEnumerator;
    ComPtr<ID3D11VideoProcessor> nextProcessor = state.videoProcessor;
    const bool rebuildProcessor = !nextProcessor || !nextEnumerator ||
        state.width != frame.width || state.height != frame.height;
    if (rebuildProcessor) {
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC description{};
        description.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        description.InputWidth = description.OutputWidth = frame.width;
        description.InputHeight = description.OutputHeight = frame.height;
        description.InputFrameRate = description.OutputFrameRate = { 60, 1 };
        description.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        nextProcessor.Reset();
        nextEnumerator.Reset();
        if (FAILED(state.videoDevice->CreateVideoProcessorEnumerator(&description, &nextEnumerator)) ||
            FAILED(state.videoDevice->CreateVideoProcessor(nextEnumerator.Get(), 0, &nextProcessor)))
            return false;
    }

    ComPtr<ID3D11Texture2D> nextTexture;
    ComPtr<ID3D11ShaderResourceView> nextView;
    bool reusedImage = false;
    if (!state.prepareImage(frame.width, frame.height, DXGI_FORMAT_B8G8R8A8_UNORM, nextTexture, nextView, reusedImage))
        return false;

    ComPtr<ID3D11VideoProcessorOutputView> nextVideoOutput = (reusedImage && !rebuildProcessor) ? state.videoOutput : nullptr;
    if (!nextVideoOutput) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC description{};
        description.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(state.videoDevice->CreateVideoProcessorOutputView(nextTexture.Get(), nextEnumerator.Get(),
            &description, &nextVideoOutput)))
            return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDescription{};
    inputViewDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputViewDescription.Texture2D.ArraySlice = frame.arraySlice;
    ComPtr<ID3D11VideoProcessorInputView> inputView;
    if (FAILED(state.videoDevice->CreateVideoProcessorInputView(frame.texture, nextEnumerator.Get(),
        &inputViewDescription, &inputView))) return false;
    RECT rectangle{ 0, 0, frame.width, frame.height };
    state.videoContext->VideoProcessorSetStreamFrameFormat(nextProcessor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    state.videoContext->VideoProcessorSetStreamSourceRect(nextProcessor.Get(), 0, TRUE, &rectangle);
    state.videoContext->VideoProcessorSetStreamDestRect(nextProcessor.Get(), 0, TRUE, &rectangle);
    state.videoContext->VideoProcessorSetOutputTargetRect(nextProcessor.Get(), TRUE, &rectangle);
    state.videoContext->VideoProcessorSetStreamAutoProcessingMode(nextProcessor.Get(), 0, FALSE);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColor{};
    inputColor.YCbCr_Matrix = frame.colorSpace == 1 || frame.colorSpace == 9;
    inputColor.Nominal_Range = frame.fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    state.videoContext->VideoProcessorSetStreamColorSpace(nextProcessor.Get(), 0, &inputColor);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputColor{};
    outputColor.RGB_Range = 0;
    outputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    state.videoContext->VideoProcessorSetOutputColorSpace(nextProcessor.Get(), &outputColor);
    ComPtr<ID3D11VideoContext1> videoContext1;
    if (SUCCEEDED(state.videoContext.As(&videoContext1))) {
        DXGI_COLOR_SPACE_TYPE color = frame.colorSpace == 9
            ? (frame.fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020)
            : (frame.colorSpace == 1
                ? (frame.fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
                : (frame.fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601));
        videoContext1->VideoProcessorSetStreamColorSpace1(nextProcessor.Get(), 0, color);
        videoContext1->VideoProcessorSetOutputColorSpace1(nextProcessor.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView.Get();
    if (FAILED(state.videoContext->VideoProcessorBlt(nextProcessor.Get(), nextVideoOutput.Get(), 0, 1, &stream)))
        return false;

    state.videoEnumerator = std::move(nextEnumerator);
    state.videoProcessor = std::move(nextProcessor);
    state.videoOutput = std::move(nextVideoOutput);
    if (!reusedImage) {
        state.texture = std::move(nextTexture);
        state.imageView = std::move(nextView);
        state.width = frame.width;
        state.height = frame.height;
        state.textureFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    }
    state.retainedSource.release();
    state.retainedGainMap.release();
    state.retainedVideo = frame;
    state.view = view;
    state.video = true;
    state.hdrMode = 0;
    state.videoRotation = ((360 - frame.rotationDegrees) / 90) & 3;
    state.mipReady = false;
    state.dirty = true;
    if (state.previousSnapshot) state.transitionNewReady = true;
    if (!state.videoLogged) {
        state.videoLogged = true;
        JARK_LOG("GPU 视频：{}x{} format={}，解码纹理直接转换/呈现，无 CPU 回读", frame.width, frame.height, static_cast<int>(inputDescription.Format));
    }
    return true;
}

bool GpuCanvasRenderer::drawImage(ID3D11RenderTargetView* target, cv::Size canvasSize, cv::Point viewportOrigin) {
    auto& state = *impl_;
    if (!target || !state.imageView || canvasSize.empty()) return false;
    cv::Size sourceSize(state.width, state.height);
    if (state.videoRotation & 1) std::swap(sourceSize.width, sourceSize.height);
    const auto geometry = imageGeometry(state.view, canvasSize, sourceSize);
    if (geometry.scale <= 0) return false;
    Constants values;
    // SV_Position is relative to the whole render target even when a D3D viewport has a non-zero origin.
    // Move the local image geometry into render-target coordinates so each comparison tile samples its own image.
    values.imageRect = { static_cast<float>(geometry.originX + viewportOrigin.x),
        static_cast<float>(geometry.originY + viewportOrigin.y),
        (std::max)(1.0f, static_cast<float>(std::round(geometry.renderedSize.width))),
        (std::max)(1.0f, static_cast<float>(std::round(geometry.renderedSize.height))) };
    float rotationOffset = 0.0f;
    if (state.rotationActive) {
        const float remaining = state.rotationRemaining();
        if (remaining <= 0.0f) {
            state.rotationActive = false;
            JARK_LOG("GPU 旋转动画：完成");
        }
        else {
            rotationOffset = state.rotationFrom * remaining;
            const double finalCenterX = values.imageRect[0] + values.imageRect[2] * 0.5;
            const double finalCenterY = values.imageRect[1] + values.imageRect[3] * 0.5;
            values.imageRect[0] = static_cast<float>(finalCenterX + (state.rotationFromCenter.x - finalCenterX) * remaining) - values.imageRect[2] * 0.5f;
            values.imageRect[1] = static_cast<float>(finalCenterY + (state.rotationFromCenter.y - finalCenterY) * remaining) - values.imageRect[3] * 0.5f;
        }
    }
    const float regionW = state.view.sourceWidth > 1e-6 ? static_cast<float>(state.view.sourceWidth) : 1.0f;
    const float regionH = state.view.sourceHeight > 1e-6 ? static_cast<float>(state.view.sourceHeight) : 1.0f;
    values.sourceRegion = { static_cast<float>(state.view.sourceLeft), static_cast<float>(state.view.sourceTop),
        regionW, regionH };
    const int rotation = state.view.sourcePreRotated ? 0 : (state.view.rotation + state.videoRotation) & 3;
    const int rotatedWidth = rotation & 1 ? state.height : state.width;
    const int rotatedHeight = rotation & 1 ? state.width : state.height;
    const double ratio = (std::max)(rotatedWidth / (values.imageRect[2] * values.sourceRegion[2]),
        rotatedHeight / (values.imageRect[3] * values.sourceRegion[3]));
    const bool shrinking = state.view.zoom < state.view.zoomBase || ratio > 1.00001;
    const bool smoothing = useSmoothSampling(state.view, GlobalVar::settingParameter.enableZoomSmoothing);
    const float filter = shrinking || (state.rotationActive && state.view.zoom == state.view.zoomBase)
        ? 1.0f : smoothing ? (state.video ? 1.0f : 2.0f) : 0.0f;
    values.sampling = { static_cast<float>(state.width), static_cast<float>(state.height), static_cast<float>(rotation), filter };
    values.options = { static_cast<float>((std::max)(0.0, std::log2((std::max)(1.0, ratio)))), state.view.border ? 1.0f : 0.0f,
        std::cos(rotationOffset), std::sin(rotationOffset) };
    values.background = colorVector(GlobalVar::settingParameter.blackFullscreenBackground && jarkUtils::IsFullScreen()
        ? 0xFF000000 : GlobalVar::currentTheme.BG);
    values.gridDark = colorVector(GlobalVar::currentTheme.BLACK_GRID);
    values.gridLight = colorVector(GlobalVar::currentTheme.WHITE_GRID);
    if (shrinking && !state.mipReady) {
        state.context->GenerateMips(state.imageView.Get());
        state.mipReady = true;
    }
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(state.context->Map(state.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    memcpy(mapped.pData, &values, sizeof(values));
    state.context->Unmap(state.constants.Get(), 0);

    HdrConstants hdrValues{};
    const float weight = state.hdrMode == 1 ? state.hdrMeta.computeWeight(state.hdrDisplay.headroom) : 0.0f;
    hdrValues.gainMapMin = { state.hdrMeta.gainMapMin[0], state.hdrMeta.gainMapMin[1], state.hdrMeta.gainMapMin[2], static_cast<float>(state.hdrMode) };
    hdrValues.gainMapMax = { state.hdrMeta.gainMapMax[0], state.hdrMeta.gainMapMax[1], state.hdrMeta.gainMapMax[2], weight };
    const auto safeInvGamma = [](float g) noexcept {
        return 1.0f / (std::isfinite(g) ? std::clamp(g, 1e-3f, 1e3f) : 1.0f);
    };
    hdrValues.gainMapGamma = { safeInvGamma(state.hdrMeta.gamma[0]), safeInvGamma(state.hdrMeta.gamma[1]),
        safeInvGamma(state.hdrMeta.gamma[2]), state.hdrDisplay.sdrWhiteScale };
    hdrValues.offsetSdr = { state.hdrMeta.offsetSdr[0], state.hdrMeta.offsetSdr[1], state.hdrMeta.offsetSdr[2], state.hdrDisplay.outputScRgb ? 1.0f : 0.0f };
    hdrValues.offsetHdr = { state.hdrMeta.offsetHdr[0], state.hdrMeta.offsetHdr[1], state.hdrMeta.offsetHdr[2], state.gainMapSingleChannel ? 1.0f : 0.0f };
    hdrValues.colorMatrix0 = { state.baseToRec709[0], state.baseToRec709[1], state.baseToRec709[2], state.hdrDisplay.headroom };
    hdrValues.colorMatrix1 = { state.baseToRec709[3], state.baseToRec709[4], state.baseToRec709[5], 0.0f };
    hdrValues.colorMatrix2 = { state.baseToRec709[6], state.baseToRec709[7], state.baseToRec709[8], 0.0f };
    if (FAILED(state.context->Map(state.hdrConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    memcpy(mapped.pData, &hdrValues, sizeof(hdrValues));
    state.context->Unmap(state.hdrConstants.Get(), 0);

    state.context->OMSetRenderTargets(1, &target, nullptr);
    state.context->OMSetBlendState(state.blend.Get(), nullptr, 0xffffffff);
    state.context->OMSetDepthStencilState(state.depth.Get(), 0);
    state.context->RSSetState(state.rasterizer.Get());
    D3D11_VIEWPORT viewport{ static_cast<float>(viewportOrigin.x), static_cast<float>(viewportOrigin.y),
        static_cast<float>(canvasSize.width), static_cast<float>(canvasSize.height), 0, 1 };
    state.context->RSSetViewports(1, &viewport);
    state.context->IASetInputLayout(nullptr);
    state.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    state.context->VSSetShader(state.vertexShader.Get(), nullptr, 0);
    state.context->PSSetShader(state.pixelShader.Get(), nullptr, 0);
    state.context->GSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* cbs[]{ state.constants.Get(), state.hdrConstants.Get() };
    state.context->PSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView* srvs[]{ state.imageView.Get(), state.hdrMode == 1 ? state.gainMapView.Get() : nullptr };
    state.context->PSSetShaderResources(0, 2, srvs);
    ID3D11SamplerState* samplers[]{ state.pointSampler.Get(), state.linearSampler.Get() };
    state.context->PSSetSamplers(0, 2, samplers);
    state.context->Draw(3, 0);
    ID3D11ShaderResourceView* empty[]{ nullptr, nullptr };
    state.context->PSSetShaderResources(0, 2, empty);
    state.dirty = false;
    return true;
}

bool GpuCanvasRenderer::hasImage() const { return impl_->imageView != nullptr; }
bool GpuCanvasRenderer::changed() const { return impl_->dirty || transitioning(); }
bool GpuCanvasRenderer::transitioning() const { return impl_->previousSnapshot != nullptr || impl_->rotationActive; }

void GpuCanvasRenderer::cancelTransition() {
    auto& state = *impl_;
    if (state.previousSnapshot || state.rotationActive) state.dirty = true;
    state.rotationActive = false;
    state.previousSnapshot.Reset();
    state.previousSnapshotView.Reset();
    state.nextSnapshot.Reset();
    state.nextSnapshotView.Reset();
    state.nextSnapshotTarget.Reset();
    state.transitionNewReady = false;
    state.transitionSize = {};
}

bool GpuCanvasRenderer::beginRotation(cv::Size canvasSize, int direction) {
    auto& state = *impl_;
    if (!state.imageView || canvasSize.empty())
        return false;
    cv::Size sourceSize(state.width, state.height);
    if (state.videoRotation & 1) std::swap(sourceSize.width, sourceSize.height);
    const auto geometry = imageGeometry(state.view, canvasSize, sourceSize);
    if (geometry.scale <= 0.0)
        return false;
    cv::Point2d center(geometry.origin.x + std::round(geometry.renderedSize.width) * 0.5,
        geometry.origin.y + std::round(geometry.renderedSize.height) * 0.5);
    float previousOffset = 0.0f;
    if (state.rotationActive) {
        const float remaining = state.rotationRemaining();
        previousOffset = state.rotationFrom * remaining;
        center.x += (state.rotationFromCenter.x - center.x) * remaining;
        center.y += (state.rotationFromCenter.y - center.y) * remaining;
    }
    cancelTransition();
    // 调用方随后把离散ViewState更新到目标90°；这段逆角偏移在起点还原当前画面。
    state.rotationFrom = previousOffset - (direction < 0 ? -1.0f : 1.0f) * 1.57079632679f;
    state.rotationFromCenter = center;
    state.rotationStart = std::chrono::steady_clock::now();
    state.rotationActive = true;
    state.dirty = true;
    JARK_LOG("GPU 旋转动画：direction={} duration=180ms", direction < 0 ? "right" : "left");
    return true;
}

bool GpuCanvasRenderer::beginTransition(cv::Size canvasSize, int direction, bool vertical) {
    auto& state = *impl_;
    if (!state.imageView || !state.transitionShader || canvasSize.empty())
        return false;
    ComPtr<ID3D11Texture2D> snapshot;
    ComPtr<ID3D11ShaderResourceView> snapshotView;
    ComPtr<ID3D11RenderTargetView> snapshotTarget;
    if (!state.createSnapshot(canvasSize, snapshot, snapshotView, snapshotTarget) ||
        !draw(snapshotTarget.Get(), canvasSize)) {
        cancelTransition();
        return false;
    }
    // 连续按键时捕获当前过渡画面，再开始下一段，不跳回最初的旧图。
    cancelTransition();
    state.previousSnapshot = std::move(snapshot);
    state.previousSnapshotView = std::move(snapshotView);
    state.transitionSize = canvasSize;
    state.transitionDirection = direction < 0 ? -1 : 1;
    state.transitionVertical = vertical;
    state.dirty = true;
    return true;
}

bool GpuCanvasRenderer::draw(ID3D11RenderTargetView* target, cv::Size canvasSize) {
    auto& state = *impl_;
    if (!state.previousSnapshot)
        return drawImage(target, canvasSize);
    if (canvasSize != state.transitionSize || !state.transitionNewReady) {
        cancelTransition();
        return drawImage(target, canvasSize);
    }
    if (!state.nextSnapshot) {
        if (!state.createSnapshot(canvasSize, state.nextSnapshot, state.nextSnapshotView, state.nextSnapshotTarget) ||
            !drawImage(state.nextSnapshotTarget.Get(), canvasSize)) {
            cancelTransition();
            return drawImage(target, canvasSize);
        }
        state.transitionStart = std::chrono::steady_clock::now();
        JARK_LOG("GPU 切图动画：axis={} direction={} duration=180ms", state.transitionVertical ? "vertical" : "horizontal", state.transitionDirection);
    }
    const double elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - state.transitionStart).count();
    if (elapsed >= 180.0) {
        cancelTransition();
        JARK_LOG("GPU 切图动画：完成");
        return drawImage(target, canvasSize);
    }
    const float time = static_cast<float>(std::clamp(elapsed / 180.0, 0.0, 1.0));
    const float progress = 1.0f - (1.0f - time) * (1.0f - time) * (1.0f - time);
    Constants values;
    values.imageRect = { static_cast<float>(canvasSize.width), static_cast<float>(canvasSize.height), progress,
        static_cast<float>(state.transitionDirection) };
    values.sourceRegion = { state.transitionVertical ? 1.0f : 0.0f, 8.0f * std::sin(progress * 3.14159265f), 0, 0 };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(state.context->Map(state.constants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        cancelTransition();
        return drawImage(target, canvasSize);
    }
    memcpy(mapped.pData, &values, sizeof(values));
    state.context->Unmap(state.constants.Get(), 0);
    state.context->OMSetRenderTargets(1, &target, nullptr);
    state.context->OMSetBlendState(state.blend.Get(), nullptr, 0xffffffff);
    state.context->OMSetDepthStencilState(state.depth.Get(), 0);
    state.context->RSSetState(state.rasterizer.Get());
    D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(canvasSize.width), static_cast<float>(canvasSize.height), 0, 1 };
    state.context->RSSetViewports(1, &viewport);
    state.context->IASetInputLayout(nullptr);
    state.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    state.context->VSSetShader(state.vertexShader.Get(), nullptr, 0);
    state.context->PSSetShader(state.transitionShader.Get(), nullptr, 0);
    state.context->GSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* constants = state.constants.Get();
    state.context->PSSetConstantBuffers(0, 1, &constants);
    ID3D11ShaderResourceView* images[]{ state.previousSnapshotView.Get(), state.nextSnapshotView.Get() };
    state.context->PSSetShaderResources(0, 2, images);
    ID3D11SamplerState* sampler = state.linearSampler.Get();
    state.context->PSSetSamplers(0, 1, &sampler);
    state.context->Draw(3, 0);
    ID3D11ShaderResourceView* empty[]{ nullptr, nullptr };
    state.context->PSSetShaderResources(0, 2, empty);
    return true;
}

bool GpuCanvasRenderer::drawViewport(ID3D11RenderTargetView* target, cv::Size viewportSize, cv::Point viewportOrigin) {
    if (viewportSize.empty())
        return false;
    return drawImage(target, viewportSize, viewportOrigin);
}

bool GpuCanvasRenderer::compositeSdrOverlay(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* overlay,
    cv::Size canvasSize, float sdrWhiteScale) {
    auto& state = *impl_;
    if (!target || !overlay || !state.overlayShader || !state.overlayBlend || canvasSize.empty())
        return false;
    OverlayConstants values{};
    values.params = { sdrWhiteScale, 0.0f, 0.0f, 0.0f };
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(state.context->Map(state.overlayConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        return false;
    memcpy(mapped.pData, &values, sizeof(values));
    state.context->Unmap(state.overlayConstants.Get(), 0);

    state.context->OMSetRenderTargets(1, &target, nullptr);
    const float blendFactor[4]{ 0, 0, 0, 0 };
    state.context->OMSetBlendState(state.overlayBlend.Get(), blendFactor, 0xffffffff);
    state.context->OMSetDepthStencilState(state.depth.Get(), 0);
    state.context->RSSetState(state.rasterizer.Get());
    D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(canvasSize.width), static_cast<float>(canvasSize.height), 0, 1 };
    state.context->RSSetViewports(1, &viewport);
    state.context->IASetInputLayout(nullptr);
    state.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    state.context->VSSetShader(state.vertexShader.Get(), nullptr, 0);
    state.context->PSSetShader(state.overlayShader.Get(), nullptr, 0);
    state.context->GSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* cb = state.overlayConstants.Get();
    state.context->PSSetConstantBuffers(0, 1, &cb);
    state.context->PSSetShaderResources(0, 1, &overlay);
    state.context->Draw(3, 0);
    ID3D11ShaderResourceView* empty = nullptr;
    state.context->PSSetShaderResources(0, 1, &empty);
    return true;
}

void GpuCanvasRenderer::clear() {
    cancelTransition();
    impl_->imageView.Reset();
    impl_->texture.Reset();
    impl_->gainMapView.Reset();
    impl_->gainMapTexture.Reset();
    impl_->videoOutput.Reset();
    impl_->retainedSource.release();
    impl_->retainedGainMap.release();
    impl_->retainedVideo = {};
    impl_->width = impl_->height = 0;
    impl_->gainMapWidth = impl_->gainMapHeight = 0;
    impl_->textureFormat = DXGI_FORMAT_UNKNOWN;
    impl_->gainMapFormat = DXGI_FORMAT_UNKNOWN;
    impl_->hdrMode = 0;
}

} // namespace jark
