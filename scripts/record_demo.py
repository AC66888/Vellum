import ctypes
import ctypes.wintypes as wt
import os
import subprocess
import threading
import time
from PIL import ImageGrab, ImageDraw

# 启用 Per-Monitor V2 DPI 感知，确保 GetWindowRect 与鼠标坐标全部为真实物理像素
ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))

user32 = ctypes.windll.user32
FFMPEG = r"C:\Users\26411\AppData\Local\Programs\Python\Python311\Lib\site-packages\imageio_ffmpeg\binaries\ffmpeg-win-x86_64-v7.1.exe"
EXE = r"D:\LiquidGlass\build\Release\LiquidGlass.exe"
OUT_VIDEO = r"D:\LiquidGlass\dist\LiquidGlass_FullDemo.mp4"

INPUT_MOUSE = 0
INPUT_KEYBOARD = 1
MOUSEEVENTF_LEFTDOWN = 0x0002
MOUSEEVENTF_LEFTUP = 0x0004
KEYEVENTF_KEYUP = 0x0002
KEYEVENTF_UNICODE = 0x0004

class MOUSEINPUT(ctypes.Structure):
    _fields_ = [("dx", wt.LONG), ("dy", wt.LONG), ("mouseData", wt.DWORD),
                ("dwFlags", wt.DWORD), ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]

class KEYBDINPUT(ctypes.Structure):
    _fields_ = [("wVk", wt.WORD), ("wScan", wt.WORD), ("dwFlags", wt.DWORD),
                ("time", wt.DWORD), ("dwExtraInfo", ctypes.c_size_t)]

class HARDWAREINPUT(ctypes.Structure):
    _fields_ = [("uMsg", wt.DWORD), ("wParamL", wt.WORD), ("wParamH", wt.WORD)]

class _INPUTunion(ctypes.Union):
    _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT), ("hi", HARDWAREINPUT)]

class INPUT(ctypes.Structure):
    _fields_ = [("type", wt.DWORD), ("union", _INPUTunion)]

def send_mouse(flags):
    inp = INPUT(type=INPUT_MOUSE)
    inp.union.mi = MOUSEINPUT(0, 0, 0, flags, 0, 0)
    user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(INPUT))

def send_key(vk, up=False):
    inp = INPUT(type=INPUT_KEYBOARD)
    inp.union.ki = KEYBDINPUT(vk, 0, KEYEVENTF_KEYUP if up else 0, 0, 0)
    user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(INPUT))

def tap_key(vk, delay=0.05):
    send_key(vk, False)
    time.sleep(delay)
    send_key(vk, True)
    time.sleep(0.06)

def combo_key(vk1, vk2):
    send_key(vk1, False)
    time.sleep(0.05)
    send_key(vk2, False)
    time.sleep(0.06)
    send_key(vk2, True)
    time.sleep(0.05)
    send_key(vk1, True)
    time.sleep(0.15)

def type_text(text, interval=0.07):
    for ch in text:
        code = ord(ch)
        inp_down = INPUT(type=INPUT_KEYBOARD)
        inp_down.union.ki = KEYBDINPUT(0, code, KEYEVENTF_UNICODE, 0, 0)
        inp_up = INPUT(type=INPUT_KEYBOARD)
        inp_up.union.ki = KEYBDINPUT(0, code, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP, 0, 0)
        user32.SendInput(1, ctypes.byref(inp_down), ctypes.sizeof(INPUT))
        user32.SendInput(1, ctypes.byref(inp_up), ctypes.sizeof(INPUT))
        time.sleep(interval)

def get_cursor():
    pt = wt.POINT()
    user32.GetCursorPos(ctypes.byref(pt))
    return pt.x, pt.y

def move_smooth(tx, ty, duration=0.5, steps=30):
    sx, sy = get_cursor()
    for i in range(1, steps + 1):
        t = i / steps
        # ease in-out
        e = t * t * (3.0 - 2.0 * t)
        x = int(sx + (tx - sx) * e)
        y = int(sy + (ty - sy) * e)
        user32.SetCursorPos(x, y)
        time.sleep(duration / steps)

def click_at(x, y, move_dur=0.4):
    move_smooth(x, y, move_dur)
    time.sleep(0.08)
    send_mouse(MOUSEEVENTF_LEFTDOWN)
    time.sleep(0.06)
    send_mouse(MOUSEEVENTF_LEFTUP)
    time.sleep(0.15)

def get_rect(class_name):
    hwnd = user32.FindWindowW(class_name, None)
    if not hwnd:
        return None, None
    rc = wt.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(rc))
    return hwnd, rc

def set_clipboard_text(text):
    subprocess.run(
        ["powershell", "-NoProfile", "-Command", f"Set-Clipboard -Value '{text}'"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )

def main():
    os.makedirs(os.path.dirname(OUT_VIDEO), exist_ok=True)
    if os.path.exists(OUT_VIDEO):
        os.remove(OUT_VIDEO)

    # 1. 先显示桌面（Win+D），保证演示画面干净
    combo_key(0x5B, 0x44)  # VK_LWIN + 'D'
    time.sleep(0.8)

    # 2. 启动 LiquidGlass v1.0.0
    subprocess.Popen([EXE], cwd=os.path.dirname(EXE))
    time.sleep(2.2)

    # 预先写入两条剪贴板样本供灵动岛演示
    set_clipboard_text("https://github.com/LiquidGlass/Windows-Suite")
    time.sleep(0.25)
    set_clipboard_text("LiquidGlass v1.0.0 纯原生 C++20 液态玻璃桌面套件")
    time.sleep(0.3)

    scr_w = user32.GetSystemMetrics(0)
    scr_h = user32.GetSystemMetrics(1)
    print(f"Physical screen: {scr_w}x{scr_h}")

    # 3. 后台线程通过 PIL ImageGrab (CAPTUREBLT) 捕获 DWM 合成画面并实时管道喂给 FFmpeg 编码 H.264 MP4
    fps = 20
    cmd = [
        FFMPEG, "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{scr_w}x{scr_h}", "-r", str(fps),
        "-i", "-",
        "-vf", "scale=1920:-2",
        "-c:v", "libx264", "-preset", "veryfast", "-crf", "20",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart",
        OUT_VIDEO
    ]
    rec = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    stop_event = threading.Event()
    frame_count = [0]

    def capture_loop():
        period = 1.0 / fps
        while not stop_event.is_set():
            t0 = time.perf_counter()
            try:
                img = ImageGrab.grab(all_screens=False)
                if img.size != (scr_w, scr_h):
                    img = img.resize((scr_w, scr_h))
                # 绘制清晰光标指示点便于观看交互轨迹
                cx, cy = get_cursor()
                draw = ImageDraw.Draw(img)
                draw.ellipse((cx - 10, cy - 10, cx + 10, cy + 10), fill=(255, 255, 255), outline=(40, 140, 255), width=3)
                rec.stdin.write(img.tobytes())
                frame_count[0] += 1
            except Exception:
                break
            dt = time.perf_counter() - t0
            if dt < period:
                time.sleep(period - dt)

    cap_thread = threading.Thread(target=capture_loop, daemon=True)
    cap_thread.start()
    time.sleep(0.6)

    try:
        # Scene 1: 全景停留（展示 Dock + 顶部灵动岛 + 右侧时钟与音乐小组件）
        move_smooth(scr_w // 2, scr_h // 2, 0.4)
        time.sleep(1.8)

        # Scene 2: Dock 丝滑高刷波浪悬停放大
        _, dock_rc = get_rect("LiquidGlassDockBackdrop")
        if dock_rc:
            dock_y = (dock_rc.top + dock_rc.bottom) // 2
            move_smooth(dock_rc.left + 25, dock_y, 0.5)
            time.sleep(0.25)
            move_smooth(dock_rc.right - 25, dock_y, 1.8, steps=70)
            time.sleep(0.25)
            move_smooth(dock_rc.left + 35, dock_y, 1.4, steps=55)
            time.sleep(0.2)
            # 移出展示弹性恢复
            move_smooth(scr_w // 2, scr_h // 2, 0.5)
            time.sleep(0.8)

        # Scene 3: 顶部灵动岛展开 + 音乐 / 剪贴板 / 随手记三页签
        _, isl_rc = get_rect("LiquidGlassIslandBackdrop")
        if isl_rc:
            isl_cx = (isl_rc.left + isl_rc.right) // 2
            isl_cy = (isl_rc.top + isl_rc.bottom) // 2
            move_smooth(isl_cx, isl_cy, 0.55)
            time.sleep(1.5)  # 停留展示音乐页

            # 读取展开后的灵动岛位置
            _, isl_exp = get_rect("LiquidGlassIslandBackdrop")
            if isl_exp:
                scale = (isl_exp.right - isl_exp.left) / 412.0
                # 点击「剪贴板」页签（tab 1: left + 16 + 76 + 34 = left + 126 dip）
                click_at(int(isl_exp.left + 126 * scale), int(isl_exp.top + 25 * scale), 0.35)
                time.sleep(1.0)
                # 点击第一条剪贴板记录触发“已复制到剪贴板”轻提示
                click_at(int(isl_exp.left + 160 * scale), int(isl_exp.top + 100 * scale), 0.35)
                time.sleep(1.2)
                # 点击「随手记」页签（tab 2: left + 16 + 152 + 34 = left + 202 dip）
                click_at(int(isl_exp.left + 202 * scale), int(isl_exp.top + 25 * scale), 0.35)
                time.sleep(0.6)
                # 点击随手记输入框并输入便签 + 回车
                click_at(int(isl_exp.left + 140 * scale), int(isl_exp.top + 67 * scale), 0.3)
                type_text("LiquidGlass Demo OK", 0.05)
                tap_key(0x0D)  # Enter
                time.sleep(0.9)
                # 勾选刚添加的待办
                click_at(int(isl_exp.left + 40 * scale), int(isl_exp.top + 105 * scale), 0.3)
                time.sleep(0.9)

            # 移出鼠标让灵动岛平滑收起
            move_smooth(scr_w // 2, scr_h // 2, 0.5)
            time.sleep(1.2)

        # Scene 4: 点击 Dock 最右侧图标呼出「快捷控制中心」
        _, dock_rc2 = get_rect("LiquidGlassDockBackdrop")
        if dock_rc2:
            dock_y = (dock_rc2.top + dock_rc2.bottom) // 2
            click_at(dock_rc2.right - 38, dock_y, 0.55)
            time.sleep(1.3)
            _, cc_rc = get_rect("LiquidGlassControlCenterBackdrop")
            if cc_rc:
                cc_scale = (cc_rc.right - cc_rc.left) / 340.0
                # 轻扫滑块与磁贴展示交互
                move_smooth(int(cc_rc.left + 90 * cc_scale), int(cc_rc.top + 46 * cc_scale), 0.45)
                time.sleep(0.4)
                move_smooth(int(cc_rc.left + 180 * cc_scale), int(cc_rc.top + 128 * cc_scale), 0.45)
                time.sleep(0.6)
                move_smooth(int(cc_rc.left + 170 * cc_scale), int(cc_rc.top + 270 * cc_scale), 0.45)
                time.sleep(0.6)
            tap_key(0x1B)  # Esc 关闭控制中心
            time.sleep(0.9)

        # Scene 5: 全局热键 Alt+Space 呼出「极速应用搜索面板」
        combo_key(0x12, 0x20)  # VK_MENU (Alt) + VK_SPACE
        time.sleep(1.0)
        type_text("jsb", 0.12)  # 拼音首字母检索“记事本”
        time.sleep(1.0)
        tap_key(0x08); tap_key(0x08); tap_key(0x08)  # Backspace x3
        time.sleep(0.3)
        type_text("edge", 0.10)  # 英文模糊检索
        time.sleep(0.8)
        tap_key(0x28)  # Down arrow
        time.sleep(0.5)
        tap_key(0x1B)  # Esc 关闭搜索面板
        time.sleep(1.0)

        # Scene 6: 再次 Win+D 验证 Dock 与小组件/灵动岛防隐藏
        combo_key(0x5B, 0x44)
        time.sleep(1.6)

    finally:
        stop_event.set()
        cap_thread.join(timeout=5)
        try:
            rec.stdin.close()
        except Exception:
            pass
        rec.wait(timeout=15)

    if os.path.exists(OUT_VIDEO):
        mb = os.path.getsize(OUT_VIDEO) / (1024 * 1024)
        print(f"SUCCESS: {OUT_VIDEO} ({mb:.2f} MB, {frame_count[0]} frames)")
    else:
        print("FAILED: video not created")

if __name__ == "__main__":
    main()
