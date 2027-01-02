#pragma once

#include <dwrite.h>
#include <wrl/client.h>
#include <string>

#include "modules/widgets/WidgetBase.h"

namespace lg {

// 液态玻璃桌面便签 + 内置 25 分钟专注番茄钟小组件
class NoteWidget final : public WidgetBase {
public:
    NoteWidget();
    ~NoteWidget() override;

protected:
    bool OnCreateContent() override;
    void OnDestroyContent() override;
    void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) override;
    bool OnPointerDown(float dipX, float dipY) override;
    void OnPointerMove(float dipX, float dipY) override;
    void OnPointerLeave() override;
    void OnPointerUp(float dipX, float dipY) override;
    void OnWidgetTimer(UINT_PTR timerId) override;
    void OnAppendContextMenu(HMENU hMenu) override;
    bool OnContextMenuCommand(UINT cmd) override;

private:
    static constexpr UINT_PTR kTimerIdPomodoro = 2701;
    static constexpr UINT kMenuIdEditNote = 42701;
    static constexpr UINT kMenuIdTogglePomo = 42702;
    static constexpr UINT kMenuIdResetPomo = 42703;
    static constexpr int kDefaultPomodoroSec = 25 * 60;

    D2D1_RECT_F GetEditBtnRect() const;
    D2D1_RECT_F GetPomoBtnRect() const;
    D2D1_RECT_F GetResetBtnRect() const;
    void PromptEditNote();
    void TogglePomodoro();
    void ResetPomodoro();

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_hdrFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_bodyFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_btnFmt;

    std::wstring m_noteText;
    int m_pomoRemainingSec = kDefaultPomodoroSec;
    bool m_pomoRunning = false;
    bool m_pomoFinished = false;
    int m_hoverBtn = 0; // 0=无, 1=番茄开始/暂停, 2=重置, 3=编辑
    int m_pressedBtn = 0;
};

} // namespace lg
