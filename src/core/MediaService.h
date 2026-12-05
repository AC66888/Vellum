#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>

namespace lg {

class GraphicsDevice;

struct LyricLine {
    double timeSec = 0.0;
    std::wstring text;
};

struct MediaState {
    std::wstring title = L"未在播放媒体";
    std::wstring artist = L"等待系统媒体会话";
    bool isPlaying = false;
    bool hasSession = false;
    ID2D1Bitmap1* coverBitmap = nullptr;

    // SMTC 时间线（零轮询，本地高精度 QPC 推算）
    bool hasTimeline = false;
    double durationSec = 0.0;
    double anchorPosSec = 0.0;
    int64_t anchorQpc = 0;
    int64_t startTimeTicks = 0;
};

class MediaService {
public:
    static constexpr UINT kMsgMediaServiceUpdate = WM_APP + 150;

    MediaService() = default;
    ~MediaService();

    MediaService(const MediaService&) = delete;
    MediaService& operator=(const MediaService&) = delete;

    bool Initialize(GraphicsDevice& graphics, HWND hostHwnd, bool onlineLyricsEnabled = true);
    void Shutdown();

    void SetOnlineLyricsEnabled(bool enabled);
    bool IsOnlineLyricsEnabled() const { return m_onlineLyricsEnabled; }

    void OnHostMessage();
    void OnDeviceLost();
    void OnDeviceRestored();

    void AddListener(void* token, std::function<void()> callback);
    void RemoveListener(void* token);

    const MediaState& State() const { return m_state; }
    double CurrentPositionSec() const;
    bool HasLyrics() const { return !m_lyrics.empty(); }
    bool GetCurrentLyric(double posSec, std::wstring& outText, double& outSecondsToNext) const;

    void TrySkipPrevious();
    void TryTogglePlayPause();
    void TrySkipNext();
    void SeekToSeconds(double sec);

private:
    struct Bridge;

    void InitSmtcAsync();
    void AttachCurrentSession();
    void QuerySessionMediaAsync();
    void RefreshTimelineFromSession();
    void DecodeCoverBitmap(const std::vector<uint8_t>& bytes);
    void FetchLyricsAsync(const std::wstring& title, const std::wstring& artist);
    static std::vector<LyricLine> ParseLrc(const std::string& lrcUtf8);
    void NotifyListeners();

    GraphicsDevice* m_graphics = nullptr;
    HWND m_hostHwnd = nullptr;
    LARGE_INTEGER m_qpcFreq{};
    bool m_onlineLyricsEnabled = true;

    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_decodeContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_coverBitmap;
    std::vector<uint8_t> m_lastCoverBytes;

    MediaState m_state;
    std::wstring m_lastLyricTrackKey;
    std::vector<LyricLine> m_lyrics;
    std::shared_ptr<Bridge> m_bridge;

    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager m_sessionManager{ nullptr };
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession m_currentSession{ nullptr };
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::CurrentSessionChanged_revoker m_sessionChangedRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::MediaPropertiesChanged_revoker m_mediaPropsRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::PlaybackInfoChanged_revoker m_playbackInfoRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::TimelinePropertiesChanged_revoker m_timelineRevoker;

    std::vector<std::pair<void*, std::function<void()>>> m_listeners;
};

} // namespace lg
