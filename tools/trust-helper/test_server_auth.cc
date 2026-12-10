#include "server_auth.h"

#include <openssl/err.h>
#include <openssl/x509_vfy.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace ioswine::trust;

namespace {

Certificate fixture(const char* name) {
    std::ifstream in(std::string(name) + ".der", std::ios::binary);
    if (!in) throw std::runtime_error(std::string("missing test fixture: ") + name);
    return {std::istreambuf_iterator<char>(in), {}};
}

unsigned int cases = 0;

void check(const char* label, const Request& request, Status status, int error = 0, int depth = -1,
           const Certificates& chain = {}) {
    auto actual = verify_server_auth(request);
    if (actual.status != status || actual.verify_error != error || actual.error_depth != depth ||
        actual.verified_chain != chain || ERR_peek_error() != 0) {
        std::cerr << "FAIL " << label << ": status=" << static_cast<int>(actual.status)
                  << " error=" << actual.verify_error << " depth=" << actual.error_depth
                  << " chain_count=" << actual.verified_chain.size() << '\n';
        std::exit(1);
    }
    ++cases;
}

}  // namespace

int main() {
    const auto root = fixture("root"), issuer = fixture("issuer"), leaf = fixture("leaf");
    const Certificates chain{leaf, issuer, root};
    constexpr double start = 915148800;  // Leaf first valid at 2030-01-01T00:00:00Z, CF seconds.
    const Request valid{offline_server_auth, {}, "service.test", start + 43200.25,
                        AnchorMode::custom_only, {leaf, issuer}, Certificates{root}};
    check("explicit private root", valid, Status::accepted, 0, -1, chain);
    for (const char* name : {"SERVICE.TEST", "127.0.0.1", "::1"}) {
        auto req = valid;
        req.reference_name = name;
        check("exact SAN", req, Status::accepted, 0, -1, chain);
    }
    auto req = valid;
    req.reference_name = "other.test";
    check("wrong DNS", req, Status::rejected, X509_V_ERR_HOSTNAME_MISMATCH, 0);
    req.reference_name = "127.0.0.9";
    check("dNSName containing IP is not an iPAddress SAN", req, Status::rejected,
          X509_V_ERR_IP_ADDRESS_MISMATCH, 0);
    req.reference_name = "::2";
    check("wrong IPv6", req, Status::rejected, X509_V_ERR_IP_ADDRESS_MISMATCH, 0);
    for (const char* name : {"", ".test", "service.test.", "[::1]", "127.1", "*.test", "https://service.test"}) {
        req.reference_name = name;
        check("unsupported reference name syntax", req, Status::invalid_request);
    }
    req.reference_name = std::string("service.test\0other", 18);
    check("embedded NUL", req, Status::invalid_request);

    req = valid;
    req.cf_verify_date = start - 0.125;
    check("before requested validity", req, Status::rejected, X509_V_ERR_CERT_NOT_YET_VALID, 0);
    req.cf_verify_date = start + 2 * 86400 + 0.125;
    check("after requested validity", req, Status::rejected, X509_V_ERR_CERT_HAS_EXPIRED, 0);
    for (double date : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                        -978307201.0, 4102444800.0 - 978307200.0}) {
        req.cf_verify_date = date;
        check("invalid time", req, Status::invalid_request);
    }

    req = valid;
    req.anchors = Certificates{fixture("unrelated")};
    check("unknown issuer", req, Status::rejected, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY, 1);
    req.presented.push_back(root);
    check("presented root cannot establish trust", req, Status::rejected, X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN, 2);
    req.anchors = Certificates{};
    check("explicit empty anchors", req, Status::rejected, X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN, 2);
    req.anchors.reset();
    check("missing anchors", req, Status::invalid_request);
    req = valid;
    req.presented.resize(1);
    check("missing intermediate", req, Status::rejected, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY, 0);
    req.presented.push_back(fixture("unrelated"));
    req.presented.push_back(issuer);
    check("return evaluated path, not presented list", req, Status::accepted, 0, -1, chain);
    req.presented = {leaf, fixture("replacement")};
    check("substituted issuer key", req, Status::rejected, X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY, 0);
    req.presented = {fixture("extra_leaf"), fixture("extra_ca"), issuer};
    check("issuer path length exceeded", req, Status::rejected, X509_V_ERR_PATH_LENGTH_EXCEEDED, 2);
    req = valid;
    req.anchor_mode = AnchorMode::additive;
    check("additive cannot fall back to custom only", req, Status::system_store_unavailable);
    req.anchors.reset();
    check("additive requires explicit anchor array", req, Status::invalid_request);
    req.anchor_mode = AnchorMode::system;
    check("no system trust provider", req, Status::system_store_unavailable);
    req.anchors = Certificates{};
    check("system only cannot consume custom anchors", req, Status::invalid_request);
    req.anchor_mode = AnchorMode::unspecified;
    check("no inferred anchor mode", req, Status::invalid_request);

    req = valid;
    req.policy = "1.2.840.113635.100.1.3.1++sslServer";
    check("23G90 SSL server profile unsupported", req, Status::unsupported_policy);
    req.policy = offline_server_auth;
    req.additional_requirements = {"ExtendedKeyUsage", "WeakKeySize", "CriticalExtensions"};
    check("never drop captured Apple options", req, Status::unsupported_policy);
    req.additional_requirements = {"unknown-future-option"};
    check("unknown option", req, Status::unsupported_policy);

    req = valid;
    for (const char* name : {"client_only", "no_eku", "no_ku", "wrong_ku"}) {
        req.presented[0] = fixture(name);
        check(name, req, Status::rejected, X509_V_ERR_INVALID_PURPOSE, 0);
    }
    req.presented[0] = fixture("cn_only");
    check("no fallback to common name", req, Status::rejected, X509_V_ERR_HOSTNAME_MISMATCH, 0);
    req.presented[0] = fixture("unknown_critical");
    check("unknown critical certificate extension", req, Status::rejected, X509_V_ERR_UNHANDLED_CRITICAL_EXTENSION, 0);
    req = valid;
    req.presented[0].back() ^= 1;  // Corrupt only the leaf signature.
    check("bad certificate signature", req, Status::rejected, X509_V_ERR_CERT_SIGNATURE_FAILURE, 0);
    req = valid;
    for (const auto& cert : {leaf, issuer}) {
        req.anchors = Certificates{cert};
        check("no leaf pins or intermediate anchors", req, Status::unsupported_anchor);
    }
    req = valid;
    req.presented[1].push_back(0);
    check("trailing certificate data", req, Status::invalid_request);
    req = valid;
    req.anchors = Certificates{Certificate{0x30, 0xff}};
    check("malformed anchor", req, Status::invalid_request);
    req = valid;
    req.presented.resize(17);
    check("untrusted count bound", req, Status::invalid_request);
    req.presented.clear();
    check("missing leaf", req, Status::invalid_request);
    req = valid;
    req.presented[0].resize(32769);
    check("certificate size bound", req, Status::invalid_request);
    check("independent request after failures", valid, Status::accepted, 0, -1, chain);
    std::cout << cases << " OpenSSL offline serverAuth checks passed\n";
}
