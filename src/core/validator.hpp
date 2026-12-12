#pragma once

#include <string>
#include <vector>

namespace core {

/// Result of a single pre-flight VHDX boot-readiness check.
struct ValidationItem {
    std::wstring checkName;
    bool passed = false;
    bool isCritical = false; // If critical and failed, blocks boot / entry creation
    std::wstring details;
};

/// Aggregated pre-flight validation report for a target VHD/VHDX image.
struct PreFlightReport {
    std::wstring targetVhdxPath;
    bool overallPass = true;
    std::vector<ValidationItem> items;
};

/// Runs native-boot readiness checks (NTFS host, writability, expansion space, BitLocker, parent chain, auto-locate collisions).
class PreFlightValidator {
public:
    static PreFlightReport validateVhdx(const std::wstring& vhdxPath);
};

} // namespace core
