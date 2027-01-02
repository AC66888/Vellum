#include "modules/launcher/AppIndex.h"
#include "core/AppPaths.h"
#include "core/ConfigManager.h"

#include <nlohmann/json.hpp>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_set>

namespace lg {

namespace {

// 纯 C++ 静态 GB2312 一级汉字完整拼音区间表（396 个标准汉语拼音音节，覆盖约 3755 个常用简体汉字）
struct GbPinyinEntry {
    uint16_t code;
    const wchar_t* py;
};

static constexpr GbPinyinEntry kGbPinyinTable[] = {
    {0xB0A1, L"a"},     {0xB0A3, L"ai"},    {0xB0B0, L"an"},    {0xB0B9, L"ang"},   {0xB0BC, L"ao"},
    {0xB0C5, L"ba"},    {0xB0D7, L"bai"},   {0xB0DF, L"ban"},   {0xB0EE, L"bang"},  {0xB0FA, L"bao"},
    {0xB1AD, L"bei"},   {0xB1BC, L"ben"},   {0xB1C0, L"beng"},  {0xB1C6, L"bi"},    {0xB1DE, L"bian"},
    {0xB1EA, L"biao"},  {0xB1EE, L"bie"},   {0xB1F2, L"bin"},   {0xB1F8, L"bing"},  {0xB2A3, L"bo"},
    {0xB2B8, L"bu"},    {0xB2C1, L"ca"},    {0xB2C2, L"cai"},   {0xB2CD, L"can"},   {0xB2D4, L"cang"},
    {0xB2D9, L"cao"},   {0xB2DE, L"ce"},    {0xB2E3, L"ceng"},  {0xB2E5, L"cha"},   {0xB2F0, L"chai"},
    {0xB2F3, L"chan"},  {0xB2FD, L"chang"}, {0xB3AC, L"chao"},  {0xB3B5, L"che"},   {0xB3BB, L"chen"},
    {0xB3C5, L"cheng"}, {0xB3D4, L"chi"},   {0xB3E4, L"chong"}, {0xB3E9, L"chou"},  {0xB3F5, L"chu"},
    {0xB4A7, L"chuai"}, {0xB4A8, L"chuan"}, {0xB4AF, L"chuang"},{0xB4B5, L"chui"},  {0xB4BA, L"chun"},
    {0xB4C1, L"chuo"},  {0xB4C3, L"ci"},    {0xB4CF, L"cong"},  {0xB4D5, L"cou"},   {0xB4D6, L"cu"},
    {0xB4DA, L"cuan"},  {0xB4DD, L"cui"},   {0xB4E5, L"cun"},   {0xB4E8, L"cuo"},   {0xB4EE, L"da"},
    {0xB4F4, L"dai"},   {0xB5A2, L"dan"},   {0xB5B1, L"dang"},  {0xB5B6, L"dao"},   {0xB5C2, L"de"},
    {0xB5C5, L"deng"},  {0xB5CC, L"di"},    {0xB5DF, L"dian"},  {0xB5EF, L"diao"},  {0xB5F8, L"die"},
    {0xB6A1, L"ding"},  {0xB6AA, L"diu"},   {0xB6AB, L"dong"},  {0xB6B5, L"dou"},   {0xB6BC, L"du"},
    {0xB6CB, L"duan"},  {0xB6D1, L"dui"},   {0xB6D5, L"dun"},   {0xB6DE, L"duo"},   {0xB6EA, L"e"},
    {0xB6F7, L"en"},    {0xB6F8, L"er"},    {0xB7A2, L"fa"},    {0xB7AA, L"fan"},   {0xB7BB, L"fang"},
    {0xB7C6, L"fei"},   {0xB7D2, L"fen"},   {0xB7E1, L"feng"},  {0xB7F0, L"fo"},    {0xB7F1, L"fou"},
    {0xB7F2, L"fu"},    {0xB8C1, L"ga"},    {0xB8C3, L"gai"},   {0xB8C9, L"gan"},   {0xB8D4, L"gang"},
    {0xB8DD, L"gao"},   {0xB8E7, L"ge"},    {0xB8F8, L"gei"},   {0xB8F9, L"gen"},   {0xB8FB, L"geng"},
    {0xB9A4, L"gong"},  {0xB9B3, L"gou"},   {0xB9BC, L"gu"},    {0xB9CE, L"gua"},   {0xB9D4, L"guai"},
    {0xB9D7, L"guan"},  {0xB9E2, L"guang"}, {0xB9E5, L"gui"},   {0xB9F5, L"gun"},   {0xB9F8, L"guo"},
    {0xB9FE, L"ha"},    {0xBAA1, L"hai"},   {0xBAA8, L"han"},   {0xBABB, L"hang"},  {0xBABE, L"hao"},
    {0xBAC7, L"he"},    {0xBAD9, L"hei"},   {0xBADB, L"hen"},   {0xBADF, L"heng"},  {0xBAE4, L"hong"},
    {0xBAED, L"hou"},   {0xBAF4, L"hu"},    {0xBBA8, L"hua"},   {0xBBB1, L"huai"},  {0xBBB6, L"huan"},
    {0xBBC4, L"huang"}, {0xBBD2, L"hui"},   {0xBBE7, L"hun"},   {0xBBED, L"huo"},   {0xBBF7, L"ji"},
    {0xBCCE, L"jia"},   {0xBCDF, L"jian"},  {0xBDA9, L"jiang"}, {0xBDB6, L"jiao"},  {0xBDD2, L"jie"},
    {0xBDED, L"jin"},   {0xBEA3, L"jing"},  {0xBEBC, L"jiong"}, {0xBEBE, L"jiu"},   {0xBECF, L"ju"},
    {0xBEE8, L"juan"},  {0xBEEF, L"jue"},   {0xBEF9, L"jun"},   {0xBFA6, L"ka"},    {0xBFAA, L"kai"},
    {0xBFAF, L"kan"},   {0xBFB5, L"kang"},  {0xBFBC, L"kao"},   {0xBFC0, L"ke"},    {0xBFCF, L"ken"},
    {0xBFD3, L"keng"},  {0xBFD5, L"kong"},  {0xBFD9, L"kou"},   {0xBFDD, L"ku"},    {0xBFE4, L"kua"},
    {0xBFE9, L"kuai"},  {0xBFED, L"kuan"},  {0xBFEF, L"kuang"}, {0xBFF7, L"kui"},   {0xC0A4, L"kun"},
    {0xC0A8, L"kuo"},   {0xC0AC, L"la"},    {0xC0B3, L"lai"},   {0xC0B6, L"lan"},   {0xC0C5, L"lang"},
    {0xC0CC, L"lao"},   {0xC0D5, L"le"},    {0xC0D7, L"lei"},   {0xC0E2, L"leng"},  {0xC0E5, L"li"},
    {0xC1A9, L"lia"},   {0xC1AA, L"lian"},  {0xC1B8, L"liang"}, {0xC1C3, L"liao"},  {0xC1D0, L"lie"},
    {0xC1D5, L"lin"},   {0xC1E1, L"ling"},  {0xC1EF, L"liu"},   {0xC1FA, L"long"},  {0xC2A5, L"lou"},
    {0xC2AB, L"lu"},    {0xC2BF, L"lv"},    {0xC2CD, L"luan"},  {0xC2D3, L"lue"},   {0xC2D5, L"lun"},
    {0xC2DC, L"luo"},   {0xC2E8, L"ma"},    {0xC2F1, L"mai"},   {0xC2F7, L"man"},   {0xC3A2, L"mang"},
    {0xC3A8, L"mao"},   {0xC3B4, L"me"},    {0xC3B5, L"mei"},   {0xC3C5, L"men"},   {0xC3C8, L"meng"},
    {0xC3D0, L"mi"},    {0xC3DE, L"mian"},  {0xC3E7, L"miao"},  {0xC3EF, L"mie"},   {0xC3F1, L"min"},
    {0xC3F7, L"ming"},  {0xC3FD, L"miu"},   {0xC3FE, L"mo"},    {0xC4B1, L"mou"},   {0xC4B4, L"mu"},
    {0xC4C3, L"na"},    {0xC4CA, L"nai"},   {0xC4CF, L"nan"},   {0xC4D2, L"nang"},  {0xC4D3, L"nao"},
    {0xC4D8, L"ne"},    {0xC4D9, L"nei"},   {0xC4DB, L"nen"},   {0xC4DC, L"neng"},  {0xC4DD, L"ni"},
    {0xC4E8, L"nian"},  {0xC4EF, L"niang"}, {0xC4F1, L"niao"},  {0xC4F3, L"nie"},   {0xC4FA, L"nin"},
    {0xC4FB, L"ning"},  {0xC5A3, L"niu"},   {0xC5A7, L"nong"},  {0xC5AB, L"nu"},    {0xC5AE, L"nv"},
    {0xC5AF, L"nuan"},  {0xC5B0, L"nue"},   {0xC5B2, L"nuo"},   {0xC5B6, L"o"},     {0xC5B7, L"ou"},
    {0xC5BE, L"pa"},    {0xC5C4, L"pai"},   {0xC5CA, L"pan"},   {0xC5D2, L"pang"},  {0xC5D7, L"pao"},
    {0xC5DE, L"pei"},   {0xC5E7, L"pen"},   {0xC5E9, L"peng"},  {0xC5F7, L"pi"},    {0xC6AA, L"pian"},
    {0xC6AE, L"piao"},  {0xC6B2, L"pie"},   {0xC6B4, L"pin"},   {0xC6B9, L"ping"},  {0xC6C2, L"po"},
    {0xC6CB, L"pu"},    {0xC6DA, L"qi"},    {0xC6FE, L"qia"},   {0xC7A3, L"qian"},  {0xC7B9, L"qiang"},
    {0xC7C1, L"qiao"},  {0xC7D0, L"qie"},   {0xC7D5, L"qin"},   {0xC7E0, L"qing"},  {0xC7ED, L"qiong"},
    {0xC7EF, L"qiu"},   {0xC7F7, L"qu"},    {0xC8A6, L"quan"},  {0xC8B1, L"que"},   {0xC8B9, L"qun"},
    {0xC8BB, L"ran"},   {0xC8BF, L"rang"},  {0xC8C4, L"rao"},   {0xC8C7, L"re"},    {0xC8C9, L"ren"},
    {0xC8D3, L"reng"},  {0xC8D5, L"ri"},    {0xC8D6, L"rong"},  {0xC8E0, L"rou"},   {0xC8E3, L"ru"},
    {0xC8ED, L"ruan"},  {0xC8EF, L"rui"},   {0xC8F2, L"run"},   {0xC8F4, L"ruo"},   {0xC8F6, L"sa"},
    {0xC8F9, L"sai"},   {0xC8FD, L"san"},   {0xC9A3, L"sang"},  {0xC9A6, L"sao"},   {0xC9AA, L"se"},
    {0xC9AD, L"sen"},   {0xC9AE, L"seng"},  {0xC9AF, L"sha"},   {0xC9B8, L"shai"},  {0xC9BA, L"shan"},
    {0xC9CA, L"shang"}, {0xC9D2, L"shao"},  {0xC9DD, L"she"},   {0xC9E9, L"shen"},  {0xC9F9, L"sheng"},
    {0xCAA6, L"shi"},   {0xCAD5, L"shou"},  {0xCADF, L"shu"},   {0xCBA2, L"shua"},  {0xCBA4, L"shuai"},
    {0xCBA8, L"shuan"}, {0xCBAA, L"shuang"},{0xCBAD, L"shui"},  {0xCBB1, L"shun"},  {0xCBB5, L"shuo"},
    {0xCBB9, L"si"},    {0xCBC9, L"song"},  {0xCBD1, L"sou"},   {0xCBD4, L"su"},    {0xCBE1, L"suan"},
    {0xCBE4, L"sui"},   {0xCBEF, L"sun"},   {0xCBF2, L"suo"},   {0xCBFA, L"ta"},    {0xCCA5, L"tai"},
    {0xCCAE, L"tan"},   {0xCCC0, L"tang"},  {0xCCCD, L"tao"},   {0xCCD8, L"te"},    {0xCCD9, L"teng"},
    {0xCCDD, L"ti"},    {0xCCEC, L"tian"},  {0xCCF4, L"tiao"},  {0xCCF9, L"tie"},   {0xCCFC, L"ting"},
    {0xCDA8, L"tong"},  {0xCDB5, L"tou"},   {0xCDB9, L"tu"},    {0xCDC4, L"tuan"},  {0xCDC6, L"tui"},
    {0xCDCC, L"tun"},   {0xCDCF, L"tuo"},   {0xCDDA, L"wa"},    {0xCDE1, L"wai"},   {0xCDE3, L"wan"},
    {0xCDF4, L"wang"},  {0xCDFE, L"wei"},   {0xCEC1, L"wen"},   {0xCECB, L"weng"},  {0xCECE, L"wo"},
    {0xCED7, L"wu"},    {0xCEF4, L"xi"},    {0xCFB9, L"xia"},   {0xCFC6, L"xian"},  {0xCFE0, L"xiang"},
    {0xCFF4, L"xiao"},  {0xD0A8, L"xie"},   {0xD0BD, L"xin"},   {0xD0C7, L"xing"},  {0xD0D6, L"xiong"},
    {0xD0DD, L"xiu"},   {0xD0E6, L"xu"},    {0xD0F9, L"xuan"},  {0xD1A5, L"xue"},   {0xD1AB, L"xun"},
    {0xD1B9, L"ya"},    {0xD1C9, L"yan"},   {0xD1EA, L"yang"},  {0xD1FB, L"yao"},   {0xD2AC, L"ye"},
    {0xD2BB, L"yi"},    {0xD2F0, L"yin"},   {0xD3A2, L"ying"},  {0xD3B4, L"yo"},    {0xD3B5, L"yong"},
    {0xD3C4, L"you"},   {0xD3D9, L"yu"},    {0xD4A7, L"yuan"},  {0xD4BB, L"yue"},   {0xD4C5, L"yun"},
    {0xD4D1, L"za"},    {0xD4D4, L"zai"},   {0xD4DB, L"zan"},   {0xD4DF, L"zang"},  {0xD4E2, L"zao"},
    {0xD4F0, L"ze"},    {0xD4F4, L"zei"},   {0xD4F5, L"zen"},   {0xD4F6, L"zeng"},  {0xD4FA, L"zha"},
    {0xD5AA, L"zhai"},  {0xD5B0, L"zhan"},  {0xD5C1, L"zhang"}, {0xD5D0, L"zhao"},  {0xD5DA, L"zhe"},
    {0xD5E4, L"zhen"},  {0xD5F4, L"zheng"}, {0xD6A5, L"zhi"},   {0xD6D0, L"zhong"}, {0xD6DB, L"zhou"},
    {0xD6E9, L"zhu"},   {0xD7A5, L"zhua"},  {0xD7A7, L"zhuai"}, {0xD7A8, L"zhuan"}, {0xD7AE, L"zhuang"},
    {0xD7B5, L"zhui"},  {0xD7BB, L"zhun"},  {0xD7BD, L"zhuo"},  {0xD7C8, L"zi"},    {0xD7D7, L"zong"},
    {0xD7DE, L"zou"},   {0xD7E2, L"zu"},    {0xD7EA, L"zuan"},  {0xD7EC, L"zui"},   {0xD7F0, L"zun"},
    {0xD7F2, L"zuo"}
};

const wchar_t* LookupGbPinyin(wchar_t ch) {
    // 常用软件名/地名生僻字及高频扩展字补全（GB2312 二级字及 GBK 扩展）
    struct ExtraPy { wchar_t c; const wchar_t* py; };
    static constexpr ExtraPy kExtra[] = {
        { L'琉', L"liu" },  { L'璃', L"li" },   { L'炫', L"xuan" }, { L'酷', L"ku" },
        { L'鑫', L"xin" },  { L'睿', L"rui" },  { L'梓', L"zi" },   { L'轩', L"xuan" },
        { L'昊', L"hao" },  { L'琪', L"qi" },   { L'钰', L"yu" },   { L'烨', L"ye" },
        { L'鲲', L"kun" },  { L'鹏', L"peng" }, { L'鸿', L"hong" }, { L'麟', L"lin" },
        { L'麒', L"qi" },   { L'玥', L"yue" },  { L'瑶', L"yao" },  { L'璇', L"xuan" },
        { L'岚', L"lan" },  { L'曦', L"xi" },   { L'曜', L"yao" },  { L'皓', L"hao" },
        { L'瀚', L"han" },  { L'淼', L"miao" }, { L'焱', L"yan" },  { L'蔚', L"wei" },
        { L'讯', L"xun" },  { L'咪', L"mi" },   { L'咕', L"gu" },   { L'哔', L"bi" },
        { L'哩', L"li" },   { L'抖', L"dou" },  { L'钉', L"ding" }, { L'飞', L"fei" },
        { L'剪', L"jian" }, { L'映', L"ying" }, { L'夸', L"kua" },  { L'迅', L"xun" },
        { L'搜', L"sou" },  { L'狗', L"gou" },  { L'百', L"bai" },  { L'腾', L"teng" },
    };
    for (const auto& e : kExtra) {
        if (e.c == ch) return e.py;
    }

    char gbk[4]{};
    BOOL usedDefault = FALSE;
    const int len = WideCharToMultiByte(936, 0, &ch, 1, gbk, sizeof(gbk), nullptr, &usedDefault);
    if (len != 2 || usedDefault) {
        return nullptr;
    }
    const uint16_t code = (static_cast<uint16_t>(static_cast<uint8_t>(gbk[0])) << 8) |
                          static_cast<uint16_t>(static_cast<uint8_t>(gbk[1]));
    constexpr size_t kN = ARRAYSIZE(kGbPinyinTable);
    if (code < kGbPinyinTable[0].code || code > 0xD7F9) {
        return nullptr;
    }
    size_t lo = 0, hi = kN;
    while (lo + 1 < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (kGbPinyinTable[mid].code <= code) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return kGbPinyinTable[lo].py;
}

std::wstring GetKnownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        out = raw;
        CoTaskMemFree(raw);
    }
    return out;
}

bool IsIgnoredShortcutName(const std::wstring& lower) {
    static constexpr const wchar_t* kNoise[] = {
        L"uninstall", L"卸载", L"readme", L"自述", L"帮助", L"help",
        L"license", L"manual", L"documentation", L"website", L"主页",
        L"desktop.ini", L"thumbs.db", L"on the web", L"release notes"
    };
    for (const wchar_t* kw : kNoise) {
        if (lower.find(kw) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

AppIndex::~AppIndex() {
    Stop();
}

std::wstring AppIndex::LaunchFreqFilePath() const {
    return AppPaths::GetLaunchFreqPath();
}

void AppIndex::LoadLaunchCounts() {
    const std::wstring path = LaunchFreqFilePath();
    if (path.empty()) return;
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object()) {
            std::lock_guard<std::mutex> lock(m_mtx);
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (it.value().is_number_integer()) {
                    const int cnt = it.value().get<int>();
                    std::wstring key = ConfigManager::Utf8ToWide(it.key());
                    if (cnt > 0 && !key.empty()) {
                        m_launchCounts[key] = cnt;
                    }
                }
            }
        }
    } catch (...) {
    }
}

void AppIndex::SaveLaunchCounts() const {
    const std::wstring path = LaunchFreqFilePath();
    if (path.empty()) return;
    std::unordered_map<std::wstring, int> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        snapshot = m_launchCounts;
    }
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, v] : snapshot) {
        if (v > 0 && !k.empty()) {
            j[ConfigManager::WideToUtf8(k)] = v;
        }
    }
    const std::wstring tmpPath = path + L".tmp";
    std::ofstream ofs(std::filesystem::path(tmpPath), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return;
    ofs << j.dump(2);
    ofs.close();
    MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void AppIndex::RecordLaunch(const std::wstring& launchKey) {
    if (launchKey.empty()) return;
    const std::wstring key = ToLower(launchKey);
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        const int nextCnt = ++m_launchCounts[key];
        for (auto& app : m_apps) {
            if (ToLower(app.launchPath) == key) {
                app.launchCount = nextCnt;
            }
        }
    }
    SaveLaunchCounts();
}

void AppIndex::Start() {
    Stop();
    m_watchDirs.clear();
    LoadLaunchCounts();

    auto addDir = [this](REFKNOWNFOLDERID id, bool recursive) {
        std::wstring p = GetKnownFolderPath(id);
        std::error_code ec;
        if (!p.empty() && std::filesystem::exists(p, ec)) {
            m_watchDirs.emplace_back(std::move(p), recursive);
        }
    };
    // 同步桌面 + 公共桌面 + 用户/系统开始菜单程序目录，全面覆盖已安装应用
    addDir(FOLDERID_Desktop, false);
    addDir(FOLDERID_PublicDesktop, false);
    addDir(FOLDERID_Programs, true);
    addDir(FOLDERID_CommonPrograms, true);

    m_stop.store(false, std::memory_order_release);
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (m_stopEvent) {
        // 后台线程异步完成首次索引与 ReadDirectoryChangesW 目录监控，绝不阻塞启动主线程
        m_watcher = std::thread(&AppIndex::WatcherLoop, this);
    }
}

void AppIndex::Stop() {
    m_stop.store(true, std::memory_order_release);
    if (m_stopEvent) {
        SetEvent(m_stopEvent);
    }
    if (m_watcher.joinable()) {
        m_watcher.join();
    }
    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
    std::lock_guard<std::mutex> lock(m_mtx);
    m_apps.clear();
}

void AppIndex::ScanUwpApps(std::vector<IndexedApp>& out) {
    Microsoft::WRL::ComPtr<IShellItem> appsFolder;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&appsFolder))) || !appsFolder) {
        return;
    }
    Microsoft::WRL::ComPtr<IEnumShellItems> enumerator;
    if (FAILED(appsFolder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&enumerator))) || !enumerator) {
        return;
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    ULONG fetched = 0;
    while (!m_stop.load(std::memory_order_acquire) &&
           enumerator->Next(1, &item, &fetched) == S_OK && fetched == 1) {
        Microsoft::WRL::ComPtr<IShellItem2> item2;
        if (SUCCEEDED(item.As(&item2)) && item2) {
            PWSTR dispRaw = nullptr;
            PWSTR aumidRaw = nullptr;
            if (SUCCEEDED(item2->GetDisplayName(SIGDN_NORMALDISPLAY, &dispRaw)) && dispRaw) {
                std::wstring name = dispRaw;
                CoTaskMemFree(dispRaw);
                if (SUCCEEDED(item2->GetString(PKEY_AppUserModel_ID, &aumidRaw)) && aumidRaw) {
                    std::wstring aumid = aumidRaw;
                    CoTaskMemFree(aumidRaw);
                    std::wstring lower = ToLower(name);
                    if (!name.empty() && !aumid.empty() && !IsIgnoredShortcutName(lower)) {
                        IndexedApp app{};
                        app.name = std::move(name);
                        app.lowerName = std::move(lower);
                        BuildPinyin(app.name, app.pinyinFull, app.pinyinInitials);
                        app.aumid = aumid;
                        app.launchPath = L"shell:AppsFolder\\" + aumid;
                        app.isUwp = (aumid.find(L'!') != std::wstring::npos);
                        out.push_back(std::move(app));
                    }
                }
            }
        }
        item.Reset();
    }
}

void AppIndex::ScanDirectory(const std::wstring& dirPath, bool recursive, std::vector<IndexedApp>& out) {
    auto processEntry = [&](const std::filesystem::path& p) {
        std::wstring fullPath = p.wstring();
        const DWORD attrs = GetFileAttributesW(fullPath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
            return;
        }
        const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (recursive && isDir) {
            return; // 开始菜单子目录仅展开不作为独立应用收录
        }
        std::wstring ext = isDir ? std::wstring{} : ToLower(p.extension().wstring());
        if (recursive && ext != L".lnk" && ext != L".exe" && ext != L".appref-ms") {
            return;
        }
        if (!isDir && (ext == L".ini" || ext == L".tmp" || ext == L".db" ||
                       ext == L".crdownload" || ext == L".part" || ext == L".opdownload")) {
            return;
        }

        std::wstring displayName = (isDir || (ext != L".lnk" && ext != L".url" && ext != L".exe" && ext != L".appref-ms"))
            ? p.filename().wstring()
            : p.stem().wstring();
        if (displayName.empty()) {
            return;
        }
        std::wstring lower = ToLower(displayName);
        if (IsIgnoredShortcutName(lower)) {
            return;
        }

        IndexedApp app{};
        app.name = std::move(displayName);
        app.lowerName = std::move(lower);
        app.exeNameLower = ToLower(p.stem().wstring());
        // 解析 .lnk 真实目标 exe 名称（搜 "code" 可命中 "Visual Studio Code.lnk"）
        if (ext == L".lnk") {
            Microsoft::WRL::ComPtr<IShellLinkW> link;
            Microsoft::WRL::ComPtr<IPersistFile> pf;
            if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
                SUCCEEDED(link.As(&pf)) &&
                SUCCEEDED(pf->Load(fullPath.c_str(), STGM_READ))) {
                wchar_t targetBuf[MAX_PATH]{};
                if (SUCCEEDED(link->GetPath(targetBuf, MAX_PATH, nullptr, SLGP_RAWPATH)) && targetBuf[0] != L'\0') {
                    std::wstring tStem = ToLower(std::filesystem::path(targetBuf).stem().wstring());
                    if (!tStem.empty()) {
                        app.exeNameLower = std::move(tStem);
                    }
                }
            }
        }
        BuildPinyin(app.name, app.pinyinFull, app.pinyinInitials);
        app.launchPath = std::move(fullPath);
        out.push_back(std::move(app));
    };

    std::error_code ec;
    if (recursive) {
        std::filesystem::recursive_directory_iterator it(
            dirPath, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::recursive_directory_iterator end;
        for (; !m_stop.load(std::memory_order_acquire) && it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            processEntry(it->path());
        }
    } else {
        std::filesystem::directory_iterator it(
            dirPath, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        for (; !m_stop.load(std::memory_order_acquire) && it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            processEntry(it->path());
        }
    }
}

void AppIndex::AppendBuiltinCommands(std::vector<IndexedApp>& out) {
    struct BuiltinCmd {
        const wchar_t* name;
        const wchar_t* alias;
        const wchar_t* cmdPath;
    };
    static constexpr BuiltinCmd kCmds[] = {
        { L"琉光控制中心", L"controlcenter cc", L"vellum:cmd:control_center" },
        { L"琉光设置中心", L"vellum settings", L"vellum:cmd:settings" },
        { L"Windows 系统设置", L"ms-settings winset", L"vellum:cmd:win_settings" },
        { L"任务管理器", L"taskmgr", L"vellum:cmd:taskmgr" },
        { L"Windows 终端", L"wt powershell cmd terminal", L"vellum:cmd:terminal" },
        { L"锁定电脑", L"lock", L"vellum:cmd:lock" },
        { L"睡眠", L"sleep suspend", L"vellum:cmd:sleep" },
        { L"重启资源管理器", L"restart explorer", L"vellum:cmd:restart_explorer" },
        { L"回收站", L"recycle trash", L"vellum:cmd:recycle" },
        { L"重启电脑", L"reboot restart", L"vellum:cmd:reboot" },
        { L"关机", L"shutdown poweroff", L"vellum:cmd:shutdown" },
    };
    for (const auto& c : kCmds) {
        IndexedApp app{};
        app.name = c.name;
        app.lowerName = ToLower(c.name);
        app.exeNameLower = c.alias;
        BuildPinyin(app.name, app.pinyinFull, app.pinyinInitials);
        app.launchPath = c.cmdPath;
        app.isCommand = true;
        out.push_back(std::move(app));
    }
}

void AppIndex::RebuildIndex() {
    std::vector<IndexedApp> list;
    for (const auto& [dir, rec] : m_watchDirs) {
        if (m_stop.load(std::memory_order_acquire)) return;
        ScanDirectory(dir, rec, list);
    }
    if (!m_stop.load(std::memory_order_acquire)) {
        ScanUwpApps(list);
    }
    AppendBuiltinCommands(list);

    // 合并去重（优先保留桌面/开始菜单 .lnk，再补入 UWP 应用与内置系统命令）
    std::unordered_set<std::wstring> seen;
    std::vector<IndexedApp> uniqueList;
    uniqueList.reserve(list.size());
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        for (auto& app : list) {
            if (seen.insert(app.lowerName).second) {
                auto it = m_launchCounts.find(ToLower(app.launchPath));
                if (it != m_launchCounts.end()) {
                    app.launchCount = it->second;
                }
                uniqueList.push_back(std::move(app));
            }
        }
    }

    std::sort(uniqueList.begin(), uniqueList.end(), [](const IndexedApp& a, const IndexedApp& b) {
        if (a.isCommand != b.isCommand) {
            return !a.isCommand; // 空查询时常规应用优先，内置命令排后
        }
        if (a.launchCount != b.launchCount) {
            return a.launchCount > b.launchCount;
        }
        return a.lowerName < b.lowerName;
    });

    std::lock_guard<std::mutex> lock(m_mtx);
    m_apps = std::move(uniqueList);
}

void AppIndex::WatcherLoop() {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    RebuildIndex();

    struct WatchEntry {
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEvent = nullptr;
        OVERLAPPED ov{};
        bool recursive = false;
        std::vector<BYTE> buf;
    };

    std::vector<WatchEntry> entries;
    entries.reserve(m_watchDirs.size());

    for (const auto& [dir, rec] : m_watchDirs) {
        HANDLE hDir = CreateFileW(
            dir.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hDir == INVALID_HANDLE_VALUE) {
            continue;
        }
        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(hDir);
            continue;
        }
        WatchEntry e;
        e.hDir = hDir;
        e.hEvent = hEv;
        e.recursive = rec;
        e.ov.hEvent = hEv;
        e.buf.resize(4096);
        entries.push_back(std::move(e));
    }

    if (!entries.empty()) {
        auto armWatch = [](WatchEntry& e) {
            ResetEvent(e.hEvent);
            e.ov = {};
            e.ov.hEvent = e.hEvent;
            ReadDirectoryChangesW(
                e.hDir,
                e.buf.data(),
                static_cast<DWORD>(e.buf.size()),
                e.recursive ? TRUE : FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
                nullptr,
                &e.ov,
                nullptr);
        };

        std::vector<HANDLE> waitHandles;
        waitHandles.push_back(m_stopEvent);
        for (auto& e : entries) {
            armWatch(e);
            waitHandles.push_back(e.hEvent);
        }

        // 挂载 SHChangeNotifyRegister 同时监听用户桌面与公共桌面
        constexpr UINT kMsgShellNotify = WM_APP + 401;
        HWND notifyHwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        ULONG shRegId = 0;
        PIDLIST_ABSOLUTE desktopPidl = nullptr;
        PIDLIST_ABSOLUTE pubDesktopPidl = nullptr;
        SHChangeNotifyEntry sneList[2]{};
        int sneCount = 0;
        if (notifyHwnd) {
            if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &desktopPidl)) && desktopPidl) {
                sneList[sneCount++] = SHChangeNotifyEntry{ desktopPidl, FALSE };
            }
            if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_PublicDesktop, 0, nullptr, &pubDesktopPidl)) && pubDesktopPidl) {
                sneList[sneCount++] = SHChangeNotifyEntry{ pubDesktopPidl, FALSE };
            }
            if (sneCount > 0) {
                shRegId = SHChangeNotifyRegister(
                    notifyHwnd,
                    SHCNRF_ShellLevel | SHCNRF_InterruptLevel,
                    SHCNE_CREATE | SHCNE_DELETE | SHCNE_RENAMEITEM | SHCNE_UPDATEDIR,
                    kMsgShellNotify,
                    sneCount,
                    sneList);
            }
        }

        while (!m_stop.load(std::memory_order_acquire)) {
            DWORD res = MsgWaitForMultipleObjects(
                static_cast<DWORD>(waitHandles.size()),
                waitHandles.data(),
                FALSE,
                INFINITE,
                QS_ALLINPUT);
            if (res == WAIT_OBJECT_0 || m_stop.load(std::memory_order_acquire)) {
                break;
            }
            bool needRebuild = false;
            if (res == WAIT_OBJECT_0 + waitHandles.size()) {
                MSG msg{};
                while (PeekMessageW(&msg, notifyHwnd, 0, 0, PM_REMOVE)) {
                    if (msg.message == kMsgShellNotify) {
                        needRebuild = true;
                    }
                }
            } else if (res > WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + waitHandles.size()) {
                size_t idx = static_cast<size_t>(res - WAIT_OBJECT_0 - 1);
                DWORD bytes = 0;
                GetOverlappedResult(entries[idx].hDir, &entries[idx].ov, &bytes, FALSE);
                armWatch(entries[idx]);
                needRebuild = true;
            }
            if (needRebuild) {
                // 300ms 防抖合并，确保新下载/安装软件的桌面图标在 1 秒内稳定同步
                if (WaitForSingleObject(m_stopEvent, 300) == WAIT_OBJECT_0) {
                    break;
                }
                RebuildIndex();
            }
        }

        if (shRegId != 0) {
            SHChangeNotifyDeregister(shRegId);
        }
        if (desktopPidl) {
            CoTaskMemFree(desktopPidl);
        }
        if (pubDesktopPidl) {
            CoTaskMemFree(pubDesktopPidl);
        }
        if (notifyHwnd) {
            DestroyWindow(notifyHwnd);
        }

        for (auto& e : entries) {
            CancelIo(e.hDir);
            CloseHandle(e.hEvent);
            CloseHandle(e.hDir);
        }
    }

    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
}

std::wstring AppIndex::ToLower(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return out;
}

void AppIndex::BuildPinyin(const std::wstring& s, std::wstring& outFull, std::wstring& outInitials) {
    outFull.clear();
    outInitials.clear();
    outFull.reserve(s.size() * 3);
    outInitials.reserve(s.size());
    bool prevAlphaNum = false;
    for (wchar_t c : s) {
        if (c < 0x80) {
            const wchar_t lc = static_cast<wchar_t>(std::towlower(c));
            if (std::iswalnum(lc)) {
                outFull.push_back(lc);
                if (!prevAlphaNum) {
                    outInitials.push_back(lc);
                }
                prevAlphaNum = true;
            } else {
                prevAlphaNum = false;
            }
            continue;
        }
        prevAlphaNum = false;
        if (const wchar_t* py = LookupGbPinyin(c)) {
            outFull.append(py);
            if (py[0] != L'\0') {
                outInitials.push_back(py[0]);
            }
        }
    }
}

int AppIndex::ScoreMatch(const IndexedApp& app, const std::wstring& lowerQuery) {
    if (lowerQuery.empty()) {
        return 1 + std::min(app.launchCount * 10, 200);
    }

    const int freqBoost = std::min(app.launchCount * 12, 180);

    // 1. 名称前缀匹配
    if (app.lowerName.starts_with(lowerQuery)) {
        return 1200 - static_cast<int>(app.lowerName.size()) + freqBoost;
    }
    // 2. 拼音首字母前缀 / Exe 前缀匹配
    if (app.pinyinInitials.starts_with(lowerQuery)) {
        return 1020 - static_cast<int>(app.pinyinInitials.size()) + freqBoost;
    }
    if (!app.exeNameLower.empty() && app.exeNameLower.starts_with(lowerQuery)) {
        return 980 - static_cast<int>(app.exeNameLower.size()) + freqBoost;
    }
    // 3. 全拼前缀 / 名称子串匹配
    if (app.pinyinFull.starts_with(lowerQuery)) {
        return 860 - static_cast<int>(app.pinyinFull.size()) + freqBoost;
    }
    size_t subPos = app.lowerName.find(lowerQuery);
    if (subPos != std::wstring::npos) {
        return 780 - static_cast<int>(subPos * 4) + freqBoost;
    }
    // 4. 全拼 / 首字母 / Exe 子串匹配
    size_t pyFullPos = app.pinyinFull.find(lowerQuery);
    if (pyFullPos != std::wstring::npos) {
        return 660 - static_cast<int>(pyFullPos * 3) + freqBoost;
    }
    size_t pyInitPos = app.pinyinInitials.find(lowerQuery);
    if (pyInitPos != std::wstring::npos) {
        return 620 - static_cast<int>(pyInitPos * 4) + freqBoost;
    }
    if (!app.exeNameLower.empty()) {
        size_t exePos = app.exeNameLower.find(lowerQuery);
        if (exePos != std::wstring::npos) {
            return 580 - static_cast<int>(exePos * 3) + freqBoost;
        }
    }

    // 5. 模糊子序列匹配（名称 / 全拼 / 首字母）
    auto subseqMatch = [](const std::wstring& haystack, const std::wstring& needle) -> bool {
        size_t j = 0;
        for (wchar_t c : haystack) {
            if (j < needle.size() && c == needle[j]) {
                ++j;
            }
        }
        return j == needle.size();
    };
    if (subseqMatch(app.lowerName, lowerQuery) ||
        subseqMatch(app.pinyinFull, lowerQuery) ||
        subseqMatch(app.pinyinInitials, lowerQuery)) {
        return 360 - static_cast<int>(app.lowerName.size()) + freqBoost;
    }
    return 0;
}

std::vector<IndexedApp> AppIndex::Search(const std::wstring& query, size_t maxResults) const {
    const std::wstring q = ToLower(query);
    std::vector<std::pair<int, IndexedApp>> scored;

    {
        std::lock_guard<std::mutex> lock(m_mtx);
        scored.reserve(m_apps.size());
        for (const auto& app : m_apps) {
            const int score = ScoreMatch(app, q);
            if (score > 0) {
                scored.emplace_back(score, app);
            }
        }
    }

    std::sort(scored.begin(), scored.end(), [&q](const auto& a, const auto& b) {
        if (q.empty() && a.second.isCommand != b.second.isCommand) {
            return !a.second.isCommand;
        }
        if (a.first != b.first) {
            return a.first > b.first;
        }
        return a.second.lowerName < b.second.lowerName;
    });

    std::vector<IndexedApp> out;
    const size_t n = std::min(maxResults, scored.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(std::move(scored[i].second));
    }
    return out;
}

namespace {

struct ExprParser {
    std::wstring s;
    size_t pos = 0;
    bool ok = true;
    bool sawOp = false;

    void SkipWs() {
        while (pos < s.size() && std::iswspace(s[pos])) ++pos;
    }

    double ParseExpr() {
        double v = ParseTerm();
        while (ok) {
            SkipWs();
            if (pos < s.size() && (s[pos] == L'+' || s[pos] == L'-')) {
                const wchar_t op = s[pos++];
                sawOp = true;
                const double rhs = ParseTerm();
                v = (op == L'+') ? (v + rhs) : (v - rhs);
            } else {
                break;
            }
        }
        return v;
    }

    double ParseTerm() {
        double v = ParsePower();
        while (ok) {
            SkipWs();
            if (pos < s.size() && (s[pos] == L'*' || s[pos] == L'/' || s[pos] == L'%')) {
                const wchar_t op = s[pos++];
                sawOp = true;
                const double rhs = ParsePower();
                if (op == L'*') v *= rhs;
                else if (op == L'/') {
                    if (std::fabs(rhs) < 1e-15) { ok = false; return 0.0; }
                    v /= rhs;
                } else {
                    if (std::fabs(rhs) < 1e-15) { ok = false; return 0.0; }
                    v = std::fmod(v, rhs);
                }
            } else {
                break;
            }
        }
        return v;
    }

    double ParsePower() {
        double base = ParseUnary();
        SkipWs();
        if (ok && pos < s.size() && s[pos] == L'^') {
            ++pos;
            sawOp = true;
            const double expv = ParsePower();
            base = std::pow(base, expv);
            if (!std::isfinite(base)) { ok = false; return 0.0; }
        }
        return base;
    }

    double ParseUnary() {
        SkipWs();
        if (pos < s.size() && (s[pos] == L'+' || s[pos] == L'-')) {
            const wchar_t op = s[pos++];
            const double val = ParseUnary();
            return (op == L'-') ? -val : val;
        }
        return ParsePrimary();
    }

    double ParsePrimary() {
        SkipWs();
        if (pos >= s.size()) { ok = false; return 0.0; }
        if (s[pos] == L'(') {
            ++pos;
            double v = ParseExpr();
            SkipWs();
            if (pos >= s.size() || s[pos] != L')') { ok = false; return 0.0; }
            ++pos;
            return v;
        }
        if (std::iswalpha(s[pos])) {
            const size_t start = pos;
            while (pos < s.size() && std::iswalpha(s[pos])) ++pos;
            std::wstring fn = s.substr(start, pos - start);
            for (auto& c : fn) c = static_cast<wchar_t>(std::towlower(c));
            if (fn == L"pi") return 3.14159265358979323846;
            if (fn == L"e") return 2.71828182845904523536;
            SkipWs();
            if (pos >= s.size() || s[pos] != L'(') { ok = false; return 0.0; }
            ++pos;
            sawOp = true;
            const double arg = ParseExpr();
            SkipWs();
            if (pos >= s.size() || s[pos] != L')') { ok = false; return 0.0; }
            ++pos;
            if (fn == L"sqrt") { if (arg < 0.0) { ok = false; return 0.0; } return std::sqrt(arg); }
            if (fn == L"abs") return std::fabs(arg);
            if (fn == L"sin") return std::sin(arg);
            if (fn == L"cos") return std::cos(arg);
            if (fn == L"tan") return std::tan(arg);
            if (fn == L"round") return std::round(arg);
            ok = false;
            return 0.0;
        }
        if (std::iswdigit(s[pos]) || s[pos] == L'.') {
            const size_t start = pos;
            bool hasDot = false;
            while (pos < s.size() && (std::iswdigit(s[pos]) || (!hasDot && s[pos] == L'.'))) {
                if (s[pos] == L'.') hasDot = true;
                ++pos;
            }
            try {
                return std::stod(s.substr(start, pos - start));
            } catch (...) {
                ok = false;
                return 0.0;
            }
        }
        ok = false;
        return 0.0;
    }
};

} // namespace

bool AppIndex::TryEvaluateExpression(const std::wstring& query, std::wstring& outResult) {
    outResult.clear();
    if (query.empty() || query.size() > 96) return false;
    std::wstring expr = query;
    bool explicitEq = false;
    size_t lead = 0;
    while (lead < expr.size() && std::iswspace(expr[lead])) ++lead;
    if (lead < expr.size() && expr[lead] == L'=') {
        explicitEq = true;
        expr = expr.substr(lead + 1);
    }
    if (expr.empty()) return false;

    ExprParser p{ expr, 0, true, false };
    const double val = p.ParseExpr();
    p.SkipWs();
    if (!p.ok || p.pos != expr.size() || !std::isfinite(val)) return false;
    if (!explicitEq && !p.sawOp) return false;

    std::wostringstream oss;
    const double rounded = std::round(val);
    if (std::fabs(val - rounded) < 1e-9 && std::fabs(val) < 1e15) {
        oss << static_cast<long long>(rounded);
    } else {
        oss << std::fixed << std::setprecision(6) << val;
        std::wstring s = oss.str();
        while (!s.empty() && s.back() == L'0') s.pop_back();
        if (!s.empty() && s.back() == L'.') s.pop_back();
        outResult = std::move(s);
        return !outResult.empty();
    }
    outResult = oss.str();
    return !outResult.empty();
}

} // namespace lg
