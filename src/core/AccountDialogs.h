#pragma once

#include <windows.h>

namespace lg {

class AppContext;

// 独立可激活的深色模态对话框（不带 WS_EX_NOACTIVATE，100% 支持中文输入法与 Ctrl+V 粘贴）
// 返回 true 表示用户成功保存了新账号
bool ShowAddMailAccountDialog(HWND owner, AppContext& ctx);
bool ShowAddAiAccountDialog(HWND owner, AppContext& ctx);

} // namespace lg
