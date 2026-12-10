#include "server_auth.h"

#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <cmath>
#include <ctime>
#include <memory>
#include <string_view>

namespace ioswine::trust {
namespace {

constexpr size_t max_certificates = 16;  // Per array, including the leaf.
constexpr size_t max_der_bytes = 32 * 1024;

using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Store = std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)>;
using Context = std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)>;

void free_chain(STACK_OF(X509)* stack) { sk_X509_pop_free(stack, X509_free); }
using Chain = std::unique_ptr<STACK_OF(X509), decltype(&free_chain)>;

Cert parse_certificate(const Certificate& der) {
    if (der.empty() || der.size() > max_der_bytes) return {nullptr, X509_free};
    const auto* next = der.data();
    Cert cert(d2i_X509(nullptr, &next, static_cast<long>(der.size())), X509_free);
    if (next != der.data() + der.size()) cert.reset();
    return cert;
}

bool ascii_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// OpenSSL also accepts reference names beginning with '.' as domain suffixes.
// Only individual ASCII DNS names with an alphabetic start to the final label
// belong to this profile (in particular, no legacy/ambiguous numeric IP forms).
bool is_dns_name(std::string_view name) {
    while (!name.empty()) {
        auto end = name.find('.');
        auto label = name.substr(0, end);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
            return false;
        for (char c : label) {
            if (!ascii_letter(c) && !(c >= '0' && c <= '9') && c != '-') return false;
        }
        if (end == name.npos) return ascii_letter(label.front());
        name.remove_prefix(end + 1);
    }
    return false;
}

std::optional<Status> configure_identity(X509_VERIFY_PARAM* params, const std::string& name) {
    if (name.empty() || name.size() > 253 || name.find('\0') != name.npos)
        return Status::invalid_request;
    unsigned char ip[16];
    size_t length = 0;
    if (inet_pton(AF_INET, name.c_str(), ip) == 1) length = 4;
    else if (inet_pton(AF_INET6, name.c_str(), ip) == 1) length = 16;
    if (length != 0) {
        if (!X509_VERIFY_PARAM_set1_ip(params, ip, length)) return Status::backend_error;
    } else {
        if (!is_dns_name(name)) return Status::invalid_request;
        X509_VERIFY_PARAM_set_hostflags(params, X509_CHECK_FLAG_NEVER_CHECK_SUBJECT |
                                               X509_CHECK_FLAG_NO_WILDCARDS);
        if (!X509_VERIFY_PARAM_set1_host(params, name.data(), name.size())) return Status::backend_error;
    }
    return std::nullopt;
}

Result verify(const Request& request) {
    if (request.policy != offline_server_auth || !request.additional_requirements.empty())
        return {Status::unsupported_policy};
    switch (request.anchor_mode) {
    case AnchorMode::system:
        return {request.anchors ? Status::invalid_request : Status::system_store_unavailable};
    case AnchorMode::additive:
        return {request.anchors ? Status::system_store_unavailable : Status::invalid_request};
    case AnchorMode::custom_only:
        if (!request.anchors) return {Status::invalid_request};
        break;
    default:
        return {Status::invalid_request};
    }
    if (request.presented.empty() || request.presented.size() > max_certificates ||
        request.anchors->size() > max_certificates) return {Status::invalid_request};

    constexpr double cf_epoch = 978307200;  // Seconds from 1970-01-01 UTC to 2001-01-01 UTC.
    const double date = request.cf_verify_date;
    if (!std::isfinite(date) || date < -cf_epoch || date >= 4102444800.0 - cf_epoch)
        return {Status::invalid_request};  // 1970 through 2099 inclusive.
    static_assert(sizeof(time_t) >= 8);
    const auto verify_time = static_cast<time_t>(std::floor(date) + cf_epoch);

    Store store(X509_STORE_new(), X509_STORE_free);  // Empty: no default files or directories.
    Chain candidates(sk_X509_new_null(), free_chain);
    if (!store || !candidates) return {Status::backend_error};
    for (const auto& der : *request.anchors) {
        auto ca = parse_certificate(der);
        if (!ca) return {Status::invalid_request};
        // The profile supports self-signed v3 CA roots, not leaf pins or a
        // non-self-signed intermediate as the trust boundary (no PARTIAL_CHAIN).
        if (X509_check_ca(ca.get()) != 1 || X509_self_signed(ca.get(), 1) != 1)
            return {Status::unsupported_anchor};
        if (!X509_STORE_add_cert(store.get(), ca.get())) return {Status::backend_error};
    }
    auto leaf = parse_certificate(request.presented.front());
    if (!leaf) return {Status::invalid_request};
    for (size_t i = 1; i < request.presented.size(); ++i) {
        auto candidate = parse_certificate(request.presented[i]);
        if (!candidate) return {Status::invalid_request};
        if (!sk_X509_push(candidates.get(), candidate.get())) return {Status::backend_error};
        candidate.release();  // Now owned by candidates.
    }

    Context ctx(X509_STORE_CTX_new(), X509_STORE_CTX_free);
    if (!ctx || !X509_STORE_CTX_init(ctx.get(), store.get(), leaf.get(), candidates.get()) ||
        !X509_STORE_CTX_set_purpose(ctx.get(), X509_PURPOSE_SSL_SERVER)) return {Status::backend_error};
    auto* params = X509_STORE_CTX_get0_param(ctx.get());
    if (!X509_VERIFY_PARAM_set_flags(params, X509_V_FLAG_X509_STRICT | X509_V_FLAG_CHECK_SS_SIGNATURE |
                                            X509_V_FLAG_POLICY_CHECK))
        return {Status::backend_error};
    X509_VERIFY_PARAM_set_auth_level(params, 2);  // At least 112-bit security.
    X509_VERIFY_PARAM_set_depth(params, max_certificates - 1);
    X509_VERIFY_PARAM_set_time(params, verify_time);
    if (auto error = configure_identity(params, request.reference_name)) return {*error};

    const int rc = X509_verify_cert(ctx.get());
    if (rc != 1) {
        int error = X509_STORE_CTX_get_error(ctx.get());
        if (rc < 0 || error == X509_V_OK || error == X509_V_ERR_OUT_OF_MEM ||
            error == X509_V_ERR_INVALID_CALL || error == X509_V_ERR_STORE_LOOKUP ||
            error == X509_V_ERR_UNSPECIFIED) return {Status::backend_error};
        return {Status::rejected, error, X509_STORE_CTX_get_error_depth(ctx.get())};
    }

    // SSL_SERVER permits an unrestricted EKU. This narrower TLS signing
    // profile additionally requires explicit leaf serverAuth and digitalSignature.
    auto flags = X509_get_extension_flags(leaf.get());
    if (X509_check_ca(leaf.get()) != 0 || !(flags & EXFLAG_XKUSAGE) ||
        !(X509_get_extended_key_usage(leaf.get()) & XKU_SSL_SERVER) || !(flags & EXFLAG_KUSAGE) ||
        !(X509_get_key_usage(leaf.get()) & KU_DIGITAL_SIGNATURE))
        return {Status::rejected, X509_V_ERR_INVALID_PURPOSE, 0};

    auto* verified = X509_STORE_CTX_get0_chain(ctx.get());
    if (sk_X509_num(verified) < 2) return {Status::backend_error};
    Result result{Status::accepted};
    for (int i = 0; i < sk_X509_num(verified); ++i) {
        X509* cert = sk_X509_value(verified, i);
        int size = i2d_X509(cert, nullptr);
        if (size <= 0 || static_cast<size_t>(size) > max_der_bytes) return {Status::backend_error};
        auto& der = result.verified_chain.emplace_back(static_cast<size_t>(size));
        auto* next = der.data();
        if (i2d_X509(cert, &next) != size) return {Status::backend_error};
    }
    return result;
}

}  // namespace

Result verify_server_auth(const Request& request) {
    // This worker owns its thread's OpenSSL error queue. Requests share neither
    // certificates nor any provider diagnostics left by an earlier failure.
    ERR_clear_error();
    Result result;
    try {
        result = verify(request);
    } catch (const std::bad_alloc&) {
        result = {Status::backend_error};
    }
    ERR_clear_error();
    return result;
}

}  // namespace ioswine::trust
