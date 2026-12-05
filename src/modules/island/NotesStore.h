#pragma once

#include <string>
#include <vector>

namespace lg {

struct NoteItem {
    std::wstring text;
    bool done = false;
};

class NotesStore {
public:
    static constexpr size_t kMaxNotes = 50;

    bool Load();
    bool Save() const;

    bool AddNote(const std::wstring& text);
    bool ToggleDone(size_t index);
    bool DeleteNote(size_t index);

    const std::vector<NoteItem>& Items() const { return m_items; }

private:
    std::wstring m_filePath;
    std::vector<NoteItem> m_items;
};

} // namespace lg
