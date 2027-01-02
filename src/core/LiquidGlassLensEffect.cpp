#include "core/LiquidGlassLensEffect.h"
#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"

#include <d3dcompiler.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace lg {

namespace {

struct alignas(16) KawaseCBData {
    float invTexSize[2];
    float offset;
    float pad0;
};

struct alignas(16) LensCBData {
    float texSize[2];
    float invSize[2];
    float lensRect[4];
    float baseRect[4];
    float lensRadius;
    float baseRadius;
    float bevelWidthPx;
    float refractStrengthPx;
    float centerZoom;
    float dispersionRatio;
    float specularIntensity;
    float innerTroughDarkness;
    float velX;
    float lensAlpha;
    float dpiScale;
    float timeSec;
};

struct alignas(16) PanelCBData {
    float texSize[2];
    float invSize[2];
    float panelRect[4];
    float cornerRadius;
    float refractHeight;
    float refractAmount;
    float depthEffect;
    float dispersion;
    float saturation;
    float frostMix;
    float specularIntensity;
    float tintColor[4];
    float dpiScale;
    float opacity;
    float highlightAngle;
    float pad0;
};

constexpr const char kFallbackHlsl[] = R"(
Texture2D g_tex0 : register(t0);
Texture2D g_tex1 : register(t1);
SamplerState g_linearClamp : register(s0);
cbuffer KawaseCB : register(b0) { float2 g_invTexSize; float g_offset; float g_pad0; };
cbuffer LensCB : register(b0) {
    float2 g_texSize; float2 g_invSize;
    float4 g_lensRect; float4 g_baseRect;
    float g_lensRadius; float g_baseRadius;
    float g_bevelWidthPx; float g_refractStrengthPx;
    float g_centerZoom; float g_dispersionRatio;
    float g_specularIntensity; float g_innerTroughDarkness;
    float g_velX; float g_lensAlpha; float g_dpiScale; float g_timeSec;
};
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o; float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv; o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0); return o;
}
float4 PSDualKawaseDown(VSOut i) : SV_TARGET {
    float2 hp = g_invTexSize * (g_offset + 0.5);
    float4 s = g_tex0.Sample(g_linearClamp, i.uv) * 4.0;
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x, -hp.y));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x, -hp.y));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x,  hp.y));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x,  hp.y));
    return s * 0.125;
}
float4 PSDualKawaseUp(VSOut i) : SV_TARGET {
    float2 hp = g_invTexSize * (g_offset + 0.5);
    float4 s = 0.0;
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x * 2.0, 0.0));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x * 2.0, 0.0));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(0.0, -hp.y * 2.0));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(0.0,  hp.y * 2.0));
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x, -hp.y)) * 2.0;
    s += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x, -hp.y)) * 2.0;
    s += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x,  hp.y)) * 2.0;
    s += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x,  hp.y)) * 2.0;
    return s / 12.0;
}
float sdRoundedBox(float2 p, float2 b, float r) {
    float rr = min(r, min(b.x, b.y));
    float2 q = abs(p) - (b - rr);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - rr;
}
float4 PSLiquidGlassLens(VSOut i) : SV_TARGET {
    float4 baseOut = g_tex1.Sample(g_linearClamp, i.uv);
    float dLens = sdRoundedBox(i.pos.xy - g_lensRect.xy, g_lensRect.zw, g_lensRadius);
    float m = saturate(0.5 - dLens) * g_lensAlpha;
    if (m <= 0.001) return baseOut;
    float4 raw = g_tex0.Sample(g_linearClamp, i.uv);
    float3 rgb = lerp(baseOut.rgb, raw.rgb + 0.12, m);
    return float4(rgb, saturate(max(baseOut.a, m)));
}
cbuffer PanelCB : register(b1) {
    float2 g_pTexSize; float2 g_pInvSize; float4 g_pRect;
    float g_pCornerRadius; float g_pRefractHeight; float g_pRefractAmount; float g_pDepthEffect;
    float g_pDispersion; float g_pSaturation; float g_pFrostMix; float g_pSpecularIntensity;
    float4 g_pTintColor; float g_pDpiScale; float g_pOpacity; float g_pHighlightAngle; float g_pPad0;
};
float4 PSLiquidGlassPanel(VSOut i) : SV_TARGET {
    float sd = sdRoundedBox(i.pos.xy - g_pRect.xy, g_pRect.zw, g_pCornerRadius);
    float a = saturate(0.5 - sd) * g_pOpacity;
    if (a <= 0.001) return float4(0, 0, 0, 0);
    float3 col = lerp(g_tex0.Sample(g_linearClamp, i.uv).rgb, g_tex1.Sample(g_linearClamp, i.uv).rgb, g_pFrostMix);
    col = lerp(col, g_pTintColor.rgb, g_pTintColor.a);
    return float4(col * a, a);
}
)";

bool FileExists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

void LiquidGlassLensEffect::LogShaderEvent(const std::string& msg) {
    OutputDebugStringA(("[VellumLens] " + msg + "\n").c_str());
    if (!ClickAuditLog::Instance().IsEnabled()) {
        return;
    }
    const auto dir = AppPaths::GetLogDir();
    std::ofstream ofs(dir / L"shader_reload.log", std::ios::app);
    if (ofs.is_open()) {
        ofs << "[VellumLens] " << msg << "\n";
    }
}

bool LiquidGlassLensEffect::GetFileWriteTime(const std::wstring& path, FILETIME& outFt) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    outFt = fad.ftLastWriteTime;
    return true;
}

void LiquidGlassLensEffect::ResolveAssetPaths() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path exeDir = std::filesystem::path(exePath).parent_path();

    // 外部覆盖着色器优先查找 exeDir 及源码目录；无外部文件时自动加载内嵌 RCDATA(201) 满血光学着色器
    const std::filesystem::path candidates[] = {
        exeDir,
        exeDir.parent_path(),
        exeDir.parent_path().parent_path()
    };
    for (const auto& base : candidates) {
        const auto sp = (base / L"shaders" / L"liquid_glass_lens.hlsl").wstring();
        if (FileExists(sp)) {
            m_shaderPath = sp;
            break;
        }
    }
    if (m_shaderPath.empty()) {
        m_shaderPath = (exeDir / L"shaders" / L"liquid_glass_lens.hlsl").wstring();
    }

    // 参数配置统一读写可写数据目录（支持 Program Files 只读安装目录）；首次缺失时从程序目录预置模板继承
    const auto writableProfile = AppPaths::GetGlassProfilePath();
    m_profilePath = writableProfile.wstring();
    if (!FileExists(m_profilePath)) {
        for (const auto& base : candidates) {
            const auto seed = base / L"glass_profile.json";
            if (FileExists(seed.wstring())) {
                std::error_code ec;
                std::filesystem::copy_file(seed, writableProfile, std::filesystem::copy_options::skip_existing, ec);
                break;
            }
        }
    }
}

bool LiquidGlassLensEffect::Initialize(ID3D11Device* d3dDevice) {
    Shutdown();
    if (!d3dDevice) {
        return false;
    }
    m_device = d3dDevice;
    ResolveAssetPaths();
    LoadProfile();
    GetFileWriteTime(m_profilePath, m_lastProfileFt);

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(m_device->CreateSamplerState(&sd, &m_linearClamp))) {
        return false;
    }

    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = sizeof(KawaseCBData);
    if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_kawaseCB))) {
        return false;
    }
    bd.ByteWidth = sizeof(LensCBData);
    if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_lensCB))) {
        return false;
    }
    bd.ByteWidth = sizeof(PanelCBData);
    if (FAILED(m_device->CreateBuffer(&bd, nullptr, &m_panelCB))) {
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(m_device->CreateRasterizerState(&rd, &m_rsNoCull))) {
        return false;
    }

    D3D11_BLEND_DESC bld{};
    bld.RenderTarget[0].BlendEnable = FALSE;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&bld, &m_bsOpaque))) {
        return false;
    }

    D3D11_BLEND_DESC pbld{};
    pbld.RenderTarget[0].BlendEnable = TRUE;
    pbld.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    pbld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    pbld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    pbld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    pbld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    pbld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    pbld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(m_device->CreateBlendState(&pbld, &m_bsPremulAlpha))) {
        return false;
    }

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    m_device->CreateQuery(&qd, &m_qDisjoint);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    m_device->CreateQuery(&qd, &m_qStart);
    m_device->CreateQuery(&qd, &m_qEnd);

    bool shaderLoaded = CompileShadersFromFile(m_shaderPath);
    if (shaderLoaded) {
        GetFileWriteTime(m_shaderPath, m_lastShaderFt);
    } else {
        // 优先加载 RCDATA(201) 内嵌的完整 liquid_glass_lens.hlsl，确保单文件便携 exe 仍拥有 100% 满血光学折射画质
        if (HRSRC hRes = FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(201), RT_RCDATA)) {
            if (HGLOBAL hMem = LoadResource(GetModuleHandleW(nullptr), hRes)) {
                const DWORD sz = SizeofResource(GetModuleHandleW(nullptr), hRes);
                const auto* ptr = static_cast<const char*>(LockResource(hMem));
                if (ptr && sz > 0) {
                    shaderLoaded = CompileShadersFromSource(ptr, static_cast<size_t>(sz), "rcdata_liquid_glass_lens.hlsl");
                }
            }
        }
    }
    if (!shaderLoaded) {
        LogShaderEvent("Falling back to minimal embedded HLSL shader.");
        if (!CompileShadersFromSource(kFallbackHlsl, sizeof(kFallbackHlsl) - 1, "embedded_liquid_glass_lens.hlsl")) {
            return false;
        }
    }

    return true;
}

void LiquidGlassLensEffect::Shutdown() {
    m_qEnd.Reset();
    m_qStart.Reset();
    m_qDisjoint.Reset();
    m_queryInFlight = false;
    for (int i = 0; i < kKawaseLevels; ++i) {
        m_kawaseRTV[i].Reset();
        m_kawaseSRV[i].Reset();
        m_kawaseTex[i].Reset();
        m_kawaseW[i] = 0;
        m_kawaseH[i] = 0;
    }
    m_kawaseBaseW = 0;
    m_kawaseBaseH = 0;
    m_bsPremulAlpha.Reset();
    m_bsOpaque.Reset();
    m_rsNoCull.Reset();
    m_panelCB.Reset();
    m_lensCB.Reset();
    m_kawaseCB.Reset();
    m_linearClamp.Reset();
    m_psPanel.Reset();
    m_psLens.Reset();
    m_psKawaseUp.Reset();
    m_psKawaseDown.Reset();
    m_vs.Reset();
    m_device = nullptr;
}

bool LiquidGlassLensEffect::CompileShadersFromFile(const std::wstring& path) {
    if (!m_device || !FileExists(path)) {
        return false;
    }
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string src = oss.str();
    if (src.empty()) {
        return false;
    }
    return CompileShadersFromSource(src.data(), src.size(), "shaders/liquid_glass_lens.hlsl");
}

bool LiquidGlassLensEffect::CompileShadersFromSource(const char* src, size_t len, const char* debugName) {
    if (!m_device || !src || len == 0) {
        return false;
    }
    const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;

    auto compileStage = [&](const char* entry, const char* target, Microsoft::WRL::ComPtr<ID3DBlob>& outBlob) -> bool {
        Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
        HRESULT hr = D3DCompile(src, len, debugName, nullptr, nullptr, entry, target, flags, 0, &outBlob, &errBlob);
        if (FAILED(hr) || !outBlob) {
            std::string errMsg = std::string("HLSL compile failed [") + entry + "]: ";
            if (errBlob && errBlob->GetBufferPointer()) {
                errMsg.append(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize());
            } else {
                errMsg += "unknown error";
            }
            LogShaderEvent(errMsg);
            return false;
        }
        return true;
    };

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, downBlob, upBlob, lensBlob, panelBlob;
    if (!compileStage("VSMain", "vs_5_0", vsBlob) ||
        !compileStage("PSDualKawaseDown", "ps_5_0", downBlob) ||
        !compileStage("PSDualKawaseUp", "ps_5_0", upBlob) ||
        !compileStage("PSLiquidGlassLens", "ps_5_0", lensBlob) ||
        !compileStage("PSLiquidGlassPanel", "ps_5_0", panelBlob)) {
        // Keep previous valid shaders intact on compile failure!
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11VertexShader> newVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> newDown, newUp, newLens, newPanel;
    if (FAILED(m_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &newVs)) ||
        FAILED(m_device->CreatePixelShader(downBlob->GetBufferPointer(), downBlob->GetBufferSize(), nullptr, &newDown)) ||
        FAILED(m_device->CreatePixelShader(upBlob->GetBufferPointer(), upBlob->GetBufferSize(), nullptr, &newUp)) ||
        FAILED(m_device->CreatePixelShader(lensBlob->GetBufferPointer(), lensBlob->GetBufferSize(), nullptr, &newLens)) ||
        FAILED(m_device->CreatePixelShader(panelBlob->GetBufferPointer(), panelBlob->GetBufferSize(), nullptr, &newPanel))) {
        return false;
    }

    m_vs = std::move(newVs);
    m_psKawaseDown = std::move(newDown);
    m_psKawaseUp = std::move(newUp);
    m_psLens = std::move(newLens);
    m_psPanel = std::move(newPanel);
    LogShaderEvent(std::string("Compiled shaders OK: ") + debugName);
    return true;
}

bool LiquidGlassLensEffect::LoadProfile() {
    if (m_profilePath.empty() || !FileExists(m_profilePath)) {
        return false;
    }
    try {
        std::ifstream ifs{ std::filesystem::path(m_profilePath) };
        if (!ifs.is_open()) {
            return false;
        }
        nlohmann::json j;
        ifs >> j;
        auto readF = [&](const char* key, float& dst, float lo, float hi) {
            if (j.contains(key) && j[key].is_number()) {
                dst = std::clamp(j[key].get<float>(), lo, hi);
            }
        };
        readF("bevelWidthPx", m_profile.bevelWidthPx, 2.0f, 36.0f);
        readF("refractStrengthPx", m_profile.refractStrengthPx, 0.0f, 48.0f);
        readF("centerZoom", m_profile.centerZoom, 1.0f, 1.25f);
        readF("dispersionRatio", m_profile.dispersionRatio, 0.0f, 0.60f);
        readF("protrudePx", m_profile.protrudePx, 0.0f, 16.0f);
        readF("specularIntensity", m_profile.specularIntensity, 0.0f, 2.0f);
        readF("innerTroughDarkness", m_profile.innerTroughDarkness, 0.0f, 0.55f);
        readF("stiffness", m_profile.stiffness, 80.0f, 900.0f);
        readF("damping", m_profile.damping, 8.0f, 80.0f);
        return true;
    } catch (...) {
        return false;
    }
}

bool LiquidGlassLensEffect::SaveProfile() const {
    if (m_profilePath.empty()) {
        return false;
    }
    try {
        nlohmann::json j;
        j["bevelWidthPx"] = m_profile.bevelWidthPx;
        j["refractStrengthPx"] = m_profile.refractStrengthPx;
        j["centerZoom"] = m_profile.centerZoom;
        j["dispersionRatio"] = m_profile.dispersionRatio;
        j["protrudePx"] = m_profile.protrudePx;
        j["specularIntensity"] = m_profile.specularIntensity;
        j["innerTroughDarkness"] = m_profile.innerTroughDarkness;
        j["stiffness"] = m_profile.stiffness;
        j["damping"] = m_profile.damping;

        const std::wstring tmpPath = m_profilePath + L".tmp";
        {
            std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                return false;
            }
            ofs << j.dump(2) << "\n";
        }
        return MoveFileExW(tmpPath.c_str(), m_profilePath.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    } catch (...) {
        return false;
    }
}

bool LiquidGlassLensEffect::TryHotReload(bool force) {
    if (!force && !m_autoHotReloadEnabled) {
        return false;
    }
    const ULONGLONG now = GetTickCount64();
    if (!force && (now - m_lastHotCheckMs < 1000)) {
        return false;
    }
    m_lastHotCheckMs = now;

    bool reloaded = false;
    FILETIME ft{};
    if (GetFileWriteTime(m_shaderPath, ft) &&
        (ft.dwLowDateTime != m_lastShaderFt.dwLowDateTime || ft.dwHighDateTime != m_lastShaderFt.dwHighDateTime)) {
        m_lastShaderFt = ft;
        if (CompileShadersFromFile(m_shaderPath)) {
            reloaded = true;
        }
    }
    if (GetFileWriteTime(m_profilePath, ft) &&
        (ft.dwLowDateTime != m_lastProfileFt.dwLowDateTime || ft.dwHighDateTime != m_lastProfileFt.dwHighDateTime)) {
        m_lastProfileFt = ft;
        if (LoadProfile()) {
            LogShaderEvent("Hot-reloaded glass_profile.json");
            reloaded = true;
        }
    }
    return reloaded;
}

void LiquidGlassLensEffect::SetBaseCapsule(float cxPx, float cyPx, float halfWPx, float halfHPx, float radiusPx, float dpiScale) {
    m_baseCx = cxPx;
    m_baseCy = cyPx;
    m_baseHalfW = std::max(1.0f, halfWPx);
    m_baseHalfH = std::max(1.0f, halfHPx);
    m_baseRadius = std::max(1.0f, radiusPx);
    m_dpiScale = std::max(0.5f, dpiScale);
}

void LiquidGlassLensEffect::SetTargetSize(UINT widthPx, UINT heightPx) {
    m_targetW = std::max(1u, widthPx);
    m_targetH = std::max(1u, heightPx);
}

bool LiquidGlassLensEffect::UpdatePhysics(float dt, std::optional<LensTarget> target) {
    const float clampedDt = std::clamp(dt, 0.0f, 0.05f);
    m_timeSec += clampedDt;

    if (target.has_value()) {
        if (!m_hasSnappedOnce || m_alphaSpring.value <= 0.01f) {
            m_x.Snap(target->centerX);
            m_y.Snap(target->centerY);
            m_w.Snap(target->width);
            m_h.Snap(target->height);
            m_scale.Snap(0.86f);
            m_hasSnappedOnce = true;
        }
        m_x.target = target->centerX;
        m_y.target = target->centerY;
        m_w.target = target->width;
        m_h.target = target->height;
        m_curRadius = target->cornerRadius;
        m_scale.target = 1.0f;
        m_alphaSpring.target = 1.0f;
    } else {
        m_scale.target = 0.88f;
        m_alphaSpring.target = 0.0f;
    }

    // Fixed 240Hz micro-substep spring integrator (consistent feel across 60/120/144/240Hz)
    constexpr float kSubstep = 1.0f / 240.0f;
    const float k = m_profile.stiffness;
    const float c = m_profile.damping;
    const float kAlpha = 420.0f;
    const float cAlpha = 32.0f;

    auto stepSpring = [](Spring1D& s, float h, float stiffness, float damping) {
        const float acc = (s.target - s.value) * stiffness - s.velocity * damping;
        s.velocity += acc * h;
        s.value += s.velocity * h;
    };

    m_accumDt = std::min(m_accumDt + clampedDt, 0.05f);
    while (m_accumDt >= kSubstep) {
        stepSpring(m_x, kSubstep, k, c);
        stepSpring(m_y, kSubstep, k, c);
        stepSpring(m_w, kSubstep, k, c);
        stepSpring(m_h, kSubstep, k, c);
        stepSpring(m_scale, kSubstep, kAlpha, cAlpha);
        stepSpring(m_alphaSpring, kSubstep, kAlpha, cAlpha);
        m_accumDt -= kSubstep;
    }

    m_curX = m_x.value;
    m_curY = m_y.value;
    m_curW = std::max(8.0f, m_w.value);
    m_curH = std::max(8.0f, m_h.value);
    m_velX = m_x.velocity;
    m_alpha = std::clamp(m_alphaSpring.value, 0.0f, 1.0f);

    auto settledPx = [](const Spring1D& s) {
        return std::fabs(s.velocity) < 0.01f && std::fabs(s.target - s.value) < 0.05f;
    };
    auto settledUnit = [](const Spring1D& s) {
        return std::fabs(s.velocity) < 0.002f && std::fabs(s.target - s.value) < 0.002f;
    };

    const bool allSettled = settledPx(m_x) && settledPx(m_y) && settledPx(m_w) &&
                            settledPx(m_h) && settledUnit(m_scale) && settledUnit(m_alphaSpring);
    if (allSettled) {
        m_x.Snap(m_x.target);
        m_y.Snap(m_y.target);
        m_w.Snap(m_w.target);
        m_h.Snap(m_h.target);
        m_scale.Snap(m_scale.target);
        m_alphaSpring.Snap(m_alphaSpring.target);
        m_curX = m_x.value;
        m_curY = m_y.value;
        m_curW = m_w.value;
        m_curH = m_h.value;
        m_velX = 0.0f;
        m_alpha = std::clamp(m_alphaSpring.value, 0.0f, 1.0f);
        m_accumDt = 0.0f;
        m_animating = false;
        return false;
    }

    m_animating = true;
    return true;
}

bool LiquidGlassLensEffect::EnsureKawaseTargets(UINT width, UINT height) {
    if (!m_device || width == 0 || height == 0) {
        return false;
    }
    if (m_kawaseBaseW == width && m_kawaseBaseH == height && m_kawaseTex[kKawaseLevels - 1]) {
        return true;
    }
    m_kawaseBaseW = 0;
    m_kawaseBaseH = 0;

    UINT w = width;
    UINT h = height;
    for (int i = 0; i < kKawaseLevels; ++i) {
        w = std::max(2u, w / 2u);
        h = std::max(2u, h / 2u);
        m_kawaseW[i] = w;
        m_kawaseH[i] = h;
        m_kawaseRTV[i].Reset();
        m_kawaseSRV[i].Reset();
        m_kawaseTex[i].Reset();

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_kawaseTex[i])) ||
            FAILED(m_device->CreateShaderResourceView(m_kawaseTex[i].Get(), nullptr, &m_kawaseSRV[i])) ||
            FAILED(m_device->CreateRenderTargetView(m_kawaseTex[i].Get(), nullptr, &m_kawaseRTV[i]))) {
            for (int k = 0; k < kKawaseLevels; ++k) {
                m_kawaseRTV[k].Reset();
                m_kawaseSRV[k].Reset();
                m_kawaseTex[k].Reset();
            }
            return false;
        }
    }
    m_kawaseBaseW = width;
    m_kawaseBaseH = height;
    return true;
}

void LiquidGlassLensEffect::RunDualKawaseBlur(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* srcSRV,
    ID3D11RenderTargetView* dstRTV,
    UINT width,
    UINT height)
{
    if (!ctx || !srcSRV || !dstRTV || !m_vs || !m_psKawaseDown || !m_psKawaseUp) {
        return;
    }
    if (!EnsureKawaseTargets(width, height)) {
        return;
    }

    auto drawPass = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* inSrv,
                        ID3D11RenderTargetView* outRtv, UINT srcW, UINT srcH, UINT dstW, UINT dstH, float offset) {
        ID3D11ShaderResourceView* nullSrv[2] = { nullptr, nullptr };
        ctx->PSSetShaderResources(0, 2, nullSrv);
        ctx->OMSetRenderTargets(1, &outRtv, nullptr);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH), 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(m_rsNoCull.Get());
        ctx->OMSetBlendState(m_bsOpaque.Get(), nullptr, 0xFFFFFFFF);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(m_kawaseCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* cb = static_cast<KawaseCBData*>(mapped.pData);
            // 传入源纹理半像素步长 1/srcW, 1/srcH，消除降采样双倍步长混叠与升采样半步长欠模糊
            cb->invTexSize[0] = 1.0f / static_cast<float>(std::max(1u, srcW));
            cb->invTexSize[1] = 1.0f / static_cast<float>(std::max(1u, srcH));
            cb->offset = offset;
            cb->pad0 = 0.0f;
            ctx->Unmap(m_kawaseCB.Get(), 0);
        }
        ID3D11Buffer* cbs[1] = { m_kawaseCB.Get() };
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11SamplerState* samps[1] = { m_linearClamp.Get() };
        ctx->PSSetSamplers(0, 1, samps);
        ctx->PSSetShaderResources(0, 1, &inSrv);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, nullSrv);
    };

    // 3-level downsample
    drawPass(m_psKawaseDown.Get(), srcSRV, m_kawaseRTV[0].Get(), width, height, m_kawaseW[0], m_kawaseH[0], 1.25f);
    drawPass(m_psKawaseDown.Get(), m_kawaseSRV[0].Get(), m_kawaseRTV[1].Get(), m_kawaseW[0], m_kawaseH[0], m_kawaseW[1], m_kawaseH[1], 1.5f);
    drawPass(m_psKawaseDown.Get(), m_kawaseSRV[1].Get(), m_kawaseRTV[2].Get(), m_kawaseW[1], m_kawaseH[1], m_kawaseW[2], m_kawaseH[2], 1.75f);

    // 3-level upsample back to full resolution dstRTV
    drawPass(m_psKawaseUp.Get(), m_kawaseSRV[2].Get(), m_kawaseRTV[1].Get(), m_kawaseW[2], m_kawaseH[2], m_kawaseW[1], m_kawaseH[1], 1.5f);
    drawPass(m_psKawaseUp.Get(), m_kawaseSRV[1].Get(), m_kawaseRTV[0].Get(), m_kawaseW[1], m_kawaseH[1], m_kawaseW[0], m_kawaseH[0], 1.25f);
    drawPass(m_psKawaseUp.Get(), m_kawaseSRV[0].Get(), dstRTV, m_kawaseW[0], m_kawaseH[0], width, height, 1.0f);
    ID3D11RenderTargetView* nullRtv[1] = { nullptr };
    ctx->OMSetRenderTargets(1, nullRtv, nullptr);
}

void LiquidGlassLensEffect::RunLightLiquidBlur(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* srcSRV,
    ID3D11RenderTargetView* dstRTV,
    UINT width,
    UINT height)
{
    if (!ctx || !srcSRV || !dstRTV || !m_vs || !m_psKawaseDown || !m_psKawaseUp) {
        return;
    }
    if (!EnsureKawaseTargets(width, height)) {
        return;
    }

    auto drawPass = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* inSrv,
                        ID3D11RenderTargetView* outRtv, UINT srcW, UINT srcH, UINT dstW, UINT dstH, float offset) {
        ID3D11ShaderResourceView* nullSrv[2] = { nullptr, nullptr };
        ctx->PSSetShaderResources(0, 2, nullSrv);
        ctx->OMSetRenderTargets(1, &outRtv, nullptr);

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(dstW), static_cast<float>(dstH), 0.0f, 1.0f };
        ctx->RSSetViewports(1, &vp);
        ctx->RSSetState(m_rsNoCull.Get());
        ctx->OMSetBlendState(m_bsOpaque.Get(), nullptr, 0xFFFFFFFF);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(m_vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(ctx->Map(m_kawaseCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            auto* cb = static_cast<KawaseCBData*>(mapped.pData);
            cb->invTexSize[0] = 1.0f / static_cast<float>(std::max(1u, srcW));
            cb->invTexSize[1] = 1.0f / static_cast<float>(std::max(1u, srcH));
            cb->offset = offset;
            cb->pad0 = 0.0f;
            ctx->Unmap(m_kawaseCB.Get(), 0);
        }
        ID3D11Buffer* cbs[1] = { m_kawaseCB.Get() };
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11SamplerState* samps[1] = { m_linearClamp.Get() };
        ctx->PSSetSamplers(0, 1, samps);
        ctx->PSSetShaderResources(0, 1, &inSrv);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 2, nullSrv);
    };

    // 仅 1 级极轻半分辨率连续柔化（约 3px 丝滑光学微柔）
    drawPass(m_psKawaseDown.Get(), srcSRV, m_kawaseRTV[0].Get(), width, height, m_kawaseW[0], m_kawaseH[0], 0.25f);
    drawPass(m_psKawaseUp.Get(), m_kawaseSRV[0].Get(), dstRTV, m_kawaseW[0], m_kawaseH[0], width, height, 0.20f);
    ID3D11RenderTargetView* nullRtv[1] = { nullptr };
    ctx->OMSetRenderTargets(1, nullRtv, nullptr);
}

void LiquidGlassLensEffect::Render(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* rawBackdropSRV,
    ID3D11ShaderResourceView* baseBarSRV,
    ID3D11RenderTargetView* outRTV)
{
    if (!ctx || !rawBackdropSRV || !baseBarSRV || !outRTV || !m_vs || !m_psLens) {
        return;
    }

    // Collect previous GPU timestamp query without stalling CPU
    if (m_queryInFlight && m_qDisjoint && m_qStart && m_qEnd) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (ctx->GetData(m_qDisjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
            UINT64 t0 = 0, t1 = 0;
            if (!dj.Disjoint && dj.Frequency > 0 &&
                ctx->GetData(m_qStart.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                ctx->GetData(m_qEnd.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                t1 >= t0) {
                m_lastGpuMs = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dj.Frequency));
            }
            m_queryInFlight = false;
        }
    }

    const bool startQuery = (!m_queryInFlight && m_qDisjoint && m_qStart && m_qEnd);
    if (startQuery) {
        ctx->Begin(m_qDisjoint.Get());
        ctx->End(m_qStart.Get());
    }

    // Volume-preserving velocity stretch: width up to +22%, height squashed by -40% of stretch ratio
    const float stretch = std::clamp(std::fabs(m_velX) / 2200.0f, 0.0f, 0.22f);
    const float sc = std::clamp(m_scale.value, 0.5f, 1.25f);
    const float protrudeTotal = 2.0f * m_profile.protrudePx * m_dpiScale;
    const float lensW = m_curW * (1.0f + stretch) * sc;
    const float lensH = (m_curH + protrudeTotal) * (1.0f - 0.40f * stretch) * sc;
    const float lensHalfW = lensW * 0.5f;
    const float lensHalfH = lensH * 0.5f;
    const float lensRad = std::min(m_curRadius * sc + m_profile.protrudePx * m_dpiScale * 0.5f,
                                   std::min(lensHalfW, lensHalfH));

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(ctx->Map(m_lensCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        auto* cb = static_cast<LensCBData*>(mapped.pData);
        cb->texSize[0] = static_cast<float>(m_targetW);
        cb->texSize[1] = static_cast<float>(m_targetH);
        cb->invSize[0] = 1.0f / static_cast<float>(m_targetW);
        cb->invSize[1] = 1.0f / static_cast<float>(m_targetH);
        cb->lensRect[0] = m_curX;
        cb->lensRect[1] = m_curY;
        cb->lensRect[2] = lensHalfW;
        cb->lensRect[3] = lensHalfH;
        cb->baseRect[0] = m_baseCx;
        cb->baseRect[1] = m_baseCy;
        cb->baseRect[2] = m_baseHalfW;
        cb->baseRect[3] = m_baseHalfH;
        cb->lensRadius = lensRad;
        cb->baseRadius = m_baseRadius;
        cb->bevelWidthPx = m_profile.bevelWidthPx;
        cb->refractStrengthPx = m_profile.refractStrengthPx;
        cb->centerZoom = m_profile.centerZoom;
        cb->dispersionRatio = m_profile.dispersionRatio;
        cb->specularIntensity = m_profile.specularIntensity;
        cb->innerTroughDarkness = m_profile.innerTroughDarkness;
        cb->velX = m_velX;
        cb->lensAlpha = m_alpha;
        cb->dpiScale = m_dpiScale;
        cb->timeSec = m_timeSec;
        ctx->Unmap(m_lensCB.Get(), 0);
    }

    ID3D11ShaderResourceView* nullSrv[2] = { nullptr, nullptr };
    ctx->PSSetShaderResources(0, 2, nullSrv);
    ctx->OMSetRenderTargets(1, &outRTV, nullptr);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(m_targetW), static_cast<float>(m_targetH), 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(m_rsNoCull.Get());
    ctx->OMSetBlendState(m_bsOpaque.Get(), nullptr, 0xFFFFFFFF);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->PSSetShader(m_psLens.Get(), nullptr, 0);

    ID3D11Buffer* cbs[1] = { m_lensCB.Get() };
    ctx->PSSetConstantBuffers(0, 1, cbs);
    ID3D11SamplerState* samps[1] = { m_linearClamp.Get() };
    ctx->PSSetSamplers(0, 1, samps);
    ID3D11ShaderResourceView* srvs[2] = { rawBackdropSRV, baseBarSRV };
    ctx->PSSetShaderResources(0, 2, srvs);

    ctx->Draw(3, 0);

    ctx->PSSetShaderResources(0, 2, nullSrv);
    ID3D11RenderTargetView* nullRtv[1] = { nullptr };
    ctx->OMSetRenderTargets(1, nullRtv, nullptr);
    if (startQuery) {
        ctx->End(m_qEnd.Get());
        ctx->End(m_qDisjoint.Get());
        m_queryInFlight = true;
    }
}

bool LiquidGlassLensEffect::RenderGlassPanel(
    ID3D11DeviceContext* ctx,
    ID3D11ShaderResourceView* rawBackdropSRV,
    ID3D11ShaderResourceView* blurredBackdropSRV,
    ID3D11RenderTargetView* outRTV,
    UINT targetW,
    UINT targetH,
    const GlassPanelParams& params)
{
    if (!ctx || !rawBackdropSRV || !outRTV || !m_vs || !m_psPanel || !m_panelCB || targetW == 0 || targetH == 0) {
        return false;
    }
    ID3D11ShaderResourceView* blurSrv = blurredBackdropSRV ? blurredBackdropSRV : rawBackdropSRV;

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(m_panelCB.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return false;
    }
    auto* cb = static_cast<PanelCBData*>(mapped.pData);
    cb->texSize[0] = static_cast<float>(targetW);
    cb->texSize[1] = static_cast<float>(targetH);
    cb->invSize[0] = 1.0f / static_cast<float>(targetW);
    cb->invSize[1] = 1.0f / static_cast<float>(targetH);
    cb->panelRect[0] = params.centerX;
    cb->panelRect[1] = params.centerY;
    cb->panelRect[2] = params.halfW;
    cb->panelRect[3] = params.halfH;
    cb->cornerRadius = params.cornerRadius;
    cb->refractHeight = params.refractionHeight * params.dpiScale;
    cb->refractAmount = params.refractionAmount * params.dpiScale;
    cb->depthEffect = params.depthEffect;
    cb->dispersion = params.dispersion;
    cb->saturation = params.saturation;
    cb->frostMix = params.frostMix;
    cb->specularIntensity = params.specularIntensity;
    cb->tintColor[0] = params.tintR;
    cb->tintColor[1] = params.tintG;
    cb->tintColor[2] = params.tintB;
    cb->tintColor[3] = params.tintA;
    cb->dpiScale = params.dpiScale;
    cb->opacity = params.opacity;
    cb->highlightAngle = params.highlightAngle;
    cb->pad0 = 0.0f;
    ctx->Unmap(m_panelCB.Get(), 0);

    ID3D11ShaderResourceView* nullSrv[2] = { nullptr, nullptr };
    ctx->PSSetShaderResources(0, 2, nullSrv);
    ctx->OMSetRenderTargets(1, &outRTV, nullptr);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(m_rsNoCull.Get());
    ctx->OMSetBlendState(
        params.additiveOverExisting ? m_bsPremulAlpha.Get() : m_bsOpaque.Get(),
        nullptr, 0xFFFFFFFF);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    ctx->PSSetShader(m_psPanel.Get(), nullptr, 0);

    ID3D11Buffer* cbs[1] = { m_panelCB.Get() };
    ctx->PSSetConstantBuffers(1, 1, cbs);
    ID3D11SamplerState* samps[1] = { m_linearClamp.Get() };
    ctx->PSSetSamplers(0, 1, samps);
    ID3D11ShaderResourceView* srvs[2] = { rawBackdropSRV, blurSrv };
    ctx->PSSetShaderResources(0, 2, srvs);

    ctx->Draw(3, 0);

    // Critical: always unbind SRVs and RTV so D2D BeginDraw on the same SwapChain never fails!
    ctx->PSSetShaderResources(0, 2, nullSrv);
    ID3D11RenderTargetView* nullRtv[1] = { nullptr };
    ctx->OMSetRenderTargets(1, nullRtv, nullptr);
    return true;
}

} // namespace lg
