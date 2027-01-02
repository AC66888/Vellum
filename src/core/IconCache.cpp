#include "core/IconCache.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <commoncontrols.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <vector>

namespace lg {

using Microsoft::WRL::ComPtr;

namespace {

// 将 WIC 位图的有效非透明像素区域裁剪并居中缩放到目标尺寸（88% 光学视框），消除不同应用图标留白不均的问题
ComPtr<ID2D1Bitmap1> NormalizeAndCreateD2DBitmap(
    ID2D1DeviceContext* d2dContext,
    IWICImagingFactory* wicFactory,
    IWICBitmapSource* source,
    UINT targetSize) {
    if (!d2dContext || !wicFactory || !source || targetSize == 0) {
        return nullptr;
    }

    ComPtr<IWICFormatConverter> preConv;
    if (FAILED(wicFactory->CreateFormatConverter(&preConv))) {
        return nullptr;
    }
    if (FAILED(preConv->Initialize(
            source,
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    UINT srcW = 0;
    UINT srcH = 0;
    if (FAILED(preConv->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return nullptr;
    }

    const UINT stride = srcW * 4;
    std::vector<BYTE> pixels(static_cast<size_t>(stride) * srcH);
    if (FAILED(preConv->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
        return nullptr;
    }

    // 扫描非透明像素的最小外接矩形
    UINT minX = srcW;
    UINT minY = srcH;
    UINT maxX = 0;
    UINT maxY = 0;
    bool foundOpaque = false;

    for (UINT y = 0; y < srcH; ++y) {
        const BYTE* row = pixels.data() + static_cast<size_t>(y) * stride;
        for (UINT x = 0; x < srcW; ++x) {
            if (row[x * 4 + 3] > 12) {
                minX = std::min(minX, x);
                minY = std::min(minY, y);
                maxX = std::max(maxX, x);
                maxY = std::max(maxY, y);
                foundOpaque = true;
            }
        }
    }

    ComPtr<IWICBitmap> memBmp;
    if (FAILED(wicFactory->CreateBitmapFromMemory(
            srcW,
            srcH,
            GUID_WICPixelFormat32bppPBGRA,
            stride,
            static_cast<UINT>(pixels.size()),
            pixels.data(),
            &memBmp))) {
        return nullptr;
    }

    ComPtr<IWICBitmapSource> croppedSource = memBmp;
    UINT cropW = srcW;
    UINT cropH = srcH;

    if (foundOpaque && maxX >= minX && maxY >= minY) {
        UINT bw = maxX - minX + 1;
        UINT bh = maxY - minY + 1;
        // 仅当存在明显多余透明边距时才裁剪，保持等比正方形视框
        UINT side = std::max(bw, bh);
        int cx = static_cast<int>(minX + bw / 2);
        int cy = static_cast<int>(minY + bh / 2);
        int half = static_cast<int>((side + 1) / 2);
        int left = std::clamp(cx - half, 0, static_cast<int>(srcW - 1));
        int top = std::clamp(cy - half, 0, static_cast<int>(srcH - 1));
        int right = std::clamp(left + static_cast<int>(side), left + 1, static_cast<int>(srcW));
        int bottom = std::clamp(top + static_cast<int>(side), top + 1, static_cast<int>(srcH));

        WICRect rc{ left, top, right - left, bottom - top };
        ComPtr<IWICBitmapClipper> clipper;
        if (SUCCEEDED(wicFactory->CreateBitmapClipper(&clipper)) &&
            SUCCEEDED(clipper->Initialize(memBmp.Get(), &rc))) {
            croppedSource = clipper;
            cropW = static_cast<UINT>(rc.Width);
            cropH = static_cast<UINT>(rc.Height);
        }
    }

    // 留出 6% 四周统一光学边距（88% 视框填充），所有应用图标视觉大小高度一致
    const UINT innerSize = std::max(static_cast<UINT>(std::lround(targetSize * 0.88)), 1u);
    UINT scaledW = innerSize;
    UINT scaledH = innerSize;
    if (cropW > cropH) {
        scaledH = std::max(static_cast<UINT>(std::lround(static_cast<double>(innerSize) * cropH / cropW)), 1u);
    } else if (cropH > cropW) {
        scaledW = std::max(static_cast<UINT>(std::lround(static_cast<double>(innerSize) * cropW / cropH)), 1u);
    }

    ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wicFactory->CreateBitmapScaler(&scaler))) {
        return nullptr;
    }
    if (FAILED(scaler->Initialize(croppedSource.Get(), scaledW, scaledH, WICBitmapInterpolationModeHighQualityCubic))) {
        return nullptr;
    }

    const UINT dstStride = targetSize * 4;
    std::vector<BYTE> canvas(static_cast<size_t>(dstStride) * targetSize, 0);
    std::vector<BYTE> scaledBuf(static_cast<size_t>(scaledW) * 4 * scaledH);
    if (FAILED(scaler->CopyPixels(nullptr, scaledW * 4, static_cast<UINT>(scaledBuf.size()), scaledBuf.data()))) {
        return nullptr;
    }

    // 若图标为不透明硬直角方形（检测内缩 5% 处的四角像素，兼容带 1~2px 抗锯齿边的老式/现代方形图标），
    // 自动施加 macOS 风格 24% 抗锯齿圆角遮罩
    auto alphaAt = [&](UINT x, UINT y) -> BYTE {
        x = std::min(x, scaledW - 1);
        y = std::min(y, scaledH - 1);
        return scaledBuf[(static_cast<size_t>(y) * scaledW + x) * 4 + 3];
    };
    const UINT probe = std::max(1u, std::min(scaledW, scaledH) / 20u);
    if (scaledW >= 16 && scaledH >= 16 &&
        alphaAt(probe, probe) > 180 && alphaAt(scaledW - 1 - probe, probe) > 180 &&
        alphaAt(probe, scaledH - 1 - probe) > 180 && alphaAt(scaledW - 1 - probe, scaledH - 1 - probe) > 180) {
        const float r = static_cast<float>(std::min(scaledW, scaledH)) * 0.24f;
        const float fw = static_cast<float>(scaledW);
        const float fh = static_cast<float>(scaledH);
        for (UINT y = 0; y < scaledH; ++y) {
            float py = static_cast<float>(y) + 0.5f;
            float dy = 0.0f;
            if (py < r) dy = r - py;
            else if (py > fh - r) dy = py - (fh - r);
            if (dy == 0.0f) continue;

            BYTE* row = scaledBuf.data() + static_cast<size_t>(y) * scaledW * 4;
            for (UINT x = 0; x < scaledW; ++x) {
                float px = static_cast<float>(x) + 0.5f;
                float dx = 0.0f;
                if (px < r) dx = r - px;
                else if (px > fw - r) dx = px - (fw - r);
                if (dx == 0.0f) continue;

                float dist = std::sqrt(dx * dx + dy * dy);
                if (dist > r - 0.5f) {
                    float cov = std::clamp(r + 0.5f - dist, 0.0f, 1.0f);
                    BYTE* p = row + x * 4;
                    p[0] = static_cast<BYTE>(std::lround(p[0] * cov));
                    p[1] = static_cast<BYTE>(std::lround(p[1] * cov));
                    p[2] = static_cast<BYTE>(std::lround(p[2] * cov));
                    p[3] = static_cast<BYTE>(std::lround(p[3] * cov));
                }
            }
        }
    }

    const UINT offX = (targetSize - scaledW) / 2;
    const UINT offY = (targetSize - scaledH) / 2;
    for (UINT y = 0; y < scaledH; ++y) {
        std::memcpy(
            canvas.data() + static_cast<size_t>(offY + y) * dstStride + static_cast<size_t>(offX) * 4,
            scaledBuf.data() + static_cast<size_t>(y) * scaledW * 4,
            static_cast<size_t>(scaledW) * 4);
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    ComPtr<ID2D1Bitmap1> d2dBitmap;
    if (FAILED(d2dContext->CreateBitmap(D2D1::SizeU(targetSize, targetSize), canvas.data(), dstStride, &props, &d2dBitmap))) {
        return nullptr;
    }
    return d2dBitmap;
}

ComPtr<ID2D1Bitmap1> TryExtractViaShellItemFactory(
    ID2D1DeviceContext* d2dContext,
    IWICImagingFactory* wicFactory,
    const std::wstring& path,
    UINT targetSize) {
    if (!d2dContext || !wicFactory || path.empty() || !PathFileExistsW(path.c_str())) {
        return nullptr;
    }

    ComPtr<IShellItemImageFactory> factory;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) {
        return nullptr;
    }

    HBITMAP hBmp = nullptr;
    SIZE reqSize{ 256, 256 };
    HRESULT hr = factory->GetImage(reqSize, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hBmp);
    if (FAILED(hr) || !hBmp) {
        return nullptr;
    }

    ComPtr<IWICBitmap> wicBmp;
    hr = wicFactory->CreateBitmapFromHBITMAP(hBmp, nullptr, WICBitmapUseAlpha, &wicBmp);
    DeleteObject(hBmp); // 立即释放 GDI HBITMAP 句柄

    if (FAILED(hr) || !wicBmp) {
        return nullptr;
    }

    return NormalizeAndCreateD2DBitmap(d2dContext, wicFactory, wicBmp.Get(), targetSize);
}

} // namespace

bool IconCache::ResolveDroppedFile(const std::wstring& filePath, ResolvedAppInfo& outInfo) {
    if (filePath.empty() || !PathFileExistsW(filePath.c_str())) {
        return false;
    }

    std::filesystem::path p(filePath);
    std::wstring ext = p.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

    outInfo = {};
    outInfo.displayName = p.stem().wstring();
    outInfo.targetPath = filePath;

    if (ext == L".lnk") {
        ComPtr<IShellLinkW> shellLink;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink)))) {
            ComPtr<IPersistFile> persistFile;
            if (SUCCEEDED(shellLink.As(&persistFile)) &&
                SUCCEEDED(persistFile->Load(filePath.c_str(), STGM_READ))) {
                wchar_t target[MAX_PATH]{};
                WIN32_FIND_DATAW fd{};
                if (SUCCEEDED(shellLink->GetPath(target, MAX_PATH, &fd, SLGP_RAWPATH)) && target[0] != L'\0') {
                    wchar_t expanded[MAX_PATH]{};
                    if (ExpandEnvironmentStringsW(target, expanded, MAX_PATH) > 0 && PathFileExistsW(expanded)) {
                        outInfo.targetPath = expanded;
                    } else if (PathFileExistsW(target)) {
                        outInfo.targetPath = target;
                    }
                }

                wchar_t args[1024]{};
                if (SUCCEEDED(shellLink->GetArguments(args, ARRAYSIZE(args))) && args[0] != L'\0') {
                    outInfo.args = args;
                }

                wchar_t iconLoc[MAX_PATH]{};
                int iconIdx = 0;
                if (SUCCEEDED(shellLink->GetIconLocation(iconLoc, MAX_PATH, &iconIdx)) && iconLoc[0] != L'\0') {
                    wchar_t expandedIcon[MAX_PATH]{};
                    if (ExpandEnvironmentStringsW(iconLoc, expandedIcon, MAX_PATH) > 0 && PathFileExistsW(expandedIcon)) {
                        outInfo.iconPath = expandedIcon;
                        outInfo.iconIndex = iconIdx;
                    }
                }
            }
        }
    } else if (ext == L".url") {
        wchar_t iconFile[MAX_PATH]{};
        GetPrivateProfileStringW(L"InternetShortcut", L"IconFile", L"", iconFile, MAX_PATH, filePath.c_str());
        if (iconFile[0] != L'\0') {
            wchar_t expandedIcon[MAX_PATH]{};
            if (ExpandEnvironmentStringsW(iconFile, expandedIcon, MAX_PATH) > 0 && PathFileExistsW(expandedIcon)) {
                outInfo.iconPath = expandedIcon;
                outInfo.iconIndex = static_cast<int>(GetPrivateProfileIntW(L"InternetShortcut", L"IconIndex", 0, filePath.c_str()));
            }
        }
    }

    return true;
}

std::wstring IconCache::MakeCacheKey(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex, UINT targetSize) {
    std::wstring key = iconPath.empty() ? appPath : iconPath;
    std::transform(key.begin(), key.end(), key.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    key.push_back(L'|');
    key += std::to_wstring(iconIndex);
    key.push_back(L'|');
    key += std::to_wstring(targetSize);
    return key;
}

HICON IconCache::ExtractHighResIcon(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex, bool& outIsFallback) {
    outIsFallback = false;
    HICON hIcon = nullptr;
    UINT iconId = 0;

    const std::wstring& source = (!iconPath.empty() && PathFileExistsW(iconPath.c_str())) ? iconPath : appPath;
    if (PrivateExtractIconsW(source.c_str(), iconIndex, 256, 256, &hIcon, &iconId, 1, LR_DEFAULTCOLOR) >= 1 && hIcon) {
        return hIcon;
    }

    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(appPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX)) {
        ComPtr<IImageList> imageList;
        if (SUCCEEDED(SHGetImageList(SHIL_JUMBO, IID_PPV_ARGS(&imageList))) ||
            SUCCEEDED(SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&imageList)))) {
            if (SUCCEEDED(imageList->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &hIcon)) && hIcon) {
                return hIcon;
            }
        }
    }

    if (SHGetFileInfoW(appPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        return sfi.hIcon;
    }

    outIsFallback = true;
    return CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
}

void IconCache::TrimIfNeeded() {
    while (m_cache.size() >= kMaxCacheEntries) {
        auto oldest = m_cache.end();
        uint64_t oldestSeq = UINT64_MAX;
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
            auto lit = m_lastUsed.find(it->first);
            const uint64_t seq = (lit != m_lastUsed.end()) ? lit->second : 0;
            if (seq < oldestSeq) {
                oldestSeq = seq;
                oldest = it;
            }
        }
        if (oldest == m_cache.end()) {
            break;
        }
        m_lastUsed.erase(oldest->first);
        m_cache.erase(oldest);
    }
}

ComPtr<ID2D1Bitmap1> IconCache::CreateBitmapFromHIcon(
    ID2D1DeviceContext* d2dContext,
    IWICImagingFactory* wicFactory,
    HICON hIcon,
    UINT targetSize) {
    if (!d2dContext || !wicFactory || !hIcon) {
        return nullptr;
    }

    ComPtr<IWICBitmap> wicBitmap;
    if (FAILED(wicFactory->CreateBitmapFromHICON(hIcon, &wicBitmap))) {
        return nullptr;
    }

    return NormalizeAndCreateD2DBitmap(d2dContext, wicFactory, wicBitmap.Get(), targetSize);
}

ComPtr<ID2D1Bitmap1> IconCache::GetIconBitmap(
    ID2D1DeviceContext* d2dContext,
    IWICImagingFactory* wicFactory,
    const std::wstring& appPath,
    const std::wstring& iconPath,
    int iconIndex,
    UINT targetSize) {
    std::wstring key = MakeCacheKey(appPath, iconPath, iconIndex, targetSize);
    auto it = m_cache.find(key);
    if (it != m_cache.end() && it->second) {
        m_lastUsed[key] = ++m_accessSeq;
        return it->second;
    }

    ComPtr<ID2D1Bitmap1> bmp;
    bool isFallback = false;
    // 优先使用 Win10/11 原生 IShellItemImageFactory（完美支持 UWP/Modern/高分图标）
    if (iconPath.empty()) {
        bmp = TryExtractViaShellItemFactory(d2dContext, wicFactory, appPath, targetSize);
    }

    if (!bmp) {
        HICON hIcon = ExtractHighResIcon(appPath, iconPath, iconIndex, isFallback);
        if (hIcon) {
            bmp = CreateBitmapFromHIcon(d2dContext, wicFactory, hIcon, targetSize);
            DestroyIcon(hIcon);
        }
    }

    // 提取失败回退到通用 IDI_APPLICATION 时不永久污染缓存，下次允许重试
    if (bmp && !isFallback) {
        TrimIfNeeded();
        m_cache[key] = bmp;
        m_lastUsed[key] = ++m_accessSeq;
    }
    return bmp;
}

void IconCache::Evict(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex) {
    std::wstring prefix = iconPath.empty() ? appPath : iconPath;
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    prefix.push_back(L'|');
    prefix += std::to_wstring(iconIndex);
    prefix.push_back(L'|');
    for (auto it = m_cache.begin(); it != m_cache.end(); ) {
        if (it->first.rfind(prefix, 0) == 0) {
            m_lastUsed.erase(it->first);
            it = m_cache.erase(it);
        } else {
            ++it;
        }
    }
}

ComPtr<ID2D1Bitmap1> IconCache::GetCachedByAppKey(const std::wstring& appKey) const {
    if (appKey.empty()) return nullptr;
    auto it = m_cache.find(L"appkey:" + appKey);
    return (it != m_cache.end()) ? it->second : nullptr;
}

void IconCache::PutCachedByAppKey(const std::wstring& appKey, ComPtr<ID2D1Bitmap1> bmp) {
    if (!appKey.empty() && bmp) {
        TrimIfNeeded();
        const std::wstring k = L"appkey:" + appKey;
        m_cache[k] = std::move(bmp);
        m_lastUsed[k] = ++m_accessSeq;
    }
}

void IconCache::EvictByAppKey(const std::wstring& appKey) {
    if (!appKey.empty()) {
        const std::wstring k = L"appkey:" + appKey;
        m_cache.erase(k);
        m_lastUsed.erase(k);
    }
}

void IconCache::Clear() {
    m_cache.clear();
    m_lastUsed.clear();
}

} // namespace lg
