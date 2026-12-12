#pragma once
// ============================================================================
// console.hpp — Terminal UI primitives, layout frames, modals, and text helpers
// Part of vhdbootmgr / ui
// ============================================================================

#include <string>
#include <vector>
#include <windows.h>
#include <cstdint>

namespace ui {

enum class Color { 
    DEFAULT, BLACK, RED, GREEN, YELLOW, BLUE, CYAN, MAGENTA, WHITE, BRIGHT_WHITE 
};

// Console lifecycle & font scaling
void initConsole();
void restoreConsole();
bool isInteractiveConsole() noexcept;
bool isAmbiguousWidthTwo() noexcept;
bool setConsoleFontSize(int heightPx);
bool adjustConsoleFontSize(int deltaPx, bool clearFullScreen = true);

// Screen and cursor manipulation
void clearScreen();
void clearLine(int row);
void clearArea(int startRow, int endRow);
void moveCursor(int row, int col);
int  getCursorRow(int fallbackRow = 0);
void setCursorVisible(bool visible);
void setColor(Color fg, Color bg = Color::DEFAULT);
void resetColor();
void writeConsole(const std::wstring& text);
void writePadded(const std::wstring& text, int width, Color fg = Color::DEFAULT, Color bg = Color::DEFAULT);

// Layout and UI frames
void drawBox(int row, int col, int width, int height, const std::wstring& title = L"", Color borderColor = Color::CYAN);
void drawHeader(const std::wstring& appTitle, const std::wstring& envBadge,
                const std::wstring& bcdTarget, int width);
void drawSubHeader(const std::wstring& subTitle, int width);
void drawStatusBar(const std::wstring& msg, int row, int width);
void drawFooterTiers(int row, int width, const std::vector<std::wstring>& tiers);
void drawTargetContextBanner(int row, const std::wstring& targetContext, int width);
// Clears screen body (or full screen) and renders the standard vhdbootmgr v1.0 header, subheader,
// optional persistent target context banner (row 4), and optional status bar.
void drawScreenFrame(const std::wstring& envBadge,
                     const std::wstring& bcdTarget,
                     const std::wstring& subTitle,
                     const std::wstring& statusText = L"",
                     bool clearFull = true,
                     const std::wstring& targetContext = L"");

// Interactive menu
struct MenuItem {
    std::wstring label;
    std::wstring badge;
    Color badgeColor = Color::DEFAULT;
};

int drawMenu(const std::vector<MenuItem>& items, int selected, int startRow, int startCol, int maxRows = -1, bool showNumbers = false);
void drawProgressBar(int row, int col, int width, double progress, const std::wstring& label = L"");
void renderProgressStatus(int progRow, int statusRow, const std::wstring& barTitle, double pct, const std::wstring& statusText);

// Keyboard handling
enum class Key {
    UP, DOWN, LEFT, RIGHT, ENTER, ESCAPE, BACKSPACE, DELETE_KEY,
    HOME, END, PAGE_UP, PAGE_DOWN,
    F5, PASTE, ZOOM_IN, ZOOM_OUT, CHAR_H, CHAR_Q, CHAR_R, CHAR_J, CHAR_K, CHAR_Y, CHAR_N, OTHER
};

struct KeyEvent {
    Key key = Key::OTHER;
    wchar_t ch = 0;
};

KeyEvent readKey();

// Screen buffer saving / restoration for flicker-free modal popups
struct SavedRect {
    int row = 0;
    int col = 0;
    int width = 0;
    int height = 0;
    std::vector<CHAR_INFO> buffer;
    bool valid = false;
};

SavedRect saveConsoleArea(int row, int col, int width, int height);
void restoreConsoleArea(const SavedRect& saved);

// Modal dialogs and inputs
enum class AccessMode {
    CANCEL = 0,
    READ_ONLY = 1,
    READ_WRITE = 2
};

enum class DiskTypeChoice {
    CANCEL = 0,
    DYNAMIC = 1,
    FIXED = 2
};

enum class FormatChoice {
    CANCEL = 0,
    GPT_NTFS = 1,
    RAW = 2
};

struct HelpEntry {
    std::wstring keyAction;
    std::wstring description;
    std::wstring sideEffect;
    Color accent = Color::CYAN;
    Color sideEffectColor = Color::DEFAULT;
};

struct MenuPickerItem {
    MenuItem item;
    std::wstring infoTitle;
    std::wstring infoDesc;
    std::wstring infoSideEffect;
    Color infoSideEffectColor = Color::CYAN;
};

struct MenuPickerConfig {
    std::wstring envBadge;
    std::wstring bcdTarget;
    std::wstring subTitle;
    std::wstring targetContext;
    std::vector<MenuPickerItem> items;
    std::vector<std::wstring> footerTiers;
    std::wstring helpTitle;
    std::vector<HelpEntry> helpEntries;
    int initialSelected = 0;
    int maxRowsWithPanelOffset = 13;
    int maxRowsWithoutPanelOffset = 7;
    int fixedMaxRowsNoPanel = 0;
    int panelMinHeight = 19;
};

// Interactive numbered/arrow list picker supporting resize, font-scaling, optional details panel, and [H] Help.
// Returns 0-based selected index, or -1 if cancelled ([Esc] / [Q]).
int runMenuPicker(const MenuPickerConfig& cfg);

std::vector<std::wstring> wrapText(const std::wstring& text, int maxWidth);
int drawWrappedText(int startRow, int col, int maxWidth, int maxRows,
                    const std::wstring& text, Color fg = Color::WHITE,
                    int hangingIndent = 0);
void drawActionInfoPanel(int startRow, int width, int maxRows,
                         const std::wstring& actionTitle,
                         const std::wstring& description,
                         const std::wstring& sideEffect,
                         Color sideEffectCol = Color::YELLOW);
void showHelpModal(const std::wstring& title, const std::vector<HelpEntry>& entries);
bool handleFontResizeKey(const KeyEvent& ev, bool clearFullScreen = true);

bool confirmAction(const std::wstring& prompt,
                   const std::wstring& yesLabel = L"Yes",
                   const std::wstring& noLabel = L"No");
void showModalMessage(const std::wstring& title, const std::wstring& msg, Color col = Color::DEFAULT);
AccessMode promptAccessMode(const std::wstring& vhdPath, bool isParent = false, int childCount = 0, bool isStandardDrive = false);
DiskTypeChoice promptDiskTypeChoice(uint64_t gb);
FormatChoice promptFormatChoice();
std::wstring inputString(const std::wstring& prompt, int maxLen = 260, const std::wstring& defaultValue = L"", bool* outCancelled = nullptr);

int getConsoleWidth();
int getConsoleHeight();

// Unicode / terminal-column text utilities
int measureDisplayCells(const std::wstring& text) noexcept;
std::wstring sanitizeConsoleText(const std::wstring& text, bool expandTabs = true);
std::wstring clipToDisplayCells(const std::wstring& text, int maxCols, int* outUsedCols = nullptr);

} // namespace ui
