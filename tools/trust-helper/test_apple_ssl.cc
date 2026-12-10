#include "apple_ssl_coverage.h"

extern "C" {
#include "xpcwire.h"
}

#include <cassert>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>

using namespace ioswine::trust;
using Bytes = std::vector<uint8_t>;
constexpr int64_t issued = INT64_C(1893456000000000000);  // 2030-01-01 in Unix ns, not CF seconds.
const Bytes server_auth{0x2b, 6, 1, 5, 5, 7, 3, 1}, any_eku{0x55, 0x1d, 0x25, 0};
const std::vector<Bytes> ssl_ekus{{}, any_eku, server_auth, {0x2b,6,1,4,1,0x82,0x37,0xa,3,3},
                                   {0x60,0x86,0x48,1,0x86,0xf8,0x42,4,1}};
constexpr uint32_t all = TRUST_OPTION(TR_OPTION_COUNT) - 1;

struct Case {
    const char* leaf = "leaf";
    int ku = 1;  // 0 means the offline producer omitted the option.
    std::vector<Bytes> ekus = ssl_ekus;
    std::vector<trust_period> system = {{issued + 1000000000, 1}, {issued, 172800}};
    std::vector<trust_period> other = {{issued, 172799.5}};
    AppleAnchors mode = AppleAnchors::explicit_only;
    bool unknown = false;
};

void cert(xw_builder& b, const char* name) {
    std::ifstream in(std::string(name) + ".der", std::ios::binary);
    assert(in);
    Bytes der{std::istreambuf_iterator<char>(in), {}};
    assert(xw_add_data(&b, der.data(), der.size()) == XW_OK);
}

void schedule(xw_builder& b, const char* name, const std::vector<trust_period>& rules) {
    assert(!xw_dict_add_array_begin(&b, name));
    for (auto rule : rules) {
        assert(!xw_array_begin(&b));
        assert(!xw_add_date(&b, rule.start_unix_ns));
        assert(!xw_add_double(&b, rule.max_seconds));
        assert(!xw_array_end(&b));
    }
    assert(!xw_array_end(&b));
}

// Build synthetic messages with the real producer's known keys, using public certs
// and deliberately discriminating values. They are not recordings of a guest.
trust_decode decode(const Case& c, trust_request& req) {
    Bytes body(TRUST_MAX_WIRE);
    xw_builder b;
    assert(!xw_builder_init(&b, body.data(), body.size()));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_uint64(&b, "operation", 8));
    assert(!xw_dict_add_uint64(&b, "attribution", 2));
    assert(!xw_dict_add_double(&b, "verifyDate", 915192000.25));
    assert(!xw_dict_add_bool(&b, "keychainsAllowed", true));
    assert(!xw_dict_add_array_begin(&b, "certificates"));
    cert(b, c.leaf); cert(b, "issuer");
    assert(!xw_array_end(&b));
    if (c.mode != AppleAnchors::system) {
        assert(!xw_dict_add_array_begin(&b, "anchors"));
        cert(b, "root");
        assert(!xw_array_end(&b));
        if (c.mode == AppleAnchors::explicit_only) assert(!xw_dict_add_bool(&b, "anchorsOnly", true));
    }
    assert(!xw_dict_add_array_begin(&b, "policies"));
    assert(!xw_array_begin(&b));
    assert(!xw_add_string(&b, "1.2.840.113635.100.1.3.1++sslServer"));
    assert(!xw_dict_begin(&b));
    assert(!xw_dict_add_string(&b, "SSLHostname", "service.test"));
    for (auto* name : {"BasicConstraints", "CriticalExtensions", "TemporalValidity", "WeakSignature", "WeakKeySize",
                       "ServerAuthEKU", "SystemTrustedCTRequired", "UnparseableExtension", "DuplicateExtension",
                       "IdLinkage", "NonEmptySubject", "BlackListedLeaf", "GrayListedLeaf"})
        assert(!xw_dict_add_bool(&b, name, std::strcmp(name, "GrayListedLeaf") != 0));
    if (c.unknown) assert(!xw_dict_add_bool(&b, "UnexpectedPin", false));
    if (c.ku) {
        assert(!xw_dict_add_array_begin(&b, "KeyUsage"));
        assert(!xw_add_int64(&b, c.ku)); assert(!xw_add_int64(&b, 0)); assert(!xw_array_end(&b));
    } else assert(!xw_dict_add_bool(&b, "NoNetworkAccess", true));
    assert(!xw_dict_add_array_begin(&b, "ExtendedKeyUsage"));
    for (const auto& oid : c.ekus) assert(!xw_add_data(&b, oid.data(), oid.size()));
    assert(!xw_array_end(&b));
    schedule(b, "SystemTrustValidityPeriod", c.system);
    schedule(b, "OtherTrustValidityPeriod", c.other);
    assert(!xw_dict_add_array_begin(&b, "SignatureHashAlgorithms"));
    assert(!xw_add_string(&b, "SignatureDigestMD5")); assert(!xw_array_end(&b));
    assert(!xw_dict_add_dict_begin(&b, "KeySize"));
    assert(!xw_dict_add_int64(&b, "42", 2048)); assert(!xw_dict_add_int64(&b, "73", 256));
    assert(!xw_dict_end(&b)); assert(!xw_dict_end(&b)); assert(!xw_array_end(&b));
    assert(!xw_array_end(&b)); assert(!xw_dict_end(&b));
    return trust_decode_request(body.data(), b.len, &req);
}

unsigned checks = 0;
void check(const Case& c, Attribute expected_ku, Attribute expected_eku,
           Attribute sys = Attribute::matches, Attribute other = Attribute::mismatches) {
    trust_request req;
    auto decoded = decode(c, req);
    assert(decoded == TRUST_APPLE_SSL_DECODED);
    auto copy = req;
    auto report = inspect_apple_ssl(decoded, req);
    assert(!std::memcmp(&req, &copy, sizeof(req)));
    assert(report.key_usage == expected_ku && report.leaf_eku == expected_eku);
    assert(report.system_period_if_applicable == sys && report.other_period_if_applicable == other);
    assert(report.status == AppleStatus::unsupported_policy && report.keychains_allowed && report.anchors == c.mode);
    // Every other option, even a present false bool, remains explicitly outstanding.
    const uint32_t expected_options = all & ~TRUST_OPTION(c.ku ? TR_NO_NETWORK : TR_KEY_USAGE);
    assert(req.options == expected_options && !(req.true_options & TRUST_OPTION(TR_GRAY_LEAF)));
    auto evaluated = expected_ku == Attribute::matches || expected_ku == Attribute::mismatches;
    assert(report.remaining_options == (evaluated ? expected_options & ~TRUST_OPTION(TR_KEY_USAGE) : expected_options));
    ++checks;
}

int main() {
    constexpr auto yes = Attribute::matches, no = Attribute::mismatches, unknown = Attribute::unsupported;
    Case c;
    std::ifstream reference("attribute-controls");
    std::string name;
    bool sign, encrypt, listed;
    while (reference >> name >> sign >> encrypt >> listed) {
        c.leaf = name.c_str();
        c.ku = 1; check(c, sign ? yes : no, listed ? yes : no);
        c.ku = 4; check(c, encrypt ? yes : no, listed ? yes : no);
    }
    assert(reference.eof() && checks == 14);
    c.leaf = "bad_ku"; check(c, unknown, yes);
    c.leaf = "no_eku";
    c.ekus = {any_eku, server_auth}; check(c, no, no);
    c.leaf = "any_eku";
    c.ekus = {server_auth}; check(c, no, no);
    c.leaf = "ms_sgc";
    c.ekus = {server_auth, {}}; check(c, no, no);
    c.leaf = "bad_eku"; check(c, no, unknown);
    c.leaf = "leaf"; c.ekus = {server_auth, {0x80}}; check(c, no, unknown);
    c = Case{};
    c.ku = 0; check(c, Attribute::absent, yes);
    c.system = {{issued, 100}, {issued, 172800}};  // All eligible rules apply, not just the latest.
    c.other = {{issued + 1000000000, 1}};  // Based on notBefore, even though verifyDate is later.
    check(c, Attribute::absent, yes, no, yes);
    c.system.push_back({issued + 1, 1}); // Unsupported precision even after a failing rule.
    check(c, Attribute::absent, yes, unknown, yes);
    c = Case{};
    c.mode = AppleAnchors::system; check(c, yes, yes);
    c.mode = AppleAnchors::additive; check(c, yes, yes);
    trust_request req;
    c.unknown = true;
    auto decoded = decode(c, req);
    assert(decoded == TRUST_UNKNOWN_FIELD && inspect_apple_ssl(decoded, req).status == AppleStatus::not_decoded);
    c.unknown = false;
    decoded = decode(c, req);
    req.presented.cert[0].offset = UINT32_MAX;
    auto bad = inspect_apple_ssl(decoded, req);
    assert(bad.status == AppleStatus::invalid_input && bad.remaining_options == req.options);
    std::cout << checks << " decoded Apple option/anchor cases (14 with PyCA attribute oracle)"
              << " + 2 fail-closed handoff controls passed\n";
}
