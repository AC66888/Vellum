// LiquidGlass 2.0 Optical Refraction + Dual-Kawase Blur HLSL Shader
// Supports live hot-reload via LiquidGlassLensEffect::TryHotReload()

Texture2D g_tex0 : register(t0); // RawBackdropTex (unblurred wallpaper + WGC windows) or Kawase input
Texture2D g_tex1 : register(t1); // BaseBarTex (Dual-Kawase frosted capsule + unselected icons)
SamplerState g_linearClamp : register(s0);

cbuffer KawaseCB : register(b0)
{
    float2 g_invTexSize;
    float  g_offset;
    float  g_pad0;
};

cbuffer LensCB : register(b0)
{
    float2 g_texSize;
    float2 g_invSize;
    float4 g_lensRect;            // (centerX, centerY, halfW, halfH) in physical px
    float4 g_baseRect;            // (centerX, centerY, halfW, halfH) in physical px
    float  g_lensRadius;          // px
    float  g_baseRadius;          // px
    float  g_bevelWidthPx;        // default 14.0
    float  g_refractStrengthPx;   // default 16.0
    float  g_centerZoom;          // default 1.045
    float  g_dispersionRatio;     // default 0.15
    float  g_specularIntensity;   // default 0.85
    float  g_innerTroughDarkness; // default 0.16
    float  g_velX;                // px/s horizontal velocity (tilts specular +-12 deg)
    float  g_lensAlpha;           // 0..1 spring alpha
    float  g_dpiScale;
    float  g_timeSec;
};

struct VSOut
{
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

// Fullscreen triangle (no vertex buffer required)
VSOut VSMain(uint vid : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

// ===== Pass 1a: Dual-Kawase Downsample (5-tap) =====
float4 PSDualKawaseDown(VSOut i) : SV_TARGET
{
    float2 hp = g_invTexSize * (g_offset + 0.5);
    float4 sum = g_tex0.Sample(g_linearClamp, i.uv) * 4.0;
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x, -hp.y));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x, -hp.y));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x,  hp.y));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x,  hp.y));
    return sum * 0.125;
}

// ===== Pass 1b: Dual-Kawase Upsample (8-tap) =====
float4 PSDualKawaseUp(VSOut i) : SV_TARGET
{
    float2 hp = g_invTexSize * (g_offset + 0.5);
    float4 sum = 0.0;
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x * 2.0, 0.0));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x * 2.0, 0.0));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(0.0, -hp.y * 2.0));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(0.0,  hp.y * 2.0));
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x, -hp.y)) * 2.0;
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x, -hp.y)) * 2.0;
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2(-hp.x,  hp.y)) * 2.0;
    sum += g_tex0.Sample(g_linearClamp, i.uv + float2( hp.x,  hp.y)) * 2.0;
    return sum / 12.0;
}

// ===== Rounded Capsule Signed Distance Field =====
float sdRoundedBox(float2 p, float2 b, float r)
{
    float rr = min(r, min(b.x, b.y));
    float2 q = abs(p) - (b - rr);
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - rr;
}

float2 Rotate2D(float2 v, float rad)
{
    float s, c;
    sincos(rad, s, c);
    return float2(v.x * c - v.y * s, v.x * s + v.y * c);
}

// Interleaved Gradient Noise (1/255 dithering to eliminate dark glass banding)
float InterleavedGradientNoise(float2 pixelPos)
{
    float3 magic = float3(0.06711056, 0.00583715, 52.9829189);
    return frac(magic.z * frac(dot(pixelPos, magic.xy)));
}

// Sample composite scene at UV: inside base capsule blends BaseBarTex + RawBackdropTex;
// outside base capsule (protruding top/bottom lips) directly samples unblurred RawBackdropTex.
float3 SampleDualBackdrop(float2 uv, float insideBaseMask)
{
    float2 clampedUv = saturate(uv);
    float4 rawCol  = g_tex0.Sample(g_linearClamp, clampedUv);
    float4 baseCol = g_tex1.Sample(g_linearClamp, clampedUv);

    // BaseBarTex is premultiplied BGRA over transparent; composite it over RawBackdropTex
    float3 baseOverRaw = baseCol.rgb + rawCol.rgb * (1.0 - saturate(baseCol.a));
    // Inside base capsule: strong frosted capsule + crisp icon refraction; outside: pure unblurred backdrop
    return lerp(rawCol.rgb, lerp(rawCol.rgb, baseOverRaw, 0.88), insideBaseMask);
}

// ===== Pass 2: Liquid Glass 2.0 Optical Lens Shader =====
float4 PSLiquidGlassLens(VSOut i) : SV_TARGET
{
    float2 p = i.pos.xy;
    float4 baseOut = g_tex1.Sample(g_linearClamp, i.uv);

    if (g_lensAlpha <= 0.002 || g_lensRect.z <= 2.0 || g_lensRect.w <= 2.0)
    {
        return baseOut;
    }

    float dLens = sdRoundedBox(p - g_lensRect.xy, g_lensRect.zw, g_lensRadius);

    // Soft floating drop shadow directly underneath the protruding lens
    float shadowSpread = 10.0 * g_dpiScale;
    if (dLens > shadowSpread)
    {
        return baseOut;
    }

    float lensMask = saturate(0.5 - dLens);
    float2 shadowOff = float2(0.0, 2.5 * g_dpiScale);
    float dShadow = sdRoundedBox((p - shadowOff) - g_lensRect.xy, g_lensRect.zw, g_lensRadius);
    float shadowAlpha = (1.0 - smoothstep(0.0, shadowSpread, max(0.0, dShadow))) * 0.24 * g_lensAlpha * (1.0 - lensMask);

    if (lensMask <= 0.001)
    {
        // Composite soft drop shadow behind/underneath lens onto BaseBarTex
        float3 sc = baseOut.rgb * (1.0 - shadowAlpha);
        float sa = saturate(baseOut.a + shadowAlpha * (1.0 - baseOut.a));
        return float4(sc, sa);
    }

    // 1. Continuous curvature spherical surface normal from rounded-box SDF
    float bevel = max(2.0, g_bevelWidthPx * g_dpiScale);
    float edgeDist = max(0.0, -dLens);
    float t = saturate(edgeDist / bevel); // 0 at rim, 1 in flat crystal interior

    float eps = 1.0;
    float gx = sdRoundedBox((p + float2(eps, 0.0)) - g_lensRect.xy, g_lensRect.zw, g_lensRadius)
             - sdRoundedBox((p - float2(eps, 0.0)) - g_lensRect.xy, g_lensRect.zw, g_lensRadius);
    float gy = sdRoundedBox((p + float2(0.0, eps)) - g_lensRect.xy, g_lensRect.zw, g_lensRadius)
             - sdRoundedBox((p - float2(0.0, eps)) - g_lensRect.xy, g_lensRect.zw, g_lensRadius);
    float2 grad = normalize(float2(gx, gy) + float2(1e-5, 0.0));

    // Semi-circular smooth cross-section: sin(theta) = 1 - t (zero crease at t = 1)
    float sinTheta = 1.0 - t;
    float cosTheta = sqrt(max(0.0001, 1.0 - sinTheta * sinTheta));
    float3 N = normalize(float3(grad * sinTheta, cosTheta));

    // 2. Determine whether current pixel is inside base capsule or on protruding crystal lips
    float dBase = sdRoundedBox(p - g_baseRect.xy, g_baseRect.zw, g_baseRadius);
    float insideBase = saturate(0.5 - dBase);

    // 3. Center subtle convex zoom + physical refraction + restrained edge-only RGB dispersion
    float zoom = max(1.0, g_centerZoom);
    float2 zoomedPos = g_lensRect.xy + (p - g_lensRect.xy) / zoom;
    float2 baseUv = zoomedPos * g_invSize;

    float refractPx = g_refractStrengthPx * g_dpiScale;
    float2 refractVec = -N.xy * refractPx;

    // Strictly 0 dispersion in the center (t = 1), rising smoothly only on thick curved rim
    float edgeDispFactor = pow(1.0 - t, 2.2) * g_dispersionRatio;
    float2 uvR = baseUv + (refractVec * (1.0 + edgeDispFactor)) * g_invSize;
    float2 uvG = baseUv +  refractVec * g_invSize;
    float2 uvB = baseUv + (refractVec * (1.0 - edgeDispFactor)) * g_invSize;

    float3 colR = SampleDualBackdrop(uvR, insideBase);
    float3 colG = SampleDualBackdrop(uvG, insideBase);
    float3 colB = SampleDualBackdrop(uvB, insideBase);
    float3 refracted = float3(colR.r, colG.g, colB.b);

    // Subtle crystal clarity boost (slight contrast & saturation on refracted glass)
    float luma = dot(refracted, float3(0.299, 0.587, 0.114));
    refracted = lerp(float3(luma, luma, luma), refracted, 1.12);

    // 4. Inner glass thickness trough + Luma-adaptive compensation
    float troughBand = smoothstep(0.06, 0.34, t) * (1.0 - smoothstep(0.34, 0.88, t));
    float adaptiveDark = g_innerTroughDarkness * (0.75 + luma * 0.90);
    refracted *= (1.0 - troughBand * adaptiveDark);

    // Subtle dark-backdrop inner luminance lift so glass stays visible on pure black wallpapers
    float darkLift = (1.0 - luma) * 0.045 * (1.0 - t * 0.6);
    refracted += darkLift;

    // 5. Velocity-tilted dual-direction Fresnel specular highlights (+-12 deg max tilt)
    float tiltRad = clamp(g_velX / 1800.0, -1.0, 1.0) * 0.20943951; // 12 deg in rad
    float2 dirPrimary   = Rotate2D(normalize(float2(-0.60, -0.80)), tiltRad);
    float2 dirSecondary = Rotate2D(normalize(float2( 0.56,  0.83)), tiltRad);

    float fresnel = pow(1.0 - saturate(N.z), 2.35);
    float rimTight = pow(1.0 - t, 3.2);

    float spec1 = pow(saturate(dot(grad, dirPrimary)), 2.2) * (0.65 * fresnel + 0.55 * rimTight);
    float spec2 = pow(saturate(dot(grad, dirSecondary)), 2.6) * (0.38 * fresnel + 0.30 * rimTight);
    float rimGlow = fresnel * 0.14 * (1.0 + (1.0 - luma) * 0.35);

    float totalSpec = (spec1 + spec2 + rimGlow) * g_specularIntensity;
    float3 lensRgb = saturate(refracted + totalSpec);

    // 6. 1/255 InterleavedGradientNoise dithering to eliminate dark-glass banding
    float dither = (InterleavedGradientNoise(p) - 0.5) / 255.0;
    lensRgb = saturate(lensRgb + dither);

    // 7. Premultiplied blend of lens over BaseBarTex
    float a = lensMask * g_lensAlpha;
    float3 outRgb = lensRgb * a + baseOut.rgb * (1.0 - a);
    float  outA   = saturate(a + baseOut.a * (1.0 - a));
    return float4(outRgb, outA);
}

// ===== Pass 3: Full-Panel WebGL-Grade Liquid Glass Optical Shader =====
// Ported from martin65536/liquid-glass-webgl (RoundedRectRefractionWithDispersion + Dual-Side Specular Highlight)
cbuffer PanelCB : register(b1)
{
    float2 g_pTexSize;
    float2 g_pInvSize;
    float4 g_pRect;            // (centerX, centerY, halfW, halfH) in physical px
    float  g_pCornerRadius;    // physical px
    float  g_pRefractHeight;   // physical px
    float  g_pRefractAmount;   // physical px (negative = inward thick glass refraction)
    float  g_pDepthEffect;
    float  g_pDispersion;
    float  g_pSaturation;
    float  g_pFrostMix;
    float  g_pSpecularIntensity;
    float4 g_pTintColor;       // rgba surface glass tint
    float  g_pDpiScale;
    float  g_pOpacity;
    float  g_pHighlightAngle;
    float  g_pPad0;
};

float CircleMap(float x)
{
    float cx = clamp(x, 0.0, 0.9999);
    return 1.0 - sqrt(max(0.0, 1.0 - cx * cx));
}

// Analytical rounded-box gradient ported 1:1 from admin_page_v13.py grR()
float2 GradSdRoundedBox(float2 c, float2 h, float r)
{
    float2 q = abs(c) - (h - float2(r, r));
    if (q.x >= 0.0 || q.y >= 0.0)
    {
        float2 v = max(q, 0.0);
        float l = length(v);
        return (l < 1e-6) ? float2(0.0, 0.0) : sign(c) * (v / l);
    }
    float gx = step(q.y, q.x);
    return sign(c) * float2(gx, 1.0 - gx);
}

// 对标服务器 V13 / Apple Liquid Glass：内部连续 3px 丝滑微柔（零马赛克、零重影），弯曲折光边自动过渡到 100% 锐利折射
float3 SamplePanelBackdrop(float2 scPx, float sharpMix)
{
    float2 uv = clamp(scPx * g_pInvSize, 0.001, 0.999);
    float3 b = g_tex1.Sample(g_linearClamp, uv).rgb;
    if (sharpMix > 0.01)
    {
        float3 s = g_tex0.Sample(g_linearClamp, uv).rgb;
        return lerp(b, s, saturate(sharpMix));
    }
    return b;
}

// Ported 1:1 from admin_page_v13.py FS_GLASS (v7 · liquid)
float4 PSLiquidGlassPanel(VSOut i) : SV_TARGET
{
    float2 sc = i.pos.xy;
    float2 hs = max(g_pRect.zw, float2(2.0, 2.0));
    float2 p = sc - g_pRect.xy;
    float r = min(g_pCornerRadius, min(hs.x, hs.y));
    float sd = sdRoundedBox(p, hs, r);

    // 1. Soft floating drop shadow outside the glass capsule/panel (only for main outer panel, not nested search pill)
    float shadowSpread = 16.0 * g_pDpiScale;
    if (sd > shadowSpread)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    float ea = 1.0 - smoothstep(-0.55, 0.55, sd);
    float2 shadowOff = float2(0.0, 4.0 * g_pDpiScale);
    float dShadow = sdRoundedBox(p - shadowOff, hs, r);
    // g_pHighlightAngle < 0 标记内嵌子胶囊（如搜索框），去掉厚重外阴影
    float shadowWeight = (g_pHighlightAngle < 0.0) ? 0.06 : 0.28;
    float shadowA = (1.0 - smoothstep(0.0, shadowSpread, max(0.0, dShadow))) * shadowWeight * g_pOpacity * (1.0 - ea);
    if (ea <= 0.001)
    {
        return float4(0.0, 0.0, 0.0, shadowA);
    }

    // 2. Analytical SDF gradient + radial depthEffect
    float2 gr = GradSdRoundedBox(p, hs, min(r * 1.5, min(hs.x, hs.y)));
    float2 gSum = gr + g_pDepthEffect * ((length(p) > 1e-5) ? normalize(p) : float2(0.0, 0.0));
    float2 ngr = (length(gSum) > 1e-5) ? normalize(gSum) : gr;

    // 3. 对标 Apple Liquid Glass / 服务器 V13：丝滑微柔内芯 + 饱满 3D 凸透镜折光边缘 + 克制棱镜色散
    float3 col;
    float eb = 0.0;
    float rh = g_pRefractHeight;
    float ra = g_pRefractAmount;
    float2 baseSc = sc + p * (-0.018);
    float baseSharp = saturate(1.0 - g_pFrostMix);
    if (rh > 0.5 && (-sd) < rh)
    {
        float rimT = saturate(1.0 - (-min(sd, 0.0)) / rh);
        eb = CircleMap(rimT);
        float2 ro = eb * ra * ngr;
        float2 rsc = baseSc + ro;
        float sm = clamp(max(baseSharp, eb * 0.96), 0.0, 1.0);
        float effD = g_pDispersion;
        if (effD > 0.02)
        {
            float di = effD * clamp((p.x * p.y) / max(hs.x * hs.y, 1.0), -1.0, 1.0);
            float2 doff = ro * (di * 0.42);
            float3 sr = SamplePanelBackdrop(rsc + doff, sm);
            float3 sg = SamplePanelBackdrop(rsc, sm);
            float3 sb = SamplePanelBackdrop(rsc - doff, sm);
            col = float3(sr.r * 0.76 + sg.r * 0.24, sg.g, sb.b * 0.76 + sg.b * 0.24);
        }
        else
        {
            col = SamplePanelBackdrop(rsc, sm);
        }
    }
    else
    {
        col = SamplePanelBackdrop(baseSc, baseSharp);
    }

    // 4. Apple 液态玻璃色彩活力 + 亮暗自适应（天空不过曝、暗部不发死）
    float luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    col = saturate((lerp(float3(luma, luma, luma), col, g_pSaturation) - 0.5) * 1.04 + 0.505);
    float brightClamp = smoothstep(0.58, 0.95, luma) * 0.15;
    col *= (1.0 - brightClamp);
    col += (1.0 - luma) * 0.028;

    // 5. 3D 玻璃厚度暗槽（紧贴外高光内侧的微暗折射槽，让边缘呈现真实厚玻璃立体浮雕感而非扁平描边）
    if (eb > 0.01)
    {
        float trough = smoothstep(0.08, 0.42, eb) * smoothstep(0.96, 0.55, eb);
        col *= (1.0 - trough * 0.10);
    }

    // 6. 极淡深海冰青水晶透色 + 顶部柔和天光弯月面反光
    col = lerp(col, g_pTintColor.rgb, saturate(g_pTintColor.a));
    float topSheen = smoothstep(0.35, -1.0, p.y / max(hs.y, 1.0));
    col += float3(0.86, 0.95, 1.0) * (topSheen * topSheen * 0.045);

    // 7. 服务器 V13 同款克制虹彩棱镜折光带（仅在弯曲倒角显现极细微光学光泽）
    if (g_pDispersion > 0.02 && eb > 0.01)
    {
        float3 prismCol = float3(0.56 + 0.44 * ngr.x, 0.88, 0.64 - 0.36 * ngr.y);
        col = lerp(col, prismCol, saturate(eb * eb * g_pDispersion * 0.11));
    }

    // 8. Apple / V13 双层锐利液态高光边框（1.15px 切割晶边 + 45° 双侧高光 + 内折菲涅尔光晕）
    if (g_pSpecularIntensity > 0.01)
    {
        float borderPx = 1.15 * g_pDpiScale;
        float borderMask = 1.0 - smoothstep(0.0, borderPx, -sd);
        float rimBand = 1.0 - smoothstep(0.0, 2.8 * g_pDpiScale, -sd);
        float dl = dot(gr, normalize(float2(-0.72, -0.69)));
        float topEdge = saturate(-gr.y);
        float3 borderCol = float3(0.86, 0.96, 1.0);
        col = lerp(col, borderCol, borderMask * (0.30 + 0.38 * topEdge));
        float spec = (pow(max(dl, 0.0), 1.30) + pow(max(-dl, 0.0), 1.60) * 0.54) * rimBand * g_pSpecularIntensity;
        float innerGlow = exp(sd * 0.11 / max(0.5, g_pDpiScale)) * 0.058 * g_pSpecularIntensity;
        col += float3(0.92, 0.98, 1.0) * (spec * 0.64 + innerGlow);
    }

    // 8. 1/255 dithering
    float dither = (InterleavedGradientNoise(sc) - 0.5) / 255.0;
    col = saturate(col + dither);

    float outA = ea * g_pOpacity;
    return float4(col * outA, outA);
}
