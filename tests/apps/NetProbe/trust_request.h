/* Test-only, owned representation of Security.framework's op 8. This is a
 * decoder, not a certificate evaluator. No pointers into the XPC message. */
#pragma once
#include <stdint.h>

#define TRUST_MAX_WIRE (128u * 1024u)
#define TRUST_MAX_DER (32u * 1024u)
#define TRUST_MAX_CERTS 16
#define TRUST_MAX_LIST 8

struct trust_der { uint32_t offset, size; }; /* Within der[] below. */
struct trust_chain { unsigned count; struct trust_der cert[TRUST_MAX_CERTS]; };
struct trust_bytes { unsigned size; uint8_t data[32]; };
struct trust_period { int64_t start_unix_ns; double max_seconds; };
struct trust_periods { unsigned count; struct trust_period entry[TRUST_MAX_LIST]; };

enum trust_option {
    TR_HOSTNAME, TR_BASIC_CONSTRAINTS, TR_CRITICAL, TR_TEMPORAL, TR_SERVER_EKU,
    TR_WEAK_KEY, TR_WEAK_SIG, TR_UNPARSEABLE, TR_DUP_EXTENSION, TR_ID_LINKAGE,
    TR_NONEMPTY_SUBJECT, TR_BLACK_LEAF, TR_GRAY_LEAF, TR_SYSTEM_CT, TR_NO_NETWORK,
    TR_EKU_LIST, TR_HASH_LIST, TR_KEY_SIZE, TR_SYSTEM_PERIOD, TR_OTHER_PERIOD,
    TR_KEY_USAGE, TR_OPTION_COUNT
};
#define TRUST_OPTION(i) (UINT32_C(1) << (i))

struct trust_request {
    struct trust_chain presented, anchors;
    int has_anchors, has_anchors_only, anchors_only, keychains_allowed;
    uint64_t attribution;
    double verify_date_cf;
    char reference_name[254]; /* DNS SAN or textual IP; still requires verifier validation. */
    uint32_t options, true_options; /* Distinguish false, true and absent. */
    unsigned eku_count, hash_count;
    struct trust_bytes eku[TRUST_MAX_LIST]; /* Raw OID contents; zero length is significant. */
    char hash[TRUST_MAX_LIST][32];
    int64_t rsa_min_bits, ec_min_bits;
    struct trust_periods system_periods, other_periods;
    uint32_t der_bytes;
    uint8_t der[TRUST_MAX_WIRE];
    /* Optional KeyUsage only on the observed TLS policy. Each entry is a
     * separate alternative; zero is meaningful, not a list terminator. */
    uint32_t key_usage_count, key_usage[2];
};

enum trust_decode {
    TRUST_BAD_WIRE = 1, TRUST_BAD_FIELD, TRUST_LIMIT, TRUST_UNKNOWN_FIELD,
    TRUST_UNSUPPORTED_POLICY, TRUST_APPLE_SSL_DECODED
};

/* CPX body only, no Mach descriptors/OOL. out must be caller-owned, disjoint
 * from body; allocate outside the small guest thread stack. Only the last
 * status publishes a request. Even that status is NOT permission to use the
 * narrower offline-server-auth verifier: Apple options need a policy backend. */
enum trust_decode trust_decode_request(const uint8_t *body, uint32_t size,
                                       struct trust_request *out);
