#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>

#include "core/LrcParser.h"

namespace lg {

class GraphicsDevice;

struct MediaState {
    std::wstring title = L"未在播放媒体";
    std::wstring artist = L"等待系统媒体会话";
    bool isPlaying = false;
    bool hasSession = false;
    ID2D1Bitmap1* coverBitmap = nullptr;
    D2D1_COLOR_F coverAccent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
    bool hasCoverAccent = false;

    // SMTC 时间线（零轮询，本地高精度 QPC + LastUpdatedTime 推算）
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

    bool Initialize(GraphicsDevice& graphics, HWND hostHwnd, bool onlineLyricsEnabled = true, bool enableNcmCdpSync = false);
    void Shutdown();

    void SetOnlineLyricsEnabled(bool enabled);
    bool IsOnlineLyricsEnabled() const { return m_onlineLyricsEnabled; }
    void SetNcmCdpSyncEnabled(bool enabled);
    bool IsNcmCdpSyncEnabled() const { return m_enableNcmCdpSync; }
    void SetLyricsWhitelistBrowsers(bool enabled);
    bool IsLyricsWhitelistBrowsers() const { return m_lyricsWhitelistBrowsers; }
    void SetLyricsShowTranslation(bool enabled);
    bool IsLyricsShowTranslation() const { return m_lyricsShowTranslation; }
    void SetLyricsOffsetMs(int offsetMs);
    int LyricsOffsetMs() const { return m_lyricsOffsetMs; }
    int ClearLyricsCache();
    void ForceRefetchLyrics();

    // 公开静态解析器供单元测试与模块调用（支持 [offset:ms]、增强逐字清洗及双语合并）
    static std::vector<LyricLine> ParseLrc(const std::string& lrcUtf8);
    static void MergeTranslationLrc(std::vector<LyricLine>& baseLyrics, const std::string& tlyricUtf8);

    void OnHostMessage();
    void OnDeviceLost();
    void OnDeviceRestored();

    void AddListener(void* token, std::function<void()> callback);
    void RemoveListener(void* token);

    const MediaState& State() const { return m_state; }
    double CurrentPositionSec() const;
    bool IsLyricsEligibleSession() const;
    bool HasLyrics() const { return !m_lyrics.empty(); }
    bool GetCurrentLyric(double posSec, std::wstring& outText, double& outSecondsToNext) const;
    bool GetLyricWindow(
        double posSec,
        std::wstring& outPrev,
        std::wstring& outCurr,
        std::wstring& outNext,
        int& outCurrIndex,
        double& outSecondsToNext) const;
    bool GetLyricTiming(
        double posSec,
        std::wstring& outCurr,
        std::wstring& outNext,
        int& outCurrIndex,
        double& outLineProgress,
        std::wstring* outCurrTranslation = nullptr) const;
    // 返回 5 行级联歌词：[curr-2, curr-1, curr, curr+1, curr+2] 及本句扫光进度
    bool GetLyricStage5(
        double posSec,
        std::wstring outLines[5],
        int& outCurrIndex,
        double& outLineProgress) const;

    void TrySkipPrevious();
    void TryTogglePlayPause();
    void TrySkipNext();
    void SeekToSeconds(double sec);
    void PollSessionState();
    int SessionCount() const;
    void CycleNextSession();
    void UnlockPinnedSession();
    bool IsSessionPinned() const { return !m_pinnedAppId.empty(); }
    std::wstring CurrentSourceLabel() const;
    bool ActivateCurrentPlayerWindow();

private:
    struct Bridge;

    void InitSmtcAsync();
    void StartNcmCdpSyncThread();
    void AttachCurrentSession();
    void AttachSession(winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession const& targetSession);
    void OnForegroundWindowChanged(HWND hwnd);
    static void CALLBACK ForegroundWinEventProc(
        HWINEVENTHOOK hWinEventHook, DWORD event, HWND hwnd,
        LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime);
    void QuerySessionMediaAsync();
    void RefreshTimelineFromSession();
    void UploadDecodedCover(const std::vector<uint8_t>& bgraPixels, UINT width, UINT height, D2D1_COLOR_F accent, bool hasAccent);
    static bool DecodeCoverOnWorker(
        const std::vector<uint8_t>& encodedBytes,
        std::vector<uint8_t>& outBgra,
        UINT& outW,
        UINT& outH,
        D2D1_COLOR_F& outAccent,
        bool& outHasAccent);
    void FetchLyricsAsync(const std::wstring& title, const std::wstring& artist, bool bypassCache = false);
    void StopNcmCdpSyncThread();
    void NotifyListeners();

    GraphicsDevice* m_graphics = nullptr;
    HWND m_hostHwnd = nullptr;
    HWINEVENTHOOK m_fgHook = nullptr;
    LARGE_INTEGER m_qpcFreq{};
    bool m_onlineLyricsEnabled = true;
    bool m_enableNcmCdpSync = false;
    bool m_lyricsWhitelistBrowsers = false;
    bool m_lyricsShowTranslation = true;
    int m_lyricsOffsetMs = 0;
    double m_playbackRate = 1.0;
    uint64_t m_lyricFetchGen = 0;
    std::thread m_cdpThread;

    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_decodeContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_coverBitmap;
    std::vector<uint8_t> m_lastCoverBgra;
    UINT m_lastCoverW = 0;
    UINT m_lastCoverH = 0;
    D2D1_COLOR_F m_lastCoverAccent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
    bool m_lastCoverHasAccent = false;

    MediaState m_state;
    bool m_syntheticTimeline = false;
    bool m_lastSmtcPlaying = false;
    bool m_hasLastSmtcPlaying = false;
    int64_t m_lastSmtcPosTicks = -1;
    double m_lastCdpPosSec = -1.0;
    uint64_t m_lastUserToggleMs = 0;
    std::wstring m_pinnedAppId;
    std::wstring m_lastLyricTrackKey;
    std::vector<LyricLine> m_lyrics;
    std::shared_ptr<Bridge> m_bridge;

    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager m_sessionManager{ nullptr };
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession m_currentSession{ nullptr };
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::CurrentSessionChanged_revoker m_sessionChangedRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager::SessionsChanged_revoker m_sessionsChangedRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::MediaPropertiesChanged_revoker m_mediaPropsRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::PlaybackInfoChanged_revoker m_playbackInfoRevoker;
    winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession::TimelinePropertiesChanged_revoker m_timelineRevoker;

    std::vector<std::pair<void*, std::function<void()>>> m_listeners;
};

} // namespace lg
