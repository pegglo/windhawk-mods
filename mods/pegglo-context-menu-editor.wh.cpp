// ==WindhawkMod==
// @id              pegglo-context-menu-editor
// @name            Pegglo context menu editor
// @description     Remove, rename, reorder and add your own buttons in right-click menus
// @version         1.0.0
// @author          pegglo
// @github          https://github.com/pegglo
// @include         explorer.exe
// @compilerOptions -lshell32 -luser32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Pegglo context menu editor

Edits classic Windows right-click menus (File Explorer, the desktop, the
taskbar, and the full "Show more options" menu on Windows 11).

You can:

- **Remove** buttons by name (for example `Share`, `Give access to`)
- **Rename** buttons
- **Move buttons to the top** of the menu
- **Add your own buttons** that open a program, folder, file or website

## How names are matched

Type the button text the way it appears in the menu. Matching ignores upper and
lower case, the underlined `&` shortcut letter, any shortcut text after a tab,
and a trailing `...`. So `open with` matches "Open with...".

## Adding your own buttons

Custom buttons only appear in menus that contain one of the "Show custom
buttons in menus containing" entries (by default `Properties`, `Refresh`,
`Taskbar settings` and `Task Manager`). This stops them showing up in every
menu in every window. Add more entries if a menu you want to change is missed.

## Seeing every button

Windhawk's settings page can't draw a live menu, so turn on **Show menu
buttons in the log**. Every right-click menu you open is then written to the
mod's log laid out like the menu itself, in the same order, with separators and
submenus indented:

```
Open
Open in new window
--------
Share
Send to  >
    Bluetooth device
    Desktop (create shortcut)
--------
Properties
```

Copy the names straight from there into the remove, rename or move settings.
It shows whichever classic menu you open. On Windows 11, hold **Shift** while
you right-click (or press **Shift+F10**) to open the full classic menu
directly instead of the compact one.

## Limitations

- The new compact Windows 11 right-click menu is drawn differently from the
  classic menu, so this mod may not change it. The full menu behind "Show more
  options" is a classic menu and is edited.
- Submenus that Windows fills in only when you open them (such as "Send to")
  may not be editable.
- The mod runs in File Explorer only. To affect other programs, open the mod's
  **Advanced** tab in Windhawk and add them to the custom process list.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- removeItems: [""]
  $name: Buttons to remove
  $description: Button names to hide, one per line. Example - Share, Give access to, Add to Favorites.
- renameItems:
  - - from: ""
      $name: Original text
    - to: ""
      $name: New text
  $name: Buttons to rename
- moveToTop: [""]
  $name: Buttons to move to the top
  $description: Button names to move to the top of the menu, in the order you want them.
- customItems:
  - - text: ""
      $name: Button text
    - program: ""
      $name: Program, folder, file or website
      $description: Example - notepad.exe, C:\Games, https://example.com
    - args: ""
      $name: Arguments (optional)
  $name: Custom buttons
- customPosition: bottom
  $name: Where custom buttons go
  $options:
  - bottom: Bottom of the menu
  - top: Top of the menu
- logMenus: false
  $name: Show menu buttons in the log
  $description: When on, every right-click menu you open is written to this mod's log, laid out like the menu, so you can copy the exact button names.
- customMenuAnchors: ["Properties", "Refresh", "Taskbar settings", "Task Manager"]
  $name: Show custom buttons in menus containing
  $description: Custom buttons are only added to menus that contain at least one of these buttons.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

constexpr UINT kCustomBaseId = 0xE000;

struct RenameRule {
    std::wstring from;  // normalized
    std::wstring to;
};

struct CustomItem {
    std::wstring text;
    std::wstring program;
    std::wstring args;
};

static struct {
    std::vector<std::wstring> remove;   // normalized
    std::vector<std::wstring> moveTop;  // normalized
    std::vector<std::wstring> anchors;  // normalized
    std::vector<RenameRule> rename;
    std::vector<CustomItem> custom;
    bool customAtTop = false;
    bool logMenus = false;
} g_cfg;

static SRWLOCK g_lock = SRWLOCK_INIT;

using TrackPopupMenuEx_t = BOOL(WINAPI*)(HMENU, UINT, int, int, HWND, LPTPMPARAMS);
using TrackPopupMenu_t = BOOL(WINAPI*)(HMENU, UINT, int, int, int, HWND, const RECT*);
static TrackPopupMenuEx_t g_origTrackPopupMenuEx = nullptr;
static TrackPopupMenu_t g_origTrackPopupMenu = nullptr;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static std::wstring Normalize(const std::wstring& in) {
    std::wstring out;
    for (wchar_t c : in) {
        if (c == L'\t') break;
        if (c == L'&') continue;
        out.push_back(static_cast<wchar_t>(towlower(c)));
    }
    // Trim whitespace.
    size_t b = 0, e = out.size();
    while (b < e && iswspace(out[b])) b++;
    while (e > b && iswspace(out[e - 1])) e--;
    out = out.substr(b, e - b);
    // Strip a trailing ellipsis.
    while (!out.empty() && (out.back() == L'.' || out.back() == 0x2026)) out.pop_back();
    while (!out.empty() && iswspace(out.back())) out.pop_back();
    return out;
}

static std::wstring GetItemText(HMENU menu, int pos) {
    wchar_t buf[512];
    int n = GetMenuStringW(menu, pos, buf, 512, MF_BYPOSITION);
    if (n <= 0) return L"";
    return std::wstring(buf, n);
}

static bool IsSeparator(HMENU menu, int pos) {
    MENUITEMINFOW mii = {};
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_FTYPE;
    if (!GetMenuItemInfoW(menu, pos, TRUE, &mii)) return false;
    return (mii.fType & MFT_SEPARATOR) != 0;
}

static bool InList(const std::vector<std::wstring>& list, const std::wstring& norm) {
    return std::find(list.begin(), list.end(), norm) != list.end();
}

// ---------------------------------------------------------------------------
// Menu editing
// ---------------------------------------------------------------------------

static void CleanSeparators(HMENU menu) {
    int n = GetMenuItemCount(menu);
    if (n <= 0) return;

    bool prevSep = true;  // treat the start of the menu as a separator
    for (int i = 0; i < n; i++) {
        bool sep = IsSeparator(menu, i);
        if (sep && prevSep) {
            DeleteMenu(menu, i, MF_BYPOSITION);
            i--;
            n--;
            continue;
        }
        prevSep = sep;
    }

    n = GetMenuItemCount(menu);
    while (n > 0 && IsSeparator(menu, n - 1)) {
        DeleteMenu(menu, n - 1, MF_BYPOSITION);
        n--;
    }
}

// Removes and renames items. Returns true if anything was removed.
static bool ApplyRemoveAndRename(HMENU menu, int depth) {
    bool removedAny = false;
    int n = GetMenuItemCount(menu);

    for (int i = n - 1; i >= 0; i--) {
        MENUITEMINFOW mii = {};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_FTYPE | MIIM_SUBMENU;
        if (!GetMenuItemInfoW(menu, i, TRUE, &mii)) continue;
        if (mii.fType & MFT_SEPARATOR) continue;

        std::wstring norm = Normalize(GetItemText(menu, i));
        if (norm.empty()) continue;

        if (InList(g_cfg.remove, norm)) {
            DeleteMenu(menu, i, MF_BYPOSITION);
            removedAny = true;
            continue;
        }

        for (const auto& rule : g_cfg.rename) {
            if (rule.from == norm && !rule.to.empty()) {
                MENUITEMINFOW setInfo = {};
                setInfo.cbSize = sizeof(setInfo);
                setInfo.fMask = MIIM_STRING;
                setInfo.dwTypeData = const_cast<wchar_t*>(rule.to.c_str());
                SetMenuItemInfoW(menu, i, TRUE, &setInfo);
                break;
            }
        }

        if (mii.hSubMenu && depth < 4) {
            if (ApplyRemoveAndRename(mii.hSubMenu, depth + 1)) {
                CleanSeparators(mii.hSubMenu);
            }
        }
    }
    return removedAny;
}

static void MoveItemToTop(HMENU menu, int pos) {
    wchar_t buf[512];
    MENUITEMINFOW mii = {};
    mii.cbSize = sizeof(mii);
    mii.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_CHECKMARKS |
                MIIM_DATA | MIIM_STRING | MIIM_BITMAP;
    mii.dwTypeData = buf;
    mii.cch = 512;
    if (!GetMenuItemInfoW(menu, pos, TRUE, &mii)) return;
    if (!RemoveMenu(menu, pos, MF_BYPOSITION)) return;  // keeps any submenu alive
    InsertMenuItemW(menu, 0, TRUE, &mii);
}

static void ApplyMoveToTop(HMENU menu) {
    // Walk the list backwards so the first entry ends up at the very top.
    for (size_t k = g_cfg.moveTop.size(); k-- > 0;) {
        int n = GetMenuItemCount(menu);
        for (int i = 0; i < n; i++) {
            if (Normalize(GetItemText(menu, i)) == g_cfg.moveTop[k]) {
                if (i != 0) MoveItemToTop(menu, i);
                break;
            }
        }
    }
}

static bool MenuHasAnchor(HMENU menu) {
    int n = GetMenuItemCount(menu);
    for (int i = 0; i < n; i++) {
        std::wstring norm = Normalize(GetItemText(menu, i));
        if (!norm.empty() && InList(g_cfg.anchors, norm)) return true;
    }
    return false;
}

static void AddCustomItems(HMENU menu) {
    if (g_cfg.custom.empty()) return;
    if (GetMenuState(menu, kCustomBaseId, MF_BYCOMMAND) != static_cast<UINT>(-1)) return;

    if (g_cfg.customAtTop) {
        int pos = 0;
        for (size_t i = 0; i < g_cfg.custom.size(); i++) {
            InsertMenuW(menu, pos++, MF_BYPOSITION | MF_STRING,
                        kCustomBaseId + static_cast<UINT>(i), g_cfg.custom[i].text.c_str());
        }
        InsertMenuW(menu, pos, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
    } else {
        int n = GetMenuItemCount(menu);
        if (n > 0 && !IsSeparator(menu, n - 1)) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        for (size_t i = 0; i < g_cfg.custom.size(); i++) {
            AppendMenuW(menu, MF_STRING, kCustomBaseId + static_cast<UINT>(i),
                        g_cfg.custom[i].text.c_str());
        }
    }
}

// Writes the menu to the log, laid out like the menu itself.
static void LogMenu(HMENU menu, int depth) {
    int n = GetMenuItemCount(menu);
    for (int i = 0; i < n; i++) {
        MENUITEMINFOW mii = {};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_FTYPE | MIIM_SUBMENU;
        if (!GetMenuItemInfoW(menu, i, TRUE, &mii)) continue;

        std::wstring indent(static_cast<size_t>(depth) * 4, L' ');

        if (mii.fType & MFT_SEPARATOR) {
            Wh_Log(L"%s--------", indent.c_str());
            continue;
        }

        std::wstring clean;
        for (wchar_t c : GetItemText(menu, i)) {
            if (c == L'\t') break;
            if (c == L'&') continue;
            clean.push_back(c);
        }
        if (clean.empty()) clean = L"(no text)";

        Wh_Log(L"%s%s%s", indent.c_str(), clean.c_str(), mii.hSubMenu ? L"  >" : L"");

        if (mii.hSubMenu && depth < 3) {
            LogMenu(mii.hSubMenu, depth + 1);
        }
    }
}

static void PrepareMenu(HMENU menu) {
    if (!IsMenu(menu)) return;

    AcquireSRWLockShared(&g_lock);

    if (g_cfg.logMenus) {
        Wh_Log(L"=== Right-click menu (%d buttons) ===", GetMenuItemCount(menu));
        LogMenu(menu, 0);
    }

    bool wantCustom = !g_cfg.custom.empty() && MenuHasAnchor(menu);

    if (ApplyRemoveAndRename(menu, 0)) {
        CleanSeparators(menu);
    }
    if (!g_cfg.moveTop.empty()) {
        ApplyMoveToTop(menu);
    }
    if (wantCustom) {
        AddCustomItems(menu);
    }

    ReleaseSRWLockShared(&g_lock);
}

// ---------------------------------------------------------------------------
// Running custom buttons
// ---------------------------------------------------------------------------

struct LaunchRequest {
    std::wstring program;
    std::wstring args;
};

static DWORD WINAPI LaunchThread(LPVOID param) {
    LaunchRequest* req = static_cast<LaunchRequest*>(param);
    ShellExecuteW(nullptr, L"open", req->program.c_str(),
                  req->args.empty() ? nullptr : req->args.c_str(), nullptr, SW_SHOWNORMAL);
    delete req;
    return 0;
}

// Returns true if cmd was one of our custom buttons (and runs it).
static bool HandleCustomCommand(UINT cmd) {
    if (cmd < kCustomBaseId) return false;

    LaunchRequest* req = nullptr;
    AcquireSRWLockShared(&g_lock);
    size_t index = cmd - kCustomBaseId;
    if (index < g_cfg.custom.size()) {
        req = new LaunchRequest{g_cfg.custom[index].program, g_cfg.custom[index].args};
    }
    ReleaseSRWLockShared(&g_lock);

    if (!req) return false;

    HANDLE h = CreateThread(nullptr, 0, LaunchThread, req, 0, nullptr);
    if (h) {
        CloseHandle(h);
    } else {
        delete req;
    }
    return true;
}

// Takes the result of a TPM_RETURNCMD popup and gives the caller what it
// originally asked for.
static BOOL FinishTrack(BOOL result, UINT originalFlags, HWND hwnd) {
    bool callerWantsCmd = (originalFlags & TPM_RETURNCMD) != 0;
    UINT cmd = static_cast<UINT>(result);

    if (cmd != 0 && HandleCustomCommand(cmd)) {
        return callerWantsCmd ? 0 : TRUE;
    }

    if (callerWantsCmd) return result;

    if (cmd != 0 && hwnd && !(originalFlags & TPM_NONOTIFY)) {
        PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------

static BOOL WINAPI TrackPopupMenuEx_hook(HMENU hmenu, UINT flags, int x, int y, HWND hwnd,
                                         LPTPMPARAMS lptpm) {
    if (!hmenu) return g_origTrackPopupMenuEx(hmenu, flags, x, y, hwnd, lptpm);

    PrepareMenu(hmenu);
    BOOL r = g_origTrackPopupMenuEx(hmenu, flags | TPM_RETURNCMD, x, y, hwnd, lptpm);
    return FinishTrack(r, flags, hwnd);
}

static BOOL WINAPI TrackPopupMenu_hook(HMENU hmenu, UINT flags, int x, int y, int reserved,
                                       HWND hwnd, const RECT* rect) {
    if (!hmenu) return g_origTrackPopupMenu(hmenu, flags, x, y, reserved, hwnd, rect);

    PrepareMenu(hmenu);
    BOOL r = g_origTrackPopupMenu(hmenu, flags | TPM_RETURNCMD, x, y, reserved, hwnd, rect);
    return FinishTrack(r, flags, hwnd);
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

static std::wstring GetString(PCWSTR fmt, int i) {
    PCWSTR v = Wh_GetStringSetting(fmt, i);
    std::wstring out = v ? v : L"";
    if (v) Wh_FreeStringSetting(v);
    return out;
}

static std::vector<std::wstring> LoadNormalizedList(PCWSTR fmt) {
    std::vector<std::wstring> list;
    for (int i = 0;; i++) {
        std::wstring s = GetString(fmt, i);
        if (s.empty()) break;
        std::wstring norm = Normalize(s);
        if (!norm.empty()) list.push_back(norm);
    }
    return list;
}

static void LoadSettings() {
    AcquireSRWLockExclusive(&g_lock);

    g_cfg.remove = LoadNormalizedList(L"removeItems[%d]");
    g_cfg.moveTop = LoadNormalizedList(L"moveToTop[%d]");
    g_cfg.anchors = LoadNormalizedList(L"customMenuAnchors[%d]");

    g_cfg.rename.clear();
    for (int i = 0;; i++) {
        std::wstring from = GetString(L"renameItems[%d].from", i);
        if (from.empty()) break;
        std::wstring to = GetString(L"renameItems[%d].to", i);
        std::wstring normFrom = Normalize(from);
        if (!normFrom.empty() && !to.empty()) {
            g_cfg.rename.push_back({normFrom, to});
        }
    }

    g_cfg.custom.clear();
    for (int i = 0; i < 64; i++) {
        std::wstring text = GetString(L"customItems[%d].text", i);
        if (text.empty()) break;
        std::wstring program = GetString(L"customItems[%d].program", i);
        std::wstring args = GetString(L"customItems[%d].args", i);
        if (!program.empty()) {
            g_cfg.custom.push_back({text, program, args});
        }
    }

    PCWSTR pos = Wh_GetStringSetting(L"customPosition");
    g_cfg.customAtTop = pos && wcscmp(pos, L"top") == 0;
    if (pos) Wh_FreeStringSetting(pos);

    g_cfg.logMenus = Wh_GetIntSetting(L"logMenus") != 0;

    ReleaseSRWLockExclusive(&g_lock);
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

BOOL Wh_ModInit() {
    Wh_Log(L"Pegglo context menu editor: init");
    LoadSettings();

    HMODULE user32 = LoadLibraryW(L"user32.dll");
    if (!user32) return FALSE;

    void* trackEx = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenuEx"));
    void* track = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu"));
    if (!trackEx || !track) return FALSE;

    Wh_SetFunctionHook(trackEx, reinterpret_cast<void*>(TrackPopupMenuEx_hook),
                       reinterpret_cast<void**>(&g_origTrackPopupMenuEx));
    Wh_SetFunctionHook(track, reinterpret_cast<void*>(TrackPopupMenu_hook),
                       reinterpret_cast<void**>(&g_origTrackPopupMenu));
    return TRUE;
}

void Wh_ModSettingsChanged() {
    LoadSettings();
}

void Wh_ModUninit() {
    Wh_Log(L"Pegglo context menu editor: uninit");
}
