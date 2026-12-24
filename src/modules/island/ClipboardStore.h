#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace lg {

class ClipboardStore {
public:
    static constexpr size_t kMaxItems = 30;

    bool Load();
    bool Save() const;

    bool AttachListener(HWND hwnd);
    void DetachListener(HWND hwnd);

    bool OnClipboardUpdate();
    bool AddTextItemAsync(std::wstring text);
    bool ShouldIgnoreUpdate();
    bool CopyItemToSystem(size_t index);
    bool DeleteItem(size_t index);
    void ClearAll();

    bool IsPaused() const { return m_paused; }
    void SetPaused(bool paused) { m_paused = paused; }

    const std::vector<std::wstring>& Items() const { return m_items; }

private:
    std::wstring m_filePath;
    std::vector<std::wstring> m_items;
    bool m_paused = false;
    bool m_ignoreNextUpdate = false;
    bool m_listening = false;
};

} // namespace lg
