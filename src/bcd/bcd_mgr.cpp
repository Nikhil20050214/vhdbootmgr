#include "bcd/bcd_mgr.hpp"
#include "disk/disk_mgr.hpp"
#include "core/guards.hpp"
#include "core/logger.hpp"
#include "core/proc.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <algorithm>
#include <regex>
#include <chrono>
#include <ctime>
#include <cwctype>
#include <cwchar>
#include <initializer_list>

namespace bcd {

namespace {

constexpr const wchar_t* kBootMgrUuid   = L"{9dea862c-5cdd-4e70-acc1-f32b344d4795}";
constexpr const wchar_t* kFwBootMgrUuid = L"{a5a30fa2-3d06-4e9f-b5f4-a01df9d1fcba}";

std::wstring extractStrictUuid(const std::wstring& output) {
    std::wregex guidRegex(L"\\{[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\}");
    std::wsmatch match;
    if (std::regex_search(output, match, guidRegex)) {
        return match[0].str();
    }
    return L"";
}

bool isBootMgrAlias(const std::wstring& id) {
    return _wcsicmp(id.c_str(), L"{bootmgr}") == 0 ||
           _wcsicmp(id.c_str(), kBootMgrUuid) == 0;
}

bool isNonOsBootTarget(const std::wstring& id) {
    static const wchar_t* const kContainers[] = {
        L"{bootmgr}", kBootMgrUuid,
        L"{fwbootmgr}", kFwBootMgrUuid,
        L"{memdiag}", L"{bootloadersettings}", L"{globalsettings}",
        L"{dbgsettings}", L"{emssettings}", L"{badmemory}",
        L"{ramdiskoptions}", L"{hypervisorsettings}", L"{resumeloadersettings}"
    };
    for (const wchar_t* known : kContainers) {
        if (_wcsicmp(id.c_str(), known) == 0) return true;
    }
    return false;
}

bool isDashedSeparator(const std::wstring& trimmed) {
    if (trimmed.size() < 3) return false;
    for (wchar_t c : trimmed) {
        if (c != L'-') return false;
    }
    return true;
}

bool isDirectoryWritable(const std::wstring& dirPath) {
    std::wstring probe = dirPath + L"\\.vhdbootmgr_write_test_" + std::to_wstring(GetCurrentProcessId());
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

std::wstring getBackupsDirectory() {
    std::wstring exeDir = core::getExecutableDirectory();
    auto sysInfo = core::detectEnvironment();
    bool isXDrive = !exeDir.empty() && core::isWinPeRamdiskPath(exeDir);
    std::wstring cleanExe = core::stripTrailingSlashes(exeDir);
    std::wstring candidateDir = cleanExe + L"\\backups";
    bool exeBackupWritable = false;

    if (!cleanExe.empty() && !(sysInfo.isWinPE && isXDrive)) {
        DWORD prevErr = 0;
        BOOL existedBefore = (GetFileAttributesW(candidateDir.c_str()) != INVALID_FILE_ATTRIBUTES);
        if (CreateDirectoryW(candidateDir.c_str(), nullptr) || (prevErr = GetLastError()) == ERROR_ALREADY_EXISTS) {
            exeBackupWritable = isDirectoryWritable(candidateDir);
            if (!exeBackupWritable && !existedBefore) {
                RemoveDirectoryW(candidateDir.c_str());
            }
        }
        (void)prevErr;
    }

    std::wstring tempPath = core::getTempDirectory();
    std::wstring backupDir = BcdManager::selectBackupsDirectory(exeDir, tempPath, sysInfo.isWinPE, exeBackupWritable);
    if (sysInfo.isWinPE && !exeBackupWritable && core::isWinPeRamdiskPath(backupDir)) {
        std::vector<uint32_t> excludedDisks;
        for (const auto& d : disk::enumerateDisks()) {
            if (d.isWinPeBootMedia || d.isSystemOrBoot) {
                excludedDisks.push_back(d.diskNumber);
            }
        }
        std::wstring offRamDir = core::selectSafeStagingDirectory(
            L"vhdbootmgr_backups", 2ULL * 1024 * 1024, 0, excludedDisks, {}, false);
        if (!offRamDir.empty()) {
            backupDir = offRamDir;
        }
    }
    if (!exeBackupWritable) {
        CreateDirectoryW(backupDir.c_str(), nullptr);
    }
    return backupDir;
}

bool hasTimestampedBackupStem(const std::wstring& fileName) {
    // Expected prefix: bcd_YYYYMMDD_HHMMSS
    if (fileName.size() < 19 || !core::startsWithIgnoreCase(fileName, L"bcd_") || fileName[12] != L'_') {
        return false;
    }
    for (size_t i = 4; i < 12; ++i) {
        if (!iswdigit(fileName[i])) return false;
    }
    for (size_t i = 13; i < 19; ++i) {
        if (!iswdigit(fileName[i])) return false;
    }
    return true;
}

bool isAutoBackupFilename(const std::wstring& fileName) {
    return hasTimestampedBackupStem(fileName) && core::hasExtensionIgnoreCase(fileName, L".bcd.bak");
}

uint64_t parseAutoBackupSeq(const std::wstring& fileName) {
    // Expected: bcd_YYYYMMDD_HHMMSS[_NN...].bcd.bak (19-char stamp + Optional '_'+digits + 8-char .bcd.bak)
    if (fileName.size() <= 27 || fileName[19] != L'_') {
        return 0;
    }
    uint64_t seq = 0;
    std::wstring digits = fileName.substr(20, fileName.size() - 28);
    return core::parseBoundedUint64(digits, 0, 9999999, seq) ? seq : 0;
}

// Total strict-weak-ordering comparator for both listBackups() (*.bak) and pruneBackupsInDir() (*.bcd.bak)
bool compareAutoBackupNewestFirst(const std::wstring& a, const std::wstring& b) {
    std::wstring lowerA = core::toLower(a);
    std::wstring lowerB = core::toLower(b);
    std::wstring keyA = hasTimestampedBackupStem(a) ? lowerA.substr(0, 19) : lowerA;
    std::wstring keyB = hasTimestampedBackupStem(b) ? lowerB.substr(0, 19) : lowerB;
    if (keyA != keyB) {
        return keyA > keyB;
    }
    bool autoA = isAutoBackupFilename(a);
    bool autoB = isAutoBackupFilename(b);
    if (autoA != autoB) {
        return autoA; // Auto .bcd.bak consistently sorts ahead of manual .bak sharing the same stamp
    }
    if (autoA) {
        uint64_t seqA = parseAutoBackupSeq(a);
        uint64_t seqB = parseAutoBackupSeq(b);
        if (seqA != seqB) {
            return seqA > seqB;
        }
    }
    return lowerA > lowerB;
}

std::wstring formatBackupTimestampLabel(const std::wstring& fileName) {
    // Expected: bcd_YYYYMMDD_HHMMSS[_NN].bcd.bak
    if (hasTimestampedBackupStem(fileName)) {
        return fileName.substr(4, 4) + L"-" + fileName.substr(8, 2) + L"-" + fileName.substr(10, 2) +
               L" " + fileName.substr(13, 2) + L":" + fileName.substr(15, 2) + L":" + fileName.substr(17, 2);
    }
    return fileName;
}

size_t findBcdColumnSplit(const std::wstring& s) {
    // Match >=23-char localized multi-word keys BEFORE scanning for double spaces,
    // because bcdedit separates long keys from values with only a single space and
    // the value itself (e.g. a VHD path or description) may contain double spaces.
    // Match longest-first so "ordre d'affichage des outils" never matches its shorter prefix "ordre d'affichage".
    static const wchar_t* const kLongMultiWordKeys[] = {
        L"p\x00E9riph\x00E9rique du syst\x00E8me d'exploitation",
        L"za\x0159\x00EDzen\x00ED opera\x010Dn\x00EDho syst\x00E9mu",
        L"urz\x0105" L"dzenie systemu operacyjnego",
        L"po\x0159" L"ad\x00ED zobrazen\x00ED n\x00E1stroj\x016F",
        L"volgorde weergave hulpprogramma's",
        L"\x041F\x043E\x0440\x044F\x0434\x043E\x043A \x043E\x0442\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x044F \x0438\x043D\x0441\x0442\x0440\x0443\x043C\x0435\x043D\x0442\x043E\x0432",
        L"orden de visualizaci\x00F3n de herramientas",
        L"ordine di visualizzazione strumenti",
        L"kolejno\x015B\x0107 wy\x015Bwietlania narz\x0119" L"dzi",
        L"ordem de exibi\x00E7\x00E3o de ferramentas",
        L"ordre d'affichage des outils",
        L"Anzeigereihenfolge der Extras",
        L"i\x015Fletim sistemi ayg\x0131t\x0131",
        L"ara\x00E7 g\x00F6r\x00FCnt\x00FCleme s\x0131ras\x0131",
        L"sequ\x00EAncia de inicializa\x00E7\x00E3o",
        L"Anzeige des Startmen\x00FCs",
        L"s\u00E9quence de d\u00E9marrage",
        L"s\u00E9quence de r\u00E9cup\u00E9ration",
        L"secuencia de arranque",
        L"secuencia de recuperaci\u00F3n",
        L"sequ\u00EAncia de recupera\u00E7\u00E3o",
        L"sequenza di avvio",
        L"sequenza di ripristino",
        L"sekwencja rozruchu",
        L"sekwencja odzyskiwania",
        L"\u041F\u043E\u0441\u043B\u0435\u0434\u043E\u0432\u0430\u0442\u0435\u043B\u044C\u043D\u043E\u0441\u0442\u044C \u0432\u043E\u0441\u0441\u0442\u0430\u043D\u043E\u0432\u043B\u0435\u043D\u0438\u044F",
        L"\u041F\u043E\u0441\u043B\u0435\u0434\u043E\u0432\u0430\u0442\u0435\u043B\u044C\u043D\u043E\u0441\u0442\u044C \u0437\u0430\u0433\u0440\u0443\x0437\u043A\u0438",
        L"\u041E\u0431\u044A\u0435\u043A\u0442 \u0432\u043E\u0437\u043E\u0431\u043D\u043E\u0432\u043B\u0435\u043D\u0438\u044F",
        L"objeto de reanudaci\u00F3n",
        L"objet de reprise",
        L"objeto de retomada",
        L"oggetto di ripresa",
        L"obiekt wznawiania",
        L"\x0423\x0441\x0442\x0440\x043E\x0439\x0441\x0442\x0432\x043E \x041E\x0421",
        L"\x041F\x043E\x0440\x044F\x0434\x043E\x043A \x043E\x0442\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x044F",
        L"g\x00F6r\x00FCnt\x00FCleme s\x0131ras\x0131",
        L"po\x0159" L"ad\x00ED zobrazen\x00ED",
        L"orden de visualizaci\x00F3n",
        L"ordine di visualizzazione",
        L"kolejno\x015B\x0107 wy\x015Bwietlania",
        L"ordre d'affichage",
        L"ordem de exibi\x00E7\x00E3o",
        L"dispositivo de SO",
        L"dispositivo do SO",
        L"dispositivo OS",
        L"za\x0159\x00EDzen\x00ED OS",
        L"d\x00E9lai d'attente",
        L"tiempo de espera",
        L"\x010D" L"asov\x00FD limit",
        L"zaman a\x015F\x0131m\x0131",
        L"tempo limite",
        L"limit czasu",
        L"par d\x00E9" L"faut",
        L"chemin d'acc\x00E8s",
        L"OS \x30C7\x30D0\x30A4\x30B9",
        L"OS \x8BBE\x5907",
        L"OS \x88DD\x7F6E",
        L"OS \xC7A5\xCE58",
        L"\x041F\x043E \x0443\x043C\x043E\x043B\x0447\x0430\x043D\x0438\x044E",
        L"\xB3C4\xAD6C \xD45C\xC2DC \xC21C\xC11C",
        L"\xB2E4\xC2DC \xC2DC\xC791 \xAC1C\xCCB4",
        L"\xBD80\xD305 \xC2DC\xD000\xC2A4",
        L"\xBCF5\xAD6C \xC2DC\xD000\xC2A4",
        L"s\x00FC" L"rd\x00FCrme nesnesi",
        L"\x00F6ny\x00FCkleme s\x0131ras\x0131",
        L"kurtarma s\x0131ras\x0131",
        L"objekt obnoven\x00ED",
        L"po\x0159" L"ad\x00ED spu\x0161t\x011Bn\x00ED",
        L"sekvence spu\x0161t\x011Bn\x00ED",
        L"sekvence obnoven\x00ED",
        L"\xD45C\xC2DC \xC21C\xC11C",
        L"\xC81C\xD55C \xC2DC\xAC04"
    };
    size_t bestLen = 0;
    for (const wchar_t* kw : kLongMultiWordKeys) {
        size_t kwLen = std::wcslen(kw);
        if (kwLen > bestLen && s.size() > kwLen && _wcsnicmp(s.c_str(), kw, kwLen) == 0 &&
            (s[kwLen] == L' ' || s[kwLen] == L'\t')) {
            bestLen = kwLen;
        }
    }
    if (bestLen > 0) return bestLen;
    for (size_t k = 0; k < s.size(); ++k) {
        if (s[k] == L'\t') return k;
        if (s[k] == L' ' && k + 1 < s.size() && (s[k + 1] == L' ' || s[k + 1] == L'\t')) return k;
    }
    return s.find_first_of(L" \t");
}

bool matchBcdKey(const std::wstring& key, std::initializer_list<const wchar_t*> aliases) {
    for (const wchar_t* a : aliases) {
        if (_wcsicmp(key.c_str(), a) == 0) return true;
    }
    return false;
}

using core::extractProcessDetail;

bool isSameExistingPath(const std::wstring& pathA, const std::wstring& pathB) {
    if (pathA.empty() || pathB.empty()) return false;
    std::wstring cA = core::canonicalizeExistingPathLower(pathA);
    std::wstring cB = core::canonicalizeExistingPathLower(pathB);
    return !cA.empty() && !cB.empty() && cA == cB;
}

bool validateMutableEntryId(const std::wstring& id, std::wstring& outCleanId) {
    outCleanId = core::trim(id);
    return BcdManager::isValidIdentifier(outCleanId) && !isNonOsBootTarget(outCleanId);
}

bool isBcdDeviceKey(const std::wstring& k) {
    return matchBcdKey(k, { L"device", L"Ger\x00E4t", L"p\x00E9riph\x00E9rique", L"dispositivo",
                            L"apparaat", L"za\x0159\x00EDzen\x00ED", L"ayg\x0131t",
                            L"urz\x0105" L"dzenie", L"\x0423\x0441\x0442\x0440\x043E\x0439\x0441\x0442\x0432\x043E",
                            L"\x30C7\x30D0\x30A4\x30B9", L"\x8BBE\x5907", L"\x88DD\x7F6E", L"\xC7A5\xCE58" });
}

bool isBcdOsDeviceKey(const std::wstring& k) {
    return matchBcdKey(k, { L"osdevice", L"OS-Ger\x00E4t", L"Betriebssystemger\x00E4t",
                            L"p\x00E9riph\x00E9rique du syst\x00E8me d'exploitation",
                            L"dispositivo de SO", L"dispositivo do SO", L"dispositivo OS",
                            L"OS-apparaat", L"besturingssysteemapparaat",
                            L"za\x0159\x00EDzen\x00ED opera\x010Dn\x00EDho syst\x00E9mu", L"za\x0159\x00EDzen\x00ED OS",
                            L"i\x015Fletim sistemi ayg\x0131t\x0131",
                            L"urz\x0105" L"dzenie systemu operacyjnego",
                            L"\x0423\x0441\x0442\x0440\x043E\x0439\x0441\x0442\x0432\x043E \x041E\x0421",
                            L"OS \x30C7\x30D0\x30A4\x30B9", L"OS \x8BBE\x5907", L"OS \x88DD\x7F6E", L"OS \xC7A5\xCE58" });
}

bool isIdentifierKey(const std::wstring& k) {
    return matchBcdKey(k, { L"identifier", L"Bezeichner", L"identifiant", L"identificador",
                            L"identificatore", L"identyfikator", L"id", L"identificatie",
                            L"identifik\x00E1tor", L"tan\x0131mlay\x0131c\x0131",
                            L"\x0418\x0434\x0435\x043D\x0442\x0438\x0444\x0438\x043A\x0430\x0442\x043E\x0440",
                            L"\x8B58\x5225\x5B50", L"\x8B58\x5225\x78BC", L"\x6807\x8BC6\x7B26", L"\xC2DD\xBCC4\xC790" });
}

bool isTimeoutKey(const std::wstring& k) {
    return matchBcdKey(k, { L"timeout", L"Zeitlimit", L"d\x00E9lai d'attente", L"tiempo de espera",
                            L"tempo limite", L"limit czasu", L"time-out",
                            L"\x010D" L"asov\x00FD limit", L"zaman a\x015F\x0131m\x0131",
                            L"\x0422\x0430\x0439\x043C-\x0430\x0443\x0442", L"\x30BF\x30A4\x30E0\x30A2\x30A6\x30C8",
                            L"\x8D85\x65F6", L"\x903E\x6642", L"\xC81C\xD55C \xC2DC\xAC04" });
}

bool isDefaultKey(const std::wstring& k) {
    return matchBcdKey(k, { L"default", L"Standard", L"par d\x00E9" L"faut", L"predeterminado",
                            L"padr\x00E3o", L"predefinito", L"domy\x015B" L"lny",
                            L"standaard", L"v\x00FD" L"choz\x00ED", L"varsay\x0131lan",
                            L"\x041F\x043E \x0443\x043C\x043E\x043B\x0447\x0430\x043D\x0438\x044E",
                            L"\x65E2\x5B9A", L"\x9ED8\x8BA4", L"\x9810\x8A2D", L"\xAE30\xBCF8\xAC12" });
}

bool isDisplayOrderKey(const std::wstring& k) {
    return matchBcdKey(k, { L"displayorder", L"Anzeigeordnung", L"ordre d'affichage",
                            L"orden de visualizaci\x00F3n", L"ordem de exibi\x00E7\x00E3o",
                            L"ordine di visualizzazione", L"kolejno\x015B\x0107 wy\x015Bwietlania",
                            L"weergavevolgorde", L"po\x0159" L"ad\x00ED zobrazen\x00ED",
                            L"g\x00F6r\x00FCnt\x00FCleme s\x0131ras\x0131",
                            L"\x041F\x043E\x0440\x044F\x0434\x043E\x043A \x043E\x0442\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x044F",
                            L"\x8868\x793A\x9806\x5E8F", L"\x663E\x793A\x987A\x5E8F", L"\x986F\x793A\x9806\x5E8F", L"\xD45C\xC2DC \xC21C\xC11C" });
}

bool isDescriptionKey(const std::wstring& k) {
    return matchBcdKey(k, { L"description", L"Beschreibung", L"d\x00E9signation", L"descripci\x00F3n",
                            L"descri\x00E7\x00E3o", L"descrizione", L"opis",
                            L"beschrijving", L"popis", L"a\x00E7\x0131klama",
                            L"\x041E\x043F\x0438\x0441\x0430\x043D\x0438\x0435", L"\x8AAC\x660E",
                            L"\x63CF\x8FF0", L"\xC124\xBA85" });
}

bool isPathKey(const std::wstring& k) {
    return matchBcdKey(k, { L"path", L"Pfad", L"chemin", L"chemin d'acc\x00E8s", L"ruta",
                            L"caminho", L"percorso", L"\x015B" L"cie\x017C" L"ka",
                            L"pad", L"cesta", L"yol",
                            L"\x041F\x0443\x0442\x044C", L"\x30D1\x30B9", L"\x8DEF\x5F84", L"\x8DEF\x5F91", L"\xACBD\xB85C" });
}

bool isIgnoredBootMgrKey(const std::wstring& key) {
    if (core::startsWithIgnoreCase(key, L"custom:")) return true;
    return matchBcdKey(key, {
        L"toolsdisplayorder", L"resumeobject", L"inherit", L"bootsequence",
        L"recoverysequence", L"locale", L"device", L"osdevice", L"path",
        L"description", L"systemroot", L"bootmenupolicy", L"displaybootmenu",
        L"booterrorux", L"bootstatuspolicy", L"graphicsresolution", L"highestmode",
        // Localized BOOTMGR keys that carry GUIDs/identifiers so they never leak into defaultGuid/displayOrder
        L"vererben", L"h\x00E9ritage", L"heredar", L"herdar", L"ereditare", L"dziedziczenie",
        L"\x041D\x0430\x0441\x043B\x0435\x0434\x043E\x0432\x0430\x043D\x0438\x0435",
        L"Anzeigereihenfolge der Extras", L"Anzeige des Startmen\x00FCs",
        L"ordre d'affichage des outils", L"orden de visualizaci\x00F3n de herramientas",
        L"ordem de exibi\x00E7\x00E3o de ferramentas", L"ordine di visualizzazione strumenti",
        L"kolejno\x015B\x0107 wy\x015Bwietlania narz\x0119" L"dzi",
        L"\x041F\x043E\x0440\x044F\x0434\x043E\x043A \x043E\x0442\x043E\x0431\x0440\x0430\x0436\x0435\x043D\x0438\x044F \x0438\x043D\x0441\x0442\x0440\x0443\x043C\x0435\x043D\x0442\x043E\x0432",
        L"Fortsetzungsobjekt", L"objet de reprise", L"objeto de reanudaci\x00F3n",
        L"objeto de retomada", L"oggetto di ripresa", L"obiekt wznawiania",
        L"Startsequenz", L"s\u00E9quence de d\u00E9marrage", L"secuencia de arranque",
        L"sequ\u00EAncia de inicializa\u00E7\u00E3o", L"sequenza di avvio", L"sekwencja rozruchu",
        L"Wiederherstellungssequenz", L"Wiederherstellungsfolge",
        L"s\u00E9quence de r\u00E9cup\u00E9ration", L"secuencia de recuperaci\u00F3n",
        L"sequ\u00EAncia de recupera\u00E7\u00E3o", L"sequenza di ripristino", L"sekwencja odzyskiwania",
        // Russian & CJK localized inherit/toolsdisplayorder/resumeobject/bootsequence/recoverysequence
        L"\u041E\u0431\u044A\u0435\u043A\u0442 \u0432\u043E\u0437\u043E\u0431\u043D\u043E\u0432\u043B\u0435\u043D\u0438\u044F",
        L"\u041F\u043E\u0441\u043B\u0435\u0434\u043E\u0432\u0430\u0442\u0435\u043B\u044C\u043D\u043E\u0441\u0442\u044C \u0437\u0430\u0433\u0440\u0443\u0437\u043A\u0438",
        L"\u041F\u043E\u0441\u043B\u0435\u0434\u043E\u0432\u0430\u0442\u0435\u043B\u044C\u043D\u043E\u0441\u0442\u044C \u0432\u043E\u0441\u0441\u0442\u0430\u043D\u043E\u0432\u043B\u0435\u043D\u0438\u044F",
        L"\u7D99\u627F", L"\u30C4\u30FC\u30EB\u306E\u8868\u793A\u9806\u5E8F", L"\u30C4\u30FC\u30EB\u306E\u8868\u793A\u9806",
        L"\x518D\x958B\x30AA\x30D6\x30B8\x30A7\x30AF\x30C8",
        L"\u30D6\u30FC\u30C8 \u30B7\u30FC\u30B1\u30F3\u30B9", L"\u56DE\u5FA9\u30B7\u30FC\u30B1\u30F3\u30B9",
        L"\u7EE7\u627F", L"\u7E7C\u627F",
        L"\u5DE5\u5177\u663E\u793A\u987A\u5E8F", L"\u5DE5\u5177\u986F\u793A\u9806\x5E8F",
        L"\u6062\u590D\u5BF9\u8C61", L"\u7E7C\u7E8C\u7269\u4EF6", L"\u6062\u5FA9\u7269\u4EF6",
        L"\u542F\u52A8\u987A\u5E8F", L"\u542F\u52A8\u5E8F\u5217", L"\u958B\u6A5F\u9806\u5E8F", L"\u958B\u6A5F\u5E8F\u5217",
        L"\u6062\u590D\u987A\u5E8F", L"\u6062\u590D\u5E8F\u5217", L"\u5FA9\u539F\u9806\u5E8F", L"\u5FA9\u539F\u5E8F\u5217",
        L"\uC0C1\uC18D", L"\uB3C4\uAD6C \uD45C\uC2DC \uC21C\xC11C",
        L"\uB2E4\uC2DC \uC2DC\uC791 \uAC1C\uCCB4",
        L"\uBD80\uD305 \uC2DC\uD000\uC2A4", L"\uBCF5\uAD6C \uC2DC\uD000\uC2A4",
        // Dutch, Czech, Turkish localized ignored BOOTMGR keys
        L"overnemen", L"volgorde weergave hulpprogramma's",
        L"hervattingsobject", L"opstartvolgorde", L"herstelvolgorde",
        L"zd\x011B" L"dit", L"po\x0159" L"ad\x00ED zobrazen\x00ED n\x00E1stroj\x016F",
        L"objekt obnoven\x00ED", L"po\x0159" L"ad\x00ED spu\x0161t\x011Bn\x00ED",
        L"sekvence spu\x0161t\x011Bn\x00ED", L"sekvence obnoven\x00ED",
        L"devral", L"ara\x00E7 g\x00F6r\x00FCnt\x00FCleme s\x0131ras\x0131",
        L"s\x00FC" L"rd\x00FCrme nesnesi", L"\x00F6ny\x00FCkleme s\x0131ras\x0131",
        L"kurtarma s\x0131ras\x0131"
    });
}

bool isLocalizedYesValue(const std::wstring& val) {
    return matchBcdKey(val, { L"Yes", L"true", L"on", L"1", L"Oui", L"Ja",
                              L"S\x00ED", L"Si", L"Sim", L"Tak", L"Ano", L"Evet",
                              L"Igen", L"Kyll\x00E4", L"\x0422\x0430\x043A", L"\x039D\x03B1\x03B9",
                              L"\x0414\x0430", L"\x306F\x3044", L"\x662F", L"\xC608" });
}

bool parseBcdUnsignedTimeout(const std::wstring& val, uint32_t& outTimeout) {
    std::wstring s = core::trim(val);
    if (s.empty()) return false;
    uint64_t acc = 0;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') return false;
        acc = acc * 10ULL + static_cast<uint64_t>(ch - L'0');
        if (acc > static_cast<uint64_t>(UINT32_MAX)) return false;
    }
    outTimeout = static_cast<uint32_t>(acc);
    return true;
}

void appendValidIdentifiers(const std::wstring& text,
                            std::vector<std::wstring>& out,
                            bool excludeNonOsTargets) {
    std::wstringstream dss(text);
    std::wstring guid;
    while (dss >> guid) {
        if (!BcdManager::isValidIdentifier(guid)) continue;
        if (excludeNonOsTargets && (isBootMgrAlias(guid) || isNonOsBootTarget(guid))) continue;
        out.push_back(guid);
    }
}

void populateVhdDisplayFields(BcdEntry& entry) {
    std::wstring dev = core::stripQuotesAndTrim(!entry.rawDevice.empty() ? entry.rawDevice : entry.rawOsDevice);
    if (core::startsWithIgnoreCase(dev, L"ramdisk=") ||
        core::startsWithIgnoreCase(entry.rawOsDevice, L"ramdisk=")) {
        entry.isRamdisk = true;
    }
    if (dev.size() >= 4 && _wcsnicmp(dev.c_str(), L"vhd=", 4) == 0) {
        std::wstring vhdSpec = core::stripQuotesAndTrim(dev.substr(4));
        entry.isVhd = true;
        auto bracketStart = vhdSpec.find(L'[');
        auto bracketEnd = vhdSpec.find(L']');
        if (bracketStart != std::wstring::npos && bracketEnd != std::wstring::npos && bracketEnd > bracketStart) {
            std::wstring bracketContent = vhdSpec.substr(bracketStart + 1, bracketEnd - bracketStart - 1);
            std::wstring afterBracket = core::stripQuotesAndTrim(vhdSpec.substr(bracketEnd + 1));
            std::wstring lowerBracket = core::toLower(bracketContent);
            std::wstring lowerAfter = core::toLower(afterBracket);

            entry.vhdRelativePath = afterBracket;
            if (lowerBracket == L"locate" || lowerBracket == lowerAfter) {
                entry.isLocate = true;
                entry.cleanDisplayDevice = L"[LOCATE] " + afterBracket;
            } else {
                entry.isLocate = false;
                entry.cleanDisplayDevice = L"[" + bracketContent + L"] " + afterBracket;
            }
        } else {
            entry.cleanDisplayDevice = L"vhd=" + vhdSpec;
        }
    } else if (!dev.empty()) {
        entry.cleanDisplayDevice = dev;
    } else {
        entry.cleanDisplayDevice = L"None";
    }
}

void parseBcdStream(const std::wstring& output,
                    int forcedType, // 0 = auto, 1 = BOOTMGR, 2 = OSLOADER
                    BcdBootMgr& outMgr,
                    std::vector<BcdEntry>& outEntries)
{
    std::vector<std::wstring> lines;
    {
        std::wstringstream ss(output);
        std::wstring ln;
        while (std::getline(ss, ln)) {
            if (!ln.empty() && ln.back() == L'\r') ln.pop_back();
            lines.push_back(std::move(ln));
        }
    }

    auto nextNonEmpty = [&](size_t fromIdx) -> size_t {
        for (size_t k = fromIdx + 1; k < lines.size(); ++k) {
            if (!core::trim(lines[k]).empty()) return k;
        }
        return std::wstring::npos;
    };

    enum class BlockType { NONE, BOOTMGR, OSLOADER, OTHER };
    BlockType curBlock = BlockType::NONE;
    BcdEntry curEntry;
    std::wstring pendingHeader;
    bool lastKeyWasDisplayOrder = false;
    bool seenBootMgrTimeout = false;
    bool seenBootMgrDisplayOrder = false;

    auto finishEntry = [&]() {
        bool treatAsOsLoader = false;
        if (curBlock == BlockType::OSLOADER) {
            treatAsOsLoader = !curEntry.identifier.empty();
        } else if (curBlock == BlockType::OTHER && !curEntry.identifier.empty() &&
                   !isNonOsBootTarget(curEntry.identifier)) {
            std::wstring lowerPath = core::toLower(curEntry.path);
            if (!curEntry.rawOsDevice.empty() || !curEntry.systemRoot.empty() ||
                lowerPath.find(L"winload") != std::wstring::npos) {
                treatAsOsLoader = true;
            }
        }

        if (treatAsOsLoader) {
            populateVhdDisplayFields(curEntry);
            outEntries.push_back(curEntry);
        }
        curEntry = BcdEntry();
        curBlock = BlockType::NONE;
        lastKeyWasDisplayOrder = false;
        seenBootMgrTimeout = false;
        seenBootMgrDisplayOrder = false;
    };

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::wstring& line = lines[i];
        std::wstring trimmed = core::trim(line);
        if (trimmed.empty()) continue;

        if (isDashedSeparator(trimmed)) {
            finishEntry();
            if (forcedType == 1) {
                curBlock = BlockType::BOOTMGR;
            } else if (forcedType == 2) {
                curBlock = BlockType::OSLOADER;
            } else if (_wcsicmp(pendingHeader.c_str(), L"Windows Boot Manager") == 0) {
                curBlock = BlockType::BOOTMGR;
            } else if (_wcsicmp(pendingHeader.c_str(), L"Windows Boot Loader") == 0) {
                curBlock = BlockType::OSLOADER;
            } else {
                curBlock = BlockType::OTHER;
            }
            pendingHeader.clear();
            continue;
        }

        bool isIndented = (line[0] == L' ' || line[0] == L'\t');

        // Any non-indented line immediately preceding a dashed separator is unambiguously a block header
        if (!isIndented) {
            size_t nextIdx = nextNonEmpty(i);
            if (nextIdx != std::wstring::npos && isDashedSeparator(core::trim(lines[nextIdx]))) {
                finishEntry();
                pendingHeader = trimmed;
                continue;
            }
        }

        // Indented lines are always multi-line continuations of lastKey
        if (isIndented) {
            if (curBlock == BlockType::BOOTMGR && lastKeyWasDisplayOrder) {
                appendValidIdentifiers(trimmed, outMgr.displayOrder, false);
            }
            continue;
        }

        if (curBlock == BlockType::NONE) {
            pendingHeader = trimmed;
            continue;
        }

        size_t splitPos = findBcdColumnSplit(trimmed);
        if (splitPos == std::wstring::npos) {
            pendingHeader = trimmed;
            continue;
        }

        std::wstring key = core::trim(trimmed.substr(0, splitPos));
        std::wstring val = core::trim(trimmed.substr(splitPos));
        lastKeyWasDisplayOrder = false;

        // In auto mode, promote the block to BOOTMGR on identifier {bootmgr} regardless of locale header
        if (curBlock == BlockType::OTHER && (isIdentifierKey(key) || curEntry.identifier.empty()) && isBootMgrAlias(val)) {
            curBlock = BlockType::BOOTMGR;
        }

        if (curBlock == BlockType::BOOTMGR) {
            if (isIdentifierKey(key) || isBootMgrAlias(val)) {
                // Skip identifier line
            } else if (isTimeoutKey(key)) {
                if (parseBcdUnsignedTimeout(val, outMgr.timeout)) {
                    seenBootMgrTimeout = true;
                }
            } else if (isDefaultKey(key)) {
                outMgr.defaultGuid = val;
            } else if (isDisplayOrderKey(key)) {
                lastKeyWasDisplayOrder = true;
                seenBootMgrDisplayOrder = true;
                appendValidIdentifiers(val, outMgr.displayOrder, false);
            } else if (isDescriptionKey(key) || isBcdDeviceKey(key) ||
                       isBcdOsDeviceKey(key) || isPathKey(key) ||
                       isIgnoredBootMgrKey(key)) {
                // Known localized metadata/secondary keys cannot feed structural timeout/default/displayorder fallback
            } else {
                // Structural fallback for unmapped localized BOOTMGR keys (excluding toolsdisplayorder/inherit/resumeobject)
                uint32_t parsedTimeout = 0;
                if (!seenBootMgrTimeout && parseBcdUnsignedTimeout(val, parsedTimeout)) {
                    outMgr.timeout = parsedTimeout;
                    if (!outMgr.defaultGuid.empty() || seenBootMgrDisplayOrder) {
                        seenBootMgrTimeout = true;
                    }
                } else if (BcdManager::isValidIdentifier(val) && outMgr.defaultGuid.empty() &&
                           !isBootMgrAlias(val) && !isNonOsBootTarget(val)) {
                    outMgr.defaultGuid = val;
                } else if (!seenBootMgrDisplayOrder && outMgr.displayOrder.empty() && !val.empty() &&
                           val.find(L'{') != std::wstring::npos && val.find(L'}') != std::wstring::npos) {
                    std::vector<std::wstring> rowGuids;
                    appendValidIdentifiers(val, rowGuids, true);
                    if (!rowGuids.empty() &&
                        (rowGuids.size() > 1 || !outMgr.defaultGuid.empty())) {
                        lastKeyWasDisplayOrder = true;
                        seenBootMgrDisplayOrder = true;
                        for (const auto& g : rowGuids) outMgr.displayOrder.push_back(g);
                    }
                }
            }
        } else if (curBlock == BlockType::OSLOADER || curBlock == BlockType::OTHER) {
            if (isIdentifierKey(key) || (curEntry.identifier.empty() && BcdManager::isValidIdentifier(val))) {
                curEntry.identifier = val;
                if (_wcsicmp(val.c_str(), L"{current}") == 0) curEntry.isCurrent = true;
            } else if (isDescriptionKey(key)) {
                curEntry.description = val;
            } else if (isBcdDeviceKey(key)) {
                curEntry.rawDevice = val;
            } else if (isBcdOsDeviceKey(key)) {
                curEntry.rawOsDevice = val;
            } else if (isPathKey(key)) {
                curEntry.path = val;
            } else if (_wcsicmp(key.c_str(), L"systemroot") == 0) {
                curEntry.systemRoot = val;
            } else if (_wcsicmp(key.c_str(), L"detecthal") == 0) {
                curEntry.detectHal = isLocalizedYesValue(val);
            } else if (_wcsicmp(key.c_str(), L"winpe") == 0) {
                if (isLocalizedYesValue(val)) curEntry.isRamdisk = true;
            } else if (_wcsicmp(key.c_str(), L"bootmenupolicy") == 0) {
                curEntry.menuPolicy = (_wcsicmp(val.c_str(), L"Legacy") == 0 || val == L"0")
                    ? BootMenuPolicy::LEGACY
                    : BootMenuPolicy::STANDARD;
            } else {
                // Structural value-based fallback for localized keys not explicitly aliased
                std::wstring lowVal = core::toLower(val);
                if (core::startsWithIgnoreCase(val, L"vhd=") ||
                    core::startsWithIgnoreCase(val, L"partition=") ||
                    core::startsWithIgnoreCase(val, L"locate=") ||
                    core::startsWithIgnoreCase(val, L"ramdisk=")) {
                    if (curEntry.rawDevice.empty()) curEntry.rawDevice = val;
                    else if (curEntry.rawOsDevice.empty()) curEntry.rawOsDevice = val;
                } else if ((core::hasExtensionIgnoreCase(val, L".efi") || core::hasExtensionIgnoreCase(val, L".exe")) &&
                           curEntry.path.empty()) {
                    curEntry.path = val;
                } else if ((lowVal == L"\\windows" || core::startsWithIgnoreCase(val, L"\\Windows")) &&
                           curEntry.systemRoot.empty() && val.find(L'.') == std::wstring::npos) {
                    curEntry.systemRoot = val;
                } else if (_wcsicmp(val.c_str(), L"Legacy") == 0 && curEntry.menuPolicy == BootMenuPolicy::UNKNOWN) {
                    curEntry.menuPolicy = BootMenuPolicy::LEGACY;
                } else if (_wcsicmp(val.c_str(), L"Standard") == 0 && curEntry.menuPolicy == BootMenuPolicy::UNKNOWN) {
                    curEntry.menuPolicy = BootMenuPolicy::STANDARD;
                }
            }
        }
    }
    finishEntry();
}

void finalizeParsedEntries(BcdBootMgr& outMgr,
                           std::vector<BcdEntry>& outEntries,
                           const std::wstring& resolvedCurrentGuid)
{
    for (auto& ent : outEntries) {
        if (!resolvedCurrentGuid.empty() &&
            _wcsicmp(ent.identifier.c_str(), resolvedCurrentGuid.c_str()) == 0) {
            ent.isCurrent = true;
        }
        auto matchesIdOrCurrent = [&](const std::wstring& targetId) -> bool {
            if (_wcsicmp(ent.identifier.c_str(), targetId.c_str()) == 0) {
                return true;
            }
            if (ent.isCurrent) {
                if (_wcsicmp(targetId.c_str(), L"{current}") == 0) {
                    return true;
                }
                if (!resolvedCurrentGuid.empty() &&
                    _wcsicmp(targetId.c_str(), resolvedCurrentGuid.c_str()) == 0) {
                    return true;
                }
            }
            return false;
        };
        if (!outMgr.defaultGuid.empty()) {
            if (matchesIdOrCurrent(outMgr.defaultGuid) ||
                (!ent.isCurrent && _wcsicmp(ent.identifier.c_str(), L"{default}") == 0)) {
                ent.isDefault = true;
            }
        }
    }

    for (auto& ent : outEntries) {
        ent.displayOrderIndex = -1;
        for (size_t i = 0; i < outMgr.displayOrder.size(); ++i) {
            const std::wstring& ordId = outMgr.displayOrder[i];
            bool match = (_wcsicmp(ent.identifier.c_str(), ordId.c_str()) == 0) ||
                         (ent.isCurrent && (_wcsicmp(ordId.c_str(), L"{current}") == 0 ||
                                            (!resolvedCurrentGuid.empty() &&
                                             _wcsicmp(ordId.c_str(), resolvedCurrentGuid.c_str()) == 0))) ||
                         (ent.isDefault && _wcsicmp(ordId.c_str(), L"{default}") == 0);
            if (match) {
                ent.displayOrderIndex = static_cast<int>(i);
                break;
            }
        }
    }

    // Keep entries ordered by Boot Manager displayOrder first, unlisted entries after
    std::stable_sort(outEntries.begin(), outEntries.end(),
                     [](const BcdEntry& a, const BcdEntry& b) {
                         bool aInOrder = (a.displayOrderIndex >= 0);
                         bool bInOrder = (b.displayOrderIndex >= 0);
                         if (aInOrder != bInOrder) return aInOrder;
                         if (aInOrder && bInOrder) return a.displayOrderIndex < b.displayOrderIndex;
                         return false;
                     });
}

uint64_t nextBcdTempSeq() noexcept {
    static std::atomic<uint64_t> seq{ 0 };
    return ++seq;
}

struct TempBcdCopyGuard {
    std::wstring path;
    ~TempBcdCopyGuard() {
        if (!path.empty()) {
            core::forceDeleteFile(path);
            core::cleanupHiveTransactionLogs(path);
        }
    }
};

bool stageTempBcdCopy(const std::wstring& srcPath, std::wstring& outTmpPath, std::wstring* outError = nullptr) {
    outTmpPath.clear();
    if (outError) outError->clear();
    std::wstring tmpDir = core::ensureTrailingBackslash(core::getTempDirectory());
    if (tmpDir.empty()) {
        if (outError) *outError = L"No writable temporary directory available to stage a safe BCD hive copy.";
        return false;
    }
    std::wstring candTmp = tmpDir + L"vhdbootmgr_bcd_" +
                           std::to_wstring(GetCurrentProcessId()) + L"_" +
                           std::to_wstring(GetTickCount64()) + L"_" +
                           std::to_wstring(nextBcdTempSeq()) + L".bak";
    if (!CopyFileW(srcPath.c_str(), candTmp.c_str(), FALSE)) {
        DWORD err = GetLastError();
        if (outError) {
            *outError = L"Could not copy BCD hive to temporary workspace: " + core::formatWin32ErrorSummary(err);
        }
        core::forceDeleteFile(candTmp);
        return false;
    }
    SetFileAttributesW(candTmp.c_str(), FILE_ATTRIBUTE_NORMAL);
    outTmpPath = candTmp;
    return true;
}

bool validateBcdStoreCopy(const std::wstring& srcPath,
                          bool requireBootMgr,
                          std::wstring* outError = nullptr)
{
    if (outError) outError->clear();
    if (!BcdManager::isRegfHiveFile(srcPath)) {
        if (outError) {
            *outError = L"File is not a valid BCD registry hive (missing 'regf' signature or truncated):\n" + srcPath;
        }
        return false;
    }
    TempBcdCopyGuard tmpGuard;
    if (!stageTempBcdCopy(srcPath, tmpGuard.path, outError)) {
        return false;
    }
    std::wstring bcdExe = core::resolveSystemToolPath(L"bcdedit.exe");
    auto valRes = core::runProcess(bcdExe + L" /store \"" + tmpGuard.path + L"\" /enum BOOTMGR /v");
    if (valRes.exitCode != 0 && !requireBootMgr) {
        valRes = core::runProcess(bcdExe + L" /store \"" + tmpGuard.path + L"\" /enum /v");
    }
    if (valRes.exitCode != 0) {
        std::wstring detail = extractProcessDetail(valRes);
        if (outError) {
            *outError = L"BCD hive validation failed" +
                        (detail.empty() ? L"" : (L": " + detail));
        }
        return false;
    }
    return true;
}

void bestEffortFlushFile(const std::wstring& filePath) noexcept {
    HANDLE h = CreateFileW(filePath.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
}

bool placeFileWithAttrReset(const std::wstring& srcPath,
                            const std::wstring& dstPath,
                            bool moveSource,
                            bool preserveHiddenSystemOnDst,
                            DWORD* outIoError = nullptr)
{
    if (outIoError) *outIoError = ERROR_SUCCESS;
    if (!moveSource && isSameExistingPath(srcPath, dstPath)) {
        if (outIoError) *outIoError = ERROR_SHARING_VIOLATION;
        SetLastError(ERROR_SHARING_VIOLATION);
        return false;
    }
    constexpr DWORD kSpecialAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;

    std::wstring stagedSrc = srcPath;
    TempBcdCopyGuard stagedGuard;
    if (!moveSource) {
        // Stage to a sibling temporary file on the destination volume before replacing dstPath so
        // mid-copy failures or WinPE power loss never leave a live BCD store or backup truncated.
        std::wstring candStage = dstPath + L".tmp_" +
                                 std::to_wstring(GetCurrentProcessId()) + L"_" +
                                 std::to_wstring(GetTickCount64()) + L"_" +
                                 std::to_wstring(nextBcdTempSeq());
        core::forceDeleteFile(candStage);
        if (!CopyFileW(srcPath.c_str(), candStage.c_str(), FALSE)) {
            DWORD ioErr = GetLastError();
            core::forceDeleteFile(candStage);
            if (outIoError) *outIoError = ioErr;
            SetLastError(ioErr);
            return false;
        }
        stagedGuard.path = candStage;
        SetFileAttributesW(candStage.c_str(), FILE_ATTRIBUTE_NORMAL);
        bestEffortFlushFile(candStage);
        stagedSrc = candStage;
    } else {
        bestEffortFlushFile(stagedSrc);
    }

    DWORD prevDstAttrs = GetFileAttributesW(dstPath.c_str());
    if (prevDstAttrs != INVALID_FILE_ATTRIBUTES && (prevDstAttrs & kSpecialAttrs)) {
        SetFileAttributesW(dstPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    BOOL placed = MoveFileExW(stagedSrc.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (placed) {
        if (!moveSource) {
            stagedGuard.path.clear();
        }
        if (preserveHiddenSystemOnDst &&
            prevDstAttrs != INVALID_FILE_ATTRIBUTES &&
            (prevDstAttrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
            SetFileAttributesW(dstPath.c_str(), prevDstAttrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
        } else {
            DWORD clearMask = preserveHiddenSystemOnDst ? FILE_ATTRIBUTE_READONLY : kSpecialAttrs;
            DWORD newAttrs = GetFileAttributesW(dstPath.c_str());
            if (newAttrs != INVALID_FILE_ATTRIBUTES && (newAttrs & clearMask)) {
                DWORD cleanAttrs = newAttrs & ~clearMask;
                SetFileAttributesW(dstPath.c_str(), cleanAttrs != 0 ? cleanAttrs : FILE_ATTRIBUTE_NORMAL);
            }
        }
        return true;
    }
    DWORD ioErr = GetLastError();
    if (prevDstAttrs != INVALID_FILE_ATTRIBUTES && (prevDstAttrs & kSpecialAttrs)) {
        SetFileAttributesW(dstPath.c_str(), prevDstAttrs);
    }
    if (outIoError) *outIoError = ioErr;
    SetLastError(ioErr);
    return false;
}

} // namespace

BcdManager& BcdManager::instance() {
    // Guarantee EmergencyRegistry and Logger outlive BcdManager and avoid ExitProcess destructor races.
    (void)core::EmergencyRegistry::instance();
    (void)core::Logger::instance();
    static BcdManager* mgr = new BcdManager();
    return *mgr;
}

std::wstring BcdManager::selectBackupsDirectory(const std::wstring& exeDir,
                                                const std::wstring& tempDir,
                                                bool isWinPE,
                                                bool exeBackupWritable) {
    bool isXDrive = core::startsWithIgnoreCase(exeDir, L"X:");
    std::wstring cleanExe = core::stripTrailingSlashes(exeDir);
    if (!cleanExe.empty() && !(isWinPE && isXDrive) && exeBackupWritable) {
        return cleanExe + L"\\backups";
    }
    return core::ensureTrailingBackslash(tempDir) + L"vhdbootmgr_backups";
}

bool BcdManager::isValidIdentifier(const std::wstring& id) {
    std::wstring s = core::trim(id);
    if (s.size() < 3 || s.size() > 64) return false;
    if (s.front() != L'{' || s.back() != L'}') return false;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        wchar_t c = s[i];
        bool ok = iswalnum(static_cast<wint_t>(c)) || c == L'-' || c == L'_';
        if (!ok) return false;
    }
    return true;
}

bool BcdManager::isRegfHiveFile(const std::wstring& filePath) {
    std::wstring clean = core::stripQuotesAndTrim(filePath);
    if (clean.empty()) return false;
    HANDLE h = CreateFileW(clean.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    core::HandleGuard hg(h);
    LARGE_INTEGER fsz{};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 512) return false;
    char hdr[4] = {};
    DWORD br = 0;
    return ReadFile(h, hdr, 4, &br, nullptr) && br == 4 &&
           hdr[0] == 'r' && hdr[1] == 'e' && hdr[2] == 'g' && hdr[3] == 'f';
}

bool BcdManager::isProtectedIdentifier(const std::wstring& id, const std::wstring& currentActiveGuid) {
    std::wstring s = core::trim(id);
    if (s.empty()) return true;
    if (_wcsicmp(s.c_str(), L"{current}") == 0 || isNonOsBootTarget(s)) {
        return true;
    }
    if (!currentActiveGuid.empty() && _wcsicmp(s.c_str(), currentActiveGuid.c_str()) == 0) {
        return true;
    }
    return false;
}

std::wstring BcdManager::sanitizeDescription(const std::wstring& text) {
    return core::sanitizeCliArgText(text, L"");
}

bool BcdManager::buildVhdDeviceTarget(const std::wstring& vhdRelativePath,
                                      bool useLocate,
                                      wchar_t fixedDriveLetter,
                                      std::wstring& outDeviceTarget,
                                      wchar_t* outDetectedDrive)
{
    outDeviceTarget.clear();
    if (outDetectedDrive) *outDetectedDrive = 0;

    wchar_t detectedDrive = 0;
    std::wstring cleanRel = core::extractVhdRelativePath(vhdRelativePath, &detectedDrive, true);
    if (cleanRel.empty()) {
        return false;
    }
    if (outDetectedDrive) *outDetectedDrive = detectedDrive;

    if (useLocate) {
        outDeviceTarget = L"vhd=[locate]\\" + cleanRel;
        return true;
    }

    wchar_t rawLetter = fixedDriveLetter ? fixedDriveLetter : (detectedDrive ? detectedDrive : L'C');
    if (!core::isAsciiDriveLetter(rawLetter)) {
        return false;
    }
    wchar_t letter = static_cast<wchar_t>(towupper(static_cast<wint_t>(rawLetter)));
    outDeviceTarget = L"vhd=[" + std::wstring(1, letter) + L":]\\" + cleanRel;
    return true;
}

bool BcdManager::parseEnumOutput(const std::wstring& bootMgrOutput,
                                 const std::wstring& osLoaderOutput,
                                 BcdBootMgr& outMgr,
                                 std::vector<BcdEntry>& outEntries,
                                 const std::wstring& resolvedCurrentGuid)
{
    outEntries.clear();
    outMgr = BcdBootMgr();
    if (!bootMgrOutput.empty()) {
        parseBcdStream(bootMgrOutput, 1, outMgr, outEntries);
    }
    if (!osLoaderOutput.empty()) {
        parseBcdStream(osLoaderOutput, 2, outMgr, outEntries);
    }
    finalizeParsedEntries(outMgr, outEntries, resolvedCurrentGuid);
    return true;
}

bool BcdManager::parseEnumAllOutput(const std::wstring& fullOutput,
                                    BcdBootMgr& outMgr,
                                    std::vector<BcdEntry>& outEntries,
                                    const std::wstring& resolvedCurrentGuid)
{
    outEntries.clear();
    outMgr = BcdBootMgr();
    if (!fullOutput.empty()) {
        parseBcdStream(fullOutput, 0, outMgr, outEntries);
    }
    finalizeParsedEntries(outMgr, outEntries, resolvedCurrentGuid);
    return true;
}

std::wstring BcdManager::getStoreDescription() const {
    switch (currentStoreType_) {
    case StoreType::ACTIVE_SYSTEM:
        return core::isWinPeEnvironment()
            ? L"WinPE Active BCD (RAMDisk / Boot Media)"
            : L"Active System BCD";
    case StoreType::EXTERNAL_EFI:
        return std::wstring(currentExternalIsMbr_ ? L"External MBR Store (" : L"External EFI Store (") +
               (mountedEspDriveLetter_ ? (std::wstring(1, mountedEspDriveLetter_) + getExternalBcdRelPath())
                                       : L"unmounted") +
               L")";
    case StoreType::CUSTOM_FILE:
        return L"Custom File (" + customStorePath_ + L")";
    default:
        return L"Unknown Store";
    }
}

std::wstring BcdManager::getStoreArgument() const {
    if (currentStoreType_ == StoreType::EXTERNAL_EFI && mountedEspDriveLetter_ != 0) {
        return L"/store " + std::wstring(1, mountedEspDriveLetter_) + getExternalBcdRelPath() + L" ";
    } else if (currentStoreType_ == StoreType::CUSTOM_FILE && !customStorePath_.empty()) {
        return L"/store \"" + customStorePath_ + L"\" ";
    }
    return L"";
}

StoreSelectionSnapshot BcdManager::getStoreSelection() const {
    StoreSelectionSnapshot snap;
    snap.type = currentStoreType_;
    snap.customPath = customStorePath_;
    snap.espVolumePath = currentEspVolumePath_;
    snap.espDisk = currentEspDiskNum_;
    snap.espPart = currentEspPartNum_;
    snap.isMbrBootStore = currentExternalIsMbr_;
    return snap;
}

bool BcdManager::restoreStoreSelection(const StoreSelectionSnapshot& snapshot) {
    if (snapshot.type == StoreType::ACTIVE_SYSTEM) {
        return selectActiveSystemStore();
    }
    if (snapshot.type == StoreType::CUSTOM_FILE) {
        return selectCustomFileStore(snapshot.customPath);
    }
    if (currentStoreType_ == StoreType::EXTERNAL_EFI && mountedEspDriveLetter_ != 0 &&
        currentExternalIsMbr_ == snapshot.isMbrBootStore) {
        bool samePart = (snapshot.espDisk >= 0 && snapshot.espPart >= 0 &&
                         currentEspDiskNum_ == snapshot.espDisk &&
                         currentEspPartNum_ == snapshot.espPart);
        bool sameVol = (!snapshot.espVolumePath.empty() &&
                        core::equalsIgnoreCase(core::stripTrailingSlashes(currentEspVolumePath_),
                                               core::stripTrailingSlashes(snapshot.espVolumePath)));
        if (samePart || (snapshot.espDisk < 0 && snapshot.espPart < 0 && sameVol)) {
            return true;
        }
    }
    return selectExternalBootStore(snapshot.espVolumePath, snapshot.espDisk, snapshot.espPart, snapshot.isMbrBootStore);
}

bool BcdManager::selectActiveSystemStore() {
    closeCurrentStore();
    lastStoreError_.clear();
    lastStoreWasActiveLocked_ = false;
    lastStoreMissingBcd_ = false;
    currentStoreType_ = StoreType::ACTIVE_SYSTEM;
    LOG_INFO(L"Selected Active System BCD Store");
    return true;
}

bool BcdManager::selectExternalBootStore(const std::wstring& bootVolumePath,
                                         int diskNumber,
                                         int partitionNumber,
                                         bool isMbrBios) {
    closeCurrentStore();
    lastStoreError_.clear();
    lastStoreWasActiveLocked_ = false;
    lastStoreMissingBcd_ = false;

    wchar_t letter = 0;
    uint32_t espDiskNum = 0;
    uint32_t espPartNum = 0;
    bool foundPart = false;
    bool effectiveMbr = isMbrBios;
    std::wstring matchedVolPath = bootVolumePath;
    auto stores = disk::enumerateBootStorePartitions(true);
    for (const auto& store : stores) {
        bool match = false;
        if (diskNumber >= 0 && partitionNumber >= 0) {
            match = (store.diskNumber == static_cast<uint32_t>(diskNumber) &&
                     store.partitionNumber == static_cast<uint32_t>(partitionNumber));
        } else if (!bootVolumePath.empty() && !store.volumeDevicePath.empty()) {
            match = core::equalsIgnoreCase(core::stripTrailingSlashes(store.volumeDevicePath),
                                           core::stripTrailingSlashes(bootVolumePath));
        }
        if (match) {
            if (store.isActiveLockedBcd) {
                lastStoreWasActiveLocked_ = true;
                lastStoreError_ = std::wstring(store.isMbrBootStore ? L"This MBR Boot partition" : L"This EFI partition") +
                                  L" hosts the currently running Windows Boot Menu, which must be managed via [1] Active System BCD Store.";
                LOG_INFO(L"Selected boot partition hosts the active kernel-locked BCD hive; skipping transient mount.");
                return false;
            }
            espDiskNum = store.diskNumber;
            espPartNum = store.partitionNumber;
            effectiveMbr = store.isMbrBootStore;
            foundPart = true;
            if (matchedVolPath.empty() && !store.volumeDevicePath.empty()) {
                matchedVolPath = store.volumeDevicePath;
            }
            if (store.currentDriveLetter != 0) {
                letter = store.currentDriveLetter;
            }
            break;
        }
    }

    // If unmounted, mount into espMountGuard_ (diskpart first, SetVolumeMountPoint fallback)
    if (letter == 0) {
        if (foundPart) {
            letter = disk::mountEspByDiskPart(espDiskNum, espPartNum, espMountGuard_);
        }
        if (letter == 0 && !matchedVolPath.empty()) {
            letter = disk::mountEspTemporarily(matchedVolPath, espMountGuard_);
        }
        if (letter != 0) {
            mountedEspByUs_ = (espMountGuard_.letter() == letter);
        }
    }

    if (letter == 0) {
        lastStoreError_ = std::wstring(L"Could not assign a drive letter to mount that ") +
                          (effectiveMbr ? L"MBR Boot" : L"EFI Boot") + L" partition.";
        LOG_ERR(L"Failed to mount boot partition for BCD store: " + bootVolumePath);
        return false;
    }

    mountedEspDriveLetter_ = letter;
    currentExternalIsMbr_ = effectiveMbr;
    currentStoreType_ = StoreType::EXTERNAL_EFI;
    currentEspVolumePath_ = !matchedVolPath.empty() ? matchedVolPath : bootVolumePath;
    currentEspDiskNum_ = foundPart ? static_cast<int>(espDiskNum) : diskNumber;
    currentEspPartNum_ = foundPart ? static_cast<int>(espPartNum) : partitionNumber;

    std::wstring bcdFile = std::wstring(1, letter) + getExternalBcdRelPath();
    auto probeBcdFileExists = [&]() -> bool {
        DWORD attrs = GetFileAttributesW(bcdFile.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            return !(attrs & FILE_ATTRIBUTE_DIRECTORY);
        }
        DWORD attrErr = GetLastError();
        if (attrErr == ERROR_SHARING_VIOLATION || attrErr == ERROR_LOCK_VIOLATION) {
            return true;
        }
        std::error_code ec;
        return std::filesystem::is_regular_file(bcdFile, ec) && !ec;
    };
    bool bcdExists = probeBcdFileExists();
    if (!bcdExists && mountedEspByUs_) {
        for (int waitIdx = 0; waitIdx < 5; ++waitIdx) {
            Sleep(100);
            bcdExists = probeBcdFileExists();
            if (bcdExists) break;
        }
    }
    if (!bcdExists) {
        lastStoreMissingBcd_ = true;
        lastStoreError_ = std::wstring(L"That ") + (effectiveMbr ? L"MBR Boot" : L"EFI Boot") +
                          L" partition does not contain a Windows Boot Menu (BCD) store yet.";
        LOG_WARN(L"External BCD file not found: " + bcdFile);
        closeCurrentStore();
        return false;
    }

    // Reject kernel-locked active host boot store: bcdedit /export and CopyFileW fail on it under EXTERNAL_EFI
    HANDLE hActiveCheck = CreateFileW(bcdFile.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hActiveCheck != INVALID_HANDLE_VALUE) {
        CloseHandle(hActiveCheck);
    } else if (GetLastError() == ERROR_SHARING_VIOLATION) {
        lastStoreWasActiveLocked_ = true;
        lastStoreError_ = std::wstring(effectiveMbr ? L"This MBR Boot partition" : L"This EFI partition") +
                          L" hosts the currently running Windows Boot Menu, which must be managed via [1] Active System BCD Store.";
        LOG_INFO(L"Selected boot store is kernel-locked; use Active System Store ([1]) instead: " + bcdFile);
        closeCurrentStore();
        return false;
    }

    LOG_INFO(std::wstring(effectiveMbr ? L"Selected External MBR BCD Store at " : L"Selected External EFI BCD Store at ") +
             std::wstring(1, letter) + L":");
    return true;
}

bool BcdManager::selectExternalMbrStore(const std::wstring& bootVolumePath,
                                        int diskNumber,
                                        int partitionNumber) {
    return selectExternalBootStore(bootVolumePath, diskNumber, partitionNumber, true);
}

bool BcdManager::initializeEmptyExternalBootStore(const std::wstring& bootVolumePath,
                                                  int diskNumber,
                                                  int partitionNumber,
                                                  bool isMbrBios,
                                                  std::wstring* outError,
                                                  const std::wstring& fallbackMediaPath) {
    if (outError) outError->clear();
    closeCurrentStore();
    lastStoreError_.clear();
    lastStoreWasActiveLocked_ = false;
    lastStoreMissingBcd_ = false;

    const uint32_t excludeDisk = (diskNumber >= 0) ? static_cast<uint32_t>(diskNumber) : UINT32_MAX;
    disk::UefiBootSource bootSrc;
    bool gotSrc = isMbrBios
        ? disk::acquireBiosBootSourceDir(bootSrc, excludeDisk)
        : disk::acquireUefiBootSourceDir(bootSrc, excludeDisk);
    if (!gotSrc || bootSrc.winDir.empty()) {
        std::wstring msg = isMbrBios
            ? L"No local Windows or WinPE folder containing \\Boot\\PCAT\\bootmgr was found."
            : L"No local Windows or WinPE folder containing \\Boot\\EFI\\bootmgfw.efi was found.";
        lastStoreError_ = msg;
        if (outError) *outError = msg;
        return false;
    }

    auto stores = isMbrBios ? disk::enumerateMbrBootPartitions() : disk::enumerateEspPartitions();
    disk::EspVolumeInfo targetStore;
    bool found = false;
    for (const auto& store : stores) {
        bool match = false;
        if (diskNumber >= 0 && partitionNumber >= 0) {
            match = (store.diskNumber == static_cast<uint32_t>(diskNumber) &&
                     store.partitionNumber == static_cast<uint32_t>(partitionNumber));
        } else if (!bootVolumePath.empty() && !store.volumeDevicePath.empty()) {
            match = core::equalsIgnoreCase(core::stripTrailingSlashes(store.volumeDevicePath),
                                           core::stripTrailingSlashes(bootVolumePath));
        }
        if (match) {
            targetStore = store;
            found = true;
            break;
        }
    }
    if (!found) {
        std::wstring msg = isMbrBios ? L"Target MBR Boot partition could not be located."
                                     : L"Target EFI System Partition could not be located.";
        lastStoreError_ = msg;
        if (outError) *outError = msg;
        return false;
    }
    if (targetStore.isActiveLockedBcd) {
        lastStoreWasActiveLocked_ = true;
        std::wstring msg = std::wstring(isMbrBios ? L"Target MBR Boot partition" : L"Target EFI partition") +
                           L" holds the live kernel-locked Windows Boot Menu.";
        lastStoreError_ = msg;
        if (outError) *outError = msg;
        return false;
    }

    {
        disk::EspMountGuard tmpGuard;
        wchar_t ltr = tmpGuard.mountOrReuse(targetStore.diskNumber, targetStore.partitionNumber,
                                            targetStore.currentDriveLetter, targetStore.volumeDevicePath);
        if (ltr == 0) {
            std::wstring msg = L"Failed to assign a temporary drive letter to initialize the boot partition.";
            lastStoreError_ = msg;
            if (outError) *outError = msg;
            return false;
        }

        std::wstring initErr;
        bool initOk = isMbrBios
            ? disk::initializeEmptyMbrPreserveOthers(targetStore.diskNumber, targetStore.partitionNumber,
                                                     bootSrc.winDir, ltr, nullptr, &initErr, fallbackMediaPath)
            : disk::initializeEmptyEspPreserveOthers(targetStore.diskNumber, targetStore.partitionNumber,
                                                     bootSrc.winDir, ltr, false, nullptr, &initErr, targetStore.diskNumber);
        if (!initOk) {
            lastStoreError_ = initErr;
            if (outError) *outError = initErr;
            return false;
        }
        if (isMbrBios) {
            std::wstring actErr;
            if (!disk::setMbrPartitionActive(targetStore.diskNumber, targetStore.partitionNumber, &actErr)) {
                LOG_WARN(L"Could not mark MBR boot partition Active after BCD init: " + actErr);
            }
        }
        disk::flushVolumeWriteCache(ltr);
        tmpGuard.unmount();
    }
    bootSrc.mountGuard.unmount();

    if (!selectExternalBootStore(targetStore.volumeDevicePath,
                                 static_cast<int>(targetStore.diskNumber),
                                 static_cast<int>(targetStore.partitionNumber),
                                 isMbrBios)) {
        if (outError && !lastStoreError_.empty()) *outError = lastStoreError_;
        return false;
    }
    return true;
}

bool BcdManager::selectCustomFileStore(const std::wstring& bcdFilePath) {
    closeCurrentStore();
    lastStoreError_.clear();
    lastStoreWasActiveLocked_ = false;
    lastStoreMissingBcd_ = false;
    std::wstring cleanPath = core::stripQuotesAndTrim(bcdFilePath);
    if (cleanPath.empty() || cleanPath.find(L'"') != std::wstring::npos) {
        lastStoreError_ = L"The custom BCD file path is empty or contains invalid quote characters.";
        LOG_ERR(L"Invalid Custom BCD file path: " + bcdFilePath);
        return false;
    }
    std::error_code ec;
    std::filesystem::path p(cleanPath);
    std::filesystem::path absPath = std::filesystem::absolute(p, ec);
    std::wstring resolved = (!ec && !absPath.empty()) ? absPath.wstring() : cleanPath;

    if (!std::filesystem::is_regular_file(resolved, ec) || ec) {
        lastStoreError_ = L"Custom BCD file not found or is not a file:\n" + resolved;
        LOG_ERR(L"Custom BCD file not found or is a directory: " + resolved);
        return false;
    }
    std::wstring valErr;
    if (!validateBcdStoreCopy(resolved, false, &valErr)) {
        lastStoreError_ = valErr.empty()
            ? (L"File is not a valid openable BCD store:\n" + resolved)
            : (valErr + L"\n\nTarget: " + resolved);
        LOG_ERR(L"Custom BCD file failed hive validation: " + resolved +
                (valErr.empty() ? L"" : (L" (" + valErr + L")")));
        return false;
    }
    customStorePath_ = resolved;
    currentStoreType_ = StoreType::CUSTOM_FILE;
    LOG_INFO(L"Selected Custom BCD File: " + customStorePath_);
    return true;
}

void BcdManager::closeCurrentStore() {
    StoreType prevType = currentStoreType_;
    wchar_t prevLetter = mountedEspDriveLetter_;
    bool prevByUs = mountedEspByUs_;
    core::TempMountGuard localMountGuard = std::move(espMountGuard_);

    mountedEspDriveLetter_ = 0;
    mountedEspByUs_ = false;
    customStorePath_.clear();
    currentEspVolumePath_.clear();
    currentEspDiskNum_ = -1;
    currentEspPartNum_ = -1;
    currentExternalIsMbr_ = false;
    currentActiveGuid_.clear();
    currentStoreType_ = StoreType::ACTIVE_SYSTEM;

    if (prevType == StoreType::EXTERNAL_EFI) {
        if (prevLetter != 0) {
            disk::flushVolumeWriteCache(prevLetter);
        }
        try {
            if (prevByUs && prevLetter != 0) {
                std::wstring recName = std::wstring(1, prevLetter) + L":";
                bool win32TracksThis = (localMountGuard.letter() == prevLetter);
                bool tracked = false;
                {
                    std::lock_guard<std::mutex> tlk(core::EmergencyRegistry::instance().teardownMutex());
                    tracked = core::EmergencyRegistry::instance().isTracked(recName);
                }
                // Release teardownMutex before calling unmountEspLetter (diskpart / temp staging) so
                // EmergencyRegistry::trackProcessTempStagingDir cannot self-deadlock in WinPE.
                if (win32TracksThis && !tracked) {
                    localMountGuard.release(false);
                } else if (disk::unmountEspLetter(prevLetter)) {
                    localMountGuard.release(false);
                } else {
                    localMountGuard.unmount(false);
                }
            } else {
                localMountGuard.unmount(false);
            }
        } catch (...) {
            localMountGuard.unmount(false);
        }
    }
}

void BcdManager::notifyEspDiskModified(uint32_t diskNumber) {
    if (currentStoreType_ == StoreType::EXTERNAL_EFI &&
        currentEspDiskNum_ == static_cast<int>(diskNumber)) {
        LOG_INFO(L"Closing External EFI store handle after disk modification on Disk " + std::to_wstring(diskNumber));
        closeCurrentStore();
    }
}

core::ProcessResult BcdManager::runBcdEdit(const std::wstring& args) {
    std::wstring cmd = core::resolveSystemToolPath(L"bcdedit.exe") + L" " + getStoreArgument() + args;
    return core::runProcess(cmd);
}

bool BcdManager::autoBackup() {
    lastAutoBackupFailed_ = false;
    lastBackupError_.clear();
    std::wstring backupPath;
    if (createBackup(backupPath) && !backupPath.empty()) {
        std::wstring dir = std::filesystem::path(backupPath).parent_path().wstring();
        pruneBackupsInDir(dir, kDefaultMaxAutoBackups);
        return true;
    }
    if (allowMutationWithoutBackup_) {
        LOG_WARN(L"Pre-mutation BCD backup failed, continuing as explicitly permitted: " + lastBackupError_);
        return true;
    }
    lastAutoBackupFailed_ = true;
    LOG_ERR(L"Aborting BCD mutation because pre-mutation automatic backup failed: " + lastBackupError_);
    return false;
}

bool BcdManager::createBackupToFile(const std::wstring& destPath, std::wstring* outError) {
    if (outError) outError->clear();
    lastBackupError_.clear();

    auto failBackup = [&](const std::wstring& msg) -> bool {
        lastBackupError_ = msg;
        if (outError) *outError = msg;
        LOG_WARN(L"BCD backup failed: " + msg);
        return false;
    };

    std::wstring cleanDest = core::stripQuotesAndTrim(destPath);
    if (cleanDest.empty() || cleanDest.find(L'"') != std::wstring::npos ||
        cleanDest.find(L'\r') != std::wstring::npos || cleanDest.find(L'\n') != std::wstring::npos) {
        return failBackup(L"Backup destination file path is invalid.");
    }

    std::error_code ec;
    std::filesystem::path absPath = std::filesystem::absolute(std::filesystem::path(cleanDest), ec);
    std::wstring resolved = (!ec && !absPath.empty()) ? absPath.lexically_normal().wstring() : cleanDest;

    std::filesystem::path resolvedP(resolved);
    if (resolvedP.filename().empty() || (std::filesystem::is_directory(resolvedP, ec) && !ec)) {
        return failBackup(L"Backup destination must be a file path, not a directory: " + resolved);
    }

    std::wstring parentDir = resolvedP.parent_path().wstring();
    if (!parentDir.empty()) {
        std::filesystem::create_directories(parentDir, ec);
        if (ec || !std::filesystem::is_directory(parentDir, ec) || ec) {
            return failBackup(L"Could not create backup folder: " + parentDir);
        }
    }

    auto installBackupNormalizeAttrs = [&](const std::wstring& srcPath,
                                           bool moveSource,
                                           const std::wstring& storeLabel,
                                           const std::wstring& selfErrMsg) -> bool {
        if (!moveSource && isSameExistingPath(srcPath, resolved)) {
            return failBackup(selfErrMsg);
        }
        DWORD ioErr = ERROR_SUCCESS;
        if (placeFileWithAttrReset(srcPath, resolved, moveSource, false, &ioErr)) {
            LOG_INFO(L"Created " + storeLabel + L"BCD backup: " + resolved);
            return true;
        }
        return failBackup(L"Failed to save " + storeLabel + L"Boot Menu backup: " + core::formatWin32ErrorSummary(ioErr));
    };

    // bcdedit /export is ONLY valid for the system store; external/custom files must be copied directly
    if (currentStoreType_ == StoreType::EXTERNAL_EFI) {
        if (mountedEspDriveLetter_ == 0) {
            return failBackup(L"External Boot partition is no longer mounted; cannot save backup.");
        }
        std::wstring src = std::wstring(1, mountedEspDriveLetter_) + getExternalBcdRelPath();
        return installBackupNormalizeAttrs(
            src, false, currentExternalIsMbr_ ? L"External MBR " : L"External EFI ",
            L"Backup destination cannot overwrite the active External Boot BCD file itself.");
    } else if (currentStoreType_ == StoreType::CUSTOM_FILE) {
        if (customStorePath_.empty()) {
            return failBackup(L"Custom BCD file path is empty; cannot save backup.");
        }
        return installBackupNormalizeAttrs(
            customStorePath_, false, L"Custom ",
            L"Backup destination cannot overwrite the currently opened Custom BCD file itself.");
    }

    // Export to a temporary sibling file first so an existing destination backup is never
    // deleted if `bcdedit /export` fails.
    std::wstring tmpExport = resolved + L".tmp_" + std::to_wstring(GetCurrentProcessId());
    core::forceDeleteFile(tmpExport);

    struct TmpExportGuard {
        std::wstring path;
        ~TmpExportGuard() {
            if (!path.empty()) {
                core::forceDeleteFile(path);
            }
        }
    } tmpGuard{ tmpExport };

    std::wstring cmd = L"/export \"" + tmpExport + L"\"";
    auto res = runBcdEdit(cmd);
    std::error_code ecReg;
    if (res.exitCode == 0 && std::filesystem::is_regular_file(tmpExport, ecReg) && !ecReg) {
        if (installBackupNormalizeAttrs(tmpExport, true, L"", L"")) {
            tmpGuard.path.clear();
            return true;
        }
        return false;
    }
    std::wstring detail = extractProcessDetail(res);
    return failBackup(L"bcdedit /export failed (exit " + std::to_wstring(res.exitCode) + L")" +
                      (detail.empty() ? L"" : (L": " + detail)));
}

std::wstring BcdManager::getBackupsDirectory() {
    return bcd::getBackupsDirectory();
}

bool BcdManager::createBackup(std::wstring& outBackupPath) {
    outBackupPath.clear();
    lastBackupError_.clear();
    std::wstring dir = getBackupsDirectory();

    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmNow = {};
    localtime_s(&tmNow, &tt);

    std::wstringstream stampSs;
    stampSs << L"bcd_"
            << std::setfill(L'0')
            << std::setw(4) << (tmNow.tm_year + 1900)
            << std::setw(2) << (tmNow.tm_mon + 1)
            << std::setw(2) << tmNow.tm_mday << L"_"
            << std::setw(2) << tmNow.tm_hour
            << std::setw(2) << tmNow.tm_min
            << std::setw(2) << tmNow.tm_sec;

    std::wstring stamp = stampSs.str();
    std::wstring base = core::stripTrailingSlashes(dir) + L"\\" + stamp;

    // Scan existing same-second auto backups so pruning the un-suffixed file never causes
    // a new backup in the same second to reuse an older-sorting slot.
    bool anySameSecond = false;
    uint64_t maxSeq = 0;
    try {
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            std::error_code ecFile;
            if (it->is_regular_file(ecFile) && !ecFile) {
                std::wstring fname = it->path().filename().wstring();
                if (isAutoBackupFilename(fname) && core::startsWithIgnoreCase(fname, stamp)) {
                    anySameSecond = true;
                    uint64_t s = parseAutoBackupSeq(fname);
                    if (s > maxSeq) maxSeq = s;
                }
            }
            it.increment(ec);
        }
    } catch (...) {}

    std::wstring candidate;
    if (!anySameSecond) {
        candidate = base + L".bcd.bak";
    } else {
        std::error_code ecExist;
        for (uint64_t seq = maxSeq + 1; seq <= 9999999ULL; ++seq) {
            std::wstringstream suff;
            suff << base << L"_" << std::setfill(L'0') << std::setw(2) << seq << L".bcd.bak";
            std::wstring probe = suff.str();
            if (!std::filesystem::exists(probe, ecExist) && !ecExist) {
                candidate = probe;
                break;
            }
        }
    }
    if (candidate.empty()) {
        lastBackupError_ = L"Could not allocate a unique backup filename in " + dir;
        LOG_WARN(lastBackupError_);
        return false;
    }

    if (createBackupToFile(candidate)) {
        outBackupPath = candidate;
        return true;
    }
    return false;
}

bool BcdManager::restoreBackup(const std::wstring& backupPath) {
    resetBackupErrorState();
    std::wstring cleanBackup = core::stripQuotesAndTrim(backupPath);
    std::error_code ec;
    if (cleanBackup.empty() ||
        cleanBackup.find_first_of(L"\"\r\n") != std::wstring::npos ||
        !std::filesystem::is_regular_file(cleanBackup, ec) || ec) {
        LOG_ERR(L"Backup file not found or contains unsafe characters: " + backupPath);
        return false;
    }

    if (currentStoreType_ == StoreType::EXTERNAL_EFI && mountedEspDriveLetter_ == 0) {
        LOG_ERR(L"External Boot partition is not mounted; aborting restore.");
        return false;
    }
    if (currentStoreType_ == StoreType::CUSTOM_FILE && customStorePath_.empty()) {
        LOG_ERR(L"Custom BCD store path is empty; aborting restore.");
        return false;
    }

    std::wstring activeTarget;
    if (currentStoreType_ == StoreType::EXTERNAL_EFI) {
        activeTarget = std::wstring(1, mountedEspDriveLetter_) + getExternalBcdRelPath();
    } else if (currentStoreType_ == StoreType::CUSTOM_FILE) {
        activeTarget = customStorePath_;
    }
    if (!activeTarget.empty() && isSameExistingPath(cleanBackup, activeTarget)) {
        LOG_ERR(L"Refusing to restore a BCD file onto itself: " + cleanBackup);
        return false;
    }

    // Validate against a writable temporary hive copy across ALL store types before mutating
    // live BCD state so corrupt/non-BCD files fail early and .LOG* files never pollute backups.
    std::wstring valErr;
    if (!validateBcdStoreCopy(cleanBackup, currentStoreType_ != StoreType::CUSTOM_FILE, &valErr)) {
        LOG_ERR(L"Backup file failed BCD hive validation: " + cleanBackup +
                (valErr.empty() ? L"" : (L" (" + valErr + L")")));
        return false;
    }

    // Create pre-restore safety backup BEFORE reading cleanBackup, but defer rolling pruning
    // until AFTER the restore succeeds so cleanBackup cannot be pruned if it is the oldest .bcd.bak!
    std::wstring preRestoreBak;
    bool hasPreRestoreBak = createBackup(preRestoreBak);
    if (!hasPreRestoreBak) {
        if (!allowMutationWithoutBackup_) {
            lastAutoBackupFailed_ = true;
            LOG_ERR(L"Aborting BCD restore because pre-restore safety backup failed: " + lastBackupError_);
            return false;
        }
        LOG_WARN(L"Pre-restore safety backup failed, continuing as explicitly permitted: " + lastBackupError_);
    }
    auto finalizePruneIfOk = [&]() {
        if (hasPreRestoreBak && !preRestoreBak.empty()) {
            std::wstring bakDir = std::filesystem::path(preRestoreBak).parent_path().wstring();
            pruneBackupsInDir(bakDir, kDefaultMaxAutoBackups);
        }
    };

    // bcdedit /import only supports the active system store; restore external/custom stores atomically
    if (currentStoreType_ == StoreType::EXTERNAL_EFI) {
        if (placeFileWithAttrReset(cleanBackup, activeTarget, false, true)) {
            core::cleanupHiveTransactionLogs(activeTarget);
            disk::flushVolumeWriteCache(mountedEspDriveLetter_);
            finalizePruneIfOk();
            LOG_INFO(std::wstring(currentExternalIsMbr_ ? L"Successfully restored External MBR BCD from: "
                                                        : L"Successfully restored External EFI BCD from: ") + cleanBackup);
            return true;
        }
        LOG_ERR(L"Atomic restore failed for External Boot BCD, error: " + std::to_wstring(GetLastError()));
        return false;
    } else if (currentStoreType_ == StoreType::CUSTOM_FILE) {
        if (placeFileWithAttrReset(cleanBackup, activeTarget, false, true)) {
            core::cleanupHiveTransactionLogs(activeTarget);
            finalizePruneIfOk();
            LOG_INFO(L"Successfully restored Custom BCD from: " + cleanBackup);
            return true;
        }
        LOG_ERR(L"Atomic restore failed for Custom BCD, error: " + std::to_wstring(GetLastError()));
        return false;
    }

    // Stage a writable temp copy for /import so read-only backup files restore reliably and
    // hive transaction logs never appear inside the backup directory.
    TempBcdCopyGuard importGuard;
    std::wstring importPath = cleanBackup;
    std::wstring stageErr;
    if (stageTempBcdCopy(cleanBackup, importGuard.path, &stageErr)) {
        importPath = importGuard.path;
    } else {
        LOG_WARN(L"Could not stage writable temp copy for bcdedit /import (" + stageErr + L"); trying direct path.");
    }

    std::wstring cmd = L"/import \"" + importPath + L"\"";
    auto res = runBcdEdit(cmd);
    if (importGuard.path.empty()) {
        core::cleanupHiveTransactionLogs(cleanBackup);
    }
    if (res.exitCode == 0) {
        finalizePruneIfOk();
        LOG_INFO(L"Successfully restored BCD from: " + cleanBackup);
        return true;
    }
    LOG_ERR(L"Failed to restore BCD: " + extractProcessDetail(res));
    return false;
}

std::vector<BcdBackupInfo> BcdManager::listBackups() {
    std::vector<BcdBackupInfo> backups;
    std::wstring dir = getBackupsDirectory();
    try {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec) return backups;
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            std::error_code ecFile;
            if (it->is_regular_file(ecFile) && !ecFile && it->path().extension() == L".bak") {
                BcdBackupInfo b;
                b.filePath = it->path().wstring();
                b.fileName = it->path().filename().wstring();
                b.timestampStr = formatBackupTimestampLabel(b.fileName);
                backups.push_back(std::move(b));
            }
            it.increment(ec);
        }
        // Sort newest-first (numeric tie-break for same-second _NN / _NNN backups)
        std::sort(backups.begin(), backups.end(),
                  [](const BcdBackupInfo& a, const BcdBackupInfo& b) {
                      return compareAutoBackupNewestFirst(a.fileName, b.fileName);
                  });
    } catch (...) {}
    return backups;
}

size_t BcdManager::pruneBackupsInDir(const std::wstring& dir, size_t maxKeep) {
    if (dir.empty() || maxKeep == 0) return 0;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec) return 0;

    std::vector<std::filesystem::path> autoBackups;
    try {
        std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            std::error_code ecFile;
            if (it->is_regular_file(ecFile) && !ecFile &&
                isAutoBackupFilename(it->path().filename().wstring())) {
                autoBackups.push_back(it->path());
            }
            it.increment(ec);
        }
    } catch (...) {}
    if (autoBackups.size() <= maxKeep) return 0;

    // Newest-first (numeric tie-break within same timestamp second so _100 > _99 > _01 > un-suffixed)
    std::sort(autoBackups.begin(), autoBackups.end(),
              [](const std::filesystem::path& a, const std::filesystem::path& b) {
                  return compareAutoBackupNewestFirst(a.filename().wstring(), b.filename().wstring());
              });

    size_t removed = 0;
    for (size_t i = maxKeep; i < autoBackups.size(); ++i) {
        if (std::filesystem::remove(autoBackups[i], ec) && !ec) {
            ++removed;
        }
    }
    if (removed > 0) {
        LOG_INFO(L"Pruned " + std::to_wstring(removed) + L" older automatic BCD backup(s) beyond cap of " +
                 std::to_wstring(maxKeep));
    }
    return removed;
}

bool BcdManager::configureVhdOsLoaderEntry(const std::wstring& bcdStorePrefix, const VhdOsLoaderConfig& cfg) {
    std::wstring cleanGuid = core::trim(cfg.guid);
    if (!isValidIdentifier(cleanGuid) || isNonOsBootTarget(cleanGuid) ||
        cfg.deviceTarget.empty() || cfg.loaderPath.empty()) {
        LOG_ERR(L"configureVhdOsLoaderEntry: invalid OS loader configuration (guid='" + cfg.guid + L"')");
        return false;
    }

    auto rollback = [&]() {
        if (cfg.rollbackDeleteOnFailure) {
            core::runProcess(bcdStorePrefix + L"/delete " + cleanGuid + L" /f");
        }
    };

    auto rDev = core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" device \"" + cfg.deviceTarget + L"\"");
    auto rOsDev = core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" osdevice \"" + cfg.deviceTarget + L"\"");
    if (rDev.exitCode != 0 || rOsDev.exitCode != 0) {
        LOG_ERR(L"Failed setting device/osdevice on BCD entry " + cleanGuid);
        rollback();
        return false;
    }

    std::wstring safeLoaderPath = core::sanitizeCliArgText(cfg.loaderPath, L"\\Windows\\System32\\winload.efi");
    auto rPath = core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" path \"" + safeLoaderPath + L"\"");
    auto rSysRoot = core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" systemroot \\Windows");
    if (rPath.exitCode != 0 || rSysRoot.exitCode != 0) {
        LOG_ERR(L"Failed setting path/systemroot on BCD entry " + cleanGuid);
        rollback();
        return false;
    }

    auto rInherit = core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" inherit {bootloadersettings}");
    if (rInherit.exitCode != 0 && cfg.fallbackLocaleOnMissingInherit) {
        LOG_WARN(L"Optional inherit {bootloadersettings} failed for " + cleanGuid + L" (minimal store); setting fallback locale");
        core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" locale en-US");
    }

    if (cfg.applyWin8PlusSettings) {
        core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" allowedinmemorysettings 0x15000075");
        core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" isolatedcontext Yes");
        core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" bootmenupolicy legacy");
    }
    core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" nx OptIn");
    core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" detecthal on");

    if (!cfg.description.empty()) {
        std::wstring safeDesc = core::sanitizeCliArgText(cfg.description, L"Windows VHD (Native UEFI Boot)");
        core::runProcess(bcdStorePrefix + L"/set " + cleanGuid + L" description \"" + safeDesc + L"\"");
    }

    auto rOrder = core::runProcess(bcdStorePrefix + L"/displayorder " + cleanGuid + L" /addlast");
    if (rOrder.exitCode != 0) {
        if (cfg.requireDisplayOrderSuccess) {
            rollback();
            return false;
        }
        LOG_WARN(L"Failed adding " + cleanGuid + L" to {bootmgr} displayorder: " +
                 extractProcessDetail(rOrder));
    }
    return true;
}

bool BcdManager::loadAndParse(BcdBootMgr& outMgr, std::vector<BcdEntry>& outEntries) {
    outEntries.clear();
    outMgr = BcdBootMgr();
    currentActiveGuid_.clear();

    std::wstring resolvedCur;
    if (currentStoreType_ == StoreType::ACTIVE_SYSTEM) {
        auto curRes = runBcdEdit(L"/enum {current} /v");
        if (curRes.exitCode == 0) {
            resolvedCur = extractStrictUuid(curRes.stdoutStr);
            currentActiveGuid_ = resolvedCur;
        }
    }

    // Locale-independent + UUID-exact path: enumerate BOOTMGR and OSLOADER with /v
    auto looksLikeUnopenedStore = [&](const core::ProcessResult& r) -> bool {
        std::wstring low = core::toLower(extractProcessDetail(r));
        return low.find(L"could not be opened") != std::wstring::npos ||
               low.find(L"cannot find the file") != std::wstring::npos ||
               low.find(L"system cannot find") != std::wstring::npos ||
               low.find(L"impossible d'ouvrir") != std::wstring::npos ||
               low.find(L"fichier sp\x00E9" L"cifi\x00E9 introuvable") != std::wstring::npos ||
               low.find(L"konnte nicht ge\x00F6" L"ffnet") != std::wstring::npos ||
               low.find(L"angegebene datei nicht finden") != std::wstring::npos ||
               low.find(L"no se pudo abrir") != std::wstring::npos ||
               low.find(L"no puede encontrar el archivo") != std::wstring::npos ||
               low.find(L"kan niet worden geopend") != std::wstring::npos ||
               low.find(L"kan het opgegeven bestand niet vinden") != std::wstring::npos ||
               low.find(L"nelze otev\x0159\x00EDt") != std::wstring::npos ||
               low.find(L"syst\x00E9m nem\x016F\x017Ee nal\x00E9zt") != std::wstring::npos ||
               low.find(L"a\x00E7\x0131lamad\x0131") != std::wstring::npos ||
               low.find(L"dosyay\x0131 bulam\x0131yor") != std::wstring::npos ||
               low.find(L"\x043D\x0435 \x0443\x0434\x0430\x043B\x043E\x0441\x044C \x043E\x0442\x043A\x0440\x044B\x0442\x044C") != std::wstring::npos ||
               low.find(L"\x043D\x0435 \x0443\x0434\x0430\x0435\x0442\x0441\x044F \x043D\x0430\x0439\x0442\x0438") != std::wstring::npos ||
               low.find(L"\x958B\x3051\x307E\x305B\x3093") != std::wstring::npos ||
               low.find(L"\x898B\x3064\x304B\x308A\x307E\x305B\x3093") != std::wstring::npos ||
               low.find(L"\x65E0\x6CD5\x6253\x5F00") != std::wstring::npos ||
               low.find(L"\x627E\x4E0D\x5230") != std::wstring::npos ||
               low.find(L"\x7121\x6CD5\x958B\x555F") != std::wstring::npos ||
               low.find(L"\xC5F4 \xC218 \xC5C6\xC2B5\xB2C8\xB2E4") != std::wstring::npos ||
               low.find(L"\xCC3E\xC744 \xC218 \xC5C6\xC2B5\xB2C8\xB2E4") != std::wstring::npos ||
               low.find(L"nem nyithat\x00F3 meg") != std::wstring::npos ||
               low.find(L"nem tal\x00E1lja") != std::wstring::npos ||
               low.find(L"ei voi avata") != std::wstring::npos ||
               low.find(L"nie mo\x017Cna otworzy\x0107") != std::wstring::npos ||
               low.find(L"impossibile aprire") != std::wstring::npos ||
               low.find(L"n\x00E3o foi poss\x00EDvel abrir") != std::wstring::npos ||
               low.find(L"\x043D\x0435 \x0432\x0434\x0430\x043B\x043E\x0441\x044F \x0432\x0456\x0434\x043A\x0440\x0438\x0442\x0438") != std::wstring::npos ||
               low.find(L"\x03B4\x03B5\x03BD \x03AE\x03C4\x03B1\x03BD \x03B4\x03C5\x03BD\x03B1\x03C4\x03CC \x03C4\x03BF \x03AC\x03BD\x03BF\x03B9\x03B3\x03BC\x03B1") != std::wstring::npos;
    };

    auto bmRes = runBcdEdit(L"/enum BOOTMGR /v");
    if (bmRes.exitCode == 0) {
        auto osRes = runBcdEdit(L"/enum OSLOADER /v");
        if (osRes.exitCode == 0) {
            parseEnumOutput(bmRes.stdoutStr, osRes.stdoutStr, outMgr, outEntries, resolvedCur);
            LOG_INFO(L"Parsed BCD: " + std::to_wstring(outEntries.size()) + L" boot loader entries.");
            return true;
        }
        if (!looksLikeUnopenedStore(osRes)) {
            // A valid 0-entry BCD store has {bootmgr} without any OSLOADER entries; some bcdedit builds exit non-zero on empty OSLOADER
            parseEnumOutput(bmRes.stdoutStr, L"", outMgr, outEntries, resolvedCur);
            LOG_INFO(L"Parsed clean 0-entry BCD store ({bootmgr} present, 0 OSLOADER entries).");
            return true;
        }
        LOG_WARN(L"bcdedit /enum OSLOADER /v failed (exit=" + std::to_wstring(osRes.exitCode) + L"); trying full /enum fallback");
    }

    // Fallback sequence if BOOTMGR /v query failed
    auto res = runBcdEdit(L"/enum /v");
    if (res.exitCode != 0 && !looksLikeUnopenedStore(res)) res = runBcdEdit(L"/enum");
    if (res.exitCode != 0 && !looksLikeUnopenedStore(res)) res = runBcdEdit(L"/enum all /v");
    if (res.exitCode != 0 && !looksLikeUnopenedStore(res)) res = runBcdEdit(L"/enum all");
    if (res.exitCode != 0) {
        LOG_ERR(L"bcdedit /enum failed: " + extractProcessDetail(res));
        return false;
    }

    parseEnumAllOutput(res.stdoutStr, outMgr, outEntries, resolvedCur);
    LOG_INFO(L"Parsed BCD (fallback): " + std::to_wstring(outEntries.size()) + L" boot loader entries.");
    return true;
}

bool BcdManager::addVhdxBootEntry(const std::wstring& description,
                                  const std::wstring& vhdRelativePath,
                                  bool useLocate,
                                  wchar_t fixedDriveLetter,
                                  std::wstring& outNewGuid,
                                  bool isWindows7)
{
    resetBackupErrorState();
    outNewGuid.clear();

    std::wstring devTarget;
    if (!buildVhdDeviceTarget(vhdRelativePath, useLocate, fixedDriveLetter, devTarget)) {
        LOG_ERR(L"Invalid VHD relative path for BCD entry: '" + vhdRelativePath + L"'");
        return false;
    }

    std::wstring desc = sanitizeDescription(description);
    if (desc.empty()) desc = L"Windows VHDX";

    if (!autoBackup()) return false;

    std::wstring createCmd = L"/create /d \"" + desc + L"\" /application osloader";
    auto res = runBcdEdit(createCmd);
    if (res.exitCode != 0) {
        LOG_ERR(L"Failed to create OS loader BCD entry: " + extractProcessDetail(res));
        return false;
    }

    std::wstring guid = extractStrictUuid(res.stdoutStr);
    if (guid.empty()) {
        LOG_ERR(L"Failed to extract new entry GUID from bcdedit output: " + res.stdoutStr);
        return false;
    }

    LOG_INFO(L"Created new BCD entry GUID: " + guid);

    BcdBootMgr preMgr;
    std::vector<BcdEntry> preEntries;
    bool hadPreState = loadAndParse(preMgr, preEntries);

    bool targetIsEfi = (currentStoreType_ == StoreType::EXTERNAL_EFI && !currentExternalIsMbr_);
    if (!targetIsEfi && currentStoreType_ == StoreType::CUSTOM_FILE) {
        bool inferredFromStore = false;
        if (hadPreState) {
            auto bmRes = runBcdEdit(L"/enum BOOTMGR /v");
            std::wstring bmLow = core::toLower(bmRes.stdoutStr);
            if (bmLow.find(L"bootmgfw.efi") != std::wstring::npos) {
                targetIsEfi = true;
                inferredFromStore = true;
            } else if (bmLow.find(L"\\bootmgr") != std::wstring::npos) {
                targetIsEfi = false;
                inferredFromStore = true;
            } else {
                for (const auto& pe : preEntries) {
                    std::wstring pLow = core::toLower(pe.path);
                    if (core::hasExtensionIgnoreCase(pLow, L".efi")) {
                        targetIsEfi = true;
                        inferredFromStore = true;
                        break;
                    }
                    if (core::hasExtensionIgnoreCase(pLow, L".exe")) {
                        targetIsEfi = false;
                        inferredFromStore = true;
                        break;
                    }
                }
            }
        }
        if (!inferredFromStore) {
            std::wstring lowerStore = core::toLower(customStorePath_);
            if (lowerStore.find(L"\\efi\\") != std::wstring::npos) {
                targetIsEfi = true;
            } else if (lowerStore.find(L"\\boot\\bcd") == std::wstring::npos) {
                targetIsEfi = core::isUefiFirmware();
            }
        }
    } else if (!targetIsEfi && currentStoreType_ == StoreType::ACTIVE_SYSTEM) {
        targetIsEfi = core::isUefiFirmware();
    }

    bool useUefiLoader = targetIsEfi;
    if (isWindows7 && targetIsEfi) {
        LOG_WARN(L"Configuring Windows 7 VHD entry on a UEFI store using winload.efi; Windows 7 native UEFI VHD boot requires SP1+ and may need Legacy BIOS / CSM or Windows 8+ Boot Manager for [locate].");
    }

    VhdOsLoaderConfig cfg;
    cfg.guid = guid;
    cfg.deviceTarget = devTarget;
    cfg.loaderPath = useUefiLoader ? L"\\Windows\\System32\\winload.efi" : L"\\Windows\\System32\\winload.exe";
    cfg.applyWin8PlusSettings = !isWindows7;
    cfg.rollbackDeleteOnFailure = true;
    cfg.fallbackLocaleOnMissingInherit = true;
    cfg.requireDisplayOrderSuccess = false;

    std::wstring bcdPrefix = core::resolveSystemToolPath(L"bcdedit.exe") + L" " + getStoreArgument();
    if (!configureVhdOsLoaderEntry(bcdPrefix, cfg)) {
        return false;
    }

    // If the store previously had no {bootmgr} default entry or a dangling default GUID, make the new entry {default}
    bool shouldSetDefault = false;
    if (hadPreState) {
        std::wstring defLow = core::toLower(core::trim(preMgr.defaultGuid));
        if (defLow.empty()) {
            shouldSetDefault = true;
        } else {
            bool foundDef = false;
            for (const auto& pe : preEntries) {
                if (pe.isDefault ||
                    core::toLower(core::trim(pe.identifier)) == defLow ||
                    (pe.isCurrent && defLow == L"{current}")) {
                    foundDef = true;
                    break;
                }
            }
            if (!foundDef) {
                shouldSetDefault = true;
            }
        }
    }
    if (shouldSetDefault) {
        if (runBcdEdit(L"/default " + guid).exitCode == 0) {
            LOG_INFO(L"Initialized {bootmgr} default entry to added VHDX: " + guid);
        }
    }

    outNewGuid = guid;
    LOG_INFO(L"Successfully configured " + std::wstring(isWindows7 ? L"Windows 7 VHD" : L"VHDX") + L" boot entry: " + guid);
    return true;
}

bool BcdManager::updateEntryDescription(const std::wstring& guid, const std::wstring& newDescription) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    std::wstring safeDesc = sanitizeDescription(newDescription);
    if (safeDesc.empty()) return false;
    if (!autoBackup()) return false;
    auto res = runBcdEdit(L"/set " + cleanGuid + L" description \"" + safeDesc + L"\"");
    return res.exitCode == 0;
}

bool BcdManager::updateEntryDevice(const std::wstring& guid, const std::wstring& vhdRelativePath, bool useLocate, wchar_t driveLetter) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    std::wstring devTarget;
    if (!buildVhdDeviceTarget(vhdRelativePath, useLocate, driveLetter, devTarget)) {
        LOG_ERR(L"Invalid VHD path passed to updateEntryDevice: " + vhdRelativePath);
        return false;
    }

    // Capture previous `device` value using localized key splitting before updating device/osdevice
    std::wstring prevDevice;
    std::wstring prevOsDeviceFallback;
    auto prevRes = runBcdEdit(L"/enum " + cleanGuid + L" /v");
    if (prevRes.exitCode == 0) {
        std::wstringstream pss(prevRes.stdoutStr);
        std::wstring ln;
        while (std::getline(pss, ln)) {
            std::wstring tr = core::trim(ln);
            size_t sp = findBcdColumnSplit(tr);
            if (sp == std::wstring::npos) continue;
            std::wstring key = core::trim(tr.substr(0, sp));
            std::wstring val = core::trim(tr.substr(sp));
            if (isBcdDeviceKey(key) && !val.empty()) {
                prevDevice = val;
                break;
            }
            if (isBcdOsDeviceKey(key) && prevOsDeviceFallback.empty() && !val.empty()) {
                prevOsDeviceFallback = val;
            }
        }
        if (prevDevice.empty()) prevDevice = prevOsDeviceFallback;
    }

    if (!autoBackup()) return false;
    auto r1 = runBcdEdit(L"/set " + cleanGuid + L" device \"" + devTarget + L"\"");
    if (r1.exitCode != 0) {
        LOG_ERR(L"Failed updating BCD entry device for " + cleanGuid + L": " + extractProcessDetail(r1));
        return false;
    }
    auto r2 = runBcdEdit(L"/set " + cleanGuid + L" osdevice \"" + devTarget + L"\"");
    if (r2.exitCode != 0) {
        LOG_ERR(L"Failed updating BCD entry osdevice for " + cleanGuid + L"; attempting device rollback");
        std::wstring safePrevDev = core::sanitizeCliArgText(prevDevice);
        if (!safePrevDev.empty()) {
            runBcdEdit(L"/set " + cleanGuid + L" device \"" + safePrevDev + L"\"");
        }
        return false;
    }
    if (!core::hasExtensionIgnoreCase(vhdRelativePath, L".vhd")) {
        runBcdEdit(L"/set " + cleanGuid + L" allowedinmemorysettings 0x15000075");
        runBcdEdit(L"/set " + cleanGuid + L" isolatedcontext Yes");
    }
    return true;
}

bool BcdManager::toggleDetectHal(const std::wstring& guid, bool enable) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    if (!autoBackup()) return false;
    auto res = runBcdEdit(L"/set " + cleanGuid + L" detecthal " + (enable ? L"on" : L"off"));
    return res.exitCode == 0;
}

bool BcdManager::toggleBootMenuPolicy(const std::wstring& guid, BootMenuPolicy policy) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    if (!autoBackup()) return false;
    std::wstring val = (policy == BootMenuPolicy::LEGACY) ? L"legacy" : L"standard";
    auto res = runBcdEdit(L"/set " + cleanGuid + L" bootmenupolicy " + val);
    return res.exitCode == 0;
}

bool BcdManager::deleteEntry(const std::wstring& guid) {
    resetBackupErrorState();
    std::wstring cleanGuid = core::trim(guid);
    if (!isValidIdentifier(cleanGuid) || isProtectedIdentifier(cleanGuid, currentActiveGuid_)) {
        LOG_ERR(L"Refusing to delete invalid or protected entry: " + cleanGuid);
        return false;
    }
    if (currentStoreType_ == StoreType::ACTIVE_SYSTEM) {
        if (currentActiveGuid_.empty()) {
            auto curRes = runBcdEdit(L"/enum {current} /v");
            if (curRes.exitCode == 0) {
                currentActiveGuid_ = extractStrictUuid(curRes.stdoutStr);
                if (isProtectedIdentifier(cleanGuid, currentActiveGuid_)) {
                    LOG_ERR(L"Refusing to delete currently active OS entry: " + cleanGuid);
                    return false;
                }
            }
        }
        if (_wcsicmp(cleanGuid.c_str(), L"{default}") == 0) {
            auto defRes = runBcdEdit(L"/enum {default} /v");
            if (defRes.exitCode == 0) {
                std::wstring defUuid = extractStrictUuid(defRes.stdoutStr);
                if (!currentActiveGuid_.empty() && !defUuid.empty() &&
                    _wcsicmp(defUuid.c_str(), currentActiveGuid_.c_str()) == 0) {
                    LOG_ERR(L"Refusing to delete {default} because it resolves to currently active OS entry: " + currentActiveGuid_);
                    return false;
                }
            }
        }
    }
    if (!autoBackup()) return false;
    // /f allows deleting designated well-known / {default} entries once protected IDs are excluded
    auto res = runBcdEdit(L"/delete " + cleanGuid + L" /f");
    return res.exitCode == 0;
}

bool BcdManager::copyEntry(const std::wstring& sourceGuid, const std::wstring& newDescription, std::wstring& outNewGuid) {
    resetBackupErrorState();
    outNewGuid.clear();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(sourceGuid, cleanGuid)) return false;
    std::wstring safeDesc = sanitizeDescription(newDescription);
    if (safeDesc.empty()) return false;

    if (!autoBackup()) return false;
    std::wstring cmd = L"/copy " + cleanGuid + L" /d \"" + safeDesc + L"\"";
    auto res = runBcdEdit(cmd);
    if (res.exitCode != 0) return false;

    std::wstring copied = extractStrictUuid(res.stdoutStr);
    if (!copied.empty()) {
        outNewGuid = copied;
        return true;
    }
    return false;
}

bool BcdManager::setDisplayOrder(const std::vector<std::wstring>& orderedGuids) {
    resetBackupErrorState();
    if (orderedGuids.empty()) return false;
    std::wstring cmd = L"/displayorder";
    for (const auto& g : orderedGuids) {
        std::wstring trimmed = core::trim(g);
        if (!isValidIdentifier(trimmed) || isBootMgrAlias(trimmed) ||
            _wcsicmp(trimmed.c_str(), L"{fwbootmgr}") == 0 ||
            _wcsicmp(trimmed.c_str(), kFwBootMgrUuid) == 0) {
            return false;
        }
        cmd += L" " + trimmed;
    }
    if (!autoBackup()) return false;
    auto res = runBcdEdit(cmd);
    return res.exitCode == 0;
}

bool BcdManager::setDefaultEntry(const std::wstring& guid) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    if (!autoBackup()) return false;
    auto res = runBcdEdit(L"/default " + cleanGuid);
    return res.exitCode == 0;
}

bool BcdManager::setTimeout(uint32_t seconds) {
    resetBackupErrorState();
    if (!autoBackup()) return false;
    auto res = runBcdEdit(L"/timeout " + std::to_wstring(seconds));
    return res.exitCode == 0;
}

bool BcdManager::setFastPreBootMenu() {
    resetBackupErrorState();
    if (!autoBackup()) return false;
    // In Windows 8/10/11, setting bootmenupolicy legacy on {default} enables classic text-mode pre-boot menu
    auto res = runBcdEdit(L"/set {default} bootmenupolicy legacy");
    if (res.exitCode != 0) {
        BcdBootMgr mgr;
        std::vector<BcdEntry> entries;
        if (loadAndParse(mgr, entries)) {
            if (!mgr.defaultGuid.empty() &&
                _wcsicmp(mgr.defaultGuid.c_str(), L"{default}") != 0 &&
                isValidIdentifier(mgr.defaultGuid) &&
                !isNonOsBootTarget(mgr.defaultGuid)) {
                res = runBcdEdit(L"/set " + mgr.defaultGuid + L" bootmenupolicy legacy");
            }
            if (res.exitCode != 0) {
                for (const auto& ent : entries) {
                    if (ent.isDefault && isValidIdentifier(ent.identifier) && !isNonOsBootTarget(ent.identifier)) {
                        res = runBcdEdit(L"/set " + ent.identifier + L" bootmenupolicy legacy");
                        break;
                    }
                }
            }
            if (res.exitCode != 0 && entries.size() == 1 && !entries[0].isRamdisk &&
                isValidIdentifier(entries[0].identifier) && !isNonOsBootTarget(entries[0].identifier)) {
                res = runBcdEdit(L"/set " + entries[0].identifier + L" bootmenupolicy legacy");
            }
        }
    }
    return res.exitCode == 0;
}

bool BcdManager::setOneShotBoot(const std::wstring& guid) {
    resetBackupErrorState();
    std::wstring cleanGuid;
    if (!validateMutableEntryId(guid, cleanGuid)) return false;
    if (!autoBackup()) return false;
    auto res = runBcdEdit(L"/bootsequence " + cleanGuid);
    return res.exitCode == 0;
}

bool BcdManager::triggerReboot() {
    LOG_INFO(L"Triggering clean Windows reboot...");
    StoreSelectionSnapshot prevSnap = getStoreSelection();

    closeCurrentStore();
    core::EmergencyRegistry::instance().teardownAll();
    core::Logger::instance().flush();
    auto flushAllMountedVolumes = []() {
        DWORD drives = GetLogicalDrives();
        for (int di = 2; di < 26; ++di) {
            if (!(drives & (1u << di))) continue;
            wchar_t dl = static_cast<wchar_t>(L'A' + di);
            wchar_t root[4] = { dl, L':', L'\\', L'\0' };
            UINT dt = GetDriveTypeW(root);
            if (dt == DRIVE_FIXED || dt == DRIVE_REMOVABLE) {
                disk::flushVolumeWriteCache(dl);
            }
        }
    };
    flushAllMountedVolumes();
    core::acquirePrivileges();

    auto sysInfo = core::detectEnvironment();
    if (sysInfo.isWinPE) {
        LOG_INFO(L"WinPE environment: invoking wpeutil.exe reboot");
        auto wpeRes = core::runProcess(core::resolveSystemToolPath(L"wpeutil.exe") + L" reboot");
        if (wpeRes.exitCode == 0) {
            rebootPending_ = true;
            return true;
        }
        LOG_WARN(L"wpeutil.exe reboot failed (exit=" + std::to_wstring(wpeRes.exitCode) + L"), falling back to ExitWindowsEx");
    }

    const DWORD reason = SHTDN_REASON_MAJOR_OPERATINGSYSTEM |
                         SHTDN_REASON_MINOR_RECONFIG |
                         SHTDN_REASON_FLAG_PLANNED;

    if (!sysInfo.isWinPE) {
        wchar_t msg[] = L"vhdbootmgr rebooting into target VHDX";
        if (InitiateSystemShutdownExW(nullptr, msg, 0, TRUE, TRUE, reason)) {
            rebootPending_ = true;
            return true;
        }
        LOG_WARN(L"InitiateSystemShutdownExW failed (" + std::to_wstring(GetLastError()) + L"), trying ExitWindowsEx...");
    }

    if (ExitWindowsEx(EWX_REBOOT | EWX_FORCEIFHUNG, reason)) {
        rebootPending_ = true;
        return true;
    }

    LOG_WARN(L"ExitWindowsEx failed (" + std::to_wstring(GetLastError()) + L"), falling back to shutdown.exe /r /t 0 /f");
    auto shRes = core::runProcess(core::resolveSystemToolPath(L"shutdown.exe") + L" /r /t 0 /f");
    if (shRes.exitCode == 0) {
        rebootPending_ = true;
        return true;
    }

    // Last-resort kernel reboot for stripped WinPE / WinRE lacking wpeutil.exe and shutdown.exe
    core::Logger::instance().flush();
    flushAllMountedVolumes();
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        using PFN_NtShutdownSystem = LONG (NTAPI*)(ULONG);
        auto pNtShutdown = reinterpret_cast<PFN_NtShutdownSystem>(
            reinterpret_cast<void*>(GetProcAddress(hNtdll, "NtShutdownSystem")));
        if (pNtShutdown && pNtShutdown(1 /* ShutdownReboot */) >= 0) {
            rebootPending_ = true;
            return true;
        }
    }

    // Best-effort restore previously selected store when reboot fails
    if (prevSnap.type != StoreType::ACTIVE_SYSTEM) {
        restoreStoreSelection(prevSnap);
    }

    LOG_ERR(L"All reboot attempts failed (shutdown exit=" + std::to_wstring(shRes.exitCode) + L")");
    return false;
}

} // namespace bcd
