#pragma once

#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace ioswine::trust {

using Certificate = std::vector<unsigned char>;  // One DER certificate.
using Certificates = std::vector<Certificate>;

// This locally defined profile is not an alias for Apple's SSL server OID.
inline constexpr char offline_server_auth[] = "ioswine.offline-server-auth.v1";
enum class AnchorMode { unspecified, system, custom_only, additive };

struct Request {
    std::string policy;
    // Any additional policy, option or trust-setting requirement is unsupported.
    // Preserve its presence, even when the supplied value is false or empty.
    std::vector<std::string> additional_requirements;
    std::string reference_name;
    double cf_verify_date = std::numeric_limits<double>::quiet_NaN();
    AnchorMode anchor_mode = AnchorMode::unspecified;
    Certificates presented;  // Leaf first; none of these establish trust.
    std::optional<Certificates> anchors;  // Missing is distinct from present but empty.
};

enum class Status {
    invalid_request, unsupported_policy, system_store_unavailable, unsupported_anchor,
    backend_error, rejected, accepted
};

struct Result {
    Status status = Status::backend_error;
    // OpenSSL X509_V_ERR_* and zero-based chain depth for a certificate rejection.
    // These are not Apple OSStatus values.
    int verify_error = 0;
    int error_depth = -1;
    Certificates verified_chain = {};  // Only on acceptance, leaf through anchor.
};

// Synchronous, for an isolated host/worker. No guest/XPC entry point.
Result verify_server_auth(const Request& request);

}  // namespace ioswine::trust
