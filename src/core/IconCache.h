#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <string>
#include <unordered_map>

namespace lg {

struct ResolvedAppInfo {
    std::wstring displayName;
    std::wstring targetPath;
    std::wstring args;
    std::wstring iconPath;
    int iconIndex = 0;
};

class IconCache {
public:
    IconCache() = default;
    ~IconCache() = default;

    IconCache(const IconCache&) = delete;
    IconCache& operator=(const IconCache&) = delete;

    static bool ResolveDroppedFile(const std::wstring& filePath, ResolvedAppInfo& outInfo);
    static Microsoft::WRL::ComPtr<ID2D1Bitmap1> CreateBitmapFromHIcon(
        ID2D1DeviceContext* d2dContext,
        IWICImagingFactory* wicFactory,
        HICON hIcon,
        UINT targetSize);

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> GetIconBitmap(
        ID2D1DeviceContext* d2dContext,
        IWICImagingFactory* wicFactory,
        const std::wstring& appPath,
        const std::wstring& iconPath,
        int iconIndex,
        UINT targetSize = 64);

    void Evict(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex);
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> GetCachedByAppKey(const std::wstring& appKey) const;
    void PutCachedByAppKey(const std::wstring& appKey, Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp);
    void EvictByAppKey(const std::wstring& appKey);
    void Clear();
    size_t Size() const { return m_cache.size(); }

    static std::wstring MakeCacheKey(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex, UINT targetSize = 64);

private:
    static constexpr size_t kMaxCacheEntries = 256;
    static HICON ExtractHighResIcon(const std::wstring& appPath, const std::wstring& iconPath, int iconIndex, bool& outIsFallback);
    void TrimIfNeeded();

    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> m_cache;
    std::unordered_map<std::wstring, uint64_t> m_lastUsed;
    uint64_t m_accessSeq = 0;
};

} // namespace lg
