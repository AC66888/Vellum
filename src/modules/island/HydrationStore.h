#pragma once

#include <string>

namespace lg {

class HydrationStore {
public:
    static constexpr int kDailyGoalMl = 3000;
    static constexpr int kBucketMl = 1500;
    static constexpr int kSipMl = 150;

    bool Load();
    bool Save() const;

    void EnsureToday();
    void AddSip();
    void UndoSip();

    int CurrentMl() const { return m_currentMl; }
    int GoalMl() const { return kDailyGoalMl; }

private:
    static std::wstring TodayDateKey();

    std::wstring m_filePath;
    std::wstring m_dateKey;
    int m_currentMl = 0;
};

} // namespace lg
