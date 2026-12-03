import asyncio
import re
import time
import subprocess
import keyboard
import pyautogui
import tkinter as tk
from tkinter import messagebox
from playwright.async_api import async_playwright
import win32clipboard
import win32com.client
import pythoncom
import io
from PIL import Image, ImageDraw, ImageFont
import collections
import threading
import queue
import win32gui
import win32con
import win32process
import sys
import os
import json
import uuid
import ctypes
import ctypes.wintypes
from contextlib import nullcontext
from datetime import datetime, timezone, timedelta

# FIX: DPI-awareness ДО создания любых окон. Иначе при масштабировании Windows
# (125%/150%) координаты UIA, pyautogui и tkinter расходятся.
try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)
except Exception:
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass

# FIX: pyperclip импортируем нормально, а не через __import__ внутри команды
try:
    import pyperclip
except ImportError:
    pyperclip = None

# Опциональный импорт UI Automation
try:
    import uiautomation as auto
    UIA_AVAILABLE = True
except ImportError:
    auto = None
    UIA_AVAILABLE = False

pyautogui.PAUSE = 0.5
pyautogui.FAILSAFE = True

CHROME_DEBUG  = "http://localhost:9222"
BLOCKED = ("format ", "del /", "shutdown", "diskpart", "rd /s", "rm -rf")
CONFIG_FILE = "config.json"

DEFAULT_SETTINGS = {
    "enable_zoom": True,
    "enable_grid": True,
    "enable_focus": True,
    "voice_enabled": True,
    "auto_buttons": True,
    "show_overlay": True,
    "custom_prompt": ""
}

ALLOWED_APPS = {
    "notepad": "notepad.exe",
    "calc": "calc.exe",
    "explorer": "explorer.exe",
    "cmd": "cmd.exe",
    "telegram": "telegram.exe",
    "mspaint": "mspaint.exe",
    "blender": "blender.exe",
    "osu": "osu.exe"
}

ZOOM_STATE = {"x": 0, "y": 0, "scale": 1.0}
IS_GRID_MODE = False
RECENT_ACTIONS = collections.deque(maxlen=3)
LAST_IMG_SIZE = (1920, 1080)

LAST_SAY_TIME = 0.0
SAY_COOLDOWN = 12

BUTTONS_OVERLAY_MS = 3500  # сколько живёт оверлей кнопок
LAST_ELEMENTS = {}   # id -> элемент (для 'click: #N')
UI_QUEUE = None      # очередь UI, чтобы показывать оверлей из любого места

# ==========================================
# 0. ОЗВУЧКА
# ==========================================
SPEAK_ENABLED = True
_SPEAK_QUEUE = queue.Queue()
_SPEAKER_READY = threading.Event()

def _speaker_worker():
    pythoncom.CoInitialize()
    try:
        speaker = win32com.client.Dispatch("SAPI.SpVoice")
        try:
            voices = speaker.GetVoices()
            for i in range(voices.Count):
                desc = voices.Item(i).GetDescription()
                if "russian" in desc.lower() or "irina" in desc.lower() or "pavel" in desc.lower():
                    speaker.Voice = voices.Item(i)
                    break
        except Exception:
            pass
        _SPEAKER_READY.set()
        while True:
            text = _SPEAK_QUEUE.get()
            if text is None:
                break
            try:
                speaker.Speak(text, 0)
            except Exception:
                pass
    except Exception as e:
        print(f"TTS init error: {e}")
        _SPEAKER_READY.set()
    finally:
        try:
            pythoncom.CoUninitialize()
        except Exception:
            pass

threading.Thread(target=_speaker_worker, daemon=True).start()

def speak(text):
    if not SPEAK_ENABLED or not text:
        return
    try:
        while _SPEAK_QUEUE.qsize() >= 2:
            try:
                _SPEAK_QUEUE.get_nowait()
            except queue.Empty:
                break
        _SPEAK_QUEUE.put(text)
    except Exception:
        pass

def speak_throttled(text, force=False, reset_timer=False):
    global LAST_SAY_TIME
    if not text:
        return
    now = time.time()
    if force or (now - LAST_SAY_TIME >= SAY_COOLDOWN):
        speak(text)
        LAST_SAY_TIME = 0 if reset_timer else now

# ==========================================
# 0.5. ЛИМИТ GOOGLE AI
# ==========================================
LAST_PROMPT = {"text": None, "image": None}
MSK_TZ = timezone(timedelta(hours=3))
LIMIT_PHRASES = (
    "достигли лимита", "превышен лимит",
    "limit reached", "usage limit", "rate limit",
)

def detect_limit_wait(text):
    if not text:
        return None
    tl = text.lower()
    if not any(p in tl for p in LIMIT_PHRASES):
        return None
    # FIX: \b, чтобы "в"/"at" не ловились внутри других слов
    m = re.search(r'\b(?:в|at)\s+(\d{1,2}):(\d{2})', text, re.IGNORECASE)
    if not m:
        m = re.search(r'(\d{1,2}):(\d{2})', text)
    if not m:
        return 3600
    try:
        hour, minute = int(m.group(1)), int(m.group(2))
        if hour > 23 or minute > 59:
            return 3600
    except (ValueError, IndexError):
        return 3600
    now_msk = datetime.now(MSK_TZ)
    target = now_msk.replace(hour=hour, minute=minute, second=0, microsecond=0)
    if target <= now_msk:
        # FIX: время уже прошло -> если только что (<5 мин), лимит почти сброшен;
        # иначе имеется в виду завтра
        if (now_msk - target).total_seconds() < 300:
            return 60
        target += timedelta(days=1)
    return max(60, int((target - now_msk).total_seconds() + 30))

def format_duration(seconds):
    seconds = max(0, int(seconds))
    h = seconds // 3600
    m = (seconds % 3600) // 60
    s = seconds % 60
    parts = []
    if h: parts.append(f"{h}ч")
    if m: parts.append(f"{m}м")
    if s or not parts: parts.append(f"{s}с")
    return " ".join(parts)

# ==========================================
# 0.7. КНОПКИ ЧЕРЕЗ UI AUTOMATION
# ==========================================
CLICKABLE_TYPES = {
    "ButtonControl", "HyperlinkControl", "MenuItemControl", "ListItemControl",
    "TabItemControl", "CheckBoxControl", "RadioButtonControl", "ComboBoxControl",
    "EditControl", "TreeItemControl", "SplitButtonControl",
}

# Окна-чаты с ИИ — их кнопки в промпт не подмешиваем
AI_CHAT_HINTS = ("chatgpt", "gemini", "claude", "copilot", "perplexity")

def _uia_ctx():
    """FIX: UIA в НЕ-главном потоке требует отдельной инициализации COM.
    Без этого все вызовы падали в except и кнопок не находилось."""
    if UIA_AVAILABLE:
        try:
            return auto.UIAutomationInitializerInThread()
        except Exception:
            pass
    return nullcontext()

def _is_ai_chat_title(title):
    t = (title or "").lower()
    if any(h in t for h in AI_CHAT_HINTS):
        return True
    if "google" in t and (" ии" in t or " ai" in t or "режим" in t):
        return True
    return False

def _get_hwnd_at_point(x, y):
    try:
        pt = ctypes.wintypes.POINT(int(x), int(y))
        return ctypes.windll.user32.WindowFromPoint(pt)
    except Exception:
        return 0

def _get_root_hwnd(hwnd):
    try:
        if not hwnd:
            return 0
        return ctypes.windll.user32.GetAncestor(hwnd, 2)
    except Exception:
        return 0

def _is_own_window(hwnd):
    """Окно принадлежит самому агенту (вспышка, рамки, плашка статуса)."""
    try:
        return win32process.GetWindowThreadProcessId(hwnd)[1] == os.getpid()
    except Exception:
        return False

def _is_visible_at_point(x, y, target_top_hwnd):
    if not target_top_hwnd:
        return True
    hwnd_at = _get_hwnd_at_point(x, y)
    if not hwnd_at:
        return False
    root = _get_root_hwnd(hwnd_at)
    # FIX: собственные оверлеи агента не считаются «перекрытием»
    if _is_own_window(root):
        return True
    return root == _get_root_hwnd(target_top_hwnd)

def get_virtual_screen():
    u = ctypes.windll.user32
    return (
        u.GetSystemMetrics(76), u.GetSystemMetrics(77),
        u.GetSystemMetrics(78), u.GetSystemMetrics(79),
    )

def _scan_from_ctrl(ctrl, top_hwnd=0, max_count=300, skip_overlap=True,
                    deadline=None, max_nodes=4000):
    """Сканирует кликабельные элементы внутри одного UIA-контрола.
    FIX: deque вместо list.pop(0), лимит узлов и таймаут (дерево Chrome огромное)."""
    results = []
    visited = 0
    q = collections.deque([(ctrl, 0)])
    while q and len(results) < max_count and visited < max_nodes:
        if deadline and time.time() > deadline:
            break
        item, depth = q.popleft()
        visited += 1
        try:
            type_name = item.ControlTypeName or ""
            if type_name in CLICKABLE_TYPES:
                rect = item.BoundingRectangle
                if rect and rect.right > rect.left and rect.bottom > rect.top:
                    x, y = rect.left, rect.top
                    w = rect.right - rect.left
                    h = rect.bottom - rect.top
                    name = (item.Name or "").strip()
                    if name and 5 < w < 1500 and 5 < h < 400 and x > -200 and y > -200:
                        try:
                            offscreen = item.IsOffscreen
                        except Exception:
                            offscreen = False
                        if not offscreen:
                            cx, cy = x + w // 2, y + h // 2
                            visible = True
                            if skip_overlap and top_hwnd:
                                visible = (
                                    _is_visible_at_point(cx, cy, top_hwnd)
                                    or _is_visible_at_point(x + max(2, w // 4), y + max(2, h // 4), top_hwnd)
                                )
                            if visible:
                                results.append({
                                    "type": type_name.replace("Control", ""),
                                    "name": name[:80],
                                    "x": x, "y": y, "w": w, "h": h,
                                    "cx": cx, "cy": cy,
                                })
            if depth < 30:
                for child in item.GetChildren():
                    q.append((child, depth + 1))
        except Exception:
            pass
    return results

def scan_buttons_raw(window_filter=None, max_per_window=300, skip_overlap=True, timeout=6.0):
    results = []
    if not UIA_AVAILABLE:
        return results
    deadline = time.time() + timeout
    with _uia_ctx():
        try:
            root = auto.GetRootControl()
            top_windows = root.GetChildren()
        except Exception as e:
            print(f"UIA error: {e}")
            return results

        for top_win in top_windows:
            if time.time() > deadline:
                break
            try:
                title = (top_win.Name or "").strip()
                if not title:
                    continue
                if window_filter and window_filter.lower() not in title.lower():
                    continue
                try:
                    if top_win.IsOffscreen:
                        continue
                except Exception:
                    pass
                top_hwnd = 0
                try:
                    top_hwnd = top_win.NativeWindowHandle or 0
                except Exception:
                    pass
                sub = _scan_from_ctrl(top_win, top_hwnd, max_per_window, skip_overlap, deadline)
                for b in sub:
                    b["window"] = title[:40]
                results.extend(sub)
            except Exception:
                continue

    seen = set()
    unique = []
    for b in results:
        key = (b["name"], b["cx"] // 4, b["cy"] // 4)
        if key in seen:
            continue
        seen.add(key)
        unique.append(b)
    unique.sort(key=lambda b: (b["y"], b["x"]))
    return unique

def list_visible_buttons(window_filter=None, max_count=80):
    raw = scan_buttons_raw(window_filter=window_filter, skip_overlap=True)
    raw = raw[:max_count]
    for i, b in enumerate(raw):
        b["id"] = i + 1
    return raw

def format_buttons_for_ai(buttons):
    if not buttons:
        return "INFO: Кликабельных элементов не найдено (возможно, игра или нестандартный UI)."
    lines = [f"КЛИКАБЕЛЬНЫЕ ЭЛЕМЕНТЫ ({len(buttons)}), координаты — абсолютные экранные:"]
    for b in buttons:
        lines.append(
            f"  [{b['id']}] {b['type']} «{b['name'][:50]}» → клик ({b['cx']},{b['cy']}) "
            f"| окно «{b['window']}»"
        )
    return "INFO: " + "\n".join(lines)

def _to_ai_coords(cx, cy):
    """FIX: переводим реальные координаты в систему координат ТЕКУЩЕЙ картинки,
    которую увидит ИИ (при zoom координаты иначе не совпадали и клик отклонялся)."""
    if IS_GRID_MODE:
        return cx, cy  # в режиме сетки ИИ использует реальные координаты
    ax = int((cx - ZOOM_STATE["x"]) * ZOOM_STATE["scale"])
    ay = int((cy - ZOOM_STATE["y"]) * ZOOM_STATE["scale"])
    if 0 <= ax < LAST_IMG_SIZE[0] and 0 <= ay < LAST_IMG_SIZE[1]:
        return ax, ay
    return None

def get_buttons_context(max_total=25, max_windows=3):
    """Скан видимых окон (кроме AI-чата) для подмешивания в промпт."""
    if not UIA_AVAILABLE:
        return ""
    try:
        hwnds = []
        def _cb(hwnd, _):
            try:
                if win32gui.IsWindowVisible(hwnd):
                    title = win32gui.GetWindowText(hwnd).strip()
                    if title and not _is_ai_chat_title(title):
                        rect = win32gui.GetWindowRect(hwnd)
                        w = rect[2] - rect[0]
                        h = rect[3] - rect[1]
                        if w > 200 and h > 100:
                            hwnds.append((hwnd, title))
            except Exception:
                pass
            return True
        win32gui.EnumWindows(_cb, None)

        results = []
        deadline = time.time() + 4.0
        with _uia_ctx():
            for hwnd, title in hwnds[:max_windows]:
                if len(results) >= max_total or time.time() > deadline:
                    break
                try:
                    ctrl = auto.ControlFromHandle(hwnd)
                    if not ctrl:
                        continue
                    top_hwnd = ctypes.windll.user32.GetAncestor(hwnd, 2) or hwnd
                    sub = _scan_from_ctrl(
                        ctrl, top_hwnd,
                        max_count=max_total - len(results),
                        skip_overlap=True,
                        deadline=deadline,
                    )
                    for b in sub:
                        b["window"] = title[:40]
                    results.extend(sub)
                except Exception:
                    continue

        lines = []
        for b in results:
            conv = _to_ai_coords(b["cx"], b["cy"])
            if conv is None:
                continue
            lines.append(
                f"  [{len(lines) + 1}] {b['type']} «{b['name'][:35]}» → клик ({conv[0]},{conv[1]}) "
                f"| «{b['window'][:25]}»"
            )
            if len(lines) >= max_total:
                break
        if not lines:
            return ""
        return f"КНОПКИ В ВИДИМЫХ ОКНАХ ({len(lines)}) — используй ТОЧНЫЕ координаты для click:\n" + "\n".join(lines)
    except Exception as e:
        print(f"get_buttons_context error: {e}")
        return ""

def _find_desktop_hwnds():
    """Окна с иконками рабочего стола: Progman ИЛИ WorkerW (зависит от версии Windows)."""
    roots, defviews = set(), []
    def _cb(hwnd, _):
        try:
            if win32gui.GetClassName(hwnd) in ("Progman", "WorkerW"):
                dv = win32gui.FindWindowEx(hwnd, 0, "SHELLDLL_DefView", None)
                if dv:
                    roots.add(hwnd)
                    defviews.append(dv)
        except Exception:
            pass
        return True
    try:
        win32gui.EnumWindows(_cb, None)
    except Exception:
        pass
    return roots, defviews

def _enum_visible_windows(max_windows=6):
    out = []
    def _cb(hwnd, _):
        try:
            if win32gui.IsWindowVisible(hwnd) and not win32gui.IsIconic(hwnd):
                title = win32gui.GetWindowText(hwnd).strip()
                cls = win32gui.GetClassName(hwnd)
                if title and title != "tk" and cls not in ("Progman", "WorkerW") \
                        and not _is_own_window(hwnd) and not _is_ai_chat_title(title):
                    r = win32gui.GetWindowRect(hwnd)
                    if r[2] - r[0] > 200 and r[3] - r[1] > 100:
                        out.append((hwnd, title))
        except Exception:
            pass
        return True
    try:
        win32gui.EnumWindows(_cb, None)
    except Exception:
        pass
    return out[:max_windows]

def scan_elements(max_total=60, timeout=5.0):
    """Единый скан: иконки рабочего стола + видимые окна. Возвращает элементы с id."""
    results = []
    if not UIA_AVAILABLE:
        return results
    deadline = time.time() + timeout
    with _uia_ctx():
        # 1) Иконки рабочего стола (видимы только если их не закрывают окна)
        try:
            roots, defviews = _find_desktop_hwnds()
            ctrls = []
            for dv in defviews:
                c = auto.ControlFromHandle(dv)
                if c:
                    ctrls.append(c)
            if not ctrls:
                # Запасной путь: ищем Progman/WorkerW прямо через UIA
                for c in auto.GetRootControl().GetChildren():
                    try:
                        if c.ClassName in ("Progman", "WorkerW"):
                            ctrls.append(c)
                            h = c.NativeWindowHandle
                            if h:
                                roots.add(h)
                    except Exception:
                        pass
            raw_total = kept = 0
            for ctrl in ctrls:
                for b in _scan_from_ctrl(ctrl, 0, 80, False, deadline):
                    raw_total += 1
                    x, y, w, h = b["x"], b["y"], b["w"], b["h"]
                    dx = max(2, w // 5)
                    dy = max(2, h // 5)
                    # 5 точек: центр + 4 угла со сдвигом внутрь. Иконка видна,
                    # только если ВСЕ точки попадают на рабочий стол.
                    pts = [
                        (x + w // 2,     y + h // 2),
                        (x + dx,         y + dy),
                        (x + w - dx,     y + dy),
                        (x + dx,         y + h - dy),
                        (x + w - dx,     y + h - dy),
                    ]
                    all_desktop = True
                    for px, py in pts:
                        root_at = _get_root_hwnd(_get_hwnd_at_point(px, py))
                        if not (root_at in roots or _is_own_window(root_at)):
                            all_desktop = False
                            break
                    if all_desktop:
                        b["window"] = "Рабочий стол"
                        b["desktop"] = True
                        results.append(b)
                        kept += 1
            print(f"[scan] рабочий стол: корней={len(roots)} контролов={len(ctrls)} "
                  f"найдено={raw_total} принято={kept}")
        except Exception as e:
            print(f"[scan] ошибка скана рабочего стола: {e}")
        # 2) Видимые окна
        for hwnd, title in _enum_visible_windows():
            if len(results) >= max_total or time.time() > deadline:
                break
            try:
                ctrl = auto.ControlFromHandle(hwnd)
                if not ctrl:
                    continue
                top_hwnd = ctypes.windll.user32.GetAncestor(hwnd, 2) or hwnd
                for b in _scan_from_ctrl(ctrl, top_hwnd, 40, True, deadline):
                    b["window"] = title[:40]
                    results.append(b)
            except Exception:
                continue
    print(f"[scan] всего до дедупликации: {len(results)}")
    seen, unique = set(), []
    for b in results:
        key = (b["name"], b["cx"] // 4, b["cy"] // 4)
        if key in seen:
            continue
        seen.add(key)
        unique.append(b)
    unique = unique[:max_total]
    for i, b in enumerate(unique):
        b["id"] = i + 1
    return unique

def annotate_image(image, elements):
    """Рисует рамки с НОМЕРАМИ прямо на скриншоте, который увидит ИИ."""
    if not elements:
        return image
    img = image.copy().convert("RGB")
    draw = ImageDraw.Draw(img)
    try:
        font = ImageFont.truetype("arial.ttf", 13)
    except Exception:
        font = ImageFont.load_default()
    sc, ox, oy = ZOOM_STATE["scale"], ZOOM_STATE["x"], ZOOM_STATE["y"]
    palette = [(0, 200, 90), (0, 160, 255), (255, 170, 0), (255, 60, 110),
               (170, 90, 255), (255, 110, 30)]
    for b in elements:
        x1, y1 = int((b["x"] - ox) * sc), int((b["y"] - oy) * sc)
        x2, y2 = int((b["x"] + b["w"] - ox) * sc), int((b["y"] + b["h"] - oy) * sc)
        if x2 < 0 or y2 < 0 or x1 >= img.width or y1 >= img.height:
            continue
        col = palette[b["id"] % len(palette)]
        draw.rectangle((x1, y1, x2, y2), outline=col, width=2)
        label = str(b["id"])
        try:
            tw = int(draw.textlength(label, font=font))
        except Exception:
            tw = 8 * len(label)
        lx, ly = max(0, x1), max(0, y1 - 16)
        draw.rectangle((lx, ly, lx + tw + 6, ly + 15), fill=col)
        draw.text((lx + 3, ly), label, fill=(0, 0, 0), font=font)
    return img

def elements_hint(elements):
    lines = [
        f"ЭЛЕМЕНТЫ НА ЭКРАНЕ ({len(elements)}). Каждый обведён рамкой с номером на скриншоте. "
        "Чтобы нажать — 'click: #N' (двойной клик: 'dclick: #N', ПКМ: 'rclick: #N'). "
        "Иконки рабочего стола открываются ТОЛЬКО двойным кликом."
    ]
    for b in elements:
        lines.append(f"  #{b['id']} {b['type']} «{b['name'][:35]}» | {b['window'][:25]}")
    return "\n".join(lines)

# ==========================================
# 1. НАСТРОЙКИ
# ==========================================
def load_settings():
    global SPEAK_ENABLED
    if os.path.exists(CONFIG_FILE):
        try:
            with open(CONFIG_FILE, "r", encoding="utf-8") as f:
                data = {**DEFAULT_SETTINGS, **json.load(f)}
                SPEAK_ENABLED = data.get("voice_enabled", True)
                return data
        except Exception:
            pass
    SPEAK_ENABLED = DEFAULT_SETTINGS.get("voice_enabled", True)
    return DEFAULT_SETTINGS.copy()

def save_settings(settings):
    try:
        with open(CONFIG_FILE, "w", encoding="utf-8") as f:
            json.dump(settings, f, ensure_ascii=False, indent=4)
    except Exception as e:
        print(f"Ошибка сохранения настроек: {e}")

def build_system_prompt(task):
    settings = load_settings()
    if settings.get("custom_prompt", "").strip():
        return settings["custom_prompt"].replace("{task}", task)

    auto_buttons = settings.get("auto_buttons", True) and UIA_AVAILABLE

    prompt = "Ты — визуальный компьютерный агент. Я прикрепляю скриншот экрана.\nПРАВИЛА:\n"
    prompt += "1. Если задача выполнена, напиши ТОЛЬКО слово FINISH.\n"

    rule_num = 2
    if settings["enable_zoom"]:
        prompt += f"{rule_num}. Если нужен зум, напиши 'zoom: x1,y1,x2,y2'.\n"
        rule_num += 1
    if settings["enable_grid"]:
        prompt += f"{rule_num}. Если нужна сетка, напиши 'grid: true'.\n"
        rule_num += 1

    prompt += f"{rule_num}. Команды: click: x,y|#N / dclick: x,y|#N / rclick: x,y|#N / move: x,y / scroll: up|down [N] / hotkey: ctrl+c / type: текст / run: cmd / wait: сек / press: key / focus: название / taskbar: номер / say: текст / windows: list / desktop: list / buttons: scan [фильтр]\n"
    rule_num += 1

    prompt += f"{rule_num}. ДЛЯ ПЕРЕКЛЮЧЕНИЯ ОКОН: 'taskbar: 1', 'taskbar: 2' или 'taskbar: next' (Alt+Tab). НЕ КЛИКАЙ по панели задач мышкой!\n"
    rule_num += 1

    prompt += f"{rule_num}. Если не уверен в координатах — сначала 'move: x,y' без click. Я пришлю скриншот. На скриншоте курсор мыши — красная стрелка, её ОСТРИЁ указывает точную позицию.\n"
    rule_num += 1

    prompt += f"{rule_num}. 'say: текст' — озвучить мысль вслух (TTS). Только когда застрял / объясняешь стратегию / ошибка. Максимум 1 раз на 3-4 шага. Совмещай с командами.\n"
    rule_num += 1

    prompt += f"{rule_num}. 'scroll: down 3' — колёсико вниз на 3 щелчка. 'scroll: up 5' — вверх. Сначала 'move: x,y'.\n"
    rule_num += 1

    prompt += f"{rule_num}. 'windows: list' — открытые окна. 'desktop: list' — ярлыки стола. 'buttons: scan' — сканировать и показать ВСЕ кликабельные кнопки с точными координатами.\n"
    rule_num += 1

    # FIX: правило про автоблок кнопок — только если он реально включён
    if auto_buttons:
        prompt += f"{rule_num}. ВАЖНО: на КАЖДОМ скриншоте кликабельные элементы обведены рамками с НОМЕРАМИ, а в сообщении будет список «ЭЛЕМЕНТЫ НА ЭКРАНЕ». Нажимай по номеру: 'click: #N' (ПКМ — 'rclick: #N', двойной клик — 'dclick: #N'). Иконки и файлы на рабочем столе и в проводнике открываются ТОЛЬКО двойным кликом 'dclick: #N'. НЕ гадай координаты на глаз, если элемент есть в списке!\n"
        rule_num += 1
        prompt += f"{rule_num}. Если нужного элемента нет в списке — используй 'buttons: scan <окно>' или 'zoom: x1,y1,x2,y2' + 'grid: true'.\n"
        rule_num += 1
    else:
        prompt += f"{rule_num}. Если не можешь определить координаты кнопки — используй 'buttons: scan <окно>' или 'zoom: x1,y1,x2,y2' + 'grid: true'.\n"
        rule_num += 1

    prompt += f"{rule_num}. Ярлыки рабочего стола открываются ТОЛЬКО двойным кликом: 'dclick: x,y'. Целься в ВЕРХНЮЮ часть иконки (над подписью), не в текст.\n"
    rule_num += 1

    if settings["enable_focus"]:
        prompt += f"{rule_num}. Если открыл программу и хочешь печатать — сначала 'focus: название_программы'.\n"

    prompt += f"\nЗадача: {task}"
    return prompt

# ==========================================
# 2. ОКНА И СКРИНШОТЫ
# ==========================================
def focus_window(title_keyword):
    """FIX: pygetwindow.activate() часто кидает исключение с кодом 0 даже при успехе.
    Используем win32 напрямую."""
    kw = (title_keyword or "").strip().lower()
    if not kw:
        return False
    found = []
    def _cb(hwnd, _):
        try:
            if win32gui.IsWindowVisible(hwnd):
                t = win32gui.GetWindowText(hwnd)
                if t and kw in t.lower():
                    found.append(hwnd)
        except Exception:
            pass
        return True
    try:
        win32gui.EnumWindows(_cb, None)
    except Exception:
        pass
    if not found:
        return False
    hwnd = found[0]
    try:
        if win32gui.IsIconic(hwnd):
            win32gui.ShowWindow(hwnd, win32con.SW_RESTORE)
        try:
            win32gui.SetForegroundWindow(hwnd)
        except Exception:
            # Windows блокирует смену фокуса — "пинаем" нажатием Alt
            keyboard.send("alt")
            win32gui.SetForegroundWindow(hwnd)
        return True
    except Exception as e:
        print(f"Не удалось сменить фокус окна: {e}")
        return False

def list_open_windows():
    result = []
    try:
        def _cb(hwnd, _):
            try:
                if win32gui.IsWindowVisible(hwnd):
                    title = win32gui.GetWindowText(hwnd)
                    if title and title.strip():
                        rect = win32gui.GetWindowRect(hwnd)
                        x, y = rect[0], rect[1]
                        w = rect[2] - rect[0]
                        h = rect[3] - rect[1]
                        if w > 80 and h > 50:
                            result.append((title, x, y, w, h))
            except Exception:
                pass
            return True
        win32gui.EnumWindows(_cb, None)
    except Exception:
        pass
    return result

def list_desktop_shortcuts():
    names = set()
    try:
        folders = [
            os.path.join(os.path.expanduser("~"), "Desktop"),
            os.path.join(os.path.expanduser("~"), "Рабочий стол"),
            "C:\\Users\\Public\\Desktop",
            "C:\\Users\\Public\\Рабочий стол",
        ]
        exts = (".lnk", ".url", ".exe", ".bat", ".cmd", ".ps1")
        for folder in folders:
            if not os.path.exists(folder):
                continue
            try:
                for f in os.listdir(folder):
                    if f.lower().endswith(exts):
                        names.add(os.path.splitext(f)[0])
            except Exception:
                pass
    except Exception:
        pass
    return sorted(names)

def copy_image_to_clipboard(image):
    output = io.BytesIO()
    image.convert("RGB").save(output, "BMP")
    data = output.getvalue()[14:]
    output.close()
    try:
        win32clipboard.OpenClipboard()
        win32clipboard.EmptyClipboard()
        win32clipboard.SetClipboardData(win32clipboard.CF_DIB, data)
    except Exception as e:
        print(f"Ошибка буфера обмена: {e}")
    finally:
        try:
            win32clipboard.CloseClipboard()
        except Exception:
            pass

def add_grid(image, step=100):
    global IS_GRID_MODE
    IS_GRID_MODE = True
    img = image.copy()
    draw = ImageDraw.Draw(img)
    w, h = img.size
    offset_x, offset_y = ZOOM_STATE["x"], ZOOM_STATE["y"]
    scale = ZOOM_STATE["scale"]

    start_x = (offset_x // step) * step
    if start_x < offset_x: start_x += step
    for real_x in range(start_x, offset_x + int(w / scale), step):
        local_x = int((real_x - offset_x) * scale)
        draw.line([(local_x, 0), (local_x, h)], fill=(255, 0, 0), width=1)
        draw.text((local_x + 2, 2), str(real_x), fill=(255, 0, 0))

    start_y = (offset_y // step) * step
    if start_y < offset_y: start_y += step
    for real_y in range(start_y, offset_y + int(h / scale), step):
        local_y = int((real_y - offset_y) * scale)
        draw.line([(0, local_y), (w, local_y)], fill=(255, 0, 0), width=1)
        draw.text((2, local_y + 2), str(real_y), fill=(255, 0, 0))
    return img

def get_screenshot(crop_type=None, ui_queue=None):
    global ZOOM_STATE, IS_GRID_MODE, LAST_IMG_SIZE
    IS_GRID_MODE = False
    img = pyautogui.screenshot()
    w, h = img.size
    ZOOM_STATE = {"x": 0, "y": 0, "scale": 1.0}

    if ui_queue:
        ui_queue.put("FLASH")
        time.sleep(0.15)  # даём вспышке отрисоваться и (с правкой №1) стать click-through

    cursor_x, cursor_y = pyautogui.position()

    if crop_type:
        ct = crop_type.lower().strip()
        x1, y1, x2, y2 = 0, 0, w, h
        if ct == "left": x2 = w // 2
        elif ct == "right": x1 = w // 2
        elif ct == "top": y2 = h // 2
        elif ct == "bottom": y1 = h // 2
        else:
            # FIX: раньше требовалось, чтобы строка начиналась с "zoom", а парсер
            # передавал только "x1,y1,x2,y2" — зум не работал вообще.
            try:
                coords = list(map(int, re.findall(r'-?\d+', ct)))
                if len(coords) == 4:
                    x1, x2 = sorted((coords[0], coords[2]))
                    y1, y2 = sorted((coords[1], coords[3]))
                    x1, y1 = max(0, x1), max(0, y1)
                    x2, y2 = min(w, x2), min(h, y2)
            except Exception:
                pass

        if x2 > x1 and y2 > y1 and (x2 - x1, y2 - y1) != (w, h):
            img = img.crop((x1, y1, x2, y2))
            scale = max(1.0, 800 / max(img.width, img.height))
            if scale > 1.0:
                img = img.resize((int(img.width * scale), int(img.height * scale)), Image.LANCZOS)
            ZOOM_STATE = {"x": x1, "y": y1, "scale": scale}

    draw = ImageDraw.Draw(img)
    local_cx = int((cursor_x - ZOOM_STATE["x"]) * ZOOM_STATE["scale"])
    local_cy = int((cursor_y - ZOOM_STATE["y"]) * ZOOM_STATE["scale"])

    if 0 <= local_cx < img.width and 0 <= local_cy < img.height:
        # Простая красная стрелка: ОСТРИЁ ровно в точке курсора, тело уходит вправо-вниз,
        # поэтому цель под курсором не закрыта (раньше круг с перекрестием перекрывал иконку).
        shape = [(0, 0), (0, 17), (4, 13), (7, 19), (10, 18), (7, 12), (12, 12)]
        pts = [(local_cx + dx, local_cy + dy) for dx, dy in shape]
        draw.polygon(pts, fill=(255, 40, 40), outline=(255, 255, 255))

    LAST_IMG_SIZE = (img.width, img.height)
    return img

# ==========================================
# 3. ПАРСИНГ И ВЫПОЛНЕНИЕ
# ==========================================
def parse_commands(text):
    lines = text.splitlines()
    cmds = []
    needs_screenshot = False
    crop_request = None
    use_grid = False

    for line in lines:
        line = line.replace("```", "").strip()
        line = re.sub(r'^[-\*\d\.]+\s+', '', line)
        if not line: continue

        if line.upper() in ("FINISH", "DONE"):
            cmds.append(("finish", ""))
            continue

        # FIX: grid/zoom распознаём только в НАЧАЛЕ строки. Раньше `"grid:" in line`
        # срабатывал на любом тексте (в т.ч. внутри say:/type:).
        if re.match(r'^grid\b\s*:?', line, re.IGNORECASE) and (
            line.lower() == "grid" or re.match(r'^grid\s*:', line, re.IGNORECASE)
        ):
            needs_screenshot = True
            use_grid = True
            continue
        mz = re.match(r'^zoom\s*:\s*(.*)', line, re.IGNORECASE)
        if mz:
            needs_screenshot = True
            crop_request = mz.group(1).strip().strip('"\'').lower()
            continue

        match = re.match(
            r'^(hotkey|press|type|wait|click|rclick|dclick|run|focus|move|taskbar|say|scroll|windows|desktop|buttons)\s*:\s*(.*)',
            line, re.IGNORECASE
        )
        if match:
            cmd = match.group(1).lower()
            val = match.group(2).strip()
            if val or cmd == "buttons":
                cmds.append((cmd, val))

    if needs_screenshot:
        return "screenshot", {"zoom": crop_request, "grid": use_grid, "cmds": cmds}
    return "commands", cmds

def _map_coords(ai_x, ai_y):
    """Координаты из картинки ИИ -> реальные экранные. None, если вне картинки."""
    if IS_GRID_MODE:
        return ai_x, ai_y
    img_w, img_h = LAST_IMG_SIZE
    if not (0 <= ai_x < img_w and 0 <= ai_y < img_h):
        return None
    real_x = int(ZOOM_STATE["x"] + (ai_x / ZOOM_STATE["scale"]))
    real_y = int(ZOOM_STATE["y"] + (ai_y / ZOOM_STATE["scale"]))
    return real_x, real_y

def execute_action(cmd, val, update_ui, ui_queue=None):
    global LAST_SAY_TIME
    try:
        if cmd == "focus":
            update_ui(f"🔍 Фокусирую: {val}")
            speak(f"Фокус: {val}")
            if not focus_window(val):
                return f"ОШИБКА: Окно '{val}' не найдено."
            time.sleep(1.0)

        elif cmd == "hotkey":
            update_ui(f"⌨️ Нажимаю: {val}")
            keys = [k.strip().lower() for k in val.split("+")]
            keys = ['windows' if k == 'win' else k for k in keys]
            keyboard.send("+".join(keys))
            time.sleep(1.0)

        elif cmd == "press":
            update_ui(f"⌨️ Нажимаю: {val}")
            keyboard.send(val.lower())
            time.sleep(1.0)

        elif cmd == "taskbar":
            if val.lower() == "next":
                update_ui("📌 Переключаю окно (Alt+Tab)")
                speak("Переключаю окно")
                keyboard.send("alt+tab")
            else:
                update_ui(f"📌 Переключаюсь на иконку {val}")
                keyboard.send(f"win+{val}")
            time.sleep(1.0)

        elif cmd == "type":
            if pyperclip is None:
                return "ОШИБКА: pyperclip не установлен. Выполни: pip install pyperclip"
            update_ui(f"⌨️ Ввожу текст: {val[:20]}...")
            pyperclip.copy(val)
            keyboard.send('ctrl+v')
            time.sleep(0.5)

        elif cmd == "say":
            update_ui(f"💭 ИИ: {val}")
            speak(val)
            LAST_SAY_TIME = time.time()
            time.sleep(0.3)

        elif cmd == "scroll":
            v = val.strip().lower()
            if "вверх" in v or "up" in v:
                direction, arrow = 1, "↑"
            else:
                direction, arrow = -1, "↓"
            nums = re.findall(r'\d+', v)
            clicks = 3
            if nums:
                try:
                    clicks = min(30, max(1, int(nums[0])))
                except ValueError:
                    clicks = 3
            update_ui(f"🖱️ Прокрутка {arrow} x{clicks}")
            pyautogui.scroll(direction * clicks)
            time.sleep(0.6)

        elif cmd == "windows":
            if val.strip().lower() in ("list", "all", "все", "показать", ""):
                wins = list_open_windows()
                update_ui(f"🪟 Окон: {len(wins)}")
                speak("Список окон")
                if not wins:
                    return "INFO: Открытых окон не найдено."
                lines = [f"ОТКРЫТЫЕ ОКНА ({len(wins)}):"]
                for i, (title, x, y, w, h) in enumerate(wins[:20], 1):
                    lines.append(f"{i}. «{title[:60]}» ({x},{y}) {w}x{h}")
                return "INFO: " + "\n".join(lines)
            return "INFO: Используй 'windows: list'."

        elif cmd == "desktop":
            if val.strip().lower() in ("list", "all", "все", "показать", ""):
                progs = list_desktop_shortcuts()
                update_ui(f"🖥️ Ярлыков: {len(progs)}")
                speak("Список программ на столе")
                if not progs:
                    return "INFO: Ярлыков на рабочем столе не найдено."
                return "INFO: ЯРЛЫКИ НА РАБОЧЕМ СТОЛЕ:\n" + ", ".join(progs[:60])
            return "INFO: Используй 'desktop: list'."

        elif cmd == "buttons":
            if not UIA_AVAILABLE:
                return "ОШИБКА: uiautomation не установлен. Выполни: pip install uiautomation"
            fw = val.strip() if val.strip() and val.strip().lower() not in ("scan", "all", "все") else None
            update_ui(f"🔎 Сканирую кнопки{' в ' + fw if fw else ''}...")
            speak("Сканирую кнопки")
            t0 = time.time()
            found = list_visible_buttons(window_filter=fw, max_count=80)
            elapsed = time.time() - t0

            LAST_ELEMENTS.clear()
            LAST_ELEMENTS.update({b["id"]: b for b in found})
            if ui_queue and found:
                ui_queue.put(("SHOW_BUTTONS", found))

            update_ui(f"🔎 Кнопок: {len(found)} ({elapsed:.1f}с)")
            if found:
                print(f"\n=== НАЙДЕНО {len(found)} КНОПОК за {elapsed:.2f}с ===")
                for b in found[:40]:
                    print(f"  [{b['id']:2d}] {b['type']:12s} «{b['name'][:40]:40s}» → ({b['cx']},{b['cy']}) | {b['window']}")
                print("=" * 60)
                # FIX: ждём чуть ДОЛЬШЕ жизни оверлея (раньше 3.2с < 3.5с — оверлей попадал в скриншот)
                time.sleep(BUTTONS_OVERLAY_MS / 1000 + 0.6)

            return format_buttons_for_ai(found)

        elif cmd == "run":
            app_name = val.strip().lower()
            if app_name not in ALLOWED_APPS:
                return f"ОШИБКА: Запуск '{val}' запрещен. Разрешены: {', '.join(ALLOWED_APPS.keys())}"
            update_ui(f"🚀 Запускаю: {app_name}")
            speak(f"Запускаю {app_name}")
            exe = ALLOWED_APPS[app_name]
            subprocess.Popen(["cmd", "/c", "start", "", exe], creationflags=subprocess.CREATE_NO_WINDOW)
            time.sleep(2.0)

        elif cmd == "wait":
            wait_time = max(0.0, min(float(val), 30.0))
            update_ui(f"⏳ Пауза: {wait_time} сек.")
            time.sleep(wait_time)

        elif cmd in ("move", "click", "rclick", "dclick"):
            mid = re.fullmatch(r"\s*(?:#|id\s*)?(\d+)\s*", val, re.IGNORECASE)
            if mid:
                # Клик по номеру элемента — точные координаты берём из UIA
                el = LAST_ELEMENTS.get(int(mid.group(1)))
                if not el:
                    return f"ОШИБКА: Элемента #{mid.group(1)} нет в последнем списке."
                real_x, real_y = el["cx"], el["cy"]
                if el.get("desktop") and cmd == "click":
                    cmd = "dclick"  # иконку стола одиночным кликом не открыть
            else:
                coords = re.findall(r"-?\d+", val)
                if len(coords) < 2:
                    return "ОШИБКА: Неверный формат координат."
                ai_x, ai_y = int(coords[0]), int(coords[1])
                mapped = _map_coords(ai_x, ai_y)
                if mapped is None:
                    img_w, img_h = LAST_IMG_SIZE
                    return f"ОШИБКА: Координаты ({ai_x},{ai_y}) за пределами картинки {img_w}x{img_h}!"
                real_x, real_y = mapped

            if cmd == "move":
                update_ui(f"🎯 Плавно навожу на: {real_x}, {real_y}")
                pyautogui.moveTo(real_x, real_y, duration=0.8)
                time.sleep(0.5)
            else:
                btn_name = {"click": "ЛКМ", "rclick": "ПКМ", "dclick": "2×ЛКМ"}[cmd]
                update_ui(f"🖱️ Плавно навожу и {btn_name}: {real_x}, {real_y}")
                pyautogui.moveTo(real_x, real_y, duration=0.8)
                time.sleep(0.3)
                if cmd == "dclick":
                    pyautogui.doubleClick()
                else:
                    pyautogui.click(button="left" if cmd == "click" else "right")
                time.sleep(1.0)
        return "OK"
    except Exception as e:
        update_ui(f"❌ Ошибка: {cmd}")
        return f"ОШИБКА: {e}"

# ==========================================
# 4. АГЕНТ
# ==========================================
def end_marker(prompt_id):
    return f"<<END:{prompt_id}>>"

async def ensure_ai_mode(page, update_ui, announce=True):
    try:
        url = page.url.lower()
        if "aimode" in url or "udm=50" in url:
            return True
        selectors = [
            'a[role="tab"]:has-text("Режим ИИ")', 'div[role="tab"]:has-text("Режим ИИ")',
            'a[role="tab"]:has-text("AI Mode")', 'div[role="tab"]:has-text("AI Mode")',
            'a:has-text("Режим ИИ")', 'a:has-text("AI Mode")',
            'button:has-text("Режим ИИ")', 'button:has-text("AI Mode")',
            '[aria-label="Режим ИИ"]', '[aria-label="AI Mode"]',
        ]
        for sel in selectors:
            try:
                loc = page.locator(sel).first
                if await loc.count() > 0:
                    try:
                        await loc.wait_for(state="visible", timeout=1000)
                    except Exception:
                        continue
                    if announce:
                        update_ui("🤖 Включаю режим ИИ...")
                        speak("Включаю режим ИИ")
                    await loc.click(timeout=3000)
                    await asyncio.sleep(2.5)
                    return True
            except Exception:
                continue
        return False
    except Exception as e:
        print(f"ensure_ai_mode error: {e}")
        return False

async def send_to_google(page, prompt_text, image, update_ui):
    update_ui("✍️ Отправляю данные в Google...")
    # FIX: запоминаем промпт БЕЗ блока кнопок — иначе при повторной отправке
    # после лимита блок кнопок дублировался (старый + новый).
    LAST_PROMPT["text"] = prompt_text
    LAST_PROMPT["image"] = image
    await ensure_ai_mode(page, update_ui, announce=False)

    # Автоподмешивание кнопок в промпт
    settings = load_settings()
    if settings.get("auto_buttons", True) and UIA_AVAILABLE:
        try:
            update_ui("🔎 Ищу кликабельные элементы...")
            elements = await asyncio.to_thread(scan_elements)
            LAST_ELEMENTS.clear()
            LAST_ELEMENTS.update({b["id"]: b for b in elements})
            if elements:
                if image is not None:
                    image = annotate_image(image, elements)  # номера прямо на скриншоте
                prompt_text = prompt_text + "\n\n" + elements_hint(elements)
                if UI_QUEUE and settings.get("show_overlay", True):
                    UI_QUEUE.put(("SHOW_BUTTONS", elements))
            else:
                update_ui("⚠️ Кликабельные элементы не найдены")
        except Exception as e:
            print(f"auto_buttons error: {e}")

    # FIX: закрывающий маркер. Страница содержит и ваш промпт, и ответ ИИ;
    # раньше «ответом» считалось всё после [id], т.е. ещё и ВЕСЬ ваш промпт
    # (из-за чего в команды попадали строки правил вроде 'zoom:'/'grid:').
    m = re.match(r'\[(\w+)\]', prompt_text)
    if m:
        prompt_text = prompt_text.rstrip() + "\n" + end_marker(m.group(1))

    input_box = page.locator('textarea:visible, [contenteditable="true"]:visible').first
    await input_box.wait_for(state="visible", timeout=15000)
    await input_box.click()
    await asyncio.sleep(0.3)

    for _ in range(3):
        await page.keyboard.press("Control+A")
        await page.keyboard.press("Backspace")
        await asyncio.sleep(0.1)

    if image:
        copy_image_to_clipboard(image)
        await page.keyboard.press("Control+V")
        update_ui("📎 Загружаю скриншот...")
        try:
            await page.wait_for_selector(
                'img[src^="data:"], img[src^="blob:"], [aria-label="Uploaded image"], .image-preview',
                timeout=8000, state="visible"
            )
        except Exception:
            await asyncio.sleep(2.0)
        await input_box.click()
        await asyncio.sleep(0.2)

    await page.keyboard.insert_text(prompt_text)
    await asyncio.sleep(0.5)
    await input_box.press("Enter")
    await asyncio.sleep(1.0)

    try:
        tag = await input_box.evaluate("el => el.tagName")
        cur = await input_box.input_value() if tag == "TEXTAREA" else await input_box.inner_text()
        if prompt_text[:10] in cur:
            send_btn = page.locator('button[aria-label*="Отправить"], button[aria-label*="Send"], button[type="submit"]').last
            await send_btn.click(timeout=3000)
            await asyncio.sleep(1.0)
    except Exception:
        pass
    update_ui("✅ Отправлено!")

async def wait_for_response(page, prompt_id, update_ui):
    update_ui("🧠 ИИ думает...")
    speak_throttled("Думаю")
    start_time = time.time()
    last_resp = ""
    stable_count = 0
    marker = end_marker(prompt_id)
    body_text = ""

    while time.time() - start_time < 90:
        await asyncio.sleep(0.5)
        try:
            body_text = await page.inner_text("body")
            if marker not in body_text:
                continue
            cur = body_text.rsplit(marker, 1)[-1].strip()
            if not cur:
                continue
            lw = detect_limit_wait(cur)
            if lw is not None:
                return ("LIMIT", lw)
            cur = re.sub(r'[\u200b-\u200d\uFEFF]', '', cur)
            if cur == last_resp:
                stable_count += 1
            else:
                last_resp = cur
                stable_count = 0
            if stable_count >= 6 or "Ответ от режима ИИ готов" in cur:
                return cur
        except Exception:
            pass

    # Таймаут: лимит ищем только в хвосте страницы, а не во всём body
    lw = detect_limit_wait(body_text[-1500:] if body_text else "")
    if lw is not None:
        return ("LIMIT", lw)
    update_ui("⚠️ Таймаут ответа ИИ")
    speak("Таймаут")
    return None

async def agent_loop(task_queue, result_queue, ui_queue, update_ui, stop_event):
    global UI_QUEUE
    UI_QUEUE = ui_queue
    p = None
    try:
        p = await async_playwright().start()
        browser = await p.chromium.connect_over_cdp(CHROME_DEBUG)
        if not browser.contexts:
            update_ui("❌ Нет активных контекстов браузера")
            result_queue.put(("FATAL", "Нет контекстов браузера"))
            return
        ctx = browser.contexts[0]

        page = None
        for p_page in ctx.pages:
            if "google.com" in p_page.url:
                page = p_page
                break

        if not page:
            if ctx.pages:
                page = ctx.pages[0]
                print(f"🌐 Перехожу на google.com в существующей вкладке ({page.url})...")
                try:
                    await page.goto("https://www.google.com", wait_until="domcontentloaded", timeout=15000)
                except Exception as e:
                    print(f"Не удалось перейти: {e}")
            else:
                print("🌐 Вкладок нет. Создаю новую...")
                page = await ctx.new_page()
                await page.goto("https://www.google.com", wait_until="domcontentloaded", timeout=15000)
            await asyncio.sleep(2)

        await ensure_ai_mode(page, update_ui, announce=True)
        update_ui("✅ Подключено. Ожидание задачи.")
        speak("Агент готов")
        if not UIA_AVAILABLE:
            print("⚠️ uiautomation не установлен: pip install uiautomation")
            speak("Модуль uiautomation не установлен, кнопки не работают")

        while not stop_event.is_set():
            try:
                # FIX: не блокируем event loop на секунду
                task = await asyncio.to_thread(task_queue.get, True, 1.0)
            except queue.Empty:
                continue
            if task == "EXIT":
                break

            prompt_id = uuid.uuid4().hex[:8]
            RECENT_ACTIONS.clear()
            update_ui(f"🚀 Задача: {task[:30]}...")
            speak("Новая задача")

            base_prompt = build_system_prompt(task)
            system_prompt = f"[{prompt_id}]\n" + base_prompt

            try:
                wins_now = list_open_windows()
                if wins_now:
                    win_lines = [f"\n\nОТКРЫТЫЕ ОКНА СЕЙЧАС ({len(wins_now)}):"]
                    for title, x, y, w, h in wins_now[:12]:
                        win_lines.append(f"  • «{title[:50]}» ({x},{y}) {w}x{h}")
                    system_prompt += "\n".join(win_lines)
            except Exception:
                pass

            try:
                screen = get_screenshot(ui_queue=ui_queue)
                await send_to_google(page, system_prompt, screen, update_ui)
            except Exception as e:
                update_ui(f"⚠️ Ошибка отправки: {e}")
                speak("Ошибка отправки")
                result_queue.put(("ERROR", str(e)))
                continue

            task_done = False
            while not task_done and not stop_event.is_set():
                response = await wait_for_response(page, prompt_id, update_ui)

                if isinstance(response, tuple) and response[0] == "LIMIT":
                    wait_secs = response[1]
                    speak("Достигнут лимит ИИ")
                    update_ui(f"⏸ Лимит ИИ. Ожидание {format_duration(wait_secs)}")
                    end = time.time() + wait_secs
                    while time.time() < end and not stop_event.is_set():
                        remaining = int(end - time.time())
                        update_ui(f"⏸ Лимит ИИ. Осталось: {format_duration(remaining)}")
                        chunk = min(5, max(1, remaining))
                        for _ in range(chunk):
                            if stop_event.is_set(): break
                            await asyncio.sleep(1)
                    if stop_event.is_set(): break
                    prompt_id = uuid.uuid4().hex[:8]
                    old_text = LAST_PROMPT.get("text") or ""
                    body = old_text.split("\n", 1)[-1] if "\n" in old_text else old_text
                    new_text = f"[{prompt_id}]\n{body}"
                    update_ui("🔁 Отправляю снова...")
                    speak("Продолжаю работу")
                    try:
                        await send_to_google(page, new_text, LAST_PROMPT.get("image"), update_ui)
                    except Exception as e:
                        update_ui(f"⚠️ Ошибка повторной отправки: {e}")
                        break
                    continue

                if response is None: break

                action_type, data = parse_commands(response)

                if action_type == "screenshot":
                    crop = data["zoom"]
                    grid = data["grid"]
                    cmds_before = data.get("cmds", [])
                    exec_results = []
                    info_results = []
                    for cmd, val in cmds_before:
                        if cmd != "say" and any(b in val.lower() for b in BLOCKED): continue
                        res = execute_action(cmd, val, update_ui, ui_queue)
                        if res == "OK":
                            pass
                        elif isinstance(res, str) and res.startswith("INFO:"):
                            info_results.append(res[5:].strip())
                        else:
                            exec_results.append(res)
                        time.sleep(0.5)

                    update_ui("📸 Делаю скриншот...")
                    speak("Снимок экрана")
                    screen = get_screenshot(crop, ui_queue)
                    if grid:
                        screen = add_grid(screen)

                    prompt_id = uuid.uuid4().hex[:8]
                    err_msg = f"\n(Ошибки: {exec_results})" if exec_results else ""
                    info_msg = f"\n{chr(10).join(info_results)}" if info_results else ""
                    sys_prompt = f"[{prompt_id}]\nВот запрошенный вид экрана.{err_msg}{info_msg}\nПродолжай.\n"
                    try:
                        await send_to_google(page, sys_prompt, screen, update_ui)
                    except Exception as e:
                        update_ui(f"⚠️ Ошибка отправки: {e}")
                        break
                    continue

                cmds = data
                if not cmds:
                    update_ui("⚠️ ИИ не дал команд")
                    prompt_id = uuid.uuid4().hex[:8]
                    sys_prompt = f"[{prompt_id}]\nТы не написал команды! Напиши их или FINISH."
                    try:
                        await send_to_google(page, sys_prompt, get_screenshot(ui_queue=ui_queue), update_ui)
                    except Exception:
                        break
                    continue

                if any(c[0] == "finish" for c in cmds):
                    # FIX: say: вместе с FINISH раньше терялся — озвучиваем его до завершения
                    said = False
                    for c, v in cmds:
                        if c == "say":
                            execute_action(c, v, update_ui, ui_queue)
                            said = True
                    update_ui("🎉 Задача выполнена!")
                    if not said:
                        speak("Задача выполнена")
                    task_done = True
                    break

                if len(cmds) == 1 and cmds[0][0] == "move":
                    res = execute_action(cmds[0][0], cmds[0][1], update_ui, ui_queue)
                    if res != "OK":
                        update_ui(f"⚠️ {res}")
                    print("🎯 Наведение готово. Скриншот...")
                    speak("Проверяю наведение")
                    screen = get_screenshot(ui_queue=ui_queue)
                    prompt_id = uuid.uuid4().hex[:8]
                    err = f"\n({res})" if res != "OK" else ""
                    sys_prompt = f"[{prompt_id}]\nЯ навел курсор.{err} Если верно — 'click: x,y'. Если нет — скорректируй, или 'buttons: scan'."
                    try:
                        await send_to_google(page, sys_prompt, screen, update_ui)
                    except Exception:
                        break
                    continue

                cmd_str = str(cmds)
                RECENT_ACTIONS.append(cmd_str)
                if len(RECENT_ACTIONS) == 3 and len(set(RECENT_ACTIONS)) == 1:
                    update_ui("⚠️ Зацикливание! Спрашиваю ИИ...")
                    speak_throttled("Обнаружено зацикливание", force=True, reset_timer=True)
                    RECENT_ACTIONS.clear()
                    prompt_id = uuid.uuid4().hex[:8]
                    sys_prompt = (
                        f"[{prompt_id}]\n"
                        "ВНИМАНИЕ! Ты повторяешь одни и те же действия.\n"
                        "Сначала 'say: ' — что пытаешься, почему не получается.\n"
                        "Потом смени подход:\n"
                        "  1) Кнопка/иконка? → 'buttons: scan <окно>' — получишь точные координаты.\n"
                        "  2) За пределами экрана? → 'move: x,y' + 'scroll: down 5'.\n"
                        "Дай новые команды или FINISH."
                    )
                    try:
                        await send_to_google(page, sys_prompt, get_screenshot(ui_queue=ui_queue), update_ui)
                    except Exception:
                        break
                    continue

                exec_results = []
                info_results = []
                for cmd, val in cmds:
                    if cmd != "say" and any(b in val.lower() for b in BLOCKED): continue
                    res = execute_action(cmd, val, update_ui, ui_queue)
                    if res == "OK":
                        pass
                    elif isinstance(res, str) and res.startswith("INFO:"):
                        info_results.append(res[5:].strip())
                    else:
                        exec_results.append(res)

                update_ui("🔍 Смотрю результат...")
                speak_throttled("Смотрю результат")
                screen = get_screenshot(ui_queue=ui_queue)
                prompt_id = uuid.uuid4().hex[:8]
                err_msg = f"\n(Ошибки: {exec_results})" if exec_results else ""
                info_msg = f"\n{chr(10).join(info_results)}" if info_results else ""
                sys_prompt = (
                    f"[{prompt_id}]\n"
                    f"Я выполнил: {cmd_str}.{err_msg}{info_msg}\n"
                    "Вот экран СЕЙЧАС. Продолжай. Если всё готово — FINISH."
                )
                try:
                    await send_to_google(page, sys_prompt, screen, update_ui)
                except Exception as e:
                    update_ui(f"⚠️ Ошибка отправки: {e}")
                    break

            if stop_event.is_set():
                break
            # FIX: раньше "DONE" слался и при ошибках/таймауте — UI врал «Задача выполнена»
            if task_done:
                result_queue.put("DONE")
            else:
                result_queue.put(("ERROR", "Задача прервана (ошибка/таймаут)"))

    except Exception as ge:
        update_ui(f"❌ Критическая ошибка: {ge}")
        speak("Критическая ошибка")
        # FIX: FATAL — поток агента завершён, продолжать запрашивать задачи бессмысленно
        result_queue.put(("FATAL", str(ge)))
    finally:
        if p:
            try:
                await p.stop()
            except Exception:
                pass

# ==========================================
# 5. ИНТЕРФЕЙС
# ==========================================
C_BG = "#14161c"
C_CARD = "#1c1f27"
C_BORDER = "#2a2e39"
C_TEXT = "#e6e8ee"
C_MUTED = "#8b91a1"
C_ACCENT = "#6c8cff"
C_GREEN = "#3ddc97"
C_RED = "#ff5d6c"
C_AMBER = "#ffb454"
FONT = "Segoe UI"

def _blend(c1, c2, t):
    a = [int(c1[i:i + 2], 16) for i in (1, 3, 5)]
    b = [int(c2[i:i + 2], 16) for i in (1, 3, 5)]
    return "#%02x%02x%02x" % tuple(int(x + (y - x) * t) for x, y in zip(a, b))

def _lighten(c, t=0.12):
    return _blend(c, "#ffffff", t)

def apply_dark_titlebar(win):
    """Тёмный заголовок окна (Windows 10 1809+/11)."""
    try:
        win.update_idletasks()
        hwnd = ctypes.windll.user32.GetParent(win.winfo_id())
        val = ctypes.c_int(1)
        for attr in (20, 19):
            ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, attr, ctypes.byref(val), ctypes.sizeof(val))
    except Exception:
        pass

def center_window(win, w, h):
    sw, sh = win.winfo_screenwidth(), win.winfo_screenheight()
    h = min(h, sh - 60)
    x = (sw - w) // 2
    y = max(10, (sh - h) // 3)
    win.geometry(f"{w}x{h}+{x}+{y}")

def rounded_rect(cv, x1, y1, x2, y2, r, **kw):
    pts = [x1 + r, y1, x2 - r, y1, x2, y1, x2, y1 + r, x2, y2 - r, x2, y2,
           x2 - r, y2, x1 + r, y2, x1, y2, x1, y2 - r, x1, y1 + r, x1, y1]
    return cv.create_polygon(pts, smooth=True, **kw)

class FlatButton(tk.Label):
    def __init__(self, parent, text, command, bg=C_CARD, fg=C_TEXT,
                 font=(FONT, 10, "bold"), padx=18, pady=8):
        super().__init__(parent, text=text, bg=bg, fg=fg, font=font,
                         padx=padx, pady=pady, cursor="hand2")
        self._bg, self._hv, self._cmd = bg, _lighten(bg, 0.14), command
        self.bind("<Enter>", lambda e: self.config(bg=self._hv))
        self.bind("<Leave>", lambda e: self.config(bg=self._bg))
        self.bind("<Button-1>", lambda e: self._cmd())

class Switch(tk.Canvas):
    def __init__(self, parent, variable, bg=C_CARD):
        super().__init__(parent, width=42, height=24, bg=bg, highlightthickness=0, cursor="hand2")
        self.var = variable
        self.bind("<Button-1>", lambda e: self.var.set(not self.var.get()))
        self.var.trace_add("write", lambda *a: self._draw())
        self._draw()

    def _draw(self):
        self.delete("all")
        on = self.var.get()
        col = C_ACCENT if on else "#3a3f4d"
        self.create_oval(0, 0, 24, 24, fill=col, outline=col)
        self.create_oval(18, 0, 42, 24, fill=col, outline=col)
        self.create_rectangle(12, 0, 30, 24, fill=col, outline=col)
        x = 20 if on else 2
        self.create_oval(x, 2, x + 20, 22, fill="#ffffff", outline="#ffffff")

class SettingRow(tk.Frame):
    def __init__(self, parent, title, subtitle, variable):
        super().__init__(parent, bg=C_CARD)
        left = tk.Frame(self, bg=C_CARD)
        left.pack(side="left", fill="x", expand=True, padx=14, pady=8)
        tk.Label(left, text=title, bg=C_CARD, fg=C_TEXT, font=(FONT, 10, "bold")).pack(anchor="w")
        tk.Label(left, text=subtitle, bg=C_CARD, fg=C_MUTED, font=(FONT, 8)).pack(anchor="w")
        Switch(self, variable).pack(side="right", padx=14)

def _card(parent):
    return tk.Frame(parent, bg=C_CARD, highlightthickness=1, highlightbackground=C_BORDER)

def _section_label(parent, text):
    tk.Label(parent, text=text, bg=C_BG, fg=C_MUTED, font=(FONT, 8, "bold")).pack(anchor="w", pady=(14, 5))

def _separator(parent):
    tk.Frame(parent, bg=C_BORDER, height=1).pack(fill="x", padx=14)

class StatusHUD:
    """Плашка статуса: перетаскивается, сворачивается в кружок, закрывается."""
    W, H, ORB = 540, 46, 46
    COLORS = {"idle": C_GREEN, "busy": C_ACCENT, "warn": C_AMBER, "error": C_RED}

    def __init__(self, root, on_close):
        self.root = root
        self.on_close = on_close
        self.collapsed = False
        self.text = "ИИ-Агент готов..."
        self.state = "idle"
        self._hov = None
        self._btn = None
        self._moved = False
        self._pl = False
        self._off = (0, 0)
        self.key = "#010101"

        self.win = tk.Toplevel(root)
        self.win.title("tk")
        self.win.overrideredirect(True)
        self.win.attributes("-topmost", True)
        self.win.configure(bg=self.key)
        try:
            self.win.attributes("-transparentcolor", self.key)
        except Exception:
            pass
        self.x = (root.winfo_screenwidth() - self.W) // 2
        self.y = 10

        self.cv = tk.Canvas(self.win, width=self.W, height=self.H, bg=self.key, highlightthickness=0)
        self.cv.pack()
        self.cv.bind("<ButtonPress-1>", self._press)
        self.cv.bind("<B1-Motion>", self._drag)
        self.cv.bind("<ButtonRelease-1>", self._release)
        self.cv.bind("<Motion>", self._motion)
        self.cv.bind("<Leave>", lambda e: self._set_hover(None))

        self._render()
        self._place()
        self.win.update_idletasks()
        self._pulse()

    @staticmethod
    def _classify(t):
        t = t or ""
        if "Отправлено" in t:
            return "busy"
        if "❌" in t or "Ошибка" in t or "ошибка" in t:
            return "error"
        if "⏸" in t or "⚠" in t:
            return "warn"
        if "✅" in t or "🎉" in t or "готов" in t.lower() or "Ожидание" in t:
            return "idle"
        return "busy"

    def _place(self):
        w, h = (self.ORB, self.ORB) if self.collapsed else (self.W, self.H)
        self.win.geometry(f"{w}x{h}+{self.x}+{self.y}")

    def _render(self):
        cv = self.cv
        cv.delete("all")
        col = self.COLORS[self.state]
        if self.collapsed:
            cv.config(width=self.ORB, height=self.ORB, cursor="hand2")
            cv.create_oval(1, 1, self.ORB - 1, self.ORB - 1, fill=C_BG, outline=C_BORDER)
            c = self.ORB // 2
            cv.create_oval(c - 7, c - 7, c + 7, c + 7, fill=col, outline="", tags="dot")
        else:
            W, H = self.W, self.H
            cv.config(width=W, height=H, cursor="fleur")
            rounded_rect(cv, 1, 1, W - 1, H - 1, 22, fill=C_BG, outline=C_BORDER)
            cv.create_oval(18, H // 2 - 6, 30, H // 2 + 6, fill=col, outline="", tags="dot")
            t = self.text if len(self.text) <= 64 else self.text[:63] + "…"
            cv.create_text(42, H // 2, text=t, anchor="w", fill=C_TEXT, font=(FONT, 10), tags="txt")
            for name, cx, sym in (("min", W - 62, "—"), ("close", W - 30, "✕")):
                cv.create_rectangle(cx - 14, 8, cx + 14, H - 8, fill=C_BG, outline="",
                                    tags=(f"btn_{name}", f"hit_{name}"))
                cv.create_text(cx, H // 2, text=sym, fill=C_MUTED,
                               font=(FONT, 11, "bold"), tags=(f"btn_{name}",))

    def set_text(self, text):
        self.text = text
        new_state = self._classify(text)
        if self.collapsed:
            self.state = new_state
            self.cv.itemconfig("dot", fill=self.COLORS[self.state])
            return
        self.state = new_state
        t = text if len(text) <= 64 else text[:63] + "…"
        self.cv.itemconfig("txt", text=t)
        self.cv.itemconfig("dot", fill=self.COLORS[self.state])

    def toggle(self):
        self.collapsed = not self.collapsed
        if not self.collapsed:
            self.x = max(0, min(self.x, self.root.winfo_screenwidth() - self.W))
        self._hov = None
        self._render()
        self._place()

    def _set_hover(self, name):
        if name == self._hov:
            return
        self._hov = name
        for n in ("min", "close"):
            self.cv.itemconfig(f"hit_{n}", fill="#2a2e39" if name == n else C_BG)

    def _motion(self, e):
        tags = self.cv.gettags("current")
        name = "min" if "btn_min" in tags else "close" if "btn_close" in tags else None
        self._set_hover(name)
        if not self.collapsed:
            self.cv.config(cursor="hand2" if name else "fleur")

    def _press(self, e):
        tags = self.cv.gettags("current")
        self._btn = next((t for t in tags if t in ("btn_min", "btn_close")), None)
        self._off = (e.x_root - self.x, e.y_root - self.y)
        self._moved = False

    def _drag(self, e):
        if self._btn:
            return
        nx, ny = e.x_root - self._off[0], e.y_root - self._off[1]
        if self._moved or abs(nx - self.x) + abs(ny - self.y) > 3:
            self._moved = True
            self.x, self.y = nx, ny
            self._place()

    def _release(self, e):
        tags = self.cv.gettags("current")
        btn, self._btn = self._btn, None
        if btn == "btn_min" and btn in tags:
            self.toggle()
        elif btn == "btn_close" and btn in tags:
            self.on_close()
        elif btn is None and self.collapsed and not self._moved:
            self.toggle()

    def _pulse(self):
        try:
            if self.state == "busy":
                self._pl = not self._pl
                self.cv.itemconfig("dot", fill=_lighten(C_ACCENT, 0.35) if self._pl else C_ACCENT)
            self.win.after(500, self._pulse)
        except tk.TclError:
            pass

class SettingsDialog(tk.Toplevel):
    def __init__(self, parent):
        super().__init__(parent)
        self.title("Настройки агента")
        self.configure(bg=C_BG)
        self.resizable(False, False)
        self.attributes("-topmost", True)
        self.transient(parent)
        s = load_settings()
        center_window(self, 540, 690)
        apply_dark_titlebar(self)

        pad = tk.Frame(self, bg=C_BG)
        pad.pack(fill="both", expand=True, padx=24, pady=18)
        tk.Label(pad, text="Настройки", bg=C_BG, fg=C_TEXT, font=(FONT, 16, "bold")).pack(anchor="w")

        _section_label(pad, "ВОЗМОЖНОСТИ АГЕНТА")
        card = _card(pad)
        card.pack(fill="x")
        self.var_zoom = tk.BooleanVar(value=s["enable_zoom"])
        self.var_grid = tk.BooleanVar(value=s["enable_grid"])
        self.var_focus = tk.BooleanVar(value=s["enable_focus"])
        SettingRow(card, "Zoom", "Приближение области экрана", self.var_zoom).pack(fill="x")
        _separator(card)
        SettingRow(card, "Сетка координат", "Накладывать сетку на скриншот", self.var_grid).pack(fill="x")
        _separator(card)
        SettingRow(card, "Переключение окон", "Команда focus: название", self.var_focus).pack(fill="x")

        _section_label(pad, "ИНТЕРФЕЙС И ПОИСК ЭЛЕМЕНТОВ")
        card2 = _card(pad)
        card2.pack(fill="x")
        self.var_voice = tk.BooleanVar(value=s.get("voice_enabled", True))
        self.var_buttons = tk.BooleanVar(value=s.get("auto_buttons", True))
        self.var_overlay = tk.BooleanVar(value=s.get("show_overlay", True))
        SettingRow(card2, "Озвучивать действия", "Голосовые комментарии (TTS)", self.var_voice).pack(fill="x")
        _separator(card2)
        SettingRow(card2, "Автопоиск кнопок", "Нумерация элементов на скриншоте (медленнее)", self.var_buttons).pack(fill="x")
        _separator(card2)
        SettingRow(card2, "Рамки на экране", "Показывать найденные элементы поверх экрана", self.var_overlay).pack(fill="x")

        _section_label(pad, "КАСТОМНЫЙ ПРОМПТ  ·  {task} — подставится текст задачи")
        pc = _card(pad)
        pc.pack(fill="x")
        self.text_prompt = tk.Text(pc, height=5, wrap="word", font=("Consolas", 9), bg=C_CARD, fg=C_TEXT,
                                   insertbackground=C_TEXT, relief="flat", borderwidth=0, padx=12, pady=10)
        self.text_prompt.pack(fill="x")
        self.text_prompt.insert("1.0", s.get("custom_prompt", ""))

        bf = tk.Frame(pad, bg=C_BG)
        bf.pack(fill="x", pady=(16, 0))
        FlatButton(bf, "Сохранить", self.save, bg=C_ACCENT, fg="#ffffff").pack(side="right")
        FlatButton(bf, "Отмена", self.destroy, bg=C_CARD, fg=C_TEXT, font=(FONT, 10)).pack(side="right", padx=(0, 10))

        self.bind("<Escape>", lambda e: self.destroy())
        self.wait_window(self)

    def save(self):
        save_settings({
            "enable_zoom": self.var_zoom.get(),
            "enable_grid": self.var_grid.get(),
            "enable_focus": self.var_focus.get(),
            "voice_enabled": self.var_voice.get(),
            "auto_buttons": self.var_buttons.get(),
            "show_overlay": self.var_overlay.get(),
            "custom_prompt": self.text_prompt.get("1.0", "end-1c").strip()
        })
        load_settings()
        self.destroy()

class TaskDialog(tk.Toplevel):
    def __init__(self, parent):
        super().__init__(parent)
        self.title("AI Agent — новая задача")
        self.configure(bg=C_BG)
        # Без transient и с resizable(False, False): кнопка «Свернуть» остаётся, окно видно в панели задач
        self.resizable(False, False)
        self.attributes("-topmost", True)
        self.result = None
        center_window(self, 540, 330)
        apply_dark_titlebar(self)

        pad = tk.Frame(self, bg=C_BG)
        pad.pack(fill="both", expand=True, padx=24, pady=20)

        head = tk.Frame(pad, bg=C_BG)
        head.pack(fill="x")
        tk.Frame(head, bg=C_ACCENT, width=4).pack(side="left", fill="y", padx=(0, 12))
        titles = tk.Frame(head, bg=C_BG)
        titles.pack(side="left")
        tk.Label(titles, text="Новая задача", bg=C_BG, fg=C_TEXT, font=(FONT, 16, "bold")).pack(anchor="w")
        tk.Label(titles, text="Опишите, что должен сделать агент", bg=C_BG, fg=C_MUTED, font=(FONT, 9)).pack(anchor="w")
        FlatButton(head, "⚙  Настройки", self.open_settings, bg=C_CARD, fg=C_TEXT,
                   font=(FONT, 9), padx=12, pady=6).pack(side="right")

        self.card = tk.Frame(pad, bg=C_CARD, highlightthickness=1,
                             highlightbackground=C_BORDER, highlightcolor=C_ACCENT)
        self.card.pack(fill="both", expand=True, pady=(16, 8))
        self.text_area = tk.Text(self.card, height=5, wrap="word", font=(FONT, 11), bg=C_CARD, fg=C_TEXT,
                                 insertbackground=C_TEXT, relief="flat", borderwidth=0, padx=14, pady=12)
        self.text_area.pack(fill="both", expand=True)
        self.text_area.bind("<FocusIn>", lambda e: self.card.config(highlightbackground=C_ACCENT))
        self.text_area.bind("<FocusOut>", lambda e: self.card.config(highlightbackground=C_BORDER))
        self.text_area.bind("<Return>", self._on_enter)

        tk.Label(pad, text="Например: «открой блокнот и напиши привет»   •   Enter — запуск, Shift+Enter — новая строка",
                 bg=C_BG, fg=C_MUTED, font=(FONT, 8)).pack(anchor="w")

        bf = tk.Frame(pad, bg=C_BG)
        bf.pack(fill="x", pady=(14, 0))
        FlatButton(bf, "🚀  Запустить", self.on_start, bg=C_ACCENT, fg="#ffffff").pack(side="right")
        FlatButton(bf, "Отмена", self.on_cancel, bg=C_CARD, fg=C_TEXT, font=(FONT, 10)).pack(side="right", padx=(0, 10))

        self.bind("<Escape>", lambda e: self.on_cancel())
        self.protocol("WM_DELETE_WINDOW", self.on_cancel)
        self.after(80, self.text_area.focus_force)
        self.wait_window(self)

    def _on_enter(self, event):
        if event.state & 0x0001:  # Shift — перенос строки
            return None
        self.on_start()
        return "break"

    def open_settings(self):
        SettingsDialog(self)

    def on_start(self):
        t = self.text_area.get("1.0", "end-1c").strip()
        if t:
            self.result = t
            self.destroy()

    def on_cancel(self):
        self.result = None
        self.destroy()

class AgentApp:
    def __init__(self):
        self.is_closing = False
        self.root = tk.Tk()
        self.root.withdraw()
        self.task_queue = queue.Queue()
        self.result_queue = queue.Queue()
        self.ui_queue = queue.Queue()
        self.stop_event = threading.Event()

        self.hud = StatusHUD(self.root, self.on_close)
        self._keep_on_top_loop()

        self.agent_thread = threading.Thread(target=self.run_agent, daemon=True)
        self.agent_thread.start()
        self.root.after(100, self.check_queues)
        self.root.protocol("WM_DELETE_WINDOW", self.on_close)

    def _apply_topmost(self):
        try:
            win32gui.SetWindowPos(
                self.hud.win.winfo_id(), win32con.HWND_TOPMOST, 0, 0, 0, 0,
                win32con.SWP_NOMOVE | win32con.SWP_NOSIZE
                | win32con.SWP_NOACTIVATE | win32con.SWP_SHOWWINDOW
            )
        except Exception:
            pass

    def _keep_on_top_loop(self):
        if self.is_closing:
            return
        try:
            self.hud.win.attributes("-topmost", True)
            self.hud.win.lift()
            self._apply_topmost()
        except Exception:
            pass
        try:
            self.root.after(500, self._keep_on_top_loop)
        except Exception:
            pass

    def show_flash(self):
        f = tk.Toplevel(self.root)
        f.overrideredirect(True)
        f.attributes("-topmost", True)
        f.attributes("-alpha", 0.3)
        f.configure(bg="white")
        w, h = self.root.winfo_screenwidth(), self.root.winfo_screenheight()
        f.geometry(f"{w}x{h}+0+0")
        f.update()
        try:
            hwnd = f.winfo_id()
            GWL_EXSTYLE      = -20
            WS_EX_LAYERED    = 0x00080000
            WS_EX_TRANSPARENT = 0x00000020
            ex = ctypes.windll.user32.GetWindowLongW(hwnd, GWL_EXSTYLE)
            ctypes.windll.user32.SetWindowLongW(
                hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED | WS_EX_TRANSPARENT
            )
            win32gui.SetWindowPos(hwnd, win32con.HWND_TOPMOST, 0, 0, 0, 0,
                                  win32con.SWP_NOMOVE | win32con.SWP_NOSIZE
                                  | win32con.SWP_NOACTIVATE | win32con.SWP_FRAMECHANGED)
        except Exception:
            pass
        f.after(100, f.destroy)

    def show_buttons_overlay(self, buttons, duration_ms=BUTTONS_OVERLAY_MS):
        """Оверлей с рамками + названиями кнопок."""
        if not buttons:
            return
        try:
            vx, vy, vw, vh = get_virtual_screen()
        except Exception:
            vx, vy, vw, vh = 0, 0, self.root.winfo_screenwidth(), self.root.winfo_screenheight()

        TRANSPARENT = "#010101"
        ov = tk.Toplevel(self.root)
        ov.overrideredirect(True)
        ov.attributes("-topmost", True)
        ov.geometry(f"{vw}x{vh}+{vx}+{vy}")
        ov.configure(bg=TRANSPARENT)
        try:
            ov.attributes("-transparentcolor", TRANSPARENT)
            ov.attributes("-alpha", 0.85)
        except Exception:
            pass

        canvas = tk.Canvas(ov, width=vw, height=vh, bg=TRANSPARENT, highlightthickness=0)
        canvas.pack()

        colors = ["#00ff88", "#00ccff", "#ffcc00", "#ff6688",
                  "#cc88ff", "#88ff88", "#ff8844", "#ff44cc"]

        for btn in buttons[:80]:
            x = btn["x"] - vx
            y = btn["y"] - vy
            w, h = btn["w"], btn["h"]
            color = colors[btn["id"] % len(colors)]
            canvas.create_rectangle(x, y, x + w, y + h, outline=color, width=2)

            label = f"{btn['id']} · {btn['name'][:28]}"
            est_w = min(280, max(50, len(label) * 7 + 12))
            if y >= 20:
                label_top, label_bottom = y - 18, y - 2
            else:
                label_top, label_bottom = y + 2, y + 18
            canvas.create_rectangle(x, label_top, x + est_w, label_bottom, fill=color, outline=color)
            canvas.create_text(x + 4, (label_top + label_bottom) // 2, text=label, anchor="w",
                               fill="black", font=("Arial", 9, "bold"))

        try:
            ov.update_idletasks()
            win32gui.SetWindowPos(ov.winfo_id(), win32con.HWND_TOPMOST, 0, 0, 0, 0,
                                  win32con.SWP_NOMOVE | win32con.SWP_NOSIZE | win32con.SWP_NOACTIVATE)
        except Exception:
            pass

        ov.after(duration_ms, ov.destroy)

    def update_overlay(self, text):
        self.ui_queue.put(("OVERLAY", text))

    def run_agent(self):
        asyncio.run(agent_loop(self.task_queue, self.result_queue, self.ui_queue,
                               self.update_overlay, self.stop_event))

    def ask_task(self):
        d = TaskDialog(self.root)
        if not d.result:
            self.on_close()
        else:
            self.task_queue.put(d.result)
            self.update_overlay("🚀 Задача принята в работу...")

    def on_close(self):
        if self.is_closing:
            return
        self.is_closing = True
        self.stop_event.set()
        self.task_queue.put("EXIT")
        try:
            _SPEAK_QUEUE.put(None)
        except Exception:
            pass
        self.agent_thread.join(timeout=5.0)
        try:
            self.root.destroy()
        except Exception:
            pass

    def check_queues(self):
        if self.is_closing:
            return
        try:
            while True:
                msg = self.ui_queue.get_nowait()
                if isinstance(msg, tuple) and msg[0] == "OVERLAY":
                    self.hud.set_text(msg[1])
                    try:
                        self.hud.win.lift()
                        self._apply_topmost()
                    except Exception:
                        pass
                elif isinstance(msg, tuple) and msg[0] == "SHOW_BUTTONS":
                    self.show_buttons_overlay(msg[1])
                elif msg == "FLASH":
                    self.show_flash()
        except queue.Empty:
            pass

        try:
            res = self.result_queue.get_nowait()
            if res == "DONE":
                self.hud.set_text("✅ Задача выполнена! Жду новую...")
                self.ask_task()
            elif isinstance(res, tuple) and res[0] == "FATAL":
                messagebox.showerror("Критическая ошибка агента",
                                     f"{res[1]}\n\nПроверь, что Chrome запущен с --remote-debugging-port=9222.")
                self.on_close()
            elif isinstance(res, tuple) and res[0] == "ERROR":
                self.hud.set_text(f"❌ Ошибка: {res[1][:60]}")
                self.ask_task()
        except queue.Empty:
            pass

        if self.is_closing:
            return
        try:
            self.root.after(100, self.check_queues)
        except tk.TclError:
            pass

    def run(self):
        self.root.after(100, self.ask_task)
        self.root.mainloop()


if __name__ == "__main__":
    app = AgentApp()
    app.run()