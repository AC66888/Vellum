#pragma once

#include <d2d1_1.h>
#include <string>

namespace lg {

// Lucent 风格多套高质感磨砂/液态玻璃主题色板（所有底栏/菜单/弹窗共享单一数据源）
struct ThemePalette {
    const char* id = "frost";
    const wchar_t* label = L"Frost";
    bool isLight = true;       // 浅色主题（深色字）vs 深色主题（浅色字）
    bool isClearGlass = false; // true = 高通透液态玻璃折射模式

    // 胶囊/面板主体底色叠加（叠在 GPU Dual-Kawase 模糊底图之上）
    D2D1_COLOR_F surfaceFill{};
    float backdropAlpha = 0.92f;
    float frostMix = 0.72f;        // 给 HLSL RenderGlassPanel 用

    // 边框与高光
    D2D1_COLOR_F outerStroke{};
    D2D1_COLOR_F innerHighlightTop{};
    D2D1_COLOR_F innerHighlightBot{};
    D2D1_COLOR_F topSheen{};

    // 内部微胶囊（搜索框、媒体卡片、开关卡片）
    D2D1_COLOR_F subPillFill{};
    D2D1_COLOR_F subPillStroke{};
    D2D1_COLOR_F hoverFill{};
    D2D1_COLOR_F activeFill{};

    // 文字与图标
    D2D1_COLOR_F textPrimary{};
    D2D1_COLOR_F textSecondary{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F swatch{}; // 主题选择圆点预览色
};

inline ThemePalette GetThemePalette(const std::string& preset) {
    if (preset == "deep_teal") {
        ThemePalette p;
        p.id = "deep_teal";
        p.label = L"Deep Teal";
        p.isLight = false;
        p.isClearGlass = false;
        p.surfaceFill       = D2D1::ColorF(17.0f / 255.0f, 70.0f / 255.0f, 76.0f / 255.0f, 0.84f);
        p.backdropAlpha     = 0.88f;
        p.frostMix          = 0.78f;
        p.outerStroke       = D2D1::ColorF(0.03f, 0.16f, 0.18f, 0.52f);
        p.innerHighlightTop = D2D1::ColorF(0.68f, 0.96f, 0.98f, 0.28f);
        p.innerHighlightBot = D2D1::ColorF(0.68f, 0.96f, 0.98f, 0.05f);
        p.topSheen          = D2D1::ColorF(0.75f, 0.98f, 1.00f, 0.10f);
        p.subPillFill       = D2D1::ColorF(0.05f, 0.20f, 0.23f, 0.44f);
        p.subPillStroke     = D2D1::ColorF(0.68f, 0.96f, 0.98f, 0.18f);
        p.hoverFill         = D2D1::ColorF(0.82f, 0.98f, 1.00f, 0.16f);
        p.activeFill        = D2D1::ColorF(0.82f, 0.98f, 1.00f, 0.22f);
        p.textPrimary       = D2D1::ColorF(0.95f, 0.99f, 0.99f, 0.96f);
        p.textSecondary     = D2D1::ColorF(0.75f, 0.89f, 0.90f, 0.82f);
        p.accent            = D2D1::ColorF(0.28f, 0.86f, 0.84f, 0.98f);
        p.swatch            = D2D1::ColorF(0.11f, 0.45f, 0.48f, 1.00f);
        return p;
    }
    if (preset == "obsidian") {
        ThemePalette p;
        p.id = "obsidian";
        p.label = L"Obsidian";
        p.isLight = false;
        p.isClearGlass = false;
        p.surfaceFill       = D2D1::ColorF(20.0f / 255.0f, 22.0f / 255.0f, 28.0f / 255.0f, 0.82f);
        p.backdropAlpha     = 0.90f;
        p.frostMix          = 0.76f;
        p.outerStroke       = D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.50f);
        p.innerHighlightTop = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.22f);
        p.innerHighlightBot = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.03f);
        p.topSheen          = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.09f);
        p.subPillFill       = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.09f);
        p.subPillStroke     = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f);
        p.hoverFill         = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f);
        p.activeFill        = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.20f);
        p.textPrimary       = D2D1::ColorF(0.96f, 0.97f, 0.99f, 0.96f);
        p.textSecondary     = D2D1::ColorF(0.72f, 0.76f, 0.83f, 0.84f);
        p.accent            = D2D1::ColorF(0.38f, 0.74f, 1.00f, 0.98f);
        p.swatch            = D2D1::ColorF(0.14f, 0.15f, 0.19f, 1.00f);
        return p;
    }
    if (preset == "sand") {
        ThemePalette p;
        p.id = "sand";
        p.label = L"Warm Sand";
        p.isLight = true;
        p.isClearGlass = false;
        p.surfaceFill       = D2D1::ColorF(232.0f / 255.0f, 224.0f / 255.0f, 212.0f / 255.0f, 0.86f);
        p.backdropAlpha     = 0.86f;
        p.frostMix          = 0.76f;
        p.outerStroke       = D2D1::ColorF(0.32f, 0.27f, 0.22f, 0.24f);
        p.innerHighlightTop = D2D1::ColorF(1.00f, 0.99f, 0.97f, 0.68f);
        p.innerHighlightBot = D2D1::ColorF(0.65f, 0.58f, 0.50f, 0.14f);
        p.topSheen          = D2D1::ColorF(1.00f, 0.99f, 0.96f, 0.26f);
        p.subPillFill       = D2D1::ColorF(0.26f, 0.21f, 0.16f, 0.08f);
        p.subPillStroke     = D2D1::ColorF(0.28f, 0.23f, 0.18f, 0.14f);
        p.hoverFill         = D2D1::ColorF(0.22f, 0.18f, 0.14f, 0.10f);
        p.activeFill        = D2D1::ColorF(0.22f, 0.18f, 0.14f, 0.16f);
        p.textPrimary       = D2D1::ColorF(0.14f, 0.12f, 0.10f, 0.95f);
        p.textSecondary     = D2D1::ColorF(0.36f, 0.32f, 0.27f, 0.86f);
        p.accent            = D2D1::ColorF(0.20f, 0.45f, 0.72f, 0.96f);
        p.swatch            = D2D1::ColorF(0.84f, 0.78f, 0.70f, 1.00f);
        return p;
    }
    if (preset == "clear") {
        ThemePalette p;
        p.id = "clear";
        p.label = L"Clear Glass";
        p.isLight = false;
        p.isClearGlass = true;
        p.surfaceFill       = D2D1::ColorF(22.0f / 255.0f, 26.0f / 255.0f, 34.0f / 255.0f, 0.34f);
        p.backdropAlpha     = 0.98f;
        p.frostMix          = 0.26f;
        p.outerStroke       = D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.34f);
        p.innerHighlightTop = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.44f);
        p.innerHighlightBot = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.10f);
        p.topSheen          = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.18f);
        p.subPillFill       = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f);
        p.subPillStroke     = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.26f);
        p.hoverFill         = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.18f);
        p.activeFill        = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.25f);
        p.textPrimary       = D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.98f);
        p.textSecondary     = D2D1::ColorF(0.84f, 0.88f, 0.94f, 0.88f);
        p.accent            = D2D1::ColorF(0.45f, 0.80f, 1.00f, 0.98f);
        p.swatch            = D2D1::ColorF(0.76f, 0.89f, 0.99f, 0.92f);
        return p;
    }

    // 默认：Frost（霜白高可读磨砂，贴近 Lucent 浅色默认质感）
    ThemePalette p;
    p.id = "frost";
    p.label = L"Frost";
    p.isLight = true;
    p.isClearGlass = false;
    p.surfaceFill       = D2D1::ColorF(238.0f / 255.0f, 240.0f / 255.0f, 244.0f / 255.0f, 0.84f);
    p.backdropAlpha     = 0.90f;
    p.frostMix          = 0.74f;
    p.outerStroke       = D2D1::ColorF(0.18f, 0.21f, 0.26f, 0.22f);
    p.innerHighlightTop = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.78f);
    p.innerHighlightBot = D2D1::ColorF(0.55f, 0.60f, 0.68f, 0.16f);
    p.topSheen          = D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.30f);
    p.subPillFill       = D2D1::ColorF(0.12f, 0.15f, 0.20f, 0.075f);
    p.subPillStroke     = D2D1::ColorF(0.15f, 0.18f, 0.24f, 0.13f);
    p.hoverFill         = D2D1::ColorF(0.12f, 0.15f, 0.22f, 0.09f);
    p.activeFill        = D2D1::ColorF(0.12f, 0.15f, 0.22f, 0.15f);
    p.textPrimary       = D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.95f);
    p.textSecondary     = D2D1::ColorF(0.32f, 0.36f, 0.43f, 0.86f);
    p.accent            = D2D1::ColorF(0.15f, 0.46f, 0.88f, 0.96f);
    p.swatch            = D2D1::ColorF(0.92f, 0.94f, 0.97f, 1.00f);
    return p;
}

} // namespace lg
