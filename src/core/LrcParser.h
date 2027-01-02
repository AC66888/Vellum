#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

#include "core/ConfigManager.h"

namespace lg {

struct LyricLine {
    double timeSec = 0.0;
    std::wstring text;
    std::wstring translation; // 可选双语翻译行
};

inline std::string StripEnhancedLrcWordTags(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '<') {
            const size_t end = raw.find('>', i + 1);
            if (end != std::string::npos && end - i <= 16) {
                int mm = 0;
                double ss = 0.0;
                const std::string inner = raw.substr(i + 1, end - i - 1);
                if (sscanf_s(inner.c_str(), "%d:%lf", &mm, &ss) == 2) {
                    i = end;
                    continue;
                }
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

inline std::vector<LyricLine> ParseLrcContent(const std::string& lrcUtf8) {
    std::vector<LyricLine> out;
    double globalOffsetSec = 0.0;
    std::istringstream iss(lrcUtf8);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.size() > 9 && (line.rfind("[offset:", 0) == 0 || line.rfind("[OFFSET:", 0) == 0)) {
            const size_t close = line.find(']');
            if (close != std::string::npos) {
                int offMs = 0;
                if (sscanf_s(line.c_str() + 8, "%d", &offMs) == 1) {
                    globalOffsetSec = std::clamp(offMs, -30000, 30000) / 1000.0;
                }
            }
            continue;
        }

        std::vector<double> timestamps;
        size_t pos = 0;
        while (pos < line.size() && line[pos] == '[') {
            const size_t close = line.find(']', pos);
            if (close == std::string::npos) {
                break;
            }
            const std::string tag = line.substr(pos + 1, close - pos - 1);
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
        const std::string txt = StripEnhancedLrcWordTags(line.substr(pos));
        const auto first = txt.find_first_not_of(" \t");
        if (first == std::string::npos) {
            continue;
        }
        const auto last = txt.find_last_not_of(" \t");
        const std::wstring wtxt = ConfigManager::Utf8ToWide(txt.substr(first, last - first + 1));
        if (wtxt.empty()) {
            continue;
        }
        for (double ts : timestamps) {
            out.push_back(LyricLine{ std::max(0.0, ts - globalOffsetSec), wtxt, {} });
        }
    }
    std::sort(out.begin(), out.end(), [](const LyricLine& a, const LyricLine& b) {
        return a.timeSec < b.timeSec;
    });
    return out;
}

inline void MergeLrcTranslation(std::vector<LyricLine>& baseLyrics, const std::string& tlyricUtf8) {
    if (baseLyrics.empty() || tlyricUtf8.empty()) {
        return;
    }
    const auto trans = ParseLrcContent(tlyricUtf8);
    if (trans.empty()) {
        return;
    }
    for (auto& line : baseLyrics) {
        double bestDiff = 0.35;
        const std::wstring* bestMatch = nullptr;
        for (const auto& tl : trans) {
            const double diff = std::fabs(tl.timeSec - line.timeSec);
            if (diff < bestDiff) {
                bestDiff = diff;
                bestMatch = &tl.text;
            }
        }
        if (bestMatch && *bestMatch != line.text) {
            line.translation = *bestMatch;
        }
    }
}

} // namespace lg
