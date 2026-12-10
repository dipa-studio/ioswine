# Offline serverAuth verifier

`verify_server_auth` ([header](server_auth.h)) is an in-memory C++17 backend
for one explicit profile, `ioswine.offline-server-auth.v1`. Its chain engine
is OpenSSL 3 `X509_verify_cert`. It runs on a 64-bit Linux host, with no
socket, XPC service, app data files or trust-store installation. The test
links only `libcrypto` beyond the ordinary C++/system runtime. A future
Android worker would need its own maintained crypto dependency and an
app-isolated process boundary; do not link this module into the bionic-free
guest or depend on Android's private system `libcrypto` ABI.

## Run from the worktree root

```sh
python3 tools/trust-helper/host_check.py
# For a verifier-only worktree, run the Apple adapter with the parent's real C decoder:
python3 tools/trust-helper/host_check.py --decoder-root /path/to/ioswine
```

Requires Clang++ with ASan/UBSan, `pkg-config`, OpenSSL 3 development files
and Python `cryptography` with `x509.verification` (tested with 50.0.2).
The test creates fresh synthetic P-256 keys **in memory**, with fixed 2030
leaf dates and names. Public fixtures, test controls and binaries enter a
private temporary directory under `build/`, removed on exit. The test points
`SSL_CERT_FILE` at the correct synthetic root: an unknown-issuer case would
start passing if the backend ever consulted environmental roots.

The native checks cover a three-cert path including its returned DER,
DNS/IPv4/IPv6 SAN, wrong name, unknown issuer, missing intermediate,
substituted issuer key, signature corruption, validity at the requested
date, path length, critical extensions and leaf purpose. PyCA's separate
Rust X.509 verifier independently checks the common chain/name/date cases.

## Profile and limits

| Requested mode | Required `anchors` input | Outcome |
|---|---|---|
| `custom_only` | Present array (possibly empty) | Verify using **only** this call's explicit self-signed CA roots. An empty array confers no trust. |
| `system` | Absent | `system_store_unavailable`: no authoritative guest system trust provider. |
| `additive` | Present array | `system_store_unavailable` even if a supplied root alone would validate. |
| Missing/unknown mode or inconsistent array presence | — | `invalid_request` |

- A request supplies one reference name and `CFAbsoluteTime` in seconds since
  2001-01-01 UTC. Only finite dates from 1970 through 2099 are supported;
  the backend floors to an X.509 second and uses OpenSSL's validity boundary
  behavior. It never falls back to the wall clock.
- The first presented cert is the leaf. All later entries are untrusted
  candidates, including self-signed certs. Both arrays are limited to 16
  certs, each buffer to one OpenSSL-decoded cert of at most 32 KiB with no
  trailing data. An intermediate anchor or leaf pin is unsupported.
- OpenSSL checks the path, purpose (`SSL_SERVER`), signatures, critical
  extensions and constraints with strict X.509 validation, policy processing,
  root signature checking and authentication level 2. The leaf must be an
  end entity with explicit `serverAuth` EKU and `digitalSignature` key usage.
- DNS uses exact SAN matching (case-insensitive); wildcard matching and CN
  fallback are disabled. The reference must have ASCII letter/digit/hyphen
  labels and the last label must start with a letter. No Unicode conversion,
  trailing dot, URL, port or wildcard reference. Bare IPv4/IPv6 literals
  use OpenSSL's binary IP SAN comparison; no DNS or network fetch occurs.
- Any other policy identifier or any `additional_requirements` entry gets
  `unsupported_policy`. This includes Apple-specific validity/key rules,
  keychain searches, exceptions, revocation/OCSP, CT, pins, ATS or other
  unspecified restrictions. The profile performs **no revocation check**.
- Acceptance returns only the evaluated leaf-to-root path. Rejection returns
  a native verify error and failing depth, distinct from unsupported inputs
  or backend failure; no inferred Apple OSStatus/`details` or guest reply.
  Each call owns its store, path and thread-local crypto error diagnostics.

## Apple SSL option coverage (23G90)

The [coverage adapter](apple_ssl_coverage.h) takes the actual
`trust_decode_request` status plus its original `const trust_request&`. It
does not call the private verifier. Keep the original struct alongside the
report: it owns the hostname, DER arrays, date, keychain flag, attribution,
option masks and **all** raw option values. Do not use either struct as an
IPC format. The caller must pair the result with the same decode, not accept
a status or C struct purportedly produced by an unauthenticated peer.

```cpp
auto status = trust_decode_request(body, size, &owned);
auto report = ioswine::trust::inspect_apple_ssl(status, owned);
```

The result is `not_decoded`, `invalid_input`, or **`unsupported_policy`**.
There is no acceptance or rejection result. `remaining_options` starts with
every present bit, including false bools and future unknown bits. It can clear
only `KeyUsage`, and only for a checked match or mismatch. A mismatch remains
in the attribute report; an empty mask would still not constitute trust.

| Decoded input | What the adapter actually checks |
|---|---|
| `KeyUsage` | Whole leaf option for the pinned writer's two pairs. `[1,0]`: `digitalSignature` **or missing KU**; `[4,0]`: `keyEncipherment` **or missing KU**. A present nonmatching KU fails even though zero is in the list. Absent option is distinct. Duplicate, malformed or unsupported extension encodings do not take the missing-KU branch. |
| `ExtendedKeyUsage` | Leaf component only. A nonempty policy OID matches identical OID content in the leaf. An empty item allows an absent EKU, never an arbitrary present EKU. `anyExtendedKeyUsage` is an ordinary list member in this leaf check. All entries must be understood, including after a match. Sub-CA EKUs depend on the **selected path**, so the option bit stays pending. `ServerAuthEKU` is a separate, wholly pending check. |
| `SystemTrustValidityPeriod`, `OtherTrustValidityPeriod` | Compute **both conditional answers** from the leaf's `notBefore` and `notAfter`. For **each** rule with `notBefore >= start`, require `lifetime <= max_seconds`. Exact equality passes. Starts use Unix nanoseconds, never CF `verifyDate`. Only integral cutoffs and integral UTC certificate times are supported. Source membership and user-leaf exceptions have not been decided; **neither bit is cleared**. |
| Anchor mode, `keychainsAllowed` | Classify explicit-only, system, or additive; carry the keychain permission. An explicitly supplied root can also belong to the system store. Mode is not proof of terminal chain, root ownership, authority or exemptions. |
| All others | Outstanding, including hostname, temporal validity, critical extensions, weak key/signature/size/hash options, rules based on subjects/extensions, lists and CT. The private profile does not satisfy their Apple semantics. Nothing imports roots, applies pinning/Valid updates, consults keychains, or implicitly allows revocation/network requirements. |

OpenSSL decodes certificate attributes. No Apple path builder or policy engine
is linked. The KU pair interpretation is supported by the [pinned disassembly
and captures](../../tests/apps/NetProbe/trust-request.md), for iPhone17,3
23G90, cache UUID `F216D3F4-7064-3359-8840-41C1D1A2A72E`. The remaining
attribute algorithms are grounded in published Apple Security-61901.0.87.0.1:
[KU and filtered EKU comparisons](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecPolicyLeafCallbacks.c#L58-L158),
[leaf and sub-CA EKU](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/trust/trustd/SecPolicyServer.c#L343-L396),
[cutoffs, root class and leaf exception](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/trust/trustd/SecPolicyServer.c#L2116-L2182).
Published source is not a reference verdict from the 23G90 daemon. A DER
directory or an explicit request anchor alone cannot supply its policy decisions.

The host test builds synthetic op 8 frames with the real C builder/decoder,
then checks the report and that the owned input is byte-for-byte unchanged.
Offline/online option shapes, 14 KU/EKU comparisons against independent
PyCA certificate parsing, nonmatching SGC/any/missing EKUs, boundary and
conflicting schedules, all three anchor modes and unsupported fields are
covered. Both genuine captures remain unsupported, regardless of the
negative reply codec or a conditional attribute match. No guest service is
registered by either entry point.
