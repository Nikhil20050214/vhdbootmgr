// ============================================================================
// console.cpp — Terminal UI primitives, layout frames, modals, and text helpers
// Part of vhdbootmgr / ui
// ============================================================================

#include "ui/console.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/utils.hpp"
#include <sstream>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <iomanip>
#include <filesystem>
#include <cwchar>
#include <cwctype>

namespace {
    HANDLE g_hStdout = INVALID_HANDLE_VALUE;
    HANDLE g_hStdin  = INVALID_HANDLE_VALUE;
    DWORD  g_originalOutMode = 0;
    DWORD  g_originalInMode  = 0;
    CONSOLE_CURSOR_INFO g_originalCursorInfo = { sizeof(CONSOLE_CURSOR_INFO), TRUE };
    CONSOLE_FONT_INFOEX g_originalFont = {};
    bool   g_hasOriginalFont  = false;
    bool   g_fontModified     = false;
    int    g_currentFontPx    = 24;
    COORD  g_originalBufSize  = { 0, 0 };
    SMALL_RECT g_originalWindow = { 0, 0, 0, 0 };
    bool   g_hasOriginalWin   = false;
    bool   g_windowModified   = false;
    bool   g_isWindowsTerminal = false;
    bool   g_ansiSupported    = false;
    bool   g_stdoutIsConsole  = false;
    bool   g_stdinIsConsole   = false;
    bool   g_isCjkConsole     = false;
    bool   g_ambiguousWidthTwo = false;
    UINT   g_originalOutputCp = 0;
    std::atomic<bool> g_initialized{ false };
    std::atomic<bool> g_stdinFailed{ false };
    std::atomic<bool> g_allowMousePaste{ false };
    std::atomic<DWORD> g_lastMouseButtons{ 0 };
    std::recursive_mutex g_consoleMtx;

    void emergencyRestoreConsoleHook() noexcept {
        ui::restoreConsole();
    }

    constexpr int kDefaultLargeFontPx = 24;
    constexpr int kMinFontPx = 14;
    constexpr int kMaxFontPx = 36;

    bool isCjkCodePage(UINT cp) noexcept {
        return cp == 932u || cp == 936u || cp == 949u || cp == 950u || cp == 54936u;
    }

    UINT queryLocaleOemCodePage(LCID lcid) noexcept {
        DWORD cp = 0;
        if (GetLocaleInfoW(lcid, LOCALE_IDEFAULTCODEPAGE | LOCALE_RETURN_NUMBER,
                           reinterpret_cast<LPWSTR>(&cp), sizeof(cp) / sizeof(wchar_t)) > 0 && cp > 0) {
            return static_cast<UINT>(cp);
        }
        return 0;
    }

    void writeConsoleUnlocked(const std::wstring& text) {
        if (text.empty() || g_hStdout == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        if (g_stdoutIsConsole) {
            if (WriteConsoleW(g_hStdout, text.c_str(), static_cast<DWORD>(text.size()), &written, NULL)) {
                return;
            }
        }
        int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        if (needed > 0) {
            std::string utf8(static_cast<size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &utf8[0], needed, nullptr, nullptr);
            DWORD bw = 0;
            WriteFile(g_hStdout, utf8.data(), static_cast<DWORD>(utf8.size()), &bw, nullptr);
        }
    }

    void setCursorVisibleUnlocked(bool visible) {
        if (g_hStdout == INVALID_HANDLE_VALUE) return;
        CONSOLE_CURSOR_INFO cci;
        cci.dwSize = 25;
        cci.bVisible = visible ? TRUE : FALSE;
        SetConsoleCursorInfo(g_hStdout, &cci);
    }

    void resetColorUnlocked() {
        if (g_ansiSupported) {
            writeConsoleUnlocked(L"\x1b[0m\x1b[37;40m");
        } else if (g_hStdout != INVALID_HANDLE_VALUE) {
            SetConsoleTextAttribute(g_hStdout, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
        }
    }

    void probeAmbiguousGlyphWidth(bool restoreOriginalCells) noexcept {
        g_ambiguousWidthTwo = false;
        if (g_isWindowsTerminal || g_hStdout == INVALID_HANDLE_VALUE) return;
        CONSOLE_SCREEN_BUFFER_INFO probeBefore = {};
        if (!GetConsoleScreenBufferInfo(g_hStdout, &probeBefore)) return;

        COORD origin = { probeBefore.srWindow.Left, probeBefore.srWindow.Top };
        constexpr SHORT kStripW = 4;
        CHAR_INFO savedCells[kStripW] = {};
        bool haveSaved = false;
        SMALL_RECT stripRect = {
            origin.X,
            origin.Y,
            static_cast<SHORT>((std::min)(probeBefore.dwSize.X - 1, origin.X + kStripW - 1)),
            origin.Y
        };
        if (restoreOriginalCells && stripRect.Right >= stripRect.Left) {
            COORD bufSize = { static_cast<SHORT>(stripRect.Right - stripRect.Left + 1), 1 };
            COORD bufCoord = { 0, 0 };
            haveSaved = (ReadConsoleOutputW(g_hStdout, savedCells, bufSize, bufCoord, &stripRect) != FALSE);
        }

        SetConsoleCursorPosition(g_hStdout, origin);
        DWORD pw = 0;
        if (WriteConsoleW(g_hStdout, L"\x2500", 1, &pw, nullptr)) {
            CONSOLE_SCREEN_BUFFER_INFO probeAfter = {};
            if (GetConsoleScreenBufferInfo(g_hStdout, &probeAfter)) {
                int adv = static_cast<int>(probeAfter.dwCursorPosition.X - probeBefore.srWindow.Left);
                g_ambiguousWidthTwo = (adv >= 2);
            }
        }

        if (restoreOriginalCells) {
            if (haveSaved) {
                COORD bufSize = { static_cast<SHORT>(stripRect.Right - stripRect.Left + 1), 1 };
                COORD bufCoord = { 0, 0 };
                WriteConsoleOutputW(g_hStdout, savedCells, bufSize, bufCoord, &stripRect);
            }
            SetConsoleCursorPosition(g_hStdout, probeBefore.dwCursorPosition);
        }
    }
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------
namespace ui {
void writeConsole(const std::wstring& text) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    writeConsoleUnlocked(text);
}

bool isInteractiveConsole() noexcept {
    return g_stdoutIsConsole && g_stdinIsConsole && !g_stdinFailed.load(std::memory_order_acquire);
}

bool isAmbiguousWidthTwo() noexcept {
    return g_ambiguousWidthTwo;
}
} // namespace ui

using ui::writeConsole;

static int ansiCodeFg(ui::Color c) {
    switch (c) {
        case ui::Color::BLACK:        return 30;
        case ui::Color::RED:          return 31;
        case ui::Color::GREEN:        return 32;
        case ui::Color::YELLOW:       return 33;
        case ui::Color::BLUE:         return 34;
        case ui::Color::MAGENTA:      return 35;
        case ui::Color::CYAN:         return 36;
        case ui::Color::WHITE:        return 37;
        case ui::Color::BRIGHT_WHITE: return 97;
        default:                      return 37; // Consistent with BLACK TUI background across terminal themes
    }
}

static int ansiCodeBg(ui::Color c) {
    switch (c) {
        case ui::Color::BLACK:        return 40;
        case ui::Color::RED:          return 41;
        case ui::Color::GREEN:        return 42;
        case ui::Color::YELLOW:       return 43;
        case ui::Color::BLUE:         return 44;
        case ui::Color::MAGENTA:      return 45;
        case ui::Color::CYAN:         return 46;
        case ui::Color::WHITE:        return 47;
        case ui::Color::BRIGHT_WHITE: return 107;
        default:                      return 40; // Consistent with resetColor() white-on-black palette
    }
}

static WORD win32Attr(ui::Color fg, ui::Color bg) {
    auto mapFg = [](ui::Color c) -> WORD {
        switch (c) {
            case ui::Color::BLACK:        return 0;
            case ui::Color::RED:          return FOREGROUND_RED | FOREGROUND_INTENSITY;
            case ui::Color::GREEN:        return FOREGROUND_GREEN | FOREGROUND_INTENSITY;
            case ui::Color::YELLOW:       return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
            case ui::Color::BLUE:         return FOREGROUND_BLUE | FOREGROUND_INTENSITY;
            case ui::Color::MAGENTA:      return FOREGROUND_RED | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
            case ui::Color::CYAN:         return FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
            case ui::Color::WHITE:        return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
            case ui::Color::BRIGHT_WHITE: return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
            default:                      return FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
        }
    };
    auto mapBg = [](ui::Color c) -> WORD {
        switch (c) {
            case ui::Color::BLACK:        return 0;
            case ui::Color::RED:          return BACKGROUND_RED | BACKGROUND_INTENSITY;
            case ui::Color::GREEN:        return BACKGROUND_GREEN | BACKGROUND_INTENSITY;
            case ui::Color::YELLOW:       return BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_INTENSITY;
            case ui::Color::BLUE:         return BACKGROUND_BLUE | BACKGROUND_INTENSITY;
            case ui::Color::MAGENTA:      return BACKGROUND_RED | BACKGROUND_BLUE | BACKGROUND_INTENSITY;
            case ui::Color::CYAN:         return BACKGROUND_GREEN | BACKGROUND_BLUE | BACKGROUND_INTENSITY;
            case ui::Color::WHITE:        return BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_BLUE;
            case ui::Color::BRIGHT_WHITE: return BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_BLUE | BACKGROUND_INTENSITY;
            default:                      return 0;
        }
    };
    return mapFg(fg) | mapBg(bg);
}

static int wcharDisplayCells(wchar_t ch) noexcept {
    // Zero-width combining marks, joiners, bidi controls, and variation selectors occupy 0 cells
    if ((ch >= 0x0300 && ch <= 0x036F) ||
        (ch >= 0x1AB0 && ch <= 0x1AFF) ||
        (ch >= 0x1DC0 && ch <= 0x1DFF) ||
        (ch >= 0x200B && ch <= 0x200F) ||
        (ch >= 0x202A && ch <= 0x202E) ||
        (ch >= 0x2060 && ch <= 0x206F) ||
        (ch >= 0x20D0 && ch <= 0x20FF) ||
        (ch >= 0xFE00 && ch <= 0xFE0F) ||
        (ch >= 0xFE20 && ch <= 0xFE2F) ||
        ch == 0xFEFF) {
        return 0;
    }
    // East Asian / CJK fullwidth ranges occupy 2 terminal columns per glyph
    if ((ch >= 0x1100 && ch <= 0x115F) || (ch >= 0x2E80 && ch <= 0x9FFF) ||
        (ch >= 0xAC00 && ch <= 0xD7AF) || (ch >= 0xF900 && ch <= 0xFAFF) ||
        (ch >= 0xFE10 && ch <= 0xFE6F) || (ch >= 0xFF01 && ch <= 0xFF60) ||
        (ch >= 0xFFE0 && ch <= 0xFFE6)) {
        return 2;
    }
    // Legacy CJK conhost renders East Asian Ambiguous box/block/arrow/dash glyphs as 2 cells
    if (g_ambiguousWidthTwo &&
        ((ch >= 0x2010 && ch <= 0x2027) ||
         (ch >= 0x2190 && ch <= 0x2199) ||
         (ch >= 0x2500 && ch <= 0x259F))) {
        return 2;
    }
    return 1;
}

static int surrogatePairDisplayCells(wchar_t hi, wchar_t lo) noexcept {
    uint32_t cp = 0x10000u + (((static_cast<uint32_t>(hi) - 0xD800u) << 10) |
                              (static_cast<uint32_t>(lo) - 0xDC00u));
    if (cp >= 0xE0100u && cp <= 0xE01EFu) return 0; // Variation Selectors Supplement
    if ((cp >= 0x1F300u && cp <= 0x1FAFFu) || (cp >= 0x20000u && cp <= 0x323AFu)) return 2;
    return 1;
}

namespace ui {

std::wstring sanitizeConsoleText(const std::wstring& text, bool expandTabs) {
    std::wstring clean;
    clean.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        wchar_t ch = text[i];
        if (ch == L'\r' || ch == L'\n') { ++i; continue; }
        if (ch == L'\t') {
            if (expandTabs) clean += L"    ";
            ++i;
            continue;
        }
        if (ch < 32 || ch == 0x7F || (ch >= 0x80 && ch <= 0x9F)) { ++i; continue; }
        if (IS_HIGH_SURROGATE(ch)) {
            if (i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1])) {
                clean.push_back(ch);
                clean.push_back(text[i + 1]);
                i += 2;
            } else {
                ++i; // Drop orphan high surrogate
            }
            continue;
        }
        if (IS_LOW_SURROGATE(ch)) {
            ++i; // Drop orphan low surrogate
            continue;
        }
        clean.push_back(ch);
        ++i;
    }
    return clean;
}

int measureDisplayCells(const std::wstring& text) noexcept {
    int cols = 0;
    for (size_t i = 0; i < text.size();) {
        wchar_t ch = text[i];
        if (ch == L'\r' || ch == L'\n') { ++i; continue; }
        if (ch == L'\t') { cols += 4; ++i; continue; }
        if (ch < 32 || ch == 0x7F || (ch >= 0x80 && ch <= 0x9F)) { ++i; continue; }
        if (IS_HIGH_SURROGATE(ch)) {
            if (i + 1 < text.size() && IS_LOW_SURROGATE(text[i + 1])) {
                cols += surrogatePairDisplayCells(ch, text[i + 1]);
                i += 2;
            } else {
                ++i;
            }
            continue;
        }
        if (IS_LOW_SURROGATE(ch)) { ++i; continue; }
        cols += wcharDisplayCells(ch);
        ++i;
    }
    return cols;
}

std::wstring clipToDisplayCells(const std::wstring& text, int maxCols, int* outUsedCols) {
    if (maxCols <= 0) {
        if (outUsedCols) *outUsedCols = 0;
        return L"";
    }
    std::wstring clean = sanitizeConsoleText(text, true);
    std::wstring out;
    out.reserve(clean.size());
    int used = 0;
    for (size_t i = 0; i < clean.size();) {
        bool isPair = (i + 1 < clean.size()) &&
                      IS_HIGH_SURROGATE(clean[i]) &&
                      IS_LOW_SURROGATE(clean[i + 1]);
        int cw = isPair ? surrogatePairDisplayCells(clean[i], clean[i + 1])
                        : wcharDisplayCells(clean[i]);
        if (cw == 0 && out.empty()) {
            i += isPair ? 2 : 1;
            continue;
        }
        if (used + cw > maxCols) break;
        out.push_back(clean[i]);
        if (isPair) out.push_back(clean[i + 1]);
        used += cw;
        i += isPair ? 2 : 1;
    }
    if (outUsedCols) *outUsedCols = used;
    return out;
}

} // namespace ui

static std::wstring clipTailWithEllipsisCells(const std::wstring& text, int maxCols) {
    if (maxCols <= 0) return L"";
    std::wstring clean = ui::sanitizeConsoleText(text, true);
    int total = ui::measureDisplayCells(clean);
    if (total <= maxCols) return clean;
    if (maxCols <= 3) return ui::clipToDisplayCells(clean, maxCols);

    int budget = maxCols - 3;
    std::vector<size_t> cpStarts;
    std::vector<int> cpWidths;
    for (size_t i = 0; i < clean.size();) {
        bool isPair = (i + 1 < clean.size()) &&
                      IS_HIGH_SURROGATE(clean[i]) &&
                      IS_LOW_SURROGATE(clean[i + 1]);
        int cw = isPair ? surrogatePairDisplayCells(clean[i], clean[i + 1])
                        : wcharDisplayCells(clean[i]);
        cpStarts.push_back(i);
        cpWidths.push_back(cw);
        i += isPair ? 2 : 1;
    }
    int used = 0;
    size_t firstK = cpStarts.size();
    for (size_t k = cpStarts.size(); k-- > 0;) {
        if (used + cpWidths[k] > budget) break;
        used += cpWidths[k];
        firstK = k;
    }
    while (firstK < cpStarts.size() && cpWidths[firstK] == 0) {
        ++firstK;
    }
    size_t startIdx = (firstK < cpStarts.size()) ? cpStarts[firstK] : clean.size();
    return L"..." + clean.substr(startIdx);
}

static void copyFontFaceName(WCHAR (&dst)[LF_FACESIZE], const wchar_t* src) {
    size_t len = wcslen(src);
    if (len >= LF_FACESIZE) len = LF_FACESIZE - 1;
    wmemcpy(dst, src, len);
    dst[len] = L'\0';
}

static void fitConsoleWindowToMonitor(bool expandSmallDefault) {
    if (g_hStdout == INVALID_HANDLE_VALUE || g_isWindowsTerminal) return;

    CONSOLE_SCREEN_BUFFER_INFO csbi = {};
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return;

    COORD maxWin = GetLargestConsoleWindowSize(g_hStdout);
    int maxX = static_cast<int>(maxWin.X);
    int maxY = static_cast<int>(maxWin.Y);
    if (maxX < 40 || maxY < 16) return;

    int curW = static_cast<int>(csbi.srWindow.Right - csbi.srWindow.Left + 1);
    int curH = static_cast<int>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);

    int targetW = curW;
    int targetH = curH;
    if (expandSmallDefault) {
        if (targetW < 96) targetW = (std::min)(96, maxX);
        if (targetH < 30) targetH = (std::min)(30, maxY);
    }
    targetW = std::clamp<int>(targetW, (std::min)(60, maxX), maxX);
    targetH = std::clamp<int>(targetH, (std::min)(20, maxY), maxY);

    if (targetW == curW && targetH == curH &&
        csbi.dwSize.X == static_cast<SHORT>(targetW) &&
        csbi.dwSize.Y == static_cast<SHORT>(targetH)) {
        return;
    }

    // Shrink window first if needed so SetConsoleScreenBufferSize never fails due to srWindow bounds
    SMALL_RECT shrinkRect = {
        0, 0,
        static_cast<SHORT>((std::max)(1, (std::min)(static_cast<int>(csbi.dwSize.X), targetW)) - 1),
        static_cast<SHORT>((std::max)(1, (std::min)(static_cast<int>(csbi.dwSize.Y), targetH)) - 1)
    };
    SetConsoleWindowInfo(g_hStdout, TRUE, &shrinkRect);

    COORD targetBuf = { static_cast<SHORT>(targetW), static_cast<SHORT>(targetH) };
    if (SetConsoleScreenBufferSize(g_hStdout, targetBuf)) {
        SMALL_RECT targetWin = { 0, 0, static_cast<SHORT>(targetW - 1), static_cast<SHORT>(targetH - 1) };
        if (SetConsoleWindowInfo(g_hStdout, TRUE, &targetWin)) {
            g_windowModified = true;
            return;
        }
    }

    // Fallback: restore previous buffer & window geometry if console host rejected buffer resize
    SetConsoleScreenBufferSize(g_hStdout, csbi.dwSize);
    SMALL_RECT rollbackWin = {
        0, 0,
        static_cast<SHORT>((std::max)(1, curW) - 1),
        static_cast<SHORT>((std::max)(1, curH) - 1)
    };
    SetConsoleWindowInfo(g_hStdout, TRUE, &rollbackWin);
}

namespace ui {

// ---------------------------------------------------------------------------
// Console lifecycle & font scaling
// ---------------------------------------------------------------------------
bool setConsoleFontSize(int heightPx) {
    if (g_hStdout == INVALID_HANDLE_VALUE) return false;
    int clamped = std::clamp<int>(heightPx, kMinFontPx, kMaxFontPx);

    CONSOLE_FONT_INFOEX cfi = {};
    cfi.cbSize = sizeof(CONSOLE_FONT_INFOEX);
    if (!GetCurrentConsoleFontEx(g_hStdout, FALSE, &cfi)) {
        // Synthetic fallback struct when host query isn't supported
        cfi.cbSize = sizeof(CONSOLE_FONT_INFOEX);
        cfi.FontFamily = FF_DONTCARE;
        cfi.FontWeight = FW_NORMAL;
        copyFontFaceName(cfi.FaceName, L"Consolas");
    }

    bool isRasterOrEmpty = (cfi.FaceName[0] == L'\0') ||
                           (_wcsicmp(cfi.FaceName, L"Terminal") == 0) ||
                           (_wcsicmp(cfi.FaceName, L"System") == 0) ||
                           ((cfi.FontFamily & TMPF_TRUETYPE) == 0);

    CONSOLE_SCREEN_BUFFER_INFO csbiCheck = {};
    bool expandWin = (clamped >= 20);
    if (!expandWin && GetConsoleScreenBufferInfo(g_hStdout, &csbiCheck)) {
        int curW = static_cast<int>(csbiCheck.srWindow.Right - csbiCheck.srWindow.Left + 1);
        int curH = static_cast<int>(csbiCheck.srWindow.Bottom - csbiCheck.srWindow.Top + 1);
        if (curW < 80 || curH < 25) {
            expandWin = true;
        }
    }

    int appliedFontPx = clamped;
    auto tryApply = [&](const wchar_t* faceOverride) -> bool {
        CONSOLE_FONT_INFOEX req = cfi;
        req.cbSize = sizeof(CONSOLE_FONT_INFOEX);
        req.nFont = 0;
        req.dwFontSize.X = 0; // Let Windows compute proportional glyph width
        req.dwFontSize.Y = static_cast<SHORT>(clamped);
        if (faceOverride != nullptr) {
            req.FontFamily = FF_DONTCARE;
            if (req.FontWeight == 0) req.FontWeight = FW_NORMAL;
            copyFontFaceName(req.FaceName, faceOverride);
        }
        if (!SetCurrentConsoleFontEx(g_hStdout, FALSE, &req)) {
            return false;
        }
        CONSOLE_FONT_INFOEX verify = {};
        verify.cbSize = sizeof(CONSOLE_FONT_INFOEX);
        if (GetCurrentConsoleFontEx(g_hStdout, FALSE, &verify)) {
            if (faceOverride != nullptr) {
                if ((verify.FontFamily & TMPF_TRUETYPE) == 0) {
                    return false;
                }
                if (g_isCjkConsole &&
                    _wcsicmp(verify.FaceName, faceOverride) != 0 &&
                    (_wcsicmp(verify.FaceName, L"Consolas") == 0 ||
                     _wcsicmp(verify.FaceName, L"Lucida Console") == 0)) {
                    return false;
                }
            }
            if (verify.dwFontSize.Y > 0) {
                appliedFontPx = static_cast<int>(verify.dwFontSize.Y);
            }
        }
        return true;
    };

    bool applied = false;
    if (!isRasterOrEmpty) {
        applied = tryApply(nullptr);
    }
    if (!applied && g_isCjkConsole) {
        UINT cp = GetConsoleOutputCP();
        if (!isCjkCodePage(cp)) {
            UINT userCp = queryLocaleOemCodePage(LOCALE_USER_DEFAULT);
            UINT sysCp = queryLocaleOemCodePage(LOCALE_SYSTEM_DEFAULT);
            if (isCjkCodePage(userCp)) cp = userCp;
            else if (isCjkCodePage(sysCp)) cp = sysCp;
        }
        const wchar_t* cjkPrimary = (cp == 950) ? L"MingLiU"
                                  : (cp == 932) ? L"MS Gothic"
                                  : (cp == 949) ? L"GulimChe"
                                  : L"NSimSun";
        applied = tryApply(cjkPrimary);
        if (!applied) {
            for (const wchar_t* altFace : { L"NSimSun", L"SimSun", L"MingLiU", L"MS Gothic", L"GulimChe" }) {
                if (_wcsicmp(altFace, cjkPrimary) == 0) continue;
                if (tryApply(altFace)) {
                    applied = true;
                    break;
                }
            }
        }
        if (!applied) {
            applied = tryApply(nullptr);
        }
    }
    if (!applied && !g_isCjkConsole) {
        applied = tryApply(L"Consolas");
    }
    if (!applied && !g_isCjkConsole) {
        applied = tryApply(L"Lucida Console");
    }

    if (!applied) {
        return false;
    }

    g_currentFontPx = appliedFontPx;
    g_fontModified = true;
    fitConsoleWindowToMonitor(expandWin);
    probeAmbiguousGlyphWidth(true);
    return true;
}

bool adjustConsoleFontSize(int deltaPx, bool clearFullScreen) {
    int base = (g_currentFontPx > 0) ? g_currentFontPx : kDefaultLargeFontPx;
    int next = std::clamp<int>(base + deltaPx, kMinFontPx, kMaxFontPx);
    if (next == base) return false;
    if (!setConsoleFontSize(next)) return false;
    if (clearFullScreen) {
        clearScreen();
    }
    return true;
}

bool handleFontResizeKey(const KeyEvent& ev, bool clearFullScreen) {
    if (ev.key == Key::ZOOM_IN || ev.ch == L'+' || ev.ch == L'=') {
        return adjustConsoleFontSize(2, clearFullScreen);
    }
    if (ev.key == Key::ZOOM_OUT || ev.ch == L'-' || ev.ch == L'_') {
        return adjustConsoleFontSize(-2, clearFullScreen);
    }
    return false;
}

void initConsole() {
    if (g_initialized.load(std::memory_order_acquire)) return;

    g_hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
    g_hStdin  = GetStdHandle(STD_INPUT_HANDLE);

    if (g_hStdout == INVALID_HANDLE_VALUE || g_hStdout == nullptr ||
        g_hStdin == INVALID_HANDLE_VALUE || g_hStdin == nullptr) {
        LOG_ERR(L"Failed to obtain console handles");
        return;
    }

    g_isWindowsTerminal = (GetEnvironmentVariableW(L"WT_SESSION", nullptr, 0) > 0);
    g_stdinFailed.store(false, std::memory_order_release);

    // Save original modes, window/buffer, cursor, and font info
    g_stdoutIsConsole = (GetConsoleMode(g_hStdout, &g_originalOutMode) != FALSE);
    g_stdinIsConsole  = (GetConsoleMode(g_hStdin, &g_originalInMode) != FALSE);
    if (!g_stdoutIsConsole || !g_stdinIsConsole) {
        LOG_WARN(L"Console handles are redirected or not interactive");
        return;
    }
    GetConsoleCursorInfo(g_hStdout, &g_originalCursorInfo);

    CONSOLE_SCREEN_BUFFER_INFO origCsbi = {};
    if (GetConsoleScreenBufferInfo(g_hStdout, &origCsbi)) {
        g_originalBufSize = origCsbi.dwSize;
        g_originalWindow  = origCsbi.srWindow;
        g_hasOriginalWin  = true;
    }

    g_originalFont = {};
    g_originalFont.cbSize = sizeof(CONSOLE_FONT_INFOEX);
    g_hasOriginalFont = (GetCurrentConsoleFontEx(g_hStdout, FALSE, &g_originalFont) != FALSE);
    g_fontModified = false;
    g_windowModified = false;

    // Try to enable Virtual Terminal Processing for ANSI escape codes
    DWORD outMode = g_originalOutMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    if (SetConsoleMode(g_hStdout, outMode)) {
        g_ansiSupported = true;
    } else {
        g_ansiSupported = false;
        LOG_WARN(L"ANSI virtual terminal processing not supported; using Win32 console attributes");
    }

    // Raw key reading mode (ENABLE_EXTENDED_FLAGS without ENABLE_QUICK_EDIT_MODE ensures switching
    // windows or clicking inside the console never pauses background progress rendering)
    DWORD inMode = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_PROCESSED_INPUT;
    if (!SetConsoleMode(g_hStdin, inMode)) {
        const DWORD clearMask = static_cast<DWORD>(ENABLE_QUICK_EDIT_MODE | ENABLE_INSERT_MODE |
                                                   ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT);
        DWORD baseNoQuickEdit = (g_originalInMode & static_cast<DWORD>(~clearMask)) |
                                ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_PROCESSED_INPUT;
        if (!SetConsoleMode(g_hStdin, baseNoQuickEdit)) {
            SetConsoleMode(g_hStdin, ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT);
        }
    }

    SetConsoleTitleW(L"vhdbootmgr v1.0 - Windows & WinPE VHDX Boot Manager");
    g_originalOutputCp = GetConsoleOutputCP();
    UINT userOem = queryLocaleOemCodePage(LOCALE_USER_DEFAULT);
    UINT sysOem  = queryLocaleOemCodePage(LOCALE_SYSTEM_DEFAULT);
    g_isCjkConsole = isCjkCodePage(g_originalOutputCp) ||
                     (!g_isWindowsTerminal && (isCjkCodePage(userOem) || isCjkCodePage(sysOem)));
    if (!g_isCjkConsole) {
        SetConsoleOutputCP(CP_UTF8);
    }

    // If ANSI supported, enter alternate screen buffer so host prompt is untouched
    if (g_ansiSupported) {
        writeConsole(L"\x1b[?1049h");
    }

    // Enlarge console font automatically for readability, clamping down on low-res WinPE displays (< 80x25)
    int initialPx = kDefaultLargeFontPx;
    if (g_hasOriginalFont && g_originalFont.dwFontSize.Y > kDefaultLargeFontPx) {
        initialPx = std::clamp<int>(g_originalFont.dwFontSize.Y, kMinFontPx, kMaxFontPx);
    }
    if (setConsoleFontSize(initialPx)) {
        if (!g_isWindowsTerminal) {
            COORD largest = GetLargestConsoleWindowSize(g_hStdout);
            while ((largest.X > 0 && largest.X < 80) || (largest.Y > 0 && largest.Y < 25)) {
                if (initialPx <= kMinFontPx) break;
                initialPx = (std::max)(kMinFontPx, initialPx - 2);
                if (!setConsoleFontSize(initialPx)) break;
                largest = GetLargestConsoleWindowSize(g_hStdout);
            }
        }
        LOG_INFO(L"Console font initialized (" + std::to_wstring(g_currentFontPx) + L"px)");
    } else if (!g_isWindowsTerminal) {
        fitConsoleWindowToMonitor(true);
    }

    // Measure whether legacy DBCS conhost advances East Asian Ambiguous box glyphs by 2 columns
    probeAmbiguousGlyphWidth(false);

    // Hide cursor during TUI navigation
    setCursorVisible(false);

    core::Logger::instance().setConsoleEcho(false);

    clearScreen();

    g_initialized.store(true, std::memory_order_release);
    core::setEmergencyUiRestoreHook(&emergencyRestoreConsoleHook);
    LOG_INFO(L"Console initialized (ANSI=" + std::wstring(g_ansiSupported ? L"true" : L"false") +
             L", AmbiguousW=" + std::wstring(g_ambiguousWidthTwo ? L"2" : L"1") + L")");
}

void restoreConsole() {
    std::unique_lock<std::recursive_mutex> lk(g_consoleMtx, std::defer_lock);
    const bool inEmergency = core::g_inEmergencyCtrlHandler.load(std::memory_order_acquire);
    if (!inEmergency) {
        lk.lock();
    } else {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (lk.try_lock()) break;
            Sleep(10);
        }
    }
    if (!g_initialized.exchange(false, std::memory_order_acq_rel)) return;
    core::setEmergencyUiRestoreHook(nullptr);

    if (!inEmergency || lk.owns_lock()) {
        resetColor();
        setCursorVisible(true);
        if (g_ansiSupported) {
            // Exit alternate screen buffer and reset SGR attributes on the primary buffer
            writeConsole(L"\x1b[?1049l\x1b[0m");
        }
    } else {
        resetColorUnlocked();
        setCursorVisibleUnlocked(true);
        if (g_ansiSupported) {
            writeConsoleUnlocked(L"\x1b[?1049l\x1b[0m");
        }
    }

    if (g_fontModified && g_hasOriginalFont && g_hStdout != INVALID_HANDLE_VALUE) {
        g_originalFont.cbSize = sizeof(CONSOLE_FONT_INFOEX);
        SetCurrentConsoleFontEx(g_hStdout, FALSE, &g_originalFont);
        g_fontModified = false;
    }

    if (g_windowModified && g_hasOriginalWin && !g_isWindowsTerminal && g_hStdout != INVALID_HANDLE_VALUE) {
        SMALL_RECT tiny = { 0, 0, 1, 1 };
        SetConsoleWindowInfo(g_hStdout, TRUE, &tiny);
        SetConsoleScreenBufferSize(g_hStdout, g_originalBufSize);
        if (!SetConsoleWindowInfo(g_hStdout, TRUE, &g_originalWindow)) {
            CONSOLE_SCREEN_BUFFER_INFO curCsbi = {};
            if (GetConsoleScreenBufferInfo(g_hStdout, &curCsbi)) {
                SHORT origW = static_cast<SHORT>(g_originalWindow.Right - g_originalWindow.Left + 1);
                SHORT origH = static_cast<SHORT>(g_originalWindow.Bottom - g_originalWindow.Top + 1);
                SHORT safeW = (std::min)(origW, curCsbi.dwMaximumWindowSize.X);
                SHORT safeH = (std::min)(origH, curCsbi.dwMaximumWindowSize.Y);
                SMALL_RECT fallbackWin = { 0, 0,
                    static_cast<SHORT>((std::max)(1, static_cast<int>(safeW)) - 1),
                    static_cast<SHORT>((std::max)(1, static_cast<int>(safeH)) - 1) };
                SetConsoleWindowInfo(g_hStdout, TRUE, &fallbackWin);
            }
        }
        g_windowModified = false;
    }

    if (g_hStdout != INVALID_HANDLE_VALUE) {
        SetConsoleMode(g_hStdout, g_originalOutMode);
        SetConsoleCursorInfo(g_hStdout, &g_originalCursorInfo);
    }
    if (g_hStdin != INVALID_HANDLE_VALUE) {
        DWORD restoreInMode = (g_originalInMode & ENABLE_QUICK_EDIT_MODE)
            ? (g_originalInMode | ENABLE_EXTENDED_FLAGS)
            : g_originalInMode;
        if (!SetConsoleMode(g_hStdin, restoreInMode)) {
            SetConsoleMode(g_hStdin, g_originalInMode);
        }
    }
    if (g_originalOutputCp != 0) {
        SetConsoleOutputCP(g_originalOutputCp);
    }
    if (!core::g_inEmergencyCtrlHandler.load(std::memory_order_acquire)) {
        core::Logger::instance().setConsoleEcho(true);
        LOG_INFO(L"Console restored to original mode");
    }
}

void setCursorVisible(bool visible) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    setCursorVisibleUnlocked(visible);
}

// ---------------------------------------------------------------------------
// Screen primitives (Zero-Drift & Viewport-Relative)
// ---------------------------------------------------------------------------
void clearScreen() {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (g_hStdout == INVALID_HANDLE_VALUE) return;

    resetColor();

    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(g_hStdout, &csbi)) {
        COORD origin = { csbi.srWindow.Left, csbi.srWindow.Top };
        SetConsoleCursorPosition(g_hStdout, origin);

        WORD defaultAttr = win32Attr(Color::WHITE, Color::BLACK);
        DWORD totalCells = static_cast<DWORD>(csbi.dwSize.X) * static_cast<DWORD>(csbi.dwSize.Y);
        COORD bufOrigin = { 0, 0 };
        DWORD written = 0;
        FillConsoleOutputCharacterW(g_hStdout, L' ', totalCells, bufOrigin, &written);
        FillConsoleOutputAttribute(g_hStdout, defaultAttr, totalCells, bufOrigin, &written);

        SetConsoleCursorPosition(g_hStdout, origin);
    }

    if (g_ansiSupported) {
        writeConsole(L"\x1b[H\x1b[2J");
    }
}

void clearLine(int row) {
    clearArea(row, row);
}

void clearArea(int startRow, int endRow) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (g_hStdout == INVALID_HANDLE_VALUE || startRow > endRow) return;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return;

    WORD defaultAttr = win32Attr(Color::WHITE, Color::BLACK);
    int width = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    int winH = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    if (width <= 0 || winH <= 0) return;

    int safeStart = (std::max)(0, startRow);
    int safeEnd = (std::min)(endRow, winH - 1);
    for (int r = safeStart; r <= safeEnd; ++r) {
        int bufY = static_cast<int>(csbi.srWindow.Top) + r;
        if (bufY < 0 || bufY >= static_cast<int>(csbi.dwSize.Y)) continue;
        COORD rowCoord = { csbi.srWindow.Left, static_cast<SHORT>(bufY) };
        DWORD written = 0;
        FillConsoleOutputCharacterW(g_hStdout, L' ', static_cast<DWORD>(width), rowCoord, &written);
        FillConsoleOutputAttribute(g_hStdout, defaultAttr, static_cast<DWORD>(width), rowCoord, &written);
    }
}

void moveCursor(int row, int col) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (g_hStdout == INVALID_HANDLE_VALUE) return;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return;

    COORD pos;
    pos.X = static_cast<SHORT>(std::clamp<int>(csbi.srWindow.Left + col, 0, csbi.dwSize.X - 1));
    pos.Y = static_cast<SHORT>(std::clamp<int>(csbi.srWindow.Top + row, 0, csbi.dwSize.Y - 1));
    SetConsoleCursorPosition(g_hStdout, pos);
}

int getCursorRow(int fallbackRow) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (g_hStdout == INVALID_HANDLE_VALUE) return fallbackRow;
    CONSOLE_SCREEN_BUFFER_INFO csbi = {};
    if (GetConsoleScreenBufferInfo(g_hStdout, &csbi)) {
        return static_cast<int>(csbi.dwCursorPosition.Y - csbi.srWindow.Top);
    }
    return fallbackRow;
}

void setColor(Color fg, Color bg) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (g_ansiSupported) {
        int f = ansiCodeFg(fg);
        int b = ansiCodeBg(bg);
        writeConsole(L"\x1b[" + std::to_wstring(f) + L";" + std::to_wstring(b) + L"m");
    } else if (g_hStdout != INVALID_HANDLE_VALUE) {
        SetConsoleTextAttribute(g_hStdout, win32Attr(fg, bg));
    }
}

void resetColor() {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    resetColorUnlocked();
}

void writePadded(const std::wstring& text, int width, Color fg, Color bg) {
    if (width <= 0) return;
    setColor(fg, bg);
    int usedCols = 0;
    std::wstring out = clipToDisplayCells(text, width, &usedCols);
    if (usedCols < width) {
        out.append(static_cast<size_t>(width - usedCols), L' ');
    }
    writeConsole(out);
    resetColor();
}

// ---------------------------------------------------------------------------
// Box drawing (Unicode UTF-16 box chars with clean line fills)
// ---------------------------------------------------------------------------
void drawBox(int row, int col, int width, int height, const std::wstring& title, Color borderColor) {
    if (width < 2 || height < 2) return;
    const wchar_t TL  = g_ambiguousWidthTwo ? L'+' : L'\x250C';  // ┌
    const wchar_t TR  = g_ambiguousWidthTwo ? L'+' : L'\x2510';  // ┐
    const wchar_t BL  = g_ambiguousWidthTwo ? L'+' : L'\x2514';  // └
    const wchar_t BR  = g_ambiguousWidthTwo ? L'+' : L'\x2518';  // ┘
    const wchar_t HOR = g_ambiguousWidthTwo ? L'-' : L'\x2500';  // ─
    const wchar_t VER = g_ambiguousWidthTwo ? L'|' : L'\x2502';  // │

    int innerW = (std::max)(0, width - 2);

    setColor(borderColor);

    // Top border
    std::wstring topLine(1, TL);
    int titleCols = 0;
    std::wstring cleanTitle = (innerW >= 3) ? clipToDisplayCells(title, innerW - 2, &titleCols) : L"";
    if (!cleanTitle.empty() && titleCols + 2 <= innerW) {
        int padTotal = innerW - titleCols - 2;
        int padLeft  = padTotal / 2;
        int padRight = padTotal - padLeft;
        topLine += std::wstring(static_cast<size_t>(padLeft), HOR);
        topLine += L' ' + cleanTitle + L' ';
        topLine += std::wstring(static_cast<size_t>(padRight), HOR);
    } else {
        topLine += std::wstring(static_cast<size_t>(innerW), HOR);
    }
    topLine += TR;
    moveCursor(row, col);
    writeConsole(topLine);

    // Middle rows (filled with spaces to overwrite background completely)
    for (int r = 1; r < height - 1; ++r) {
        moveCursor(row + r, col);
        std::wstring line(1, VER);
        line += std::wstring(static_cast<size_t>(innerW), L' ');
        line += VER;
        writeConsole(line);
    }

    // Bottom border
    moveCursor(row + height - 1, col);
    std::wstring botLine(1, BL);
    botLine += std::wstring(static_cast<size_t>(innerW), HOR);
    botLine += BR;
    writeConsole(botLine);
    resetColor();
}

// ---------------------------------------------------------------------------
// Header / SubHeader / Status bar (Zero auto-scroll: writes width - 1)
// ---------------------------------------------------------------------------
void drawHeader(const std::wstring& appTitle, const std::wstring& envBadge,
                const std::wstring& bcdTarget, int width) {
    int safeWidth = (std::max)(10, width);
    int printWidth = safeWidth - 1; // Prevent line-wrap auto-scroll

    // Line 0: Centered title bar with cyan background
    moveCursor(0, 0);
    setColor(Color::BRIGHT_WHITE, Color::CYAN);

    int titleCols = 0;
    std::wstring cleanTitle = clipToDisplayCells(appTitle, printWidth, &titleCols);
    int pad = printWidth - titleCols;
    int padLeft  = (std::max)(pad / 2, 0);
    int padRight = (std::max)(printWidth - padLeft - titleCols, 0);

    std::wstring line0 = std::wstring(static_cast<size_t>(padLeft), L' ')
                       + cleanTitle
                       + std::wstring(static_cast<size_t>(padRight), L' ');
    writeConsole(line0);
    resetColor();

    // Line 1: Environment badges and target BCD store
    moveCursor(1, 0);
    writeConsole(std::wstring(static_cast<size_t>(printWidth), L' '));

    moveCursor(1, 1);
    int maxBadgeCols = (std::max)(0, printWidth - 2);
    int badgeCols = 0;
    std::wstring clippedBadge = clipToDisplayCells(envBadge, maxBadgeCols, &badgeCols);
    Color badgeCol = (core::toLower(clippedBadge).find(L"winpe") != std::wstring::npos) ? Color::YELLOW : Color::GREEN;
    setColor(badgeCol);
    writeConsole(clippedBadge);
    resetColor();

    if (!bcdTarget.empty()) {
        int minRightCol = 1 + badgeCols + 2;
        int availRight = printWidth - minRightCol - 1;
        if (availRight >= 8) {
            std::wstring dispBcd = clipTailWithEllipsisCells(bcdTarget, availRight);
            int dispCols = measureDisplayCells(dispBcd);
            int rightCol = printWidth - dispCols - 1;
            if (rightCol >= minRightCol) {
                moveCursor(1, rightCol);
                setColor(Color::CYAN);
                writeConsole(dispBcd);
                resetColor();
            }
        }
    }

    // Line 2: Horizontal rule
    const wchar_t HOR = g_ambiguousWidthTwo ? L'-' : L'\x2500';
    moveCursor(2, 0);
    setColor(Color::CYAN);
    writeConsole(std::wstring(static_cast<size_t>(printWidth), HOR));
    resetColor();
}

void drawSubHeader(const std::wstring& subTitle, int width) {
    int safeWidth = (std::max)(10, width - 1);
    int contentMax = (std::max)(1, safeWidth - 2);
    moveCursor(3, 0);
    setColor(Color::DEFAULT);
    writeConsole(L"  ");
    moveCursor(3, 2);
    setColor(Color::CYAN);
    int used = 0;
    std::wstring cleanSub = sanitizeConsoleText(subTitle, true);
    std::wstring text = clipToDisplayCells(cleanSub, contentMax, &used);
    if (used < contentMax) {
        text.append(static_cast<size_t>(contentMax - used), L' ');
    }
    writeConsole(text);
    resetColor();

    // Clear row 4 as separator
    moveCursor(4, 0);
    writeConsole(std::wstring(static_cast<size_t>(safeWidth), L' '));
}

void drawStatusBar(const std::wstring& msg, int row, int width) {
    moveCursor(row, 0);
    setColor(Color::BRIGHT_WHITE, Color::BLUE);

    int printWidth = (std::max)(10, width - 1);
    int used = 0;
    std::wstring padded = clipToDisplayCells(msg, printWidth, &used);
    if (used < printWidth) {
        padded.append(static_cast<size_t>(printWidth - used), L' ');
    }
    writeConsole(padded);
    resetColor();
}

void drawFooterTiers(int row, int width, const std::vector<std::wstring>& tiers) {
    if (tiers.empty()) {
        drawStatusBar(L"", row, width);
        return;
    }
    int printWidth = (std::max)(10, width - 1);
    for (const auto& tier : tiers) {
        if (measureDisplayCells(tier) <= printWidth) {
            drawStatusBar(tier, row, width);
            return;
        }
    }
    drawStatusBar(tiers.back(), row, width);
}

void drawTargetContextBanner(int row, const std::wstring& targetContext, int width) {
    int safeWidth = (std::max)(10, width - 1);
    moveCursor(row, 0);
    if (targetContext.empty()) {
        writeConsole(std::wstring(static_cast<size_t>(safeWidth), L' '));
        return;
    }
    int contentMax = (std::max)(1, safeWidth - 4);
    std::wstring cleanCtx = sanitizeConsoleText(targetContext, true);
    int used = 0;
    std::wstring clipped = clipToDisplayCells(cleanCtx, contentMax, &used);
    if (used < contentMax) {
        clipped.append(static_cast<size_t>(contentMax - used), L' ');
    }
    setColor(Color::DEFAULT);
    writeConsole(L"  ");
    setColor(Color::YELLOW);
    writeConsole(clipped);
    resetColor();
}

void drawScreenFrame(const std::wstring& envBadge,
                     const std::wstring& bcdTarget,
                     const std::wstring& subTitle,
                     const std::wstring& statusText,
                     bool clearFull,
                     const std::wstring& targetContext) {
    int w = getConsoleWidth();
    int h = getConsoleHeight();
    if (clearFull) {
        clearArea(0, h - 1);
        drawHeader(L"vhdbootmgr v1.0", envBadge, bcdTarget, w);
    } else {
        clearArea(3, h - 2);
    }
    drawSubHeader(subTitle, w);
    if (!targetContext.empty() && h >= 6) {
        drawTargetContextBanner(4, targetContext, w);
    }
    if (!statusText.empty()) {
        drawStatusBar(statusText, h - 1, w);
    }
}

// ---------------------------------------------------------------------------
// Interactive menu item renderer (with optional [1-9] numbering, word wrap & scrolling)
// ---------------------------------------------------------------------------
int drawMenu(const std::vector<MenuItem>& items, int selected, int startRow, int startCol, int maxRows, bool showNumbers) {
    int w = getConsoleWidth();
    int h = getConsoleHeight();
    int availRows = h - startRow - 1;
    int maxPrintW = w - startCol - 1;
    if (availRows <= 0 || maxPrintW <= 0) return 0;

    int printWidth = (maxPrintW >= 14) ? (w - startCol - 2) : maxPrintW;
    int rowLimit = (maxRows > 0) ? maxRows : (std::max)(1, availRows - 1);
    rowLimit = (std::min)(rowLimit, availRows);

    struct MenuRow {
        int itemIdx = -1;
        bool isFirst = true;
        std::wstring numPrefix;
        int contPadCols = 0;
        std::wstring text;
        std::wstring badge;
        Color badgeCol = Color::DEFAULT;
    };

    std::vector<MenuRow> visualRows;
    std::vector<int> itemFirstRow(items.size(), 0);
    std::vector<int> itemLastRow(items.size(), 0);

    bool anyNumberedPrefix = false;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        std::wstring badgeStr = item.badge.empty() ? L"" : (L"[" + item.badge + L"]");
        int badgeTotal = item.badge.empty() ? 0 : measureDisplayCells(badgeStr) + 2;

        std::wstring numPrefix;
        int prefixCols = 0;
        if (showNumbers) {
            if (i < 9) {
                std::wstring candidate = L"[" + std::to_wstring(i + 1) + L"] ";
                int candCols = measureDisplayCells(candidate);
                if (printWidth - 3 - candCols >= 4) {
                    numPrefix = candidate;
                    prefixCols = candCols;
                    anyNumberedPrefix = true;
                }
            } else if (anyNumberedPrefix && printWidth - 3 - 4 >= 4) {
                // Keep 10th+ items aligned cleanly without implying unsupported 2-digit hotkeys
                numPrefix = L"    ";
                prefixCols = 4;
            }
        }

        int wrapW = (std::max)(1, printWidth - 3 - prefixCols);
        int singleLineCap = (std::max)(1, wrapW - badgeTotal);

        itemFirstRow[i] = static_cast<int>(visualRows.size());
        if (measureDisplayCells(item.label) <= singleLineCap) {
            visualRows.push_back({ static_cast<int>(i), true, numPrefix, prefixCols, item.label, badgeStr, item.badgeColor });
        } else {
            auto wrapped = wrapText(item.label, wrapW);
            if (wrapped.empty()) wrapped.push_back(L"");
            for (size_t wi = 0; wi < wrapped.size(); ++wi) {
                bool isLast = (wi + 1 == wrapped.size());
                // Place badge cleanly on the last wrapped line if it fits, otherwise own trailing badge row
                if (isLast && !badgeStr.empty() &&
                    measureDisplayCells(wrapped[wi]) + badgeTotal <= wrapW) {
                    visualRows.push_back({ static_cast<int>(i), wi == 0, wi == 0 ? numPrefix : L"", prefixCols, wrapped[wi], badgeStr, item.badgeColor });
                } else {
                    visualRows.push_back({ static_cast<int>(i), wi == 0, wi == 0 ? numPrefix : L"", prefixCols, wrapped[wi], L"", Color::DEFAULT });
                }
            }
            if (!badgeStr.empty() && !wrapped.empty() &&
                measureDisplayCells(wrapped.back()) + badgeTotal > wrapW) {
                visualRows.push_back({ static_cast<int>(i), false, L"", prefixCols, L"", badgeStr, item.badgeColor });
            }
        }
        itemLastRow[i] = static_cast<int>(visualRows.size()) - 1;
    }

    int totalVisual = static_cast<int>(visualRows.size());
    int scroll = 0;
    if (!items.empty() && totalVisual > rowLimit) {
        int selIdx = std::clamp<int>(selected, 0, static_cast<int>(items.size()) - 1);
        int firstR = itemFirstRow[static_cast<size_t>(selIdx)];
        int lastR  = itemLastRow[static_cast<size_t>(selIdx)];
        if (lastR >= rowLimit) {
            scroll = lastR - rowLimit + 1;
        }
        if (firstR < scroll) {
            scroll = firstR;
        }
        scroll = std::clamp<int>(scroll, 0, (std::max)(0, totalVisual - rowLimit));
    }

    int renderedRows = 0;
    for (int r = 0; r < rowLimit; ++r) {
        int vrIdx = scroll + r;
        moveCursor(startRow + r, startCol);
        if (vrIdx < totalVisual) {
            const auto& vr = visualRows[static_cast<size_t>(vrIdx)];
            bool isSel = (vr.itemIdx == selected);
            int curLen = 0;

            if (vr.isFirst) {
                if (isSel) {
                    setColor(Color::CYAN);
                    writeConsole(clipToDisplayCells(L" > ", printWidth, &curLen));
                } else {
                    setColor(Color::WHITE);
                    writeConsole(clipToDisplayCells(L"   ", printWidth, &curLen));
                }
                if (!vr.numPrefix.empty() && curLen < printWidth) {
                    int nCols = 0;
                    std::wstring np = clipToDisplayCells(vr.numPrefix, printWidth - curLen, &nCols);
                    setColor(isSel ? Color::YELLOW : Color::CYAN);
                    writeConsole(np);
                    curLen += nCols;
                }
            } else {
                int indentCols = (std::min)(3 + vr.contPadCols, printWidth);
                setColor(isSel ? Color::BRIGHT_WHITE : Color::WHITE);
                writeConsole(std::wstring(static_cast<size_t>(indentCols), L' '));
                curLen = indentCols;
            }

            setColor(isSel ? Color::BRIGHT_WHITE : Color::WHITE);
            int maxTxt = (std::max)(0, printWidth - curLen);
            int txtCols = 0;
            std::wstring txt = clipToDisplayCells(vr.text, maxTxt, &txtCols);
            writeConsole(txt);
            curLen += txtCols;

            std::wstring safeBadge = sanitizeConsoleText(vr.badge, true);
            int badgeCols = measureDisplayCells(safeBadge);
            if (!safeBadge.empty() && curLen + 2 + badgeCols <= printWidth) {
                writeConsole(L"  ");
                setColor(vr.badgeCol);
                writeConsole(safeBadge);
                curLen += 2 + badgeCols;
            }
            resetColor();

            if (curLen < printWidth) {
                writeConsole(std::wstring(static_cast<size_t>(printWidth - curLen), L' '));
            }
            renderedRows = r + 1;
        } else {
            writeConsole(std::wstring(static_cast<size_t>(printWidth), L' '));
        }
    }
    return renderedRows;
}

// ---------------------------------------------------------------------------
// Progress bar
// ---------------------------------------------------------------------------
void drawProgressBar(int row, int col, int width, double progress, const std::wstring& label) {
    progress = (std::max)(0.0, (std::min)(1.0, progress));

    int safeTotalW = (std::max)(6, width);
    int pct = static_cast<int>(progress * 100.0);
    std::wstringstream pss;
    pss << std::setw(3) << pct << L"%";
    std::wstring pctStr = pss.str();

    moveCursor(row, col);
    if (safeTotalW < 10) {
        setColor(Color::BRIGHT_WHITE);
        writeConsole(clipToDisplayCells(pctStr, safeTotalW));
        resetColor();
        return;
    }

    int maxLabelW = (std::max)(0, safeTotalW - 14);
    int labelLen = 0;
    std::wstring dispLabel = clipToDisplayCells(label, maxLabelW, &labelLen);
    int overhead = labelLen + (labelLen > 0 ? 1 : 0) + 2 + 5;
    int barWidth = (std::max)(3, safeTotalW - overhead);

    int filled = static_cast<int>(progress * barWidth);
    int empty  = barWidth - filled;

    if (!dispLabel.empty()) {
        setColor(Color::WHITE);
        writeConsole(dispLabel + L' ');
    }

    const wchar_t BLOCK = g_ambiguousWidthTwo ? L'#' : L'\x2588'; // █
    const wchar_t SHADE = g_ambiguousWidthTwo ? L'.' : L'\x2591'; // ░

    setColor(Color::CYAN);
    writeConsole(L"[");
    setColor(Color::GREEN);
    writeConsole(std::wstring(static_cast<size_t>(filled), BLOCK));
    setColor(Color::DEFAULT);
    writeConsole(std::wstring(static_cast<size_t>(empty), SHADE));
    setColor(Color::CYAN);
    writeConsole(L"] ");

    setColor(Color::BRIGHT_WHITE);
    writeConsole(pctStr);
    resetColor();
}

void renderProgressStatus(int progRow, int statusRow, const std::wstring& barTitle, double pct, const std::wstring& statusText) {
    int curW = getConsoleWidth();
    int curH = getConsoleHeight();
    int safeProgRow = (std::min)(progRow, (std::max)(4, curH - 4));
    int safeStatusRow = (std::min)(statusRow, (std::max)(4, curH - 3));
    int barW = (std::max)(3, curW - 8);
    drawProgressBar(safeProgRow, 4, barW, pct, barTitle);
    moveCursor(safeStatusRow, 4);
    writePadded(statusText, barW, Color::WHITE);
}

// ---------------------------------------------------------------------------
// Key input
// ---------------------------------------------------------------------------
KeyEvent readKey() {
    INPUT_RECORD rec;
    DWORD eventsRead = 0;

    if (g_hStdin == INVALID_HANDLE_VALUE || !g_stdinIsConsole) {
        g_stdinFailed.store(true, std::memory_order_release);
        Sleep(25);
        return { Key::ESCAPE, 0 };
    }

    for (;;) {
        if (!ReadConsoleInputW(g_hStdin, &rec, 1, &eventsRead) || eventsRead == 0) {
            DWORD err = GetLastError();
            if (err == ERROR_OPERATION_ABORTED && g_initialized.load(std::memory_order_acquire)) {
                Sleep(10);
                continue;
            }
            g_stdinFailed.store(true, std::memory_order_release);
            Sleep(25);
            return { Key::ESCAPE, 0 };
        }
        if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            return { Key::OTHER, 0 };
        }
        if (rec.EventType == MOUSE_EVENT) {
            const auto& me = rec.Event.MouseEvent;
            DWORD prevButtons = g_lastMouseButtons.exchange(me.dwButtonState, std::memory_order_acq_rel);
            if (g_allowMousePaste.load(std::memory_order_acquire) &&
                me.dwEventFlags == 0 &&
                (me.dwButtonState & RIGHTMOST_BUTTON_PRESSED) != 0 &&
                (prevButtons & RIGHTMOST_BUTTON_PRESSED) == 0) {
                return { Key::PASTE, 0 };
            }
            continue;
        }
        if (rec.EventType != KEY_EVENT) continue;
        if (!rec.Event.KeyEvent.bKeyDown) continue;

        const auto& ke = rec.Event.KeyEvent;
        bool hasLeftAlt = (ke.dwControlKeyState & LEFT_ALT_PRESSED) != 0;
        bool hasRightAlt = (ke.dwControlKeyState & RIGHT_ALT_PRESSED) != 0;
        bool hasAnyCtrl = (ke.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
        bool hasShift = (ke.dwControlKeyState & SHIFT_PRESSED) != 0;
        // Allow AltGr (RightAlt + LeftCtrl) Unicode input; reject Alt+Key and Ctrl+Key menu/shortcut triggers
        bool isAltGr = hasRightAlt && !hasLeftAlt && ((ke.dwControlKeyState & LEFT_CTRL_PRESSED) != 0) && ke.uChar.UnicodeChar != 0;
        bool hasShortcutBlockingMod = hasLeftAlt || (hasRightAlt && !isAltGr) || (hasAnyCtrl && !isAltGr);

        if (!hasLeftAlt && !hasRightAlt && !isAltGr) {
            if ((hasAnyCtrl && ke.wVirtualKeyCode == 'V') ||
                (!hasAnyCtrl && hasShift && ke.wVirtualKeyCode == VK_INSERT)) {
                return { Key::PASTE, 0 };
            }
            if (hasAnyCtrl) {
                if (ke.wVirtualKeyCode == VK_OEM_PLUS || ke.wVirtualKeyCode == VK_ADD) {
                    return { Key::ZOOM_IN, 0 };
                }
                if (ke.wVirtualKeyCode == VK_OEM_MINUS || ke.wVirtualKeyCode == VK_SUBTRACT) {
                    return { Key::ZOOM_OUT, 0 };
                }
            }
        }

        KeyEvent result;
        result.ch = ke.uChar.UnicodeChar;

        switch (ke.wVirtualKeyCode) {
            case VK_UP:     if (!hasShortcutBlockingMod) { result.key = Key::UP;         return result; } break;
            case VK_DOWN:   if (!hasShortcutBlockingMod) { result.key = Key::DOWN;       return result; } break;
            case VK_LEFT:   if (!hasShortcutBlockingMod) { result.key = Key::LEFT;       return result; } break;
            case VK_RIGHT:  if (!hasShortcutBlockingMod) { result.key = Key::RIGHT;      return result; } break;
            case VK_RETURN: if (!hasShortcutBlockingMod) { result.key = Key::ENTER;      return result; } break;
            case VK_ESCAPE: if (!hasShortcutBlockingMod) { result.key = Key::ESCAPE;     return result; } break;
            case VK_BACK:   if (!hasShortcutBlockingMod) { result.key = Key::BACKSPACE;  return result; } break;
            case VK_DELETE: if (!hasShortcutBlockingMod) { result.key = Key::DELETE_KEY; return result; } break;
            case VK_HOME:   if (!hasShortcutBlockingMod) { result.key = Key::HOME;       return result; } break;
            case VK_END:    if (!hasShortcutBlockingMod) { result.key = Key::END;        return result; } break;
            case VK_PRIOR:  if (!hasShortcutBlockingMod) { result.key = Key::PAGE_UP;    return result; } break;
            case VK_NEXT:   if (!hasShortcutBlockingMod) { result.key = Key::PAGE_DOWN;  return result; } break;
            case VK_F5:     if (!hasShortcutBlockingMod) { result.key = Key::F5;         return result; } break;
            default: break;
        }

        if (hasShortcutBlockingMod) continue;

        // Navigation shortcut keys (case-insensitive)
        wchar_t upper = static_cast<wchar_t>(towupper(static_cast<wint_t>(ke.uChar.UnicodeChar)));
        switch (upper) {
            case L'H': result.key = Key::CHAR_H; return result;
            case L'Q': result.key = Key::CHAR_Q; return result;
            case L'R': result.key = Key::CHAR_R; return result;
            case L'J': result.key = Key::CHAR_J; return result;
            case L'K': result.key = Key::CHAR_K; return result;
            case L'Y': result.key = Key::CHAR_Y; return result;
            case L'N': result.key = Key::CHAR_N; return result;
            default: break;
        }

        if (ke.uChar.UnicodeChar != 0) {
            result.key = Key::OTHER;
            return result;
        }
    }
}

// ---------------------------------------------------------------------------
// Screen buffer saving / restoration for modal dialogs
// ---------------------------------------------------------------------------
SavedRect saveConsoleArea(int row, int col, int width, int height) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    SavedRect sr;
    if (g_hStdout == INVALID_HANDLE_VALUE || width <= 0 || height <= 0) return sr;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return sr;

    sr.row = row;
    sr.col = col;
    sr.width = width;
    sr.height = height;
    sr.buffer.resize(static_cast<size_t>(width * height));

    COORD bufSize = { static_cast<SHORT>(width), static_cast<SHORT>(height) };
    COORD bufCoord = { 0, 0 };
    SMALL_RECT readRect;
    readRect.Left = static_cast<SHORT>(csbi.srWindow.Left + col);
    readRect.Top = static_cast<SHORT>(csbi.srWindow.Top + row);
    readRect.Right = static_cast<SHORT>(readRect.Left + width - 1);
    readRect.Bottom = static_cast<SHORT>(readRect.Top + height - 1);

    if (ReadConsoleOutputW(g_hStdout, sr.buffer.data(), bufSize, bufCoord, &readRect)) {
        sr.valid = true;
    }
    return sr;
}

void restoreConsoleArea(const SavedRect& saved) {
    std::lock_guard<std::recursive_mutex> lk(g_consoleMtx);
    if (!saved.valid || g_hStdout == INVALID_HANDLE_VALUE) return;
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return;

    COORD bufSize = { static_cast<SHORT>(saved.width), static_cast<SHORT>(saved.height) };
    COORD bufCoord = { 0, 0 };
    SMALL_RECT writeRect;
    writeRect.Left = static_cast<SHORT>(csbi.srWindow.Left + saved.col);
    writeRect.Top = static_cast<SHORT>(csbi.srWindow.Top + saved.row);
    writeRect.Right = static_cast<SHORT>(writeRect.Left + saved.width - 1);
    writeRect.Bottom = static_cast<SHORT>(writeRect.Top + saved.height - 1);

    WriteConsoleOutputW(g_hStdout, saved.buffer.data(), bufSize, bufCoord, &writeRect);
}

// ---------------------------------------------------------------------------
// Shared Word-Wrapped Scrollable Text Dialog (Confirm & Info Modals)
// ---------------------------------------------------------------------------
namespace {

void drawCenteredDialogOptions(int row, int boxC, int boxW, ui::Color c,
                               const std::wstring& fullOpts,
                               const std::wstring& compactOpts,
                               const std::wstring& tinyOpts) {
    int maxOptLen = (std::max)(1, boxW - 4);
    std::wstring options = fullOpts;
    if (ui::measureDisplayCells(options) > maxOptLen) options = compactOpts;
    if (ui::measureDisplayCells(options) > maxOptLen) options = tinyOpts;
    int optCols = 0;
    options = ui::clipToDisplayCells(options, maxOptLen, &optCols);
    int optCol = boxC + (std::max)(2, (boxW - optCols) / 2);
    ui::moveCursor(row, boxC + 2);
    ui::writePadded(L"", maxOptLen, ui::Color::DEFAULT);
    ui::moveCursor(row, optCol);
    ui::setColor(c);
    ui::writeConsole(options);
    ui::resetColor();
}

bool runWrappedTextModal(const std::wstring& title, const std::wstring& body,
                         Color borderCol, bool isConfirm,
                         const std::wstring& yesLabel = L"Yes",
                         const std::wstring& noLabel = L"No") {
    int w = 80, h = 25, hiW = 76, boxW = 50, innerPad = 3, innerW = 44;
    int boxH = 7, boxR = 1, boxC = 1, viewRows = 2, totalLines = 1, maxScroll = 0;
    std::vector<std::wstring> lines;
    int scroll = 0;

    auto computeLayout = [&]() {
        w = getConsoleWidth();
        h = getConsoleHeight();
        hiW = (std::max)(8, w - 2);
        int wrapW = (std::max)(6, (std::min)(hiW - 6, isConfirm ? 76 : 82));
        lines = wrapText(body, wrapW);
        if (lines.empty()) lines.push_back(L"");

        int maxLineLen = 0;
        for (const auto& l : lines) {
            int cw = measureDisplayCells(l);
            if (cw > maxLineLen) maxLineLen = cw;
        }

        int minBoxW = isConfirm ? (std::min)(48, hiW) : (std::min)(50, hiW);
        int titleMinW = measureDisplayCells(title) + 6;
        boxW = std::clamp<int>((std::max)(maxLineLen + 8, titleMinW), (std::min)(minBoxW, hiW), hiW);

        innerPad = (boxW >= 18) ? 3 : 1;
        innerW = (std::max)(1, boxW - 2 * innerPad);
        if (maxLineLen > innerW) {
            lines = wrapText(body, innerW);
            if (lines.empty()) lines.push_back(L"");
        }

        int hiH = (std::max)(6, h - 2);
        totalLines = static_cast<int>(lines.size());
        boxH = std::clamp<int>(totalLines + 5, (std::min)(7, hiH), hiH);
        boxR = (std::max)(0, (h - boxH) / 2);
        boxC = (std::max)(1, (w - boxW) / 2);

        viewRows = (std::max)(1, boxH - 5);
        maxScroll = (std::max)(0, totalLines - viewRows);
        scroll = std::clamp<int>(scroll, 0, maxScroll);
    };

    computeLayout();
    SavedRect saved = saveConsoleArea(boxR, boxC, boxW, boxH);

    auto renderPage = [&]() {
        drawBox(boxR, boxC, boxW, boxH, L" " + title + L" ", borderCol);
        for (int r = 0; r < viewRows; ++r) {
            int li = scroll + r;
            moveCursor(boxR + 2 + r, boxC + innerPad);
            if (li < totalLines) {
                const std::wstring& line = lines[static_cast<size_t>(li)];
                int lCols = measureDisplayCells(line);
                if (maxScroll == 0 && totalLines <= 6) {
                    int padL = (std::max)(0, (innerW - lCols) / 2);
                    std::wstring centered = std::wstring(static_cast<size_t>(padL), L' ') + line;
                    writePadded(centered, innerW, Color::BRIGHT_WHITE);
                } else {
                    writePadded(line, innerW, Color::BRIGHT_WHITE);
                }
            } else {
                writePadded(L"", innerW, Color::DEFAULT);
            }
        }

        std::wstring footer = isConfirm
            ? (L"[Y] " + yesLabel + L"       [N / Esc] " + noLabel)
            : L"[Enter / Esc] OK";
        std::wstring compactFooter = footer;
        std::wstring tinyFooter = isConfirm ? L"[Y] [N/Esc]" : L"[Enter/Esc]";
        if (maxScroll > 0) {
            std::wstring range = L"[" + std::to_wstring(scroll + 1) + L"-"
                               + std::to_wstring((std::min)(totalLines, scroll + viewRows))
                               + L"/" + std::to_wstring(totalLines) + L"]";
            footer = isConfirm
                ? (L"[Y] " + yesLabel + L"  [N/Esc] " + noLabel + L"  [\x2191\x2193 Scroll " + range + L"]")
                : (L"[Enter/Esc] OK  [\x2191\x2193 Scroll " + range + L"]");
            compactFooter = isConfirm
                ? (L"[Y] " + yesLabel + L" [N/Esc] " + noLabel + L" \x2191\x2193")
                : L"[Enter/Esc] OK \x2191\x2193";
            tinyFooter = isConfirm ? L"[Y]/[N] \x2191\x2193" : L"[Esc] \x2191\x2193";
        }
        drawCenteredDialogOptions(boxR + boxH - 2, boxC, boxW,
                                  isConfirm ? Color::CYAN : Color::WHITE,
                                  footer, compactFooter, tinyFooter);
    };

    renderPage();

    bool result = false;
    for (;;) {
        KeyEvent ke = readKey();
        if (ke.key == Key::OTHER && ke.ch == 0) {
            restoreConsoleArea(saved);
            computeLayout();
            saved = saveConsoleArea(boxR, boxC, boxW, boxH);
            renderPage();
            continue;
        }
        if (ke.key == Key::ZOOM_IN || ke.key == Key::ZOOM_OUT ||
            ke.ch == L'+' || ke.ch == L'=' || ke.ch == L'-' || ke.ch == L'_') {
            restoreConsoleArea(saved);
            if (handleFontResizeKey(ke, false)) {
                computeLayout();
                saved = saveConsoleArea(boxR, boxC, boxW, boxH);
                renderPage();
                continue;
            }
            renderPage();
            continue;
        }
        if (maxScroll > 0) {
            if (ke.key == Key::UP || ke.key == Key::CHAR_K) {
                if (scroll > 0) { --scroll; renderPage(); }
                continue;
            }
            if (ke.key == Key::DOWN || ke.key == Key::CHAR_J) {
                if (scroll < maxScroll) { ++scroll; renderPage(); }
                continue;
            }
            if (ke.key == Key::PAGE_UP) {
                int next = (std::max)(0, scroll - viewRows);
                if (next != scroll) { scroll = next; renderPage(); }
                continue;
            }
            if (ke.key == Key::PAGE_DOWN) {
                int next = (std::min)(maxScroll, scroll + viewRows);
                if (next != scroll) { scroll = next; renderPage(); }
                continue;
            }
            if (ke.key == Key::HOME) {
                if (scroll != 0) { scroll = 0; renderPage(); }
                continue;
            }
            if (ke.key == Key::END) {
                if (scroll != maxScroll) { scroll = maxScroll; renderPage(); }
                continue;
            }
        }

        if (isConfirm) {
            if (ke.key == Key::CHAR_Y) {
                result = true;
                break;
            }
            if (ke.key == Key::CHAR_N || ke.key == Key::ESCAPE) {
                result = false;
                break;
            }
        } else {
            if (ke.key == Key::ENTER || ke.key == Key::ESCAPE || ke.ch == L' ' || ke.key == Key::BACKSPACE) {
                break;
            }
        }
    }

    restoreConsoleArea(saved);
    return result;
}

struct StyledModalLine {
    std::wstring text;
    Color color = Color::BRIGHT_WHITE;
};

void appendWrappedStyledEntry(std::vector<StyledModalLine>& out, const std::wstring& prefix,
                              const std::wstring& text, int maxInnerW, Color col) {
    int prefixCols = measureDisplayCells(prefix);
    if (prefixCols > 0 && maxInnerW - prefixCols < 4) {
        // Put wide label prefixes on their own line in ultra-narrow consoles so text stays readable
        out.push_back({ clipToDisplayCells(prefix, maxInnerW), col });
        int narrowW = (std::max)(4, maxInnerW - 2);
        for (const auto& line : wrapText(text, narrowW)) {
            out.push_back({ L"  " + line, col });
        }
        return;
    }
    int bodyW = (std::max)(4, maxInnerW - prefixCols);
    auto wrapped = wrapText(text, bodyW);
    if (wrapped.empty()) {
        out.push_back({ prefix, col });
        return;
    }
    std::wstring indent(static_cast<size_t>((std::max)(0, prefixCols)), L' ');
    for (size_t i = 0; i < wrapped.size(); ++i) {
        out.push_back({ (i == 0 ? prefix : indent) + wrapped[i], col });
    }
}

} // namespace

bool confirmAction(const std::wstring& prompt,
                   const std::wstring& yesLabel,
                   const std::wstring& noLabel) {
    return runWrappedTextModal(L"Confirmation", prompt, Color::YELLOW, true, yesLabel, noLabel);
}

void showModalMessage(const std::wstring& title, const std::wstring& msg, Color col) {
    Color borderCol = (col == Color::DEFAULT ? Color::CYAN : col);
    runWrappedTextModal(title, msg, borderCol, false);
}

// ---------------------------------------------------------------------------
// Text Wrapping, Inline Action Info Panel, and Scrollable Help Modal
// ---------------------------------------------------------------------------
std::vector<std::wstring> wrapText(const std::wstring& text, int maxWidth) {
    std::vector<std::wstring> result;
    int width = (std::max)(1, maxWidth);
    if (text.empty()) {
        return result;
    }

    size_t paraStart = 0;
    while (paraStart <= text.size()) {
        size_t nlPos = text.find(L'\n', paraStart);
        std::wstring rawPara = (nlPos == std::wstring::npos)
            ? text.substr(paraStart)
            : text.substr(paraStart, nlPos - paraStart);

        std::wstring para = sanitizeConsoleText(rawPara, true);

        if (para.empty()) {
            result.push_back(L"");
        } else {
            size_t pos = 0;
            while (pos < para.size()) {
                while (pos < para.size() && para[pos] == L' ') {
                    ++pos;
                }
                if (pos >= para.size()) break;

                if (measureDisplayCells(para.substr(pos)) <= width) {
                    result.push_back(para.substr(pos));
                    break;
                }

                // Walk forward counting terminal display cells & recording word/delimiter break points
                size_t cur = pos;
                size_t limitEnd = pos;
                size_t lastSpace = std::wstring::npos;
                size_t lastSoft = std::wstring::npos;
                int cols = 0;
                while (cur < para.size()) {
                    bool isPair = (cur + 1 < para.size()) &&
                                  IS_HIGH_SURROGATE(para[cur]) &&
                                  IS_LOW_SURROGATE(para[cur + 1]);
                    int step = isPair ? 2 : 1;
                    int cw = isPair ? surrogatePairDisplayCells(para[cur], para[cur + 1])
                                    : wcharDisplayCells(para[cur]);
                    if (cols + cw > width && cur > pos) break;
                    if (!isPair && para[cur] == L' ') lastSpace = cur;
                    if (!isPair && (para[cur] == L'\\' || para[cur] == L'/' || para[cur] == L',' ||
                                    para[cur] == L';' || para[cur] == L'-') && cols >= width / 3) {
                        lastSoft = cur + 1;
                    }
                    cols += cw;
                    cur += static_cast<size_t>(step);
                    limitEnd = cur;
                    if (cols >= width && cur < para.size() && para[cur] == L' ') {
                        lastSpace = cur;
                    }
                }

                if (lastSpace != std::wstring::npos && lastSpace > pos) {
                    size_t chunkEnd = lastSpace;
                    while (chunkEnd > pos && para[chunkEnd - 1] == L' ') {
                        --chunkEnd;
                    }
                    result.push_back(para.substr(pos, chunkEnd - pos));
                    pos = lastSpace + 1;
                } else if (lastSoft != std::wstring::npos && lastSoft > pos) {
                    result.push_back(para.substr(pos, lastSoft - pos));
                    pos = lastSoft;
                } else {
                    result.push_back(para.substr(pos, limitEnd - pos));
                    pos = limitEnd;
                }
            }
        }

        if (nlPos == std::wstring::npos) break;
        paraStart = nlPos + 1;
    }
    return result;
}

int drawWrappedText(int startRow, int col, int maxWidth, int maxRows,
                    const std::wstring& text, Color fg, int hangingIndent) {
    if (maxRows <= 0 || maxWidth <= 2 || text.empty()) return 0;

    int safeIndent = (hangingIndent > 0 && maxWidth - hangingIndent >= 6) ? hangingIndent : 0;
    int firstW = (std::max)(4, maxWidth);
    int contW = (std::max)(4, maxWidth - safeIndent);
    std::wstring pad(static_cast<size_t>(safeIndent), L' ');

    std::vector<std::wstring> outLines;
    size_t paraStart = 0;
    while (paraStart <= text.size()) {
        size_t nlPos = text.find(L'\n', paraStart);
        std::wstring rawPara = (nlPos == std::wstring::npos)
            ? text.substr(paraStart)
            : text.substr(paraStart, nlPos - paraStart);

        // Sanitize identically to wrapText (handles \t->4 spaces, control chars, and orphan surrogates)
        // so pLines[0].size() indexes accurately into para.
        std::wstring para = sanitizeConsoleText(rawPara, true);

        if (para.empty()) {
            outLines.push_back(L"");
        } else {
            std::vector<std::wstring> pLines = wrapText(para, firstW);
            if (pLines.empty()) {
                outLines.push_back(L"");
            } else {
                outLines.push_back(pLines[0]);
                if (pLines.size() > 1 && safeIndent > 0) {
                    // Advance directly over pLines[0] inside para to avoid delimiter rejoin artifacts
                    size_t tailStart = 0;
                    while (tailStart < para.size() && para[tailStart] == L' ') ++tailStart;
                    tailStart = (std::min)(para.size(), tailStart + pLines[0].size());
                    while (tailStart < para.size() && para[tailStart] == L' ') ++tailStart;
                    if (tailStart < para.size()) {
                        for (const auto& rl : wrapText(para.substr(tailStart), contW)) {
                            outLines.push_back(pad + rl);
                        }
                    }
                } else {
                    for (size_t i = 1; i < pLines.size(); ++i) {
                        outLines.push_back(pLines[i]);
                    }
                }
            }
        }
        if (nlPos == std::wstring::npos) break;
        paraStart = nlPos + 1;
    }

    int drawn = 0;
    for (int i = 0; i < maxRows && i < static_cast<int>(outLines.size()); ++i) {
        moveCursor(startRow + i, col);
        writePadded(outLines[static_cast<size_t>(i)], maxWidth, fg);
        ++drawn;
    }
    return drawn;
}

void drawActionInfoPanel(int startRow, int width, int maxRows,
                         const std::wstring& actionTitle,
                         const std::wstring& description,
                         const std::wstring& sideEffect,
                         Color sideEffectCol) {
    if (maxRows < 5 || width < 38) return;

    int boxC = 4;
    int boxW = (std::max)(30, width - 8);

    const std::wstring descPrefix = L"What this does : ";
    const std::wstring effPrefix  = L"What changes   : ";
    const std::wstring indentPad(descPrefix.size(), L' ');
    int contentW = (std::max)(4, boxW - 5 - static_cast<int>(descPrefix.size()));

    std::vector<std::wstring> descLines = wrapText(description, contentW);
    std::vector<std::wstring> effLines  = wrapText(sideEffect.empty() ? L"No changes made (read-only / informational)." : sideEffect, contentW);
    if (descLines.empty()) descLines.push_back(L"");

    int neededH = 2 + static_cast<int>(descLines.size()) + static_cast<int>(effLines.size());
    int boxH = std::clamp<int>(neededH, (std::min)(5, maxRows), maxRows);
    int innerRows = boxH - 2;

    std::wstring boxTitle = actionTitle.empty() ? L" Selected Option Details " : (L" " + actionTitle + L" ");
    drawBox(startRow, boxC, boxW, boxH, boxTitle, Color::CYAN);

    int descTake = (std::min)(static_cast<int>(descLines.size()), (std::max)(1, innerRows / 2));
    int effTake  = (std::min)(static_cast<int>(effLines.size()), innerRows - descTake);
    // Give unused effect rows back to description, or vice versa, so full wrapped lines fit cleanly
    if (descTake + effTake < innerRows) {
        int extraDesc = (std::min)(innerRows - descTake - effTake, static_cast<int>(descLines.size()) - descTake);
        descTake += extraDesc;
        int extraEff = (std::min)(innerRows - descTake - effTake, static_cast<int>(effLines.size()) - effTake);
        effTake += extraEff;
    }

    auto fitWithEllipsis = [&](std::wstring s, bool truncated) -> std::wstring {
        if (truncated && contentW >= 3) {
            return clipToDisplayCells(s, contentW - 3) + L"...";
        }
        return clipToDisplayCells(s, contentW);
    };

    int rowIdx = 0;
    for (int i = 0; i < descTake && rowIdx < innerRows; ++i) {
        bool truncated = (i == descTake - 1 && static_cast<int>(descLines.size()) > descTake);
        moveCursor(startRow + 1 + rowIdx, boxC + 2);
        setColor(i == 0 ? Color::CYAN : Color::DEFAULT);
        writeConsole(i == 0 ? descPrefix : indentPad);
        writePadded(fitWithEllipsis(descLines[static_cast<size_t>(i)], truncated), contentW, Color::BRIGHT_WHITE);
        ++rowIdx;
    }

    for (int i = 0; i < effTake && rowIdx < innerRows; ++i) {
        bool truncated = (i == effTake - 1 && static_cast<int>(effLines.size()) > effTake);
        moveCursor(startRow + 1 + rowIdx, boxC + 2);
        setColor(i == 0 ? sideEffectCol : Color::DEFAULT);
        writeConsole(i == 0 ? effPrefix : indentPad);
        writePadded(fitWithEllipsis(effLines[static_cast<size_t>(i)], truncated), contentW,
                    (sideEffectCol == Color::RED ? Color::RED : (i == 0 ? sideEffectCol : Color::WHITE)));
        ++rowIdx;
    }
    resetColor();
}

void showHelpModal(const std::wstring& title, const std::vector<HelpEntry>& entries) {
    struct RenderedLine {
        std::wstring text;
        Color color;
    };

    int w = 80, h = 25, hiW = 76, boxW = 60, innerPad = 3, textW = 54, boxH = 15, boxR = 1, boxC = 1;
    int viewRows = 10, totalLines = 0, maxOffset = 0, scroll = 0;
    std::vector<RenderedLine> lines;

    auto computeHelpLayout = [&]() {
        w = getConsoleWidth();
        h = getConsoleHeight();
        hiW = (std::max)(8, w - 2);
        boxW = std::clamp<int>(w - 6, (std::min)(50, hiW), (std::min)(100, hiW));
        int hiH = (std::max)(6, h - 2);
        boxH = std::clamp<int>(h - 4, (std::min)(12, hiH), hiH);
        boxR = (std::max)(0, (h - boxH) / 2);
        boxC = (std::max)(1, (w - boxW) / 2);

        innerPad = (boxW >= 18) ? 3 : 1;
        textW = (std::max)(1, boxW - 2 * innerPad);

        lines.clear();
        for (size_t idx = 0; idx < entries.size(); ++idx) {
            const auto& e = entries[idx];
            for (const auto& hl : wrapText(e.keyAction, textW)) {
                lines.push_back({ hl, e.accent });
            }

            std::wstring descIndent = (textW > 6) ? L"  " : L"";
            for (const auto& dl : wrapText(e.description, (std::max)(1, textW - static_cast<int>(descIndent.size())))) {
                lines.push_back({ descIndent + dl, Color::BRIGHT_WHITE });
            }

            Color effCol = e.sideEffectColor;
            if (effCol == Color::DEFAULT) {
                effCol = Color::YELLOW;
                std::wstring lowerEff = core::toLower(e.sideEffect);
                if (lowerEff.find(L"destructive") != std::wstring::npos ||
                    lowerEff.find(L"critical") != std::wstring::npos ||
                    lowerEff.find(L"permanent") != std::wstring::npos ||
                    lowerEff.find(L"wipes") != std::wstring::npos ||
                    lowerEff.find(L"erases all") != std::wstring::npos ||
                    lowerEff.find(L"immediately reboots") != std::wstring::npos ||
                    lowerEff.find(L"caution:") != std::wstring::npos) {
                    effCol = Color::RED;
                } else if (lowerEff.find(L"no changes") == 0 ||
                           lowerEff.find(L"none (") == 0 ||
                           lowerEff.find(L"safe (read-only)") == 0) {
                    effCol = Color::GREEN;
                }
            }

            auto effWrapped = wrapText(L"Impact: " + e.sideEffect, (std::max)(1, textW - static_cast<int>(descIndent.size())));
            for (const auto& el : effWrapped) {
                lines.push_back({ descIndent + el, effCol });
            }

            if (idx + 1 < entries.size()) {
                lines.push_back({ L"", Color::DEFAULT });
            }
        }

        viewRows = (std::max)(1, boxH - 4);
        totalLines = static_cast<int>(lines.size());
        maxOffset = (std::max)(0, totalLines - viewRows);
        scroll = std::clamp<int>(scroll, 0, maxOffset);
    };

    computeHelpLayout();
    SavedRect saved = saveConsoleArea(boxR, boxC, boxW, boxH);

    auto renderHelpPage = [&]() {
        drawBox(boxR, boxC, boxW, boxH, L" " + title + L" ", Color::CYAN);
        for (int r = 0; r < viewRows; ++r) {
            int li = scroll + r;
            moveCursor(boxR + 1 + r, boxC + innerPad);
            if (li < totalLines) {
                writePadded(lines[static_cast<size_t>(li)].text, textW, lines[static_cast<size_t>(li)].color);
            } else {
                writePadded(L"", textW, Color::DEFAULT);
            }
        }

        int firstShown = (totalLines == 0) ? 0 : (scroll + 1);
        int lastShown  = (std::min)(totalLines, scroll + viewRows);
        std::wstring footer = L" \x2191\x2193/PgUp/PgDn Scroll   [Esc / Enter] Close   ["
                            + std::to_wstring(firstShown) + L"-" + std::to_wstring(lastShown)
                            + L"/" + std::to_wstring(totalLines) + L"]";
        int footMaxW = (std::max)(1, boxW - 4);
        if (measureDisplayCells(footer) > footMaxW) {
            footer = L" \x2191\x2193 [Esc] [" + std::to_wstring(firstShown) + L"/" + std::to_wstring(totalLines) + L"]";
        }
        moveCursor(boxR + boxH - 2, boxC + 2);
        writePadded(footer, footMaxW, Color::BLACK, Color::CYAN);
        resetColor();
    };

    for (;;) {
        renderHelpPage();
        KeyEvent ke = readKey();
        if (ke.key == Key::OTHER && ke.ch == 0) {
            restoreConsoleArea(saved);
            computeHelpLayout();
            saved = saveConsoleArea(boxR, boxC, boxW, boxH);
            continue;
        }
        if (ke.key == Key::ZOOM_IN || ke.key == Key::ZOOM_OUT ||
            ke.ch == L'+' || ke.ch == L'=' || ke.ch == L'-' || ke.ch == L'_') {
            restoreConsoleArea(saved);
            if (handleFontResizeKey(ke, false)) {
                computeHelpLayout();
                saved = saveConsoleArea(boxR, boxC, boxW, boxH);
                continue;
            }
            continue;
        }
        if (ke.key == Key::ESCAPE || ke.key == Key::ENTER || ke.key == Key::CHAR_Q || ke.key == Key::CHAR_H ||
            ke.ch == L' ' || ke.ch == L'?') {
            break;
        }
        if (ke.key == Key::UP || ke.key == Key::CHAR_K) {
            if (scroll > 0) --scroll;
        } else if (ke.key == Key::DOWN || ke.key == Key::CHAR_J) {
            if (scroll < maxOffset) ++scroll;
        } else if (ke.key == Key::PAGE_UP) {
            scroll = (std::max)(0, scroll - viewRows);
        } else if (ke.key == Key::PAGE_DOWN) {
            scroll = (std::min)(maxOffset, scroll + viewRows);
        } else if (ke.key == Key::HOME) {
            scroll = 0;
        } else if (ke.key == Key::END) {
            scroll = maxOffset;
        }
    }

    restoreConsoleArea(saved);
}

int runMenuPicker(const MenuPickerConfig& cfg) {
    if (cfg.items.empty()) return -1;

    std::vector<MenuItem> menuItems;
    menuItems.reserve(cfg.items.size());
    bool hasAnyInfo = false;
    for (const auto& entry : cfg.items) {
        menuItems.push_back(entry.item);
        if (!entry.infoDesc.empty()) hasAnyInfo = true;
    }

    const int itemCount = static_cast<int>(cfg.items.size());
    int sel = std::clamp<int>(cfg.initialSelected, 0, itemCount - 1);

    const bool hasCtx = !cfg.targetContext.empty();
    const int menuStartRow = hasCtx ? 6 : 5;
    const int ctxRowShift = hasCtx ? 1 : 0;

    for (;;) {
        const int w = getConsoleWidth();
        const int h = getConsoleHeight();
        drawScreenFrame(cfg.envBadge, cfg.bcdTarget, cfg.subTitle, L"", true, cfg.targetContext);

        const bool showPanel = hasAnyInfo && h >= (cfg.panelMinHeight + ctxRowShift);
        const int maxMenuH = showPanel
            ? (std::max)(2, h - cfg.maxRowsWithPanelOffset - ctxRowShift)
            : ((cfg.fixedMaxRowsNoPanel > 0)
                   ? cfg.fixedMaxRowsNoPanel
                   : (std::max)(2, h - cfg.maxRowsWithoutPanelOffset - ctxRowShift));

        const int rowsDrawn = drawMenu(menuItems, sel, menuStartRow, 4, maxMenuH, true);
        if (showPanel) {
            const auto& cur = cfg.items[static_cast<size_t>(sel)];
            if (!cur.infoDesc.empty()) {
                const int pRow = menuStartRow + rowsDrawn + 1;
                drawActionInfoPanel(pRow, w, h - pRow - 1,
                                    cur.infoTitle.empty() ? cur.item.label : cur.infoTitle,
                                    cur.infoDesc,
                                    cur.infoSideEffect,
                                    cur.infoSideEffectColor);
            }
        }
        drawFooterTiers(h - 1, w, cfg.footerTiers);

        const auto ev = readKey();
        if (handleFontResizeKey(ev)) continue;

        if (ev.key == Key::UP || ev.key == Key::CHAR_K) {
            sel = (sel - 1 + itemCount) % itemCount;
        } else if (ev.key == Key::DOWN || ev.key == Key::CHAR_J) {
            sel = (sel + 1) % itemCount;
        } else if (ev.key == Key::HOME) {
            sel = 0;
        } else if (ev.key == Key::END) {
            sel = itemCount - 1;
        } else if (ev.key == Key::PAGE_UP) {
            sel = (std::max)(0, sel - 5);
        } else if (ev.key == Key::PAGE_DOWN) {
            sel = (std::min)(itemCount - 1, sel + 5);
        } else if ((ev.key == Key::CHAR_H || ev.ch == L'?') && !cfg.helpEntries.empty()) {
            showHelpModal(cfg.helpTitle.empty() ? L"Help" : cfg.helpTitle, cfg.helpEntries);
        } else if (ev.key == Key::ESCAPE || ev.key == Key::CHAR_Q) {
            return -1;
        } else if (ev.key == Key::ENTER) {
            return sel;
        } else if (ev.ch >= L'1' && ev.ch <= L'9') {
            const int dIdx = ev.ch - L'1';
            if (dIdx < itemCount) return dIdx;
        }
    }
}

// ---------------------------------------------------------------------------
// Access Mode Selection Dialog (Read-Only Safe vs Read-Write Mode)
// ---------------------------------------------------------------------------
namespace {
template <typename ChoiceFn, typename BuildLinesFn>
int runScrollableChoiceModal(const std::wstring& boxTitle, int minPreferredW,
                             ui::Color optCol,
                             const std::wstring& fullOpts,
                             const std::wstring& compactOpts,
                             const std::wstring& tinyOpts,
                             BuildLinesFn&& buildLines,
                             ChoiceFn&& matchKey) {
    int w = 80, h = 25, hiW = 76, boxW = 60, innerPad = 4, innerW = 52;
    int boxH = 10, boxR = 1, boxC = 1, viewRows = 5, maxScroll = 0, scroll = 0;
    std::vector<StyledModalLine> lines;

    auto computeLayout = [&]() {
        w = ui::getConsoleWidth();
        h = ui::getConsoleHeight();
        hiW = (std::max)(8, w - 2);
        innerPad = (hiW >= 18) ? 4 : 1;
        int wrapW = (std::max)(4, (std::min)(hiW - 2 * innerPad, 66));
        lines = buildLines(wrapW);
        int maxLineLen = 0;
        for (const auto& l : lines) {
            int cw = ui::measureDisplayCells(l.text);
            if (cw > maxLineLen) maxLineLen = cw;
        }
        boxW = std::clamp<int>(maxLineLen + 2 * innerPad, (std::min)(minPreferredW, hiW), hiW);
        innerPad = (boxW >= 18) ? 4 : 1;
        innerW = (std::max)(1, boxW - 2 * innerPad);
        if (maxLineLen > innerW) {
            lines = buildLines(innerW);
        }
        int hiH = (std::max)(6, h - 2);
        boxH = std::clamp<int>(static_cast<int>(lines.size()) + 5, (std::min)(7, hiH), hiH);
        boxR = (std::max)(0, (h - boxH) / 2);
        boxC = (std::max)(1, (w - boxW) / 2);
        viewRows = (std::max)(1, boxH - 5);
        maxScroll = (std::max)(0, static_cast<int>(lines.size()) - viewRows);
        scroll = std::clamp<int>(scroll, 0, maxScroll);
    };

    computeLayout();
    ui::SavedRect saved = ui::saveConsoleArea(boxR, boxC, boxW, boxH);

    auto renderPage = [&]() {
        ui::drawBox(boxR, boxC, boxW, boxH, boxTitle, ui::Color::CYAN);
        for (int i = 0; i < viewRows; ++i) {
            int li = scroll + i;
            ui::moveCursor(boxR + 2 + i, boxC + innerPad);
            if (li < static_cast<int>(lines.size())) {
                ui::writePadded(lines[static_cast<size_t>(li)].text, innerW, lines[static_cast<size_t>(li)].color);
            } else {
                ui::writePadded(L"", innerW, ui::Color::DEFAULT);
            }
        }
        std::wstring effFull = fullOpts;
        std::wstring effComp = compactOpts;
        std::wstring effTiny = tinyOpts;
        if (maxScroll > 0) {
            std::wstring rng = L" \x2191\x2193[" + std::to_wstring(scroll + 1) + L"/" + std::to_wstring(lines.size()) + L"]";
            effFull += rng;
            effComp += L" \x2191\x2193";
            effTiny += L"\x2191\x2193";
        }
        drawCenteredDialogOptions(boxR + boxH - 2, boxC, boxW, optCol, effFull, effComp, effTiny);
    };

    renderPage();

    int chosen = 0;
    for (;;) {
        ui::KeyEvent ke = ui::readKey();
        if (ke.key == ui::Key::OTHER && ke.ch == 0) {
            ui::restoreConsoleArea(saved);
            computeLayout();
            saved = ui::saveConsoleArea(boxR, boxC, boxW, boxH);
            renderPage();
            continue;
        }
        if (ke.key == ui::Key::ZOOM_IN || ke.key == ui::Key::ZOOM_OUT ||
            ke.ch == L'+' || ke.ch == L'=' || ke.ch == L'-' || ke.ch == L'_') {
            ui::restoreConsoleArea(saved);
            if (ui::handleFontResizeKey(ke, false)) {
                computeLayout();
                saved = ui::saveConsoleArea(boxR, boxC, boxW, boxH);
                renderPage();
                continue;
            }
            renderPage();
            continue;
        }
        if (maxScroll > 0) {
            if (ke.key == ui::Key::UP || ke.key == ui::Key::CHAR_K) {
                if (scroll > 0) { --scroll; renderPage(); }
                continue;
            }
            if (ke.key == ui::Key::DOWN || ke.key == ui::Key::CHAR_J) {
                if (scroll < maxScroll) { ++scroll; renderPage(); }
                continue;
            }
            if (ke.key == ui::Key::PAGE_UP) {
                int next = (std::max)(0, scroll - viewRows);
                if (next != scroll) { scroll = next; renderPage(); }
                continue;
            }
            if (ke.key == ui::Key::PAGE_DOWN) {
                int next = (std::min)(maxScroll, scroll + viewRows);
                if (next != scroll) { scroll = next; renderPage(); }
                continue;
            }
        }
        int res = matchKey(ke);
        if (res >= 0) {
            chosen = res;
            break;
        }
    }

    ui::restoreConsoleArea(saved);
    return chosen;
}
} // namespace

// ---------------------------------------------------------------------------
// Virtual Disk Access Mode Dialog (Read-Only vs Read-Write vs Cancel)
// ---------------------------------------------------------------------------
AccessMode promptAccessMode(const std::wstring& vhdPath, bool isParent, int childCount, bool isStandardDrive) {
    std::wstring displayLabel = isStandardDrive ? vhdPath : std::filesystem::path(vhdPath).filename().wstring();
    if (displayLabel.empty()) displayLabel = vhdPath;
    int res = runScrollableChoiceModal(
        L" Select Access Mode ", 58, Color::YELLOW,
        L"[1 / R] View Only (Safe)     [2 / W] Allow Changes     [Esc] Cancel",
        L"[1/R] View Only   [2/W] Edit   [Esc] Cancel",
        L"[1]View [2]Edit [Esc]",
        [&](int wrapW) {
            std::vector<StyledModalLine> lines;
            appendWrappedStyledEntry(lines, isStandardDrive ? L"Windows Drive: " : L"Virtual Disk: ", displayLabel, wrapW, Color::BRIGHT_WHITE);
            if (!isStandardDrive && isParent && childCount > 0) {
                appendWrappedStyledEntry(lines, L"",
                    L"[Base Image with " + std::to_wstring(childCount) + L" linked Sandbox Copy/Copies]",
                    wrapW, Color::YELLOW);
            }
            lines.push_back({ L"", Color::BRIGHT_WHITE });
            appendWrappedStyledEntry(lines, L"", isStandardDrive ? L"How would you like to open this Windows drive?" : L"How would you like to open this disk?", wrapW, Color::BRIGHT_WHITE);
            appendWrappedStyledEntry(lines, L"  [1] ",
                isStandardDrive
                    ? L"Safe View Only (Read-Only) - Check offline Windows settings without modifying any files."
                    : L"Safe View Only (Read-Only) - Check settings without changing any files. Keeps sandbox copies safe.",
                wrapW, Color::GREEN);
            appendWrappedStyledEntry(lines, L"  [2] ",
                (!isStandardDrive && isParent && childCount > 0)
                    ? L"Allow Changes (Read-Write) - Edit settings, drivers & files. Caution: Editing a base image directly can break linked sandbox copies."
                    : (isStandardDrive
                           ? L"Allow Changes (Read-Write) - Install drivers, change settings, or configure setup on this drive."
                           : L"Allow Changes (Read-Write) - Edit settings, drivers & files (temporarily unlocks Read-Only while mounted)."),
                wrapW, Color::CYAN);
            return lines;
        },
        [](const KeyEvent& ke) -> int {
            if (ke.key == Key::ESCAPE || ke.key == Key::CHAR_Q) return static_cast<int>(AccessMode::CANCEL);
            if (ke.ch == L'1' || ke.key == Key::CHAR_R || ke.key == Key::CHAR_Y || ke.key == Key::ENTER) {
                return static_cast<int>(AccessMode::READ_ONLY);
            }
            if (ke.ch == L'2' || ke.ch == L'w' || ke.ch == L'W') return static_cast<int>(AccessMode::READ_WRITE);
            return -1;
        });
    return static_cast<AccessMode>(res);
}

// ---------------------------------------------------------------------------
// Disk Type Selection Dialog (Dynamic vs Fixed vs Cancel)
// ---------------------------------------------------------------------------
DiskTypeChoice promptDiskTypeChoice(uint64_t gb) {
    int res = runScrollableChoiceModal(
        L" Select Storage Mode ", 62, Color::WHITE,
        L"[1] Dynamic Size   |   [2] Fixed Size   |   [Esc] Cancel",
        L"[1] Dynamic  [2] Fixed  [Esc]",
        L"[1]Dyn [2]Fix [Esc]",
        [&](int wrapW) {
            std::vector<StyledModalLine> lines;
            appendWrappedStyledEntry(lines, L"", L"Choose how space is used for your " + std::to_wstring(gb) + L" GB virtual disk:", wrapW, Color::BRIGHT_WHITE);
            lines.push_back({ L"", Color::BRIGHT_WHITE });
            appendWrappedStyledEntry(lines, L"  [1] ", L"Dynamic Size (Recommended) - Starts small (~4 MB) and grows only as you save data. Note: Ensure your drive keeps enough free room for the full " + std::to_wstring(gb) + L" GB before booting.", wrapW, Color::GREEN);
            lines.push_back({ L"", Color::BRIGHT_WHITE });
            appendWrappedStyledEntry(lines, L"  [2] ", L"Fixed Size (Maximum Stability) - Reserves all " + std::to_wstring(gb) + L" GB on your drive right now. Takes longer to create, but guarantees space cannot run out later.", wrapW, Color::YELLOW);
            return lines;
        },
        [](const KeyEvent& ke) -> int {
            if (ke.key == Key::ESCAPE || ke.key == Key::CHAR_Q) return static_cast<int>(DiskTypeChoice::CANCEL);
            if (ke.key == Key::ENTER || ke.ch == L'1' || ke.ch == L'd' || ke.ch == L'D') return static_cast<int>(DiskTypeChoice::DYNAMIC);
            if (ke.ch == L'2' || ke.ch == L'f' || ke.ch == L'F') return static_cast<int>(DiskTypeChoice::FIXED);
            return -1;
        });
    return static_cast<DiskTypeChoice>(res);
}

// ---------------------------------------------------------------------------
// Format Option Selection Dialog (GPT+NTFS vs Raw vs Cancel)
// ---------------------------------------------------------------------------
FormatChoice promptFormatChoice() {
    int res = runScrollableChoiceModal(
        L" Select Disk Format ", 64, Color::WHITE,
        L"[1] Ready to Use (GPT+NTFS)   |   [2] Unformatted   |   [Esc] Cancel",
        L"[1] GPT+NTFS  [2] Unformatted  [Esc]",
        L"[1]GPT [2]Raw [Esc]",
        [&](int wrapW) {
            std::vector<StyledModalLine> lines;
            appendWrappedStyledEntry(lines, L"", L"Choose how to initialize the new virtual disk:", wrapW, Color::BRIGHT_WHITE);
            lines.push_back({ L"", Color::BRIGHT_WHITE });
            appendWrappedStyledEntry(lines, L"  [1] ", L"Ready to Use — GPT + NTFS (Recommended) - Automatically formats the virtual disk so you can save files or install Windows right away.", wrapW, Color::GREEN);
            lines.push_back({ L"", Color::BRIGHT_WHITE });
            appendWrappedStyledEntry(lines, L"  [2] ", L"Blank Unformatted Disk (Advanced) - Leaves the virtual disk empty without partitions for manual setup later.", wrapW, Color::YELLOW);
            return lines;
        },
        [](const KeyEvent& ke) -> int {
            if (ke.key == Key::ESCAPE || ke.key == Key::CHAR_Q) return static_cast<int>(FormatChoice::CANCEL);
            if (ke.key == Key::ENTER || ke.ch == L'1' || ke.ch == L'g' || ke.ch == L'G') return static_cast<int>(FormatChoice::GPT_NTFS);
            if (ke.ch == L'2' || ke.key == Key::CHAR_R) return static_cast<int>(FormatChoice::RAW);
            return -1;
        });
    return static_cast<FormatChoice>(res);
}

// ---------------------------------------------------------------------------
// Interactive Raw-Mode Input (Arrow Navigation, In-line Editing, Row Clearing & Horizontal Scrolling)
// ---------------------------------------------------------------------------
static std::wstring readClipboardSingleLineText() {
    bool opened = false;
    for (int i = 0; i < 5; ++i) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(10);
    }
    if (!opened) return L"";
    struct ClipCloser {
        ~ClipCloser() { CloseClipboard(); }
    } clipCloser;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (!hData) return L"";
    const wchar_t* raw = static_cast<const wchar_t*>(GlobalLock(hData));
    if (!raw) return L"";
    struct MemUnlocker {
        HANDLE h;
        ~MemUnlocker() { GlobalUnlock(h); }
    } memUnlocker{ hData };
    SIZE_T bytes = GlobalSize(hData);
    if (bytes < sizeof(wchar_t)) return L"";
    size_t maxChars = bytes / sizeof(wchar_t);
    size_t len = wcsnlen(raw, maxChars);
    while (len > 0 && (raw[len - 1] == L'\r' || raw[len - 1] == L'\n')) {
        --len;
    }
    std::wstring joined;
    joined.reserve(len);
    bool prevSep = false;
    for (size_t i = 0; i < len; ++i) {
        if (raw[i] == L'\r' || raw[i] == L'\n') {
            if (!prevSep && !joined.empty()) {
                joined.push_back(L' ');
                prevSep = true;
            }
        } else {
            joined.push_back(raw[i]);
            prevSep = false;
        }
    }
    return sanitizeConsoleText(joined, false);
}

std::wstring inputString(const std::wstring& prompt, int maxLen, const std::wstring& defaultValue, bool* outCancelled) {
    if (outCancelled) *outCancelled = false;
    int w = getConsoleWidth();
    int h = getConsoleHeight();

    CONSOLE_SCREEN_BUFFER_INFO csbi;
    int startRow = 0;
    int startCol = 4;
    if (GetConsoleScreenBufferInfo(g_hStdout, &csbi)) {
        startRow = csbi.dwCursorPosition.Y - csbi.srWindow.Top;
        startCol = csbi.dwCursorPosition.X - csbi.srWindow.Left;
    }
    int rawStartRow = startRow;
    int rawStartCol = startCol;
    startRow = std::clamp<int>(startRow, 0, (std::max)(0, h - 2));
    startCol = std::clamp<int>(startCol, 0, (std::max)(0, w - 3));
    if (startRow != rawStartRow || startCol != rawStartCol) {
        moveCursor(startRow, startCol);
    }

    setColor(Color::CYAN);
    int wrapW = (std::max)(1, w - startCol - 2);
    if (measureDisplayCells(prompt) <= wrapW) {
        writeConsole(prompt);
    } else {
        auto pLines = wrapText(prompt, wrapW);
        for (size_t i = 0; i < pLines.size(); ++i) {
            if (i > 0) {
                if (startRow + 1 >= h - 1) break;
                startRow++;
                moveCursor(startRow, startCol);
            }
            bool moreRemain = (i + 1 < pLines.size());
            bool nextWillFit = (startRow + 1 < h - 1);
            if (moreRemain && !nextWillFit && wrapW >= 4) {
                std::wstring clipped = clipToDisplayCells(pLines[i], wrapW - 3) + L"...";
                writeConsole(clipped);
                break;
            }
            writeConsole(pLines[i]);
            if (moreRemain && measureDisplayCells(pLines[i]) + 1 <= wrapW) {
                writeConsole(L" ");
            }
        }
    }
    resetColor();

    int promptEndCol = startCol;
    int promptRow = startRow;
    if (GetConsoleScreenBufferInfo(g_hStdout, &csbi)) {
        promptEndCol = csbi.dwCursorPosition.X - csbi.srWindow.Left;
        promptRow = csbi.dwCursorPosition.Y - csbi.srWindow.Top;
    }
    promptRow = std::clamp<int>(promptRow, 0, (std::max)(0, h - 2));

    // If prompt left too little space on this row and there is room below, move input to next line
    if (w - promptEndCol - 2 < 12 && promptRow + 1 < h - 1) {
        promptRow++;
        promptEndCol = startCol;
        moveCursor(promptRow, promptEndCol);
    }
    promptEndCol = std::clamp<int>(promptEndCol, 0, (std::max)(0, w - 3));

    // Usable display width on this row without wrapping past right edge
    int availableWidth = (std::max)(1, w - promptEndCol - 2);

    setCursorVisible(true);

    std::wstring input;
    int cursorIdx = 0;
    int viewOffset = 0;

    const int safeMax = (std::max)(0, maxLen);
    auto insertBoundedText = [&](const std::wstring& src) -> bool {
        bool changed = false;
        for (size_t ci = 0; ci < src.size();) {
            bool pair = (ci + 1 < src.size()) &&
                        IS_HIGH_SURROGATE(src[ci]) &&
                        IS_LOW_SURROGATE(src[ci + 1]);
            int cpLen = pair ? 2 : 1;
            if (static_cast<int>(input.size()) + cpLen > safeMax) break;
            if (pair) {
                const wchar_t pairBuf[2] = { src[ci], src[ci + 1] };
                input.insert(static_cast<size_t>(cursorIdx), pairBuf, 2);
            } else {
                input.insert(static_cast<size_t>(cursorIdx), 1, src[ci]);
            }
            cursorIdx += cpLen;
            ci += static_cast<size_t>(cpLen);
            changed = true;
        }
        return changed;
    };
    insertBoundedText(sanitizeConsoleText(defaultValue, false));

    auto isSurrogatePairAt = [&](int idx) -> bool {
        return idx >= 0 && idx + 1 < static_cast<int>(input.size()) &&
               IS_HIGH_SURROGATE(input[static_cast<size_t>(idx)]) &&
               IS_LOW_SURROGATE(input[static_cast<size_t>(idx + 1)]);
    };
    auto stepLeftIdx = [&](int idx) -> int {
        if (idx <= 0) return 0;
        if (idx >= 2 && IS_LOW_SURROGATE(input[static_cast<size_t>(idx - 1)]) &&
            IS_HIGH_SURROGATE(input[static_cast<size_t>(idx - 2)])) {
            return idx - 2;
        }
        return idx - 1;
    };
    auto stepRightIdx = [&](int idx) -> int {
        int len = static_cast<int>(input.size());
        if (idx >= len) return len;
        return idx + (isSurrogatePairAt(idx) ? 2 : 1);
    };
    auto cpCellsAt = [&](int idx) -> int {
        if (isSurrogatePairAt(idx)) {
            return surrogatePairDisplayCells(input[static_cast<size_t>(idx)],
                                             input[static_cast<size_t>(idx + 1)]);
        }
        return wcharDisplayCells(input[static_cast<size_t>(idx)]);
    };
    auto measureCells = [&](int fromIdx, int toIdx) -> int {
        int cols = 0;
        for (int p = fromIdx; p < toIdx && p < static_cast<int>(input.size()); p = stepRightIdx(p)) {
            cols += cpCellsAt(p);
        }
        return cols;
    };

    auto updateViewOffset = [&]() {
        if (viewOffset < 0) viewOffset = 0;
        if (viewOffset > static_cast<int>(input.size())) viewOffset = static_cast<int>(input.size());
        if (viewOffset > 0 && viewOffset < static_cast<int>(input.size()) &&
            IS_LOW_SURROGATE(input[static_cast<size_t>(viewOffset)]) &&
            IS_HIGH_SURROGATE(input[static_cast<size_t>(viewOffset - 1)])) {
            viewOffset = stepLeftIdx(viewOffset);
        }
        if (cursorIdx < viewOffset) {
            viewOffset = cursorIdx;
        } else {
            while (viewOffset < cursorIdx && measureCells(viewOffset, cursorIdx) >= availableWidth) {
                viewOffset = stepRightIdx(viewOffset);
            }
        }
        while (viewOffset > 0) {
            int prevOff = stepLeftIdx(viewOffset);
            if (measureCells(prevOff, static_cast<int>(input.size())) <= availableWidth) {
                viewOffset = prevOff;
            } else {
                break;
            }
        }
    };

    auto redrawInput = [&]() {
        updateViewOffset();
        moveCursor(promptRow, promptEndCol);
        setColor(Color::BRIGHT_WHITE);
        int sliceEnd = viewOffset;
        int usedCols = 0;
        while (sliceEnd < static_cast<int>(input.size())) {
            int cw = cpCellsAt(sliceEnd);
            if (usedCols + cw > availableWidth) break;
            usedCols += cw;
            sliceEnd = stepRightIdx(sliceEnd);
        }
        std::wstring visiblePart = input.substr(static_cast<size_t>(viewOffset),
                                                static_cast<size_t>(sliceEnd - viewOffset));
        writeConsole(visiblePart);
        resetColor();

        int remaining = availableWidth - usedCols;
        if (remaining > 0) {
            writeConsole(std::wstring(static_cast<size_t>(remaining), L' '));
        }
        moveCursor(promptRow, promptEndCol + measureCells(viewOffset, cursorIdx));
    };

    redrawInput();

    struct InputPasteGuard {
        DWORD savedMode = 0;
        bool restoreMode = false;
        InputPasteGuard() {
            g_lastMouseButtons.store(0, std::memory_order_release);
            g_allowMousePaste.store(true, std::memory_order_release);
            if (g_hStdin != INVALID_HANDLE_VALUE && !g_isWindowsTerminal &&
                GetConsoleMode(g_hStdin, &savedMode)) {
                DWORD mouseMode = ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_MOUSE_INPUT;
                if (SetConsoleMode(g_hStdin, mouseMode)) {
                    restoreMode = true;
                }
            }
        }
        ~InputPasteGuard() {
            g_allowMousePaste.store(false, std::memory_order_release);
            if (restoreMode && g_hStdin != INVALID_HANDLE_VALUE) {
                if (!SetConsoleMode(g_hStdin, savedMode | ENABLE_EXTENDED_FLAGS)) {
                    SetConsoleMode(g_hStdin, savedMode);
                }
            }
        }
    } inputPasteGuard;

    wchar_t pendingHighSurrogate = 0;

    for (;;) {
        KeyEvent ke = readKey();
        if (ke.key == Key::ENTER) {
            pendingHighSurrogate = 0;
            if (outCancelled) *outCancelled = false;
            break;
        }
        if (ke.key == Key::ESCAPE) {
            pendingHighSurrogate = 0;
            if (outCancelled) *outCancelled = true;
            input.clear();
            break;
        }
        if (ke.key == Key::PASTE) {
            pendingHighSurrogate = 0;
            if (insertBoundedText(readClipboardSingleLineText())) redrawInput();
            continue;
        }
        // Console resize event from readKey() returns { Key::OTHER, 0 }
        if (ke.key == Key::OTHER && ke.ch == 0) {
            pendingHighSurrogate = 0;
            w = getConsoleWidth();
            h = getConsoleHeight();
            promptRow = std::clamp<int>(promptRow, 0, (std::max)(0, h - 2));
            promptEndCol = std::clamp<int>(promptEndCol, 0, (std::max)(0, w - 3));
            availableWidth = (std::max)(1, w - promptEndCol - 2);
            redrawInput();
            continue;
        }
        if (ke.key == Key::LEFT) {
            pendingHighSurrogate = 0;
            if (cursorIdx > 0) {
                cursorIdx = stepLeftIdx(cursorIdx);
                redrawInput();
            }
            continue;
        }
        if (ke.key == Key::RIGHT) {
            pendingHighSurrogate = 0;
            if (cursorIdx < static_cast<int>(input.size())) {
                cursorIdx = stepRightIdx(cursorIdx);
                redrawInput();
            }
            continue;
        }
        if (ke.key == Key::HOME) {
            pendingHighSurrogate = 0;
            cursorIdx = 0;
            redrawInput();
            continue;
        }
        if (ke.key == Key::END) {
            pendingHighSurrogate = 0;
            cursorIdx = static_cast<int>(input.size());
            redrawInput();
            continue;
        }
        if (ke.key == Key::BACKSPACE) {
            pendingHighSurrogate = 0;
            if (cursorIdx > 0) {
                int delStart = stepLeftIdx(cursorIdx);
                input.erase(static_cast<size_t>(delStart), static_cast<size_t>(cursorIdx - delStart));
                cursorIdx = delStart;
                redrawInput();
            }
            continue;
        }
        if (ke.key == Key::DELETE_KEY) {
            pendingHighSurrogate = 0;
            if (cursorIdx < static_cast<int>(input.size())) {
                int delEnd = stepRightIdx(cursorIdx);
                input.erase(static_cast<size_t>(cursorIdx), static_cast<size_t>(delEnd - cursorIdx));
                redrawInput();
            }
            continue;
        }

        // Printable Unicode character (reject DEL 0x7F and C1 control range 0x80..0x9F)
        bool isPrintable = (ke.ch >= 32 && ke.ch != 0x7F && !(ke.ch >= 0x80 && ke.ch <= 0x9F));
        if (!isPrintable) {
            pendingHighSurrogate = 0;
            continue;
        }

        if (IS_HIGH_SURROGATE(ke.ch)) {
            pendingHighSurrogate = ke.ch;
            continue;
        }

        if (IS_LOW_SURROGATE(ke.ch)) {
            if (pendingHighSurrogate != 0) {
                if (static_cast<int>(input.size()) + 2 <= safeMax) {
                    const wchar_t pair[2] = { pendingHighSurrogate, ke.ch };
                    input.insert(static_cast<size_t>(cursorIdx), pair, 2);
                    cursorIdx += 2;
                    redrawInput();
                }
                pendingHighSurrogate = 0;
            }
            continue; // Ignore orphan low surrogate
        }

        pendingHighSurrogate = 0;
        if (static_cast<int>(input.size()) < safeMax) {
            input.insert(static_cast<size_t>(cursorIdx), 1, ke.ch);
            cursorIdx++;
            redrawInput();
        }
    }

    setCursorVisible(false);
    return input;
}

int getConsoleWidth() {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return 80;
    return (std::max)(12, static_cast<int>(csbi.srWindow.Right - csbi.srWindow.Left + 1));
}

int getConsoleHeight() {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hStdout, &csbi)) return 25;
    return (std::max)(8, static_cast<int>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1));
}

} // namespace ui
