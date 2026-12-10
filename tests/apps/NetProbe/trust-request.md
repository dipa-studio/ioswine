# Decoding the 23G90 SSL request

`trust_request.c` decodes the **input** to Security op 8, independently of the
Mach envelope, TLS transport, crypto engine and trust-decision reply. This is
test code. Its one recognized policy is
`1.2.840.113635.100.1.3.1++sslServer`. `TRUST_APPLE_SSL_DECODED` (6) publishes
an owned request for inspection; it never means that a policy was enforced,
that a certificate was trusted, or that Apple's policy can be renamed
`ioswine.offline-server-auth.v1`. The private capture service still replies
`NSOSStatusErrorDomain/-4` regardless of decoding outcome.

## Evidence

The lead's `build/079-https-guest-9WgkXfV2/capture-stage/guest.log` shows an
actual 23G90 `trust-ca` evaluation: 466-byte leaf, 390-byte explicit anchor,
one two-item policy, string hostname, boolean controls, EKU and algorithm
arrays, and both duration schedules. The genuine `SecTrustEvaluateWithError`
surfaced the capture service's `-4`. Earlier name-redacted `other` entries do
not themselves prove any particular key. After the readiness fix, the lead saw
a ClientHello and an NSURLSession `-1202` refusal on both PC and native; this
still does not prove successful trusted guest HTTPS.

**Effective URL-session policy.** In `online-typed-capture/guest.log` all three
op 8 requests had the same top-level and policy keys. Against the offline
`typed-capture-ScG5ZllS/trust-default/guest.log` the **only** added option was
`KeyUsage` (array of two int64s); the only omitted option was `NoNetworkAccess`
(bool). Those two arms have identical top-level key sets, including absent
`anchors` and absent `anchorsOnly`. The offline `trust-ca` arm additionally
had those two keys. Each run carried one policy; the original online
`decoder=4` was the missing `KeyUsage` decoder, not an unidentified hostname,
CA, or certificate error. A separate `begin other` message is not an evaluation.
The server saw the numeric guest's ClientHello, followed by EOF and no GET;
the guest returned `NSURLErrorDomain/-1202`. Neither code 6 nor -1202 proves
that the requested Apple policy was enforced by a working verifier.

On 23G90 the ordinary `SecPolicyCreateSSL` zeroes the key-usage argument at
`0x188eda318`; BoringSSL instead calls `SecPolicyCreateSSLWithKeyUsage` at
`0x1aae1f64c` (stub `0x1abae4cb0`). `boringssl_helper_ciphersuite_to_key_usage`
at `0x1aae1ece4` returns 1 for protocol `0x0304`, and 0, 1 or 4 on the other
branch. If nonzero, `SecPolicyCreateSSL_internal` calls `add_ku` for that mask
and then zero at `0x188eda9f0–aa08`; the writer creates signed 32-bit CFNumbers
at `0x188ee5334–5368`. This is static evidence for the two allowed pairs. No
mask value was read from a log. `SecPolicyCheckCertKeyUsage` at `0x188ee1194–11bc`
tests entries as **alternatives**: a nonzero option requires all its bits in
the certificate's parsed usage; zero matches zero certificate usage only
(`0x188ee83d0–83e8`). It is not an unconditional wildcard or a terminator.

The pinned **Security** producers identify the following option names. The
shape capture only emits an allowlisted key or `other`; it does not print
values. Decoded values below are for policy input, never credentials or logs.

| Option(s) | Decoded input | Relationship to the independent verifier |
| --- | --- | --- |
| `SSLHostname` | Length-bounded NUL-terminated string, no embedded NUL. | Supplies the reference name only. The helper tests exact DNS/IP SAN matching within its own restricted profile. Wildcards, Unicode and broader Apple matching are not claimed. |
| `TemporalValidity` | Presence and bool value. | Whole-chain validity at the supplied CF time is tested by the helper. Fractional time, boundary behavior and Apple semantics are not declared equivalent. |
| `BasicConstraints`, `CriticalExtensions` | Separate booleans. | CA/path length and unhandled critical extension checks have backend regressions. The Apple option contract as a whole is unsupported. |
| `ServerAuthEKU`, `ExtendedKeyUsage` | Bool, plus ordered array of raw OID-content blobs. The zero-length member in the observed list is retained. | Helper requires explicit serverAuth EKU and digitalSignature. Do not replace the Apple list with that narrower rule or interpret the zero-length item as a trusted wildcard. |
| `KeyUsage` | Separate presence bit and ordered integer pair, limited to the pinned TLS writer's `[1,0]` or `[4,0]`. Reject bool/scalar, unsigned, wrong length, out-of-range masks and other orderings. | Unsupported as Apple policy. Preserve both alternatives; do not translate to one unconditional OpenSSL digitalSignature check. |
| `WeakKeySize`, `WeakSignature`, `KeySize`, `SignatureHashAlgorithms` | Two bools; `KeySize` requires the two signed positive bit thresholds keyed by `42` (RSA), `73` (EC); the hash list is an ordered string array. | Unsupported as Apple policy. OpenSSL authentication level 2 does not prove these per-algorithm, chain-role and trust-store requirements. Values remain in the owned request. |
| `SystemTrustValidityPeriod`, `OtherTrustValidityPeriod` | Distinct ordered arrays of `[XPC_DATE, positive finite DOUBLE]`; preserve signed nanoseconds from Unix epoch and duration seconds. | Unsupported. The real evaluator must classify the anchor correctly and apply the correct issuance-date schedule. These dates are **not** the CF epoch used by `verifyDate`. |
| `UnparseableExtension`, `DuplicateExtension`, `IdLinkage`, `NonEmptySubject` | Four independent bools. | Unsupported as explicit Apple checks. General DER/path validation does not establish all four. |
| `BlackListedLeaf`, `GrayListedLeaf`, `SystemTrustedCTRequired` | Three independent bools. | Unsupported. No authoritative Apple list/CT data, trust classification or equivalent enforcement has been established. |
| `NoNetworkAccess` | Bool; absence is distinct from false or true. | The helper is offline; it cannot implement a policy that requires network/revocation data. Offline operation does not make absent data valid. |

Sources (unslid, iPhone17,3 23G90): `SecPolicyAddBasicX509Options` and
`SecPolicyAddBasicCertOptions` at `0x188edb1c4` and `0x188edb23c`;
`SecPolicyCreateSSL_internal` stores the name at `0x188eda670–680`, separate
system and other schedules at `0x188eda8ec` and `0x188eda9a8`, server EKU and
system CT at `0x188eda9c8` and `0x188eda9dc`. The signature digest list and
RSA/EC minima are constructed at `0x188edaab4` and `0x188edab54`, the EKU list
at `0x188eda280`. `SecTrustSetNetworkFetchAllowed` sets the offline option in
the standalone probe. See [trust-service.md](trust-service.md) for the top-level
wire keys, conditional options and reply contract. For the normal sync writer
`anchorsOnly` is emitted only when true (`0x188ee6fd0–6fec`); `keychainsAllowed`
is emitted unconditionally (`0x188ee6ff0–7000`).

## Handoff and failure boundaries

`trust_decode_request(body, size, out)` takes raw CPX bytes and no descriptors.
It fully validates the frame with `xpcwire`, rejects unknown/duplicate fields
even when empty/false, multiple policies and wrong types. Bounds: **128 KiB**
body and total DER budget, 16 certs per array, 32 KiB per cert, eight list
entries, 32 bytes per OID, 31 bytes per hash string, 253 bytes per reference
name. `verifyDate` is finite, in the helper's 1970–2099 range, and retains
fractional CF seconds. Unsupported OCSP/SCT, exceptions, pins, audit metadata,
out-of-line data and subsequent unknown fields never turn into empty options.
DER is opaque at this layer: parsing and signature validation belong to an
actual verifier. A successful parse alone need not have the full default set
of options: every missing bool and missing option remains distinguishable.

The output is bounded, caller-owned, has no pointers, and is cleared on every
failure. `presented` retains leaf first, `anchors` is separate. Array presence
and the optional `anchorsOnly` bit distinguish system, additive, explicit and
empty-anchor requests. An explicit-only request without an anchor array is
rejected. `keychainsAllowed` and attribution are preserved, not converted into
authority to read keys or modify trust settings.

For a future worker boundary, pass the **Apple profile identity plus all
option masks and values**, `verify_date_cf`, reference, both chains and scope
to a separate process. The C struct in `trust_request.h` is an in-process
representation, not an endian- or version-stable IPC protocol. No compiler
layout should be sent directly over IPC. Authenticate profile/anchor authority
outside this untrusted request. Until each requested constraint is implemented,
the consumer must return unsupported. No verifier is called under `ipc_lock`.

## Checks

```sh
mkdir -p build/trust-decoder
src=tests/apps/NetProbe
clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
  -fno-sanitize-recover=all -iquote libsystem_kernel/src "$src/trust_request.c" \
  "$src/trust_request_test.c" libsystem_kernel/src/xpcwire.c -o build/trust-decoder/host-test
build/trust-decoder/host-test
make -j4 -f Makefile -f "$src/trust-capture.mk" netprobe-trust-capture
```

The synthetic host test checks owned output after destroying the input; present
vs absent/false/empty values; mixed-up dates; nonfinite and oversized values;
duplicate and unknown options/keys; OOL, incomplete frames and multiple
policies. For the genuine guest use the [private capture invocation](trust-service.md#private-capture-and-acceptance)
with the rebuilt `capture.dylib`. The extra receipt is `[trust-capture]
decoder=6` for a recognized structure. Codes 1–5 distinguish bad wire, bad
field, size limit, unknown field, and unsupported operation/policy, respectively.
Only a successful decode emits `policy-shape KeyUsage=int64-array NoNetworkAccess=absent`
for the expected online shape, or `KeyUsage=absent NoNetworkAccess=bool` for
the offline shape. The optional non-evaluation diagnostic labels `eventName`
and `eventAttributes` are matched against fixed strings from Security's analytics
writer (`0x188ee1640–1668`); their values are never logged or handled as policy.

**PC guest replay:** with a fresh process per arm, both `trust-ca` and
`trust-default` produced `begin evaluate` and `decoder=6`. In both cases
the Security client returned `accepted=0`, `NSOSStatusErrorDomain/-4`,
as intended for the capture-only service. This verifies that both real
messages could be decoded, including the request without explicit anchors;
it does not validate their certificates. Logs:
`build/079-https-guest-9WgkXfV2/typed-capture-ScG5ZllS/{trust-ca,trust-default}/guest.log`.

A later live HTTPS replay reached operation 8 three times after the numeric
loopback server saw a ClientHello. With `KeyUsage` decoding added, each
request reported `decoder=6`, `KeyUsage=int64-array`, and
`NoNetworkAccess=absent`. The observer deliberately still returned a service
error; `NSURLSession` reported `-1202` and the server received no GET. This
verifies decoding the online request, not that its policy was enforced.
See `build/079-https-guest-9WgkXfV2/online-policy-*/run/{guest,server}.log`.
