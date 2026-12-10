# Parser fuzzers

libFuzzer + ASan + UBSan harnesses for the lsk wire decoders.

    tools/fuzz_run.sh build             # harnesses + seed corpora (build/fuzz/)
    tools/fuzz_run.sh xpcwire 600       # xpcwire reader/envelope + bsxpc + nsxpc
    tools/fuzz_run.sh bplist 600        # bplist00 parse + write round trip
    tools/fuzz_run.sh repro xpcwire F   # replay one input

One fuzzer at a time, `-rss_limit_mb=1024`, `nice`. Crashes land in
`build/fuzz/<target>/art/`; copy real ones to `tests/fuzz/crashes/`.
