#include "os/unattend.hpp"
#include "core/logger.hpp"
#include "core/sysinfo.hpp"
#include "core/utils.hpp"

#include <windows.h>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <cwctype>

namespace unattend {

static std::wstring escapeXml(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t ch = s[i];
        // Strip unpaired UTF-16 surrogates so UTF-8 XML 1.0 remains strictly well-formed
        if (IS_HIGH_SURROGATE(ch)) {
            if (i + 1 < s.size() && IS_LOW_SURROGATE(s[i + 1])) {
                out += ch;
                out += s[++i];
            }
            continue;
        }
        if (IS_LOW_SURROGATE(ch)) continue;
        // Strip XML 1.0 illegal control characters (allow only \t, \n, \r and >= 0x20)
        if (ch < 0x20 && ch != L'\t' && ch != L'\n' && ch != L'\r') continue;
        if (ch == 0xFFFE || ch == 0xFFFF) continue;
        switch (ch) {
        case L'&':  out += L"&amp;";  break;
        case L'<':  out += L"&lt;";   break;
        case L'>':  out += L"&gt;";   break;
        case L'"':  out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default:    out += ch;        break;
        }
    }
    return out;
}

static std::wstring sanitizeUnattendComputerName(const std::wstring& rawName) {
    std::wstring clean;
    for (wchar_t ch : rawName) {
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'-') {
            clean += ch;
        } else if (ch == L' ' || ch == L'_') {
            clean += L'-';
        }
    }
    while (!clean.empty() && clean.front() == L'-') clean.erase(0, 1);
    while (!clean.empty() && clean.back() == L'-') clean.pop_back();
    if (clean.size() > 15) clean.resize(15);
    while (!clean.empty() && clean.back() == L'-') clean.pop_back();
    return clean;
}

static void appendComponentOpen(std::wstringstream& xml,
                                const wchar_t* indent,
                                const wchar_t* componentName,
                                const std::wstring& escArch) {
    xml << indent << L"<component name=\"" << componentName
        << L"\" processorArchitecture=\"" << escArch
        << L"\" publicKeyToken=\"31bf3856ad364e35\" language=\"neutral\" versionScope=\"nonSxS\""
        << L" xmlns:wcm=\"http://schemas.microsoft.com/WMIConfig/2002/State\""
        << L" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">\n";
}

static void appendUserAccounts(std::wstringstream& xml,
                               const std::wstring& accountName,
                               const std::wstring& password,
                               const std::wstring& adminGroup,
                               const wchar_t* description) {
    xml << L"      <UserAccounts>\n";
    if (_wcsicmp(accountName.c_str(), L"Administrator") == 0) {
        // Built-in Administrator account uses AdministratorPassword (cannot be in LocalAccounts)
        xml << L"        <AdministratorPassword>\n";
        xml << L"          <Value>" << escapeXml(password) << L"</Value>\n";
        xml << L"          <PlainText>true</PlainText>\n";
        xml << L"        </AdministratorPassword>\n";
    } else {
        xml << L"        <LocalAccounts>\n";
        xml << L"          <LocalAccount wcm:action=\"add\">\n";
        xml << L"            <Password>\n";
        xml << L"              <Value>" << escapeXml(password) << L"</Value>\n";
        xml << L"              <PlainText>true</PlainText>\n";
        xml << L"            </Password>\n";
        xml << L"            <Description>" << description << L"</Description>\n";
        xml << L"            <DisplayName>" << escapeXml(accountName) << L"</DisplayName>\n";
        xml << L"            <Group>" << escapeXml(adminGroup) << L"</Group>\n";
        xml << L"            <Name>" << escapeXml(accountName) << L"</Name>\n";
        xml << L"          </LocalAccount>\n";
        xml << L"        </LocalAccounts>\n";
    }
    xml << L"      </UserAccounts>\n";
}

bool UnattendGenerator::hasComputerUserNameCollision(const std::wstring& computerName,
                                                     const std::wstring& adminUsername) {
    std::wstring c = core::trim(computerName);
    std::wstring u = core::trim(adminUsername);
    return !c.empty() && !u.empty() && core::equalsIgnoreCase(c, u);
}

std::wstring UnattendGenerator::generateXml(const UnattendOptions& opt) {
    std::wstringstream xml;

    std::wstring arch = core::normalizeArchToken(opt.architecture);
    if (arch.empty()) {
        arch = core::normalizeArchToken(core::getHostArchitecture());
    }
    if (arch != L"amd64" && arch != L"arm64" && arch != L"x86") {
        arch = L"amd64";
    }
    std::wstring escArch = escapeXml(arch);
    std::wstring cleanComp = core::trim(opt.computerName);
    if (cleanComp.size() > 15) {
        cleanComp.resize(15);
        while (!cleanComp.empty() && cleanComp.back() == L'-') cleanComp.pop_back();
    }
    std::wstring cleanTz = core::trim(opt.timeZone);
    std::wstring cleanLanguage = core::trim(opt.language);
    std::wstring cleanAdminUser = core::trim(opt.adminUsername);
    std::wstring effUser = opt.minimalOobeLocalAccountOnly
        ? (cleanAdminUser.empty() ? L"Admin" : cleanAdminUser)
        : cleanAdminUser;
    if (hasComputerUserNameCollision(cleanComp, effUser)) {
        if (cleanComp.size() > 12) cleanComp.resize(12);
        while (!cleanComp.empty() && cleanComp.back() == L'-') cleanComp.pop_back();
        cleanComp += L"-PC";
    }
    std::wstring cleanAdminGroup = core::trim(opt.adminGroup);
    if (cleanAdminGroup.empty()) {
        // Per Windows Setup Unattend spec, <Group> must stay language-neutral English ("Administrators");
        // oobeSystem internally maps it to SID S-1-5-32-544 regardless of the ISO UI language pack.
        cleanAdminGroup = L"Administrators";
    }

    xml << L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    xml << L"<unattend xmlns=\"urn:schemas-microsoft-com:unattend\">\n";

    if (opt.minimalOobeLocalAccountOnly) {
        bool hasShellSpec = (!cleanComp.empty() || !cleanTz.empty());
        if (hasShellSpec || opt.bypassNro) {
            xml << L"  <settings pass=\"specialize\">\n";
            if (hasShellSpec) {
                appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Shell-Setup", escArch);
                if (!cleanComp.empty()) {
                    xml << L"      <ComputerName>" << escapeXml(cleanComp) << L"</ComputerName>\n";
                }
                if (!cleanTz.empty()) {
                    xml << L"      <TimeZone>" << escapeXml(cleanTz) << L"</TimeZone>\n";
                }
                xml << L"    </component>\n";
            }
            if (opt.bypassNro) {
                appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Deployment", escArch);
                xml << L"      <RunSynchronous>\n";
                xml << L"        <RunSynchronousCommand wcm:action=\"add\">\n";
                xml << L"          <Order>1</Order>\n";
                xml << L"          <Path>reg add \"HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE\" /v BypassNRO /t REG_DWORD /d 1 /f</Path>\n";
                xml << L"          <Description>Allow Offline Local Account Setup</Description>\n";
                xml << L"        </RunSynchronousCommand>\n";
                xml << L"      </RunSynchronous>\n";
                xml << L"    </component>\n";
            }
            xml << L"  </settings>\n";
        }
        xml << L"  <settings pass=\"oobeSystem\">\n";
        appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Shell-Setup", escArch);
        xml << L"      <OOBE>\n";
        xml << L"        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>\n";
        xml << L"      </OOBE>\n";
        appendUserAccounts(xml, effUser, opt.adminPassword, cleanAdminGroup, L"Local Administrator");
        xml << L"    </component>\n";
        if (!cleanLanguage.empty()) {
            std::wstring escLang = escapeXml(cleanLanguage);
            appendComponentOpen(xml, L"    ", L"Microsoft-Windows-International-Core", escArch);
            xml << L"      <InputLocale>" << escLang << L"</InputLocale>\n";
            xml << L"      <SystemLocale>" << escLang << L"</SystemLocale>\n";
            xml << L"      <UILanguage>" << escLang << L"</UILanguage>\n";
            xml << L"      <UserLocale>" << escLang << L"</UserLocale>\n";
            xml << L"    </component>\n";
        }
        xml << L"  </settings>\n";
        xml << L"</unattend>\n";
        return xml.str();
    }

    // 1. Specialize Pass (omit empty components / pass)
    bool hasShellSpecialize = (!cleanComp.empty() || !cleanTz.empty());
    if (hasShellSpecialize || opt.bypassNro) {
        xml << L"  <settings pass=\"specialize\">\n";
        if (hasShellSpecialize) {
            appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Shell-Setup", escArch);
            if (!cleanComp.empty()) {
                xml << L"      <ComputerName>" << escapeXml(cleanComp) << L"</ComputerName>\n";
            }
            if (!cleanTz.empty()) {
                xml << L"      <TimeZone>" << escapeXml(cleanTz) << L"</TimeZone>\n";
            }
            xml << L"    </component>\n";
        }
        // Run BypassNRO in specialize pass when requested so it takes effect BEFORE OOBE runs
        if (opt.bypassNro) {
            appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Deployment", escArch);
            xml << L"      <RunSynchronous>\n";
            xml << L"        <RunSynchronousCommand wcm:action=\"add\">\n";
            xml << L"          <Order>1</Order>\n";
            xml << L"          <Path>reg add \"HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\OOBE\" /v BypassNRO /t REG_DWORD /d 1 /f</Path>\n";
            xml << L"          <Description>Allow Offline Local Account Setup</Description>\n";
            xml << L"        </RunSynchronousCommand>\n";
            xml << L"      </RunSynchronous>\n";
            xml << L"    </component>\n";
        }
        xml << L"  </settings>\n";
    }

    // 2. oobeSystem Pass (omit empty components/pass when specialize-only settings are used)
    bool hasAutoLogon = (opt.autoLogon && !cleanAdminUser.empty());
    bool hasUserAccounts = !cleanAdminUser.empty();
    bool hasOobeNetworkLoc = (!opt.isWindows11 && !opt.omitNetworkLocation &&
                              (opt.hideEula || opt.hidePrivacyScreens || opt.bypassNro || opt.hideWirelessSetup));
    bool hasOobeFlags = (opt.hideEula || opt.hidePrivacyScreens || opt.bypassNro ||
                         opt.hideWirelessSetup || hasOobeNetworkLoc);
    bool hasShellOobe = (hasAutoLogon || hasUserAccounts || hasOobeFlags);

    if (hasShellOobe || !cleanLanguage.empty()) {
        xml << L"  <settings pass=\"oobeSystem\">\n";
        if (hasShellOobe) {
            appendComponentOpen(xml, L"    ", L"Microsoft-Windows-Shell-Setup", escArch);

            // AutoLogon
            if (hasAutoLogon) {
                uint32_t effectiveCount = (opt.autoLogonCount > 0) ? opt.autoLogonCount : 1U;
                xml << L"      <AutoLogon>\n";
                xml << L"        <Password>\n";
                xml << L"          <Value>" << escapeXml(opt.adminPassword) << L"</Value>\n";
                xml << L"          <PlainText>true</PlainText>\n";
                xml << L"        </Password>\n";
                xml << L"        <Enabled>true</Enabled>\n";
                xml << L"        <LogonCount>" << effectiveCount << L"</LogonCount>\n";
                xml << L"        <Username>" << escapeXml(cleanAdminUser) << L"</Username>\n";
                xml << L"      </AutoLogon>\n";
            }

            // OOBE Settings
            if (hasOobeFlags) {
                xml << L"      <OOBE>\n";
                if (opt.hideEula) {
                    xml << L"        <HideEULAPage>true</HideEULAPage>\n";
                    xml << L"        <HideOEMRegistrationScreen>true</HideOEMRegistrationScreen>\n";
                }
                if (opt.hidePrivacyScreens) {
                    xml << L"        <ProtectYourPC>3</ProtectYourPC>\n";
                }
                if (opt.bypassNro) {
                    xml << L"        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>\n";
                }
                if (opt.hideWirelessSetup) {
                    xml << L"        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>\n";
                }
                if (hasOobeNetworkLoc) {
                    xml << L"        <NetworkLocation>Work</NetworkLocation>\n";
                }
                xml << L"      </OOBE>\n";
            }

            // User Accounts
            if (hasUserAccounts) {
                appendUserAccounts(xml, cleanAdminUser, opt.adminPassword, cleanAdminGroup, L"Administrator");
            }

            xml << L"    </component>\n";
        }
        if (!cleanLanguage.empty()) {
            std::wstring escLang = escapeXml(cleanLanguage);
            appendComponentOpen(xml, L"    ", L"Microsoft-Windows-International-Core", escArch);
            xml << L"      <InputLocale>" << escLang << L"</InputLocale>\n";
            xml << L"      <SystemLocale>" << escLang << L"</SystemLocale>\n";
            xml << L"      <UILanguage>" << escLang << L"</UILanguage>\n";
            xml << L"      <UserLocale>" << escLang << L"</UserLocale>\n";
            xml << L"    </component>\n";
        }
        xml << L"  </settings>\n";
    }
    xml << L"</unattend>\n";

    return xml.str();
}

bool UnattendGenerator::injectIntoVhd(wchar_t vhdDriveLetter, const UnattendOptions& options) {
    if (!core::isAsciiDriveLetter(vhdDriveLetter)) {
        LOG_ERR(L"injectIntoVhd aborted: invalid drive letter.");
        return false;
    }
    wchar_t upperDrive = static_cast<wchar_t>(towupper(static_cast<wint_t>(vhdDriveLetter)));
    std::wstring winDir = std::wstring(1, upperDrive) + L":\\Windows";
    if (core::isWinPeRamdiskPath(winDir)) {
        LOG_ERR(L"injectIntoVhd blocked on WinPE RAMDisk target: " + winDir);
        return false;
    }
    std::error_code ecWin;
    if (!std::filesystem::is_directory(winDir, ecWin) || ecWin) {
        LOG_ERR(L"injectIntoVhd aborted: Windows directory not found at " + winDir);
        return false;
    }

    LOG_INFO(L"Injecting unattend.xml into " + std::wstring(1, upperDrive) + L":");

    std::wstring pantherDir = winDir + L"\\Panther";
    std::error_code ecDir;
    std::filesystem::create_directories(pantherDir, ecDir);
    if (ecDir || !std::filesystem::is_directory(pantherDir, ecDir)) {
        LOG_ERR(L"Failed to create Panther directory: " + pantherDir);
        return false;
    }

    UnattendOptions sanitizedOpts = options;
    if (!sanitizedOpts.computerName.empty()) {
        sanitizedOpts.computerName = sanitizeUnattendComputerName(sanitizedOpts.computerName);
    }
    std::wstring xmlPath = pantherDir + L"\\unattend.xml";
    std::wstring content = generateXml(sanitizedOpts);

    // Encode UTF-8 in memory BEFORE clearing file attributes or truncating any existing unattend.xml
    int needed = WideCharToMultiByte(CP_UTF8, 0, content.c_str(), static_cast<int>(content.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        LOG_ERR(L"UTF-8 conversion failed for unattend.xml (" + std::to_wstring(GetLastError()) + L")");
        return false;
    }
    std::string utf8Str(static_cast<size_t>(needed), '\0');
    int writtenConv = WideCharToMultiByte(CP_UTF8, 0, content.c_str(), static_cast<int>(content.size()),
                                          &utf8Str[0], needed, nullptr, nullptr);
    if (writtenConv <= 0) {
        LOG_ERR(L"UTF-8 encoding failed for unattend.xml (" + std::to_wstring(GetLastError()) + L")");
        return false;
    }

    DWORD prevAttrs = GetFileAttributesW(xmlPath.c_str());
    std::wstring tempXmlPath = xmlPath + L".tmp_" + std::to_wstring(GetCurrentProcessId());
    DeleteFileW(tempXmlPath.c_str());

    std::ofstream out(std::filesystem::path(tempXmlPath), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        LOG_ERR(L"Failed to open temp unattend.xml staging file: " + tempXmlPath);
        return false;
    }

    out.write(utf8Str.data(), static_cast<std::streamsize>(utf8Str.size()));
    out.flush();
    bool writeOk = !out.fail();
    out.close();
    writeOk = writeOk && !out.fail();

    if (!writeOk) {
        std::error_code ecDel;
        std::filesystem::remove(tempXmlPath, ecDel);
        LOG_ERR(L"Failed writing unattend.xml contents cleanly (preserved existing target if any): " + tempXmlPath);
        return false;
    }

    constexpr DWORD kClearAttrs = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
    if (prevAttrs != INVALID_FILE_ATTRIBUTES && (prevAttrs & kClearAttrs)) {
        SetFileAttributesW(xmlPath.c_str(), FILE_ATTRIBUTE_NORMAL);
    }
    if (!MoveFileExW(tempXmlPath.c_str(), xmlPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD mvErr = GetLastError();
        std::error_code ecDel;
        std::filesystem::remove(tempXmlPath, ecDel);
        if (prevAttrs != INVALID_FILE_ATTRIBUTES) {
            SetFileAttributesW(xmlPath.c_str(), prevAttrs);
        }
        LOG_ERR(L"Failed committing unattend.xml (" + core::formatWin32ErrorSummary(mvErr) + L")");
        return false;
    }

    LOG_INFO(L"unattend.xml written successfully to: " + xmlPath);
    return true;
}

} // namespace unattend
