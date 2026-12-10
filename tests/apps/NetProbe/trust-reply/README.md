# Reading synthetic trust rejections with Security.framework

This private fixture exercises the **client's reply reader** for operation 8.
The sender selects a fixed rejection by name. It does not evaluate the input
policy, verify certificates or modify trust settings. Even `trust-ca` with its
correct local CA can be given a synthetic `expired` or `untrusted-root` reply.
The existing [NetProbe guest](../main.m) calls the real `SecTrustEvaluateWithError`
and prints the returned boolean, CFError domain and code.

## Reply on the wire

* `result` is an XPC **signed int64**. The fixture's only result is `5`,
  `kSecTrustResultRecoverableTrustFailure`. It is neither an OSStatus nor a DER
  integer. A structured service error instead has **no** `result`.
* `chain` is an XPC **array of inline data**. Each element is a complete X.509
  certificate DER, leaf first; the array itself is not DER-encoded. This fixture
  copies the request's public leaf and, for the two-element tests, the separate
  public fixture CA. It does not derive a path by verifying those certificates.
* `details` is XPC **data containing one DER property list**. The outer array
  is a constructed SEQUENCE (`30`), each dictionary a constructed SET (`31`),
  each key/value pair a constructed SEQUENCE (`30`). The check name is a
  UTF8String (`0c`), its failed boolean is `01 01 00`. An unaffected certificate
  has an empty dictionary (`31 00`), not a missing slot. Thus details index
  *i* matches `chain[i]`. For example the complete wrong-host value is
  `30 16 31 12 30 10 0c 0b`, the eleven bytes `SSLHostname`, then
  `01 01 00 31 00`. Optional `info` is omitted in every case.

| Case | `details` in leaf-first order (notation only) | 23G90 client result (PC) |
|---|---|---:|
| `wrong-host` | `[{SSLHostname: false}, {}]` | `-67602` (`errSecHostNameMismatch`) |
| `missing-issuer` | `[{MissingIntermediate: false}]`, leaf only | `-25318` (`errSecCreateChainFailed`) |
| `untrusted-root` | `[{}, {AnchorTrusted: false}]`, self-signed terminal root | `-67843` (`errSecNotTrusted`) |
| `expired` | `[{TemporalValidity: false}, {}]` | `-67818` (`errSecCertificateExpired`) |
| `no-details` | Key omitted; `result=5`, ordinary two-cert chain | `-26276` |
| `malformed-details` | `31 00`: valid empty dictionary, wrong outer type for `details`; otherwise identical | `-50` |
| `service-error` | No `details`, `result` or `chain`; XPC `error={domain: "NSOSStatusErrorDomain", code: int64(-4)}` | `-4` (prior capture control) |

`missing-issuer` and `untrusted-root` cover different meanings of “unknown
issuer.” In the open daemon source, a non-self-signed terminal certificate with
no issuer gets `MissingIntermediate`; an untrusted self-signed terminal gets
`AnchorTrusted`. A TLS alert alone cannot select between them. Only the key
under test fails in each synthetic case. Real evaluations can have additional,
higher-priority failures.

## Evidence and limits

* **Previous 23G90 guest observation:** the capture-only service returned a
  nested `-4` service error and NetProbe surfaced `NSOSStatusErrorDomain/-4`.
  The earlier unavailable service yielded `-26276`. The [capture report](../trust-service.md)
  and [typed request report](../trust-request.md) identify the logs. Neither
  experiment observed a daemon's policy rejection.
* **Pinned client, static evidence:** the [23G90 cache analysis](../trust-service.md#pinned-client-contract-static-evidence)
  identifies the synchronous reader at `0x188ee7f08`, its `details`/`chain`/`result`
  helpers at `0x188ee7a78`/`0x188ee7b78`/`0x188ee7cb4`, and the check-map
  lookup at `0x189005a34–0x189005adc`. The table records used here are
  `0x1e64edfc0` (name), `0x1e64edfe0` (time), `0x1e64ee200` (root), and
  `0x1e64ee210` (chain). These are unslid addresses from the existing report;
  the private worktree does not contain another copy of the cache.
* **Open source:** Apple's [Security-61901.0.87.0.1](https://github.com/apple-oss-distributions/Security/tree/db15acbe6a7f257a859ad9a3bb86097bfe0679d9)
  is an independent source, not an assertion of source/binary identity.
  [trustd.c:687–698](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/trust/trustd/trustd.c#L687-L698)
  writes the signed result, optional plist details/info and an XPC chain;
  [SecCertificate.c:7098–7111](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecCertificate.c#L7098-L7111)
  appends each cert as data. [SecuritydXPC.c:320–355](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecuritydXPC.c#L320-L355)
  writes DER data; [lines 434–455](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecuritydXPC.c#L434-L455)
  distinguish missing data from a present non-array. The elementary tags and
  nesting are in [`der_array.c`, `der_dictionary.c`, `der_string.c` and `der_boolean.c`](https://github.com/apple-oss-distributions/Security/tree/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/utilities).
  [SecPolicyChecks.list](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecPolicyChecks.list#L20-L68)
  gives the names, recoverable class and status mappings. [SecPolicyServer.c](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/trust/trustd/SecPolicyServer.c#L1255-L1286)
  shows the two terminal-certificate cases; see also lines 421–439, 1338–1341
  and 2794 for hostname, validity and dictionary insertion.
  [SecTrust.c:1037–1093](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecTrust.c#L1037-L1093)
  indexes the chain at the failed certificate and maps the detail key to a
  priority/status. [Lines 1211–1226](https://github.com/apple-oss-distributions/Security/blob/db15acbe6a7f257a859ad9a3bb86097bfe0679d9/OSX/sec/Security/SecTrust.c#L1211-L1226)
  distinguish an evaluation API error from a completed negative decision.
* **Observed here:** the ASan/UBSan host test parsed all seven replies, checked
  DER nesting, dictionary indexes, false booleans, int64 vs data/array types,
  exact chain bytes and the independent service-error shape. It used synthetic
  bytes of the captured 466/390 lengths, not X.509 validation. The largest
  reply (`expired`) took 984 of the 1000 inline body bytes. Too little
  room for the second cert, the wrong request opcode and a mismatched name each
  returned a structured `-4` without a partial `result`. Both the arm64e private
  library and arm64 guest probe linked.
* **23G90 guest replay on PC:** seven fresh processes reported `accepted=0`
  and the seven distinct `NSOSStatusErrorDomain` codes in the table. Every
  case received the selected sender reply and the offline probe exited 25.
  Logs: `build/trust-reply-o_e2n9ke/`. This verifies how the client reads
  negative replies; the fixture did not evaluate a chain or establish HTTPS trust.

## Reproduce

From the worktree root, build the private dylib, the existing guest probe and
run the host checks. The make fragment must be included explicitly.

```sh
f=tests/apps/NetProbe/trust-reply
make -j4 -f Makefile -f "$f/fixture.mk" netprobe-trust-reply-host netprobe-trust-reply
```

**Parent PC acceptance**, using an existing 23G90 `tools/qrun` stage:

```sh
certs=$(mktemp -d "$PWD/build/trust-reply-certs-XXXXXXXX")/public
python3 tests/apps/NetProbe/https_fixture.py --named --self-test --export-certs "$certs"
python3 tests/apps/NetProbe/trust-reply/guest.py "$certs"
```

Alternatively pass an existing NetProbe public `leaf.der`/`ca.der` directory.
The certificate exporter runs the existing host loopback TLS controls; the
guest evaluations need no listener, network or private keys.
`guest.py` prints its new `build/trust-reply-*/` log directory. It uses a fresh
QID and process per case, selects only the private `reject.dylib`, disables IPC
byte tracing, checks the sender receipt, reads the actual CFError and requires
the probe's rejection exit `25`. A missing receipt, timeout, generic error in
place of a policy code, unexpected acceptance, or policy code for a control
fails the run. The two details controls need not differ from one another.

`sender.c` registers only when the explicit case and offline probe arm match;
it refuses an occupied service or generic IPC byte tracing. The existing
`trust_request.c` must decode the observed one-policy request and the inline
chain must fit the current reply buffer. A `[trust-reply] fallback` receipt
means the selected reply was **not sent**; do not count it as a case result.
