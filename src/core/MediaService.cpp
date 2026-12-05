#include "core/MediaService.h"
#include "core/ConfigManager.h"
#include "core/GraphicsDevice.h"

#include <wincodec.h>
#include <winhttp.h>
#include <winrt/Windows.Storage.Streams.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace lg {

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

namespace {

std::string UrlEncodeUtf8(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string HttpGetHttps(const wchar_t* host, const std::wstring& pathAndQuery) {
    std::string body;
    HINTERNET hSession = WinHttpOpen(L"LiquidGlass/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSession) {
        return body;
    }
    WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 4000);
    HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (hConnect) {
        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect, L"GET", pathAndQuery.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (hRequest) {
            if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hRequest, nullptr)) {
                DWORD statusCode = 0;
                DWORD statusSize = sizeof(statusCode);
                WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
                if (statusCode == 200) {
                    DWORD avail = 0;
                    while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 262144) {
                        size_t oldSize = body.size();
                        body.resize(oldSize + avail);
                        DWORD read = 0;
                        if (!WinHttpReadData(hRequest, body.data() + oldSize, avail, &read) || read == 0) {
                            body.resize(oldSize);
                            break;
                        }
                        body.resize(oldSize + read);
                    }
                }
            }
            WinHttpCloseHandle(hRequest);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return body;
}

std::wstring MakeLyricsCacheFilePath(const std::wstring& trackKey) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path() / L"lyrics_cache";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    size_t h = std::hash<std::wstring>{}(trackKey);
    wchar_t name[32]{};
    swprintf_s(name, L"%016llx.lrc", static_cast<unsigned long long>(h));
    return (dir / name).wstring();
}

} // namespace

struct MediaService::Bridge {
    std::atomic<bool> alive{ true };
    HWND notifyHwnd = nullptr;

    std::mutex mtx;
    std::wstring title;
    std::wstring artist;
    bool isPlaying = false;
    bool hasSession = false;
    bool coverDirty = false;
    std::vector<uint8_t> coverBytes;
    bool sessionReattachNeeded = false;
    bool timelineDirty = false;

    bool lyricsDirty = false;
    std::wstring lyricsTrackKey;
    std::vector<LyricLine> lyrics;
};

MediaService::~MediaService() {
    Shutdown();
}

bool MediaService::Initialize(GraphicsDevice& graphics, HWND hostHwnd, bool onlineLyricsEnabled) {
    Shutdown();

    QueryPerformanceFrequency(&m_qpcFreq);
    m_graphics = &graphics;
    m_hostHwnd = hostHwnd;
    m_onlineLyricsEnabled = onlineLyricsEnabled;

    if (!m_graphics->CreateD2DDeviceContext(m_decodeContext)) {
        return false;
    }

    m_bridge = std::make_shared<Bridge>();
    m_bridge->notifyHwnd = m_hostHwnd;
    InitSmtcAsync();
    return true;
}

void MediaService::Shutdown() {
    if (m_bridge) {
        m_bridge->alive.store(false, std::memory_order_release);
    }
    m_timelineRevoker.revoke();
    m_mediaPropsRevoker.revoke();
    m_playbackInfoRevoker.revoke();
    m_sessionChangedRevoker.revoke();
    m_currentSession = nullptr;
    m_sessionManager = nullptr;
    m_bridge.reset();

    m_coverBitmap.Reset();
    m_decodeContext.Reset();
    m_lastCoverBytes.clear();
    m_lyrics.clear();
    m_lastLyricTrackKey.clear();
    m_state = {};
    m_listeners.clear();
    m_graphics = nullptr;
    m_hostHwnd = nullptr;
}

void MediaService::SetOnlineLyricsEnabled(bool enabled) {
    m_onlineLyricsEnabled = enabled;
    if (!enabled) {
        m_lyrics.clear();
        m_lastLyricTrackKey.clear();
        NotifyListeners();
    } else if (m_state.hasSession && !m_state.title.empty()) {
        m_lastLyricTrackKey.clear();
        FetchLyricsAsync(m_state.title, m_state.artist);
    }
}

void MediaService::OnDeviceLost() {
    m_coverBitmap.Reset();
    m_state.coverBitmap = nullptr;
    m_decodeContext.Reset();
}

void MediaService::OnDeviceRestored() {
    if (!m_graphics) {
        return;
    }
    if (m_graphics->CreateD2DDeviceContext(m_decodeContext) && !m_lastCoverBytes.empty()) {
        DecodeCoverBitmap(m_lastCoverBytes);
    }
    NotifyListeners();
}

void MediaService::AddListener(void* token, std::function<void()> callback) {
    RemoveListener(token);
    m_listeners.emplace_back(token, std::move(callback));
}

void MediaService::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(), [token](const auto& pair) {
            return pair.first == token;
        }),
        m_listeners.end());
}

void MediaService::NotifyListeners() {
    auto copy = m_listeners;
    for (const auto& [tok, cb] : copy) {
        if (cb) {
            cb();
        }
    }
}

double MediaService::CurrentPositionSec() const {
    if (!m_state.hasTimeline || m_state.durationSec <= 0.0) {
        return 0.0;
    }
    if (!m_state.isPlaying) {
        return std::clamp(m_state.anchorPosSec, 0.0, m_state.durationSec);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double elapsed = (m_qpcFreq.QuadPart > 0)
        ? static_cast<double>(now.QuadPart - m_state.anchorQpc) / static_cast<double>(m_qpcFreq.QuadPart)
        : 0.0;
    return std::clamp(m_state.anchorPosSec + std::max(0.0, elapsed), 0.0, m_state.durationSec);
}

bool MediaService::GetCurrentLyric(double posSec, std::wstring& outText, double& outSecondsToNext) const {
    outText.clear();
    outSecondsToNext = -1.0;
    if (m_lyrics.empty()) {
        return false;
    }

    auto it = std::upper_bound(m_lyrics.begin(), m_lyrics.end(), posSec, [](double t, const LyricLine& line) {
        return t < line.timeSec;
    });

    if (it != m_lyrics.end()) {
        outSecondsToNext = std::max(0.05, it->timeSec - posSec);
    }
    if (it == m_lyrics.begin()) {
        return false;
    }
    --it;
    outText = it->text;
    return !outText.empty();
}

void MediaService::InitSmtcAsync() {
    auto bridge = m_bridge;
    if (!bridge) {
        return;
    }

    try {
        auto op = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
        op.Completed([this, bridge](auto const& asyncOp, winrt::Windows::Foundation::AsyncStatus status) {
            if (status != winrt::Windows::Foundation::AsyncStatus::Completed ||
                !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            try {
                auto mgr = asyncOp.GetResults();
                if (!mgr || !bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                m_sessionManager = mgr;
                m_sessionChangedRevoker = m_sessionManager.CurrentSessionChanged(
                    winrt::auto_revoke,
                    [bridge](auto const&, auto const&) {
                        if (!bridge->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        {
                            std::lock_guard<std::mutex> lock(bridge->mtx);
                            bridge->sessionReattachNeeded = true;
                        }
                        if (bridge->notifyHwnd) {
                            PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 1, 0);
                        }
                    });

                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->sessionReattachNeeded = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 1, 0);
                }
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

void MediaService::AttachCurrentSession() {
    m_timelineRevoker.revoke();
    m_mediaPropsRevoker.revoke();
    m_playbackInfoRevoker.revoke();
    m_currentSession = nullptr;

    if (!m_sessionManager || !m_bridge) {
        return;
    }

    try {
        m_currentSession = m_sessionManager.GetCurrentSession();
    } catch (...) {
        m_currentSession = nullptr;
    }

    if (!m_currentSession) {
        m_state = {};
        m_coverBitmap.Reset();
        m_lastCoverBytes.clear();
        m_lyrics.clear();
        m_lastLyricTrackKey.clear();
        NotifyListeners();
        return;
    }

    auto bridge = m_bridge;
    try {
        m_mediaPropsRevoker = m_currentSession.MediaPropertiesChanged(
            winrt::auto_revoke,
            [this, bridge](auto const&, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                QuerySessionMediaAsync();
            });

        m_playbackInfoRevoker = m_currentSession.PlaybackInfoChanged(
            winrt::auto_revoke,
            [bridge](wmc::GlobalSystemMediaTransportControlsSession const& sender, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                try {
                    auto info = sender.GetPlaybackInfo();
                    bool playing = info &&
                                   info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->hasSession = true;
                        bridge->isPlaying = playing;
                        bridge->timelineDirty = true;
                    }
                    if (bridge->notifyHwnd) {
                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                    }
                } catch (...) {
                }
            });

        m_timelineRevoker = m_currentSession.TimelinePropertiesChanged(
            winrt::auto_revoke,
            [bridge](auto const&, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->timelineDirty = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                }
            });
    } catch (...) {
    }

    RefreshTimelineFromSession();
    QuerySessionMediaAsync();
}

void MediaService::RefreshTimelineFromSession() {
    if (!m_currentSession) {
        m_state.hasTimeline = false;
        m_state.durationSec = 0.0;
        m_state.anchorPosSec = 0.0;
        return;
    }
    try {
        auto tl = m_currentSession.GetTimelineProperties();
        if (!tl) {
            m_state.hasTimeline = false;
            return;
        }
        int64_t startTicks = tl.StartTime().count();
        int64_t endTicks = tl.EndTime().count();
        int64_t posTicks = tl.Position().count();
        double dur = static_cast<double>(endTicks - startTicks) / 10000000.0;
        if (dur > 1.0) {
            m_state.hasTimeline = true;
            m_state.startTimeTicks = startTicks;
            m_state.durationSec = dur;
            m_state.anchorPosSec = std::clamp(static_cast<double>(posTicks - startTicks) / 10000000.0, 0.0, dur);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            m_state.anchorQpc = now.QuadPart;
        } else {
            m_state.hasTimeline = false;
            m_state.durationSec = 0.0;
            m_state.anchorPosSec = 0.0;
        }
    } catch (...) {
        m_state.hasTimeline = false;
    }
}

void MediaService::QuerySessionMediaAsync() {
    if (!m_currentSession || !m_bridge) {
        return;
    }

    auto bridge = m_bridge;
    auto session = m_currentSession;

    try {
        bool playing = false;
        if (auto info = session.GetPlaybackInfo()) {
            playing = info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        }

        auto propsOp = session.TryGetMediaPropertiesAsync();
        propsOp.Completed([bridge, playing](auto const& asyncOp, winrt::Windows::Foundation::AsyncStatus status) {
            if (status != winrt::Windows::Foundation::AsyncStatus::Completed ||
                !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            try {
                auto props = asyncOp.GetResults();
                if (!props) {
                    return;
                }
                std::wstring title(props.Title().c_str());
                std::wstring artist(props.Artist().c_str());
                if (title.empty()) {
                    title = L"未知曲目";
                }
                if (artist.empty()) {
                    artist = L"未知艺术家";
                }

                auto thumbRef = props.Thumbnail();
                if (!thumbRef) {
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->hasSession = true;
                        bridge->isPlaying = playing;
                        bridge->title = std::move(title);
                        bridge->artist = std::move(artist);
                        bridge->coverBytes.clear();
                        bridge->coverDirty = true;
                        bridge->timelineDirty = true;
                    }
                    if (bridge->notifyHwnd) {
                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                    }
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->hasSession = true;
                    bridge->isPlaying = playing;
                    bridge->title = std::move(title);
                    bridge->artist = std::move(artist);
                    bridge->timelineDirty = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                }

                auto streamOp = thumbRef.OpenReadAsync();
                streamOp.Completed([bridge](auto const& sOp, winrt::Windows::Foundation::AsyncStatus sStatus) {
                    if (sStatus != winrt::Windows::Foundation::AsyncStatus::Completed ||
                        !bridge->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    try {
                        auto stream = sOp.GetResults();
                        if (!stream) {
                            return;
                        }
                        uint64_t size64 = stream.Size();
                        if (size64 == 0 || size64 > 8 * 1024 * 1024) {
                            return;
                        }
                        uint32_t size = static_cast<uint32_t>(size64);
                        wss::DataReader reader(stream.GetInputStreamAt(0));
                        auto loadOp = reader.LoadAsync(size);
                        loadOp.Completed([bridge, reader](auto const& lOp, winrt::Windows::Foundation::AsyncStatus lStatus) {
                            if (lStatus != winrt::Windows::Foundation::AsyncStatus::Completed ||
                                !bridge->alive.load(std::memory_order_acquire)) {
                                return;
                            }
                            try {
                                uint32_t loaded = lOp.GetResults();
                                if (loaded == 0) {
                                    return;
                                }
                                std::vector<uint8_t> bytes(loaded);
                                reader.ReadBytes(bytes);
                                {
                                    std::lock_guard<std::mutex> lock(bridge->mtx);
                                    bridge->coverBytes = std::move(bytes);
                                    bridge->coverDirty = true;
                                }
                                if (bridge->notifyHwnd) {
                                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                                }
                            } catch (...) {
                            }
                        });
                    } catch (...) {
                    }
                });
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

std::vector<LyricLine> MediaService::ParseLrc(const std::string& lrcUtf8) {
    std::vector<LyricLine> out;
    std::istringstream iss(lrcUtf8);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::vector<double> timestamps;
        size_t pos = 0;
        while (pos < line.size() && line[pos] == '[') {
            size_t close = line.find(']', pos);
            if (close == std::string::npos) {
                break;
            }
            std::string tag = line.substr(pos + 1, close - pos - 1);
            int mm = 0;
            double ss = 0.0;
            if (sscanf_s(tag.c_str(), "%d:%lf", &mm, &ss) == 2 && mm >= 0 && ss >= 0.0) {
                timestamps.push_back(mm * 60.0 + ss);
            }
            pos = close + 1;
        }
        if (timestamps.empty()) {
            continue;
        }
        std::string txt = line.substr(pos);
        auto first = txt.find_first_not_of(" \t");
        if (first == std::string::npos) {
            continue;
        }
        auto last = txt.find_last_not_of(" \t");
        std::wstring wtxt = ConfigManager::Utf8ToWide(txt.substr(first, last - first + 1));
        if (wtxt.empty()) {
            continue;
        }
        for (double ts : timestamps) {
            out.push_back(LyricLine{ ts, wtxt });
        }
    }
    std::sort(out.begin(), out.end(), [](const LyricLine& a, const LyricLine& b) {
        return a.timeSec < b.timeSec;
    });
    return out;
}

void MediaService::FetchLyricsAsync(const std::wstring& title, const std::wstring& artist) {
    if (!m_onlineLyricsEnabled || !m_bridge || title.empty() || title == L"未在播放媒体") {
        return;
    }

    std::wstring trackKey = artist + L" - " + title;
    if (trackKey == m_lastLyricTrackKey) {
        return;
    }
    m_lastLyricTrackKey = trackKey;
    m_lyrics.clear();

    auto bridge = m_bridge;
    std::thread([bridge, trackKey, title, artist]() {
        std::wstring cacheFile = MakeLyricsCacheFilePath(trackKey);
        std::string syncedLrc;

        // 1. 优先读取本地歌词缓存（0 网络开销）
        {
            std::ifstream ifs(std::filesystem::path(cacheFile), std::ios::binary);
            if (ifs.is_open()) {
                std::ostringstream oss;
                oss << ifs.rdbuf();
                syncedLrc = oss.str();
            }
        }

        // 2. 缓存未命中时通过 WinHTTP 异步查询公开 LRCLIB 接口并写入本地缓存
        if (syncedLrc.empty()) {
            std::string qTrack = UrlEncodeUtf8(ConfigManager::WideToUtf8(title));
            std::string qArtist = UrlEncodeUtf8(ConfigManager::WideToUtf8(artist));
            std::wstring pathGet = ConfigManager::Utf8ToWide("/api/get?track_name=" + qTrack + "&artist_name=" + qArtist);
            std::string resp = HttpGetHttps(L"lrclib.net", pathGet);

            if (!resp.empty()) {
                try {
                    auto j = nlohmann::json::parse(resp);
                    if (j.contains("syncedLyrics") && j["syncedLyrics"].is_string()) {
                        syncedLrc = j["syncedLyrics"].get<std::string>();
                    }
                } catch (...) {
                }
            }

            if (syncedLrc.empty()) {
                std::wstring pathSearch = ConfigManager::Utf8ToWide("/api/search?q=" + qTrack + "%20" + qArtist);
                std::string sResp = HttpGetHttps(L"lrclib.net", pathSearch);
                if (!sResp.empty()) {
                    try {
                        auto arr = nlohmann::json::parse(sResp);
                        if (arr.is_array()) {
                            for (const auto& item : arr) {
                                if (item.contains("syncedLyrics") && item["syncedLyrics"].is_string()) {
                                    std::string cand = item["syncedLyrics"].get<std::string>();
                                    if (!cand.empty()) {
                                        syncedLrc = std::move(cand);
                                        break;
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }
                }
            }

            if (!syncedLrc.empty()) {
                std::ofstream ofs(std::filesystem::path(cacheFile), std::ios::binary | std::ios::trunc);
                if (ofs.is_open()) {
                    ofs.write(syncedLrc.data(), static_cast<std::streamsize>(syncedLrc.size()));
                }
            }
        }

        if (!bridge->alive.load(std::memory_order_acquire)) {
            return;
        }

        auto parsed = syncedLrc.empty() ? std::vector<LyricLine>{} : ParseLrc(syncedLrc);
        {
            std::lock_guard<std::mutex> lock(bridge->mtx);
            bridge->lyricsTrackKey = trackKey;
            bridge->lyrics = std::move(parsed);
            bridge->lyricsDirty = true;
        }
        if (bridge->notifyHwnd) {
            PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
        }
    }).detach();
}

void MediaService::OnHostMessage() {
    if (!m_bridge) {
        return;
    }

    bool reattach = false;
    bool coverDirty = false;
    bool timelineDirty = false;
    bool lyricsDirty = false;
    bool trackChanged = false;
    std::vector<uint8_t> coverBytes;
    std::wstring lyricsKey;
    std::vector<LyricLine> newLyrics;

    {
        std::lock_guard<std::mutex> lock(m_bridge->mtx);
        reattach = m_bridge->sessionReattachNeeded;
        m_bridge->sessionReattachNeeded = false;

        if (!reattach) {
            if (m_bridge->hasSession) {
                m_state.hasSession = true;
                m_state.isPlaying = m_bridge->isPlaying;
            }
            if (!m_bridge->title.empty() &&
                (m_bridge->title != m_state.title || m_bridge->artist != m_state.artist)) {
                m_state.title = m_bridge->title;
                m_state.artist = m_bridge->artist;
                trackChanged = true;
            }
            coverDirty = m_bridge->coverDirty;
            if (coverDirty) {
                coverBytes = std::move(m_bridge->coverBytes);
                m_bridge->coverDirty = false;
            }
            timelineDirty = m_bridge->timelineDirty;
            m_bridge->timelineDirty = false;

            lyricsDirty = m_bridge->lyricsDirty;
            if (lyricsDirty) {
                lyricsKey = std::move(m_bridge->lyricsTrackKey);
                newLyrics = std::move(m_bridge->lyrics);
                m_bridge->lyricsDirty = false;
            }
        }
    }

    if (reattach) {
        AttachCurrentSession();
        return;
    }

    if (timelineDirty) {
        RefreshTimelineFromSession();
    }
    if (coverDirty) {
        m_lastCoverBytes = coverBytes;
        DecodeCoverBitmap(coverBytes);
    }
    if (trackChanged && m_state.hasSession) {
        FetchLyricsAsync(m_state.title, m_state.artist);
    }
    if (lyricsDirty && lyricsKey == m_lastLyricTrackKey) {
        m_lyrics = std::move(newLyrics);
    }

    NotifyListeners();
}

void MediaService::DecodeCoverBitmap(const std::vector<uint8_t>& bytes) {
    m_coverBitmap.Reset();
    m_state.coverBitmap = nullptr;

    if (bytes.empty() || !m_graphics || !m_decodeContext) {
        return;
    }

    IWICImagingFactory* wic = m_graphics->WICFactory();
    if (!wic) {
        return;
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) {
        return;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(bytes.data()),
            static_cast<DWORD>(bytes.size())))) {
        return;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        return;
    }

    constexpr UINT kCoverPx = 112u;
    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler))) {
        return;
    }
    if (FAILED(scaler->Initialize(frame.Get(), kCoverPx, kCoverPx, WICBitmapInterpolationModeFant))) {
        return;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter))) {
        return;
    }
    if (FAILED(converter->Initialize(
            scaler.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    if (SUCCEEDED(m_decodeContext->CreateBitmapFromWicBitmap(converter.Get(), &props, &m_coverBitmap))) {
        m_state.coverBitmap = m_coverBitmap.Get();
    }
}

void MediaService::TrySkipPrevious() {
    if (!m_currentSession) {
        return;
    }
    try {
        m_currentSession.TrySkipPreviousAsync();
    } catch (...) {
    }
}

void MediaService::TryTogglePlayPause() {
    if (!m_currentSession) {
        return;
    }
    try {
        m_currentSession.TryTogglePlayPauseAsync();
    } catch (...) {
    }
}

void MediaService::TrySkipNext() {
    if (!m_currentSession) {
        return;
    }
    try {
        m_currentSession.TrySkipNextAsync();
    } catch (...) {
    }
}

void MediaService::SeekToSeconds(double sec) {
    if (!m_currentSession || !m_state.hasTimeline || m_state.durationSec <= 0.0) {
        return;
    }
    double clamped = std::clamp(sec, 0.0, m_state.durationSec);
    int64_t targetTicks = m_state.startTimeTicks + static_cast<int64_t>(clamped * 10000000.0);

    // 立即更新本地锚点，保证拖拽进度条零延迟反馈
    m_state.anchorPosSec = clamped;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    m_state.anchorQpc = now.QuadPart;

    try {
        m_currentSession.TryChangePlaybackPositionAsync(targetTicks);
    } catch (...) {
    }
    NotifyListeners();
}

} // namespace lg
