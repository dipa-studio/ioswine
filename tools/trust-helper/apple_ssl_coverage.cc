#include "apple_ssl_coverage.h"

#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <cmath>
#include <cstring>
#include <ctime>
#include <memory>

namespace ioswine::trust {
namespace {

// Updating the decoder's recognized options requires an explicit coverage review.
// All options (including unknown bits) are pending unless completely checked below.
static_assert(TR_OPTION_COUNT == 21, "review Apple SSL option coverage");

Attribute outcome(bool matches) { return matches ? Attribute::matches : Attribute::mismatches; }

// Reject duplicates and require a fully consumed canonical DER extension payload.
// A malformed extension must not be interpreted as absent by an allowance for no KU/EKU.
template <class T, T* (*Decode)(T**, const unsigned char**, long),
          int (*Encode)(const T*, unsigned char**), void (*Free)(T*)>
std::unique_ptr<T, decltype(Free)> extension(X509* cert, int nid, bool& missing) {
    std::unique_ptr<T, decltype(Free)> result(nullptr, Free);
    const int index = X509_get_ext_by_NID(cert, nid, -1);
    missing = index < 0;
    if (missing || X509_get_ext_by_NID(cert, nid, index) >= 0) return result;
    auto* octets = X509_EXTENSION_get_data(X509_get_ext(cert, index));
    const auto* input = ASN1_STRING_get0_data(octets);
    int size = ASN1_STRING_length(octets);
    if (size <= 0 || !input) return result;
    const auto* next = input;
    result.reset(Decode(nullptr, &next, size));
    if (result && next == input + size) {
        unsigned char* canonical = nullptr;
        int length = Encode(result.get(), &canonical);
        bool exact = length == size && canonical && !std::memcmp(input, canonical, size);
        OPENSSL_free(canonical);
        if (exact) return result;
    }
    result.reset();
    return result;
}

Attribute check_ku(X509* leaf, const trust_request& req) {
    if (!leaf || req.key_usage_count != 2 || (req.key_usage[0] != 1 && req.key_usage[0] != 4) ||
        req.key_usage[1] != 0) return Attribute::unsupported;
    bool missing;
    auto ku = extension<ASN1_BIT_STRING, d2i_ASN1_BIT_STRING, i2d_ASN1_BIT_STRING, ASN1_BIT_STRING_free>(
        leaf, NID_key_usage, missing);
    if (!ku) return missing ? Attribute::matches : Attribute::unsupported;
    const int size = ASN1_STRING_length(ku.get());
    const auto* bytes = ASN1_STRING_get0_data(ku.get());
    // RFC 5280: at least one set bit, and at most the nine defined bits.
    if (size < 1 || size > 2 || (size == 2 && (bytes[1] & 0x7f)) ||
        (bytes[0] == 0 && (size == 1 || bytes[1] == 0))) return Attribute::unsupported;
    return outcome(ASN1_BIT_STRING_get_bit(ku.get(), req.key_usage[0] == 1 ? 0 : 2));
}

bool valid_oid(const trust_bytes& oid) {
    // Decoder gives OID content, not a tag/length. All nonempty values fit short form.
    if (oid.size > sizeof(oid.data)) return false;
    unsigned char der[2 + sizeof(oid.data)] = {V_ASN1_OBJECT, static_cast<unsigned char>(oid.size)};
    std::memcpy(der + 2, oid.data, oid.size);
    const unsigned char* next = der;
    auto* obj = d2i_ASN1_OBJECT(nullptr, &next, oid.size + 2);
    bool ok = obj && next == der + oid.size + 2;
    ASN1_OBJECT_free(obj);
    return ok;
}

Attribute check_leaf_eku(X509* leaf, const trust_request& req) {
    if (!leaf || !req.eku_count || req.eku_count > TRUST_MAX_LIST) return Attribute::unsupported;
    bool missing;
    auto eku = extension<EXTENDED_KEY_USAGE, d2i_EXTENDED_KEY_USAGE, i2d_EXTENDED_KEY_USAGE,
                         EXTENDED_KEY_USAGE_free>(leaf, NID_ext_key_usage, missing);
    if (!missing && (!eku || sk_ASN1_OBJECT_num(eku.get()) < 1)) return Attribute::unsupported;
    bool match = false;
    for (unsigned i = 0; i < req.eku_count; ++i) {
        const auto& oid = req.eku[i];
        if (!oid.size) {
            match |= missing;
            continue;
        }
        if (!valid_oid(oid)) return Attribute::unsupported;  // Even after a matching alternative.
        for (int j = 0; j < sk_ASN1_OBJECT_num(eku.get()); ++j) {
            auto* obj = sk_ASN1_OBJECT_value(eku.get(), j);
            if (OBJ_length(obj) == oid.size && !std::memcmp(OBJ_get0_data(obj), oid.data, oid.size)) match = true;
        }
    }
    return outcome(match);
}

bool cert_seconds(const ASN1_TIME* date, time_t& seconds) {
    // Support RFC 5280 integral UTC timestamps only; omit timezone/fraction conversions.
    int size = ASN1_STRING_length(date);
    if (!((ASN1_STRING_type(date) == V_ASN1_UTCTIME && size == 13) ||
          (ASN1_STRING_type(date) == V_ASN1_GENERALIZEDTIME && size == 15)) ||
        ASN1_STRING_get0_data(date)[size - 1] != 'Z') return false;
    tm utc{};
    if (!ASN1_TIME_to_tm(date, &utc)) return false;
    static_assert(sizeof(time_t) >= 8);
    seconds = timegm(&utc);
    return true;
}

Attribute check_schedule(X509* leaf, const trust_periods& periods) {
    time_t start, end;
    if (!leaf || !periods.count || periods.count > TRUST_MAX_LIST ||
        !cert_seconds(X509_get0_notBefore(leaf), start) || !cert_seconds(X509_get0_notAfter(leaf), end) ||
        end < start) return Attribute::unsupported;
    bool match = true;
    for (unsigned i = 0; i < periods.count; ++i) {
        const auto& rule = periods.entry[i];
        constexpr int64_t ns_per_second = 1000000000;
        // Do not approximate the evaluator's CFDate rounding for subsecond cutoffs.
        if (rule.start_unix_ns % ns_per_second || !std::isfinite(rule.max_seconds) || rule.max_seconds <= 0)
            return Attribute::unsupported;
        if (start >= rule.start_unix_ns / ns_per_second && std::difftime(end, start) > rule.max_seconds)
            match = false;
    }
    return outcome(match);
}

}  // namespace

AppleCoverage inspect_apple_ssl(trust_decode status, const trust_request& req) {
    AppleCoverage report;
    if (status != TRUST_APPLE_SSL_DECODED) return report;
    report.status = AppleStatus::invalid_input;
    report.remaining_options = req.options;
    if (!req.presented.count || req.presented.count > TRUST_MAX_CERTS || req.anchors.count > TRUST_MAX_CERTS ||
        req.der_bytes > sizeof(req.der) || (req.anchors_only && (!req.has_anchors || !req.has_anchors_only)) ||
        (!req.has_anchors && req.anchors.count) || (req.true_options & ~req.options)) return report;
    report.anchors = req.anchors_only ? AppleAnchors::explicit_only :
                     req.has_anchors ? AppleAnchors::additive : AppleAnchors::system;
    report.keychains_allowed = req.keychains_allowed != 0;
    const auto& der = req.presented.cert[0];
    if (!der.size || der.size > TRUST_MAX_DER || der.offset > req.der_bytes || der.size > req.der_bytes - der.offset)
        return report;
    ERR_clear_error();  // Own diagnostics on this isolated worker thread.
    const auto* data = req.der + der.offset;
    const auto* next = data;
    std::unique_ptr<X509, decltype(&X509_free)> leaf(d2i_X509(nullptr, &next, der.size), X509_free);
    if (!leaf || next != data + der.size) leaf.reset();
    if (leaf) report.status = AppleStatus::unsupported_policy;
    if (req.options & TRUST_OPTION(TR_KEY_USAGE)) {
        report.key_usage = check_ku(leaf.get(), req);
        if (report.key_usage == Attribute::matches || report.key_usage == Attribute::mismatches)
            report.remaining_options &= ~TRUST_OPTION(TR_KEY_USAGE);  // The whole KU option is leaf-only.
    }
    if (req.options & TRUST_OPTION(TR_EKU_LIST)) report.leaf_eku = check_leaf_eku(leaf.get(), req);
    if (req.options & TRUST_OPTION(TR_SYSTEM_PERIOD))
        report.system_period_if_applicable = check_schedule(leaf.get(), req.system_periods);
    if (req.options & TRUST_OPTION(TR_OTHER_PERIOD))
        report.other_period_if_applicable = check_schedule(leaf.get(), req.other_periods);
    ERR_clear_error();
    return report;
}

}  // namespace ioswine::trust
