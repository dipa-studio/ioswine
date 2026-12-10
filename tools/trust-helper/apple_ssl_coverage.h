#pragma once

extern "C" {
#include "trust_request.h"  // The decoder's definition; never serialize its C layout.
}

namespace ioswine::trust {

enum class AppleStatus { not_decoded, invalid_input, unsupported_policy };
enum class AppleAnchors { unknown, explicit_only, additive, system };
enum class Attribute { absent, unsupported, matches, mismatches };

struct AppleCoverage {
    // This is inspection, not a completed certificate evaluation. No trust verdict exists.
    AppleStatus status = AppleStatus::not_decoded;
    AppleAnchors anchors = AppleAnchors::unknown;
    bool keychains_allowed = false;
    uint32_t remaining_options = 0;  // Starts with every present option, including false booleans.
    Attribute key_usage = Attribute::absent;
    Attribute leaf_eku = Attribute::absent;  // ExtendedKeyUsage only, not ServerAuthEKU.
    // Certificate lifetime against each supplied schedule, before trust-source selection.
    Attribute system_period_if_applicable = Attribute::absent;
    Attribute other_period_if_applicable = Attribute::absent;
};

// Call with the status and the same unmodified, caller-owned decoder output.
// It retains all raw options/values; the returned report supplements, never replaces it.
AppleCoverage inspect_apple_ssl(trust_decode status, const trust_request& request);

}  // namespace ioswine::trust
