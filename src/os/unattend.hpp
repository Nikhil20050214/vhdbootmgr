#pragma once

#include <string>
#include <cstdint>

namespace unattend {

/// Configuration options for generating Windows unattended setup XML.
struct UnattendOptions {
    std::wstring adminUsername = L"Admin";
    std::wstring adminPassword = L"";
    bool autoLogon = true;
    uint32_t autoLogonCount = 999;
    bool bypassNro = true;               // Skip MS Account requirement
    bool hideEula = true;
    bool hidePrivacyScreens = true;
    bool hideWirelessSetup = true;
    std::wstring computerName = L"";     // Empty for random
    std::wstring timeZone = L"UTC";      // e.g. "Pacific Standard Time", "UTC"
    std::wstring language = L"";         // Optional UI language tag (e.g. "en-US"); empty keeps ISO default
    std::wstring architecture = L"amd64";// amd64, x86, arm64
    bool isWindows11 = true;             // Enables Windows 11-specific OOBE bypasses
    bool omitNetworkLocation = true;     // Deprecated on Windows 10+; set false only for Windows 7
    bool minimalOobeLocalAccountOnly = false; // Win11 24H2+ (26100+): oobeSystem-only <LocalAccounts> keeping OOBE interactive
    std::wstring adminGroup = L"Administrators"; // Override for localized non-English ISOs if needed
};

/// Generates and writes UTF-8 Windows\Panther\unattend.xml files for offline installations.
class UnattendGenerator {
public:
    /// Return true if non-empty computerName equals adminUsername (causes Setup SAM collision).
    static bool hasComputerUserNameCollision(const std::wstring& computerName, const std::wstring& adminUsername);
    /// Build XML 1.0 unattend document content matching options.
    static std::wstring generateXml(const UnattendOptions& options);
    /// Write generated unattend.xml into <vhdDriveLetter>:\Windows\Panther\unattend.xml.
    static bool injectIntoVhd(wchar_t vhdDriveLetter, const UnattendOptions& options);
};

} // namespace unattend
