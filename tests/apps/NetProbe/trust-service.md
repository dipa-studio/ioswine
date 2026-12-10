# Security.framework → trustd, iOS 23G90

## Observed boundary

The three offline NetProbe arms on both the PC guest and native zeus created
the SSL policy and trust object successfully. Per-object anchors and disabling
network fetch also returned status 0. Even the matching `localhost` leaf with
its own CA then returned `SecTrustEvaluateWithError=false`,
`NSOSStatusErrorDomain/-26276`. The trace shows three unsuccessful
`com.apple.trustd` bootstrap lookups (routine `0x324`, error 124) during
evaluation. This is an internal component failure, not six certificate
decisions. Receipts: `build/079-https-guest-9WgkXfV2/{pc-trust,native-trust}`.

On the 078 guest library, both the native URL session and the corrected PC
runner connected and closed with zero TLS bytes. With the private TCP
readiness fix both sent a ClientHello and refused the fixture certificate
(`-1202`). Native curl with the test CA completed TLS 1.3 and read the full
200 body. None of those runs establishes acceptance of a trusted certificate
by the guest.

## Pinned client contract (static evidence)

The addresses here are unslid **Security.framework** code in the 23G90 arm64e
cache. They describe the client's writer/reader, not a recording of a working
Apple daemon. The service is `com.apple.trustd`, even though the shared send
helper is named `securityd_send_sync_and_do`. For synchronous evaluation the
client supplies op **8**, request encoder `0x188ee6f74`, reply reader
`0x188ee7f08` at `0x188ee7734–7744`. The async serializers start at
`0x188ee46f8` and `0x188ee86e8`. Other opcodes are not implied by this contract.

| Request key | XPC value and meaning | Writer |
| --- | --- | --- |
| `operation` | **uint64** 8; written by common send helper, not the trust encoder itself. | `0x188ecf754–764` |
| `certificates` | Ordered array of **data**, each the DER bytes of one certificate. Leaf first in SecTrust input; other entries are chain candidates, not implicitly trusted. | `0x188ee6fa8`, `0x188ee2774–2804` |
| `anchors` | Optional independent array of DER certificate data in the same format. Caller-supplied trust anchors for this evaluation only. Absent and empty are distinct inputs. | `0x188ee6fb0–6fcc` |
| `anchorsOnly`, `keychainsAllowed` | Separate **bools**. Do not coerce a missing value to caller permission to search other trust stores. | `0x188ee6fd0–7000` |
| `policies` | Array of **two-item arrays**. Item 0 is a string containing the policy OID, optionally followed by `++` and its name. Item 1 is the XPC conversion of the policy options dictionary, **not** a DER blob. The reader splits the string and checks the CF types. The SSL hostname belongs to the policy options; it is not an independent top-level URL/SNI field. Preserve all policy elements, nested options and types. | `0x188edbe2c`, `0x188edbf20–bf64`, `0x188edbfd8–c0a4`; reader `0x188edcb9c` |
| `verifyDate` | **double** CFAbsoluteTime (seconds since 2001-01-01 UTC), not XPC date or Unix seconds. A backend must use this evaluation time for validity checks. | `0x188ee7078–7088`, `SecTrustGetVerifyTime` at `0x188edc1fc` |
| `responses`, `scts` | Optional arrays of data for stapled revocation responses and signed certificate timestamps. | `0x188ee7018–7054` |
| `trustedLogs`, `exceptions` | Optional **data** containing Security's DER-encoded property lists. `der_sizeof_plist`, `der_encode_plist_repair`, then `xpc_dictionary_set_data`; not a `bplist00` file. | `0x188ee7058–7074`, `0x188ee708c–70a8`, `0x188ed2258` |
| `auditToken`, `attribution` | Optional data, plus uint64 attribution. Caller-supplied metadata is not authority to use a different app's trust settings. | `0x188ee70ac–70dc` |

Specifically, `SecPolicyCreateSSL(true, name)` enters `0x188eda608`. A
non-null name is stored under `SSLHostname` at `0x188eda670–680`. After
building its options, the **server** branch selects OID
`1.2.840.113635.100.1.3.1` and name `sslServer` at `0x188edaa0c–aa60`;
the **client** branch selects `.3.2` and `sslClient`. The serializer's `++`
separator is the CFString at `0x1ef245018`. Do not assume a generic OID ending
in `.3` is equivalent. CFNetwork may supply additional policies. These are
static properties of the supplied client, not values logged from any request.

**Reply has two distinct paths.** The common reader at `0x188ed37bc` checks
`error` **before** the result callback. For a service failure, `error` is a
dictionary: `domain` = UTF-8 string, `code` = signed int64, optional `userinfo`
= data containing a DER plist. `SecCreateCFErrorWithXPCObject` reads these at
`0x188ef3370–342c`; the error encoder is `0x189017398`. A top-level integer
`error`, as used by other service shims, is the wrong type. Capture replies with
`{error: {domain: "NSOSStatusErrorDomain", code: -4}}` (unimplemented); it sends
no result or chain. On this client even a well-formed service error need not
reappear unchanged at the higher-level API; record the guest's actual code.

For a completed evaluation the reader expects a **positive signed int64**
`result` (`SecTrustResultType`, `0x188ee7cb4`); zero/missing/negative is an
error. Optional `details` (per-certificate array) and `info` (dictionary) pass
through the DER property-list reader (`0x188ee7a78`, `0x188ee7de8`,
`0x188ed5f28`); `chain`, when present, is a nonempty array of certificate DER
data (`0x188ee7b78`). `SecTrustEvaluateWithError` accepts only Proceed (1) or
Unspecified (4) at `0x188ee721c–722c`. Other results call `SecTrustCopyError`;
a validation backend needs compatible failure details so a hostname mismatch,
expiry and unknown root remain distinguishable. No genuine successful
reference-daemon reply or measured per-policy rejection detail is available
here. Do not populate `result=4` from this schema alone.

The client has an error-priority table: its detail-key lookup bounds the index
to 79 entries at `0x189005a34–a3c`. It reads a 16-byte record at
`0x1e64edfc0 + index*16`, chooses the lower priority number and takes the
signed code at offset 4 (`0x189005aa0–aadc`). Selected **static** rows below
are identified by their own description string at offset 8. They are useful
checks against a future reference run, not observations from the absent daemon.

| Record | Detail described | Priority | OSStatus |
| --- | --- | ---: | ---: |
| `0x1e64edfc0` | SSL hostname mismatch | 9 | -67602 |
| `0x1e64edfe0` | Certificate not temporally valid | 10 | -67818 |
| `0x1e64ee030` | Extended key usage does not match | 8 | -67609 |
| `0x1e64ee200` | Root not trusted | 7 | -67843 |
| `0x1e64ee210` | Cannot build chain to root, possible missing intermediate | 7 | -25318 |
| `0x1e64ee2b0` | Unknown critical extension | 5 | -67603 |
| `0x1e64ee360` | Revoked certificate | 1 | -67820 |

In particular, a leaf presented without its issuer can fail chain building;
do not universally map a TLS unknown-CA alert to a single Apple policy error.

Reproduce selected reads without extracting Apple binaries:

```sh
DSC=vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e
ipsw dyld macho -n "$DSC" Security | grep -E 'SecTrustEvaluateWithError|SecXPCDictionarySetPolicies|der_decode_plist|SecCreateCFErrorWithXPCObject'
ipsw dyld disass -q -a 0x188ee6f74 -c 96 "$DSC"
ipsw dyld disass -q -a 0x188edc048 -c 25 "$DSC"
ipsw dyld disass -q -a 0x188ef3370 -c 57 "$DSC"
```

## Private capture and acceptance

`trust-capture.mk` relinks private test objects. Only its private `daemons.o`
redirects the call to `svchost_init` to register the observer; the wrapper calls
the real initializer first. The normal `make lsk`, release dylib, launchd,
trust stores and Apple frameworks need no changes. Registration requires both
the exact capture opt-in and a known NetProbe arm; if generic IPC tracing is
active the observer refuses to register because the generic malformed-message
diagnostic may dump raw bytes. Do not use syscall byte dumps for this capture.

```sh
make -j4 -f Makefile -f tests/apps/NetProbe/trust-capture.mk netprobe-trust-capture
make netprobe-app
certs=$(mktemp -d "$PWD/build/netprobe-capture-XXXXXXXX")/public
python3 tests/apps/NetProbe/https_fixture.py --named --self-test --export-certs "$certs"
for arm in trust-ca trust-default trust-wrong-name; do
  env -u IOSWINE_IPC_TRACE IOSWINE_TRUST_CAPTURE=1 \
    IOSWINE_LSK="$PWD/build/netprobe-trust-capture/capture.dylib" \
    IOSWINE_NET_FIXTURE_PROBE="$arm" IOSWINE_NET_FIXTURE_CERTS="$certs" \
    QID="079-capture-$arm" tools/qrun 45 "$PWD/build/tests/apps/NetProbe.app"
  grep -aE '^\[trust-capture\]|NetProbe: SecTrust' "/data/local/tmp/ioswine/q-q079-capture-$arm.log"
done
```

Require registration, `begin evaluate`, the field structure, and **no acceptance**
in all arms. A missing handler receipt is a transport/framing issue, not an
empty trust request. Shape lines contain only allowlisted key labels (`other`
otherwise), numeric XPC wire types, depth, array counts and byte lengths. No
values, identifiers, dates, OIDs, names, certificates or hashes are recorded.
Opaque data and out-of-line descriptors are not dereferenced. XPC type codes
are defined in `libsystem_kernel/src/xpcwire.h`. Capture is bounded to eight
requests and 64 nodes/request per process; the reply remains an error after
the log limit. An unavailable trace does not change the trust result.

**Private PC result (079, `trust-ca`):** the unmodified 23G90 caller reached
the observer. The request included a certificate (466 bytes), a separate
anchor (390 bytes), `verifyDate`, one policy with `SSLHostname`, server EKU
and validity constraints, and `anchorsOnly`. The client surfaced the
observer's deliberate `NSOSStatusErrorDomain/-4` after `begin evaluate`.
This establishes request/reply transport only. Log:
`build/079-https-guest-9WgkXfV2/capture-stage/guest.log`.

Host regression on the same capture handler and wire reader:

```sh
mkdir -p build/netprobe-trust-capture
clang -std=gnu11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
  -fno-sanitize-recover=all -Itests/host/host-shim -iquote libsystem_kernel/src \
  tests/apps/NetProbe/trust_capture_test.c tests/apps/NetProbe/trust_capture.c \
  libsystem_kernel/src/xpcwire.c \
  -o build/netprobe-trust-capture/host-test
build/netprobe-trust-capture/host-test
```

## Boundary for a real validator (design, not implemented)

1. Parse bounded, typed operation 8 and its complete policy array. Reject
   malformed/duplicate/conflicting fields, unrecognized critical policy options,
   unsupported constrained trust settings and nonfinite verify times. Keep the
   secure-connection/ATS policy supplied by CFNetwork. Evidence from the
   simpler offline SSL policy is insufficient to declare all URL sessions supported.
2. Validate the chain with an actual certificate engine using the exact policy
   name, evaluation time, anchor mode and isolated root set. Enforce signatures,
   constraints, path length, critical extensions, server EKU/key usage, DNS SAN
   vs IP SAN and any required revocation/CT/pinning policy. A hostname-bearing
   URL, successful TCP, SNI or a matching leaf fingerprint is not validation.
   Do not substitute the host's default CA store for the guest's trust settings.
3. Return the evaluated chain and correct per-certificate result details. Keep
   parse/IPC/backend errors separate from negative policy decisions. Test known
   positive, wrong name, expired, unknown root, substituted key and missing
   intermediate against an independent verifier; obtain a compatible rejection
   details oracle before promising equivalent Apple OSStatus values.
4. Run a slow verifier outside `ipc_lock`; `svchost` currently invokes handlers
   synchronously under that lock with a 1024-byte reply. A real DER chain can
   exceed it: use bounded work, descriptor/OOL replies with ownership and
   cancellation, and reliable wakeup. Merely increasing the capture buffer or
   registering a bootstrap name does not implement trustd.
