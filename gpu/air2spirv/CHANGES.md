# ioswine task 007: AIR/metallib to SPIR-V translator (research + skeleton)

## What this is

This component includes a freestanding C reader for the .metallib container, a
freestanding LLVM bitcode walker, a minimal AIR to SPIR-V emitter for a
trivial shader pair, and a Python scan tool. Everything in `src/` compiles
freestanding (no libc) for the Android NDK target as well as on the host.

## Contents

- `src/metallib.{c,h}`: .metallib reader. 88-byte LE header, function-list tag
  groups (bare 4-byte ENDT), bitcode located by OFFT[2] + MDSZ, wrapper magic
  checked at the exact offset, HASH tags parsed (not verified; that is the
  scan tool's job).
- `src/bitcode.{c,h}`: LLVM bitcode bitstream walker (LSB-first bits, VBR,
  Char6, Array, Blob, BLOCKINFO abbrevs incl. per-block scoping, all block
  IDs incl. STRTAB 23).
- `src/air2spirv.{c,h}`: minimal translator. Emits SPIR-V 1.0 for a trivial
  vertex/fragment pair (one vec4 input, gl_Position, one vec4 output).
- `tools/metallib_scan.py`: stdlib-only inventory tool. Parses a .metallib,
  lists functions with AIR/language versions, wrapper header, metadata tags,
  a heuristic intrinsic listing, and verifies each bitcode blob's SHA-256
  against its HASH tag (MATCH/MISMATCH reported, mismatched blobs must not
  be translated).
- `tests/host/`: `metallib_test.c`, `bitcode_test.c`, `air2spirv_test.c`,
  `rebuild_2015.py` + `ml_2015_check.c` (rebuild the 2015 HelloTriangle
  .metallib from the printed hex dump and check it against the C reader),
  `run_tests.sh` (one command: NDK check, host ASan+UBSan tests, scan,
  2015 reconstruction, spirv-val).

## Verification (independent, by the verifier)

- `bash tests/host/run_tests.sh 100000`: ALL GREEN. NDK r28c freestanding
  compile clean (-Wall -Wextra -Werror); metallib_test 59 checks,
  bitcode_test 89 checks, air2spirv_test 45 checks, ml_2015_check 49 checks,
  all 0 failures; 100,000 fuzz iterations clean each under ASan+UBSan;
  spirv-val validated all 3 emitted modules; scan.py text + JSON OK.
- The 2015 reconstruction parses end to end: 2 functions, vertexShader /
  fragmentShader, OFFT (0,0,0) / (8,8,0xAF0), MDSZ 0xAF0 / 0x8C0, VERS
  (2,0,2,0), wrapper magic exactly at the header's bitcode offset 0x182.
  Both HASH tags report MISMATCH, as expected: the article does not print
  the bitcode bodies, so they are zero-filled in the reconstruction.

## Fixes the verifier made (all re-tested after the fix)

1. Doc section 1.7 "8-byte anomaly" was false: the live dump shows the
   wrapper magic exactly at 0x182, and 0x17A holds `04 00 00 00`, the size
   field of the second private-metadata record. Rewrote 1.7; fixed the
   dependent lines in 1.10, 3.2, 4.3, section 5 stage 0, and section 6 Q2.
   The code was already right (it checks the magic only at the exact offset).
2. Doc section 1.3 had the metadata record order backwards: each record is
   [UInt32 4][ENDT], not [ENDT][UInt32 4]. Fixed; also removed the false
   claim that the private-metadata tail overlaps the bitcode area (the
   sections tile exactly: 0x162-0x171, 0x172-0x181, bitcode from 0x182).
3. Doc section 1.3 tag table implied every tag has a UInt16 size. Stated
   explicitly that ENDT is a bare 4-byte code with no size field.
4. Doc section 1.5 said the embedded-source item count is UInt16. The YuAo
   README table says UInt16, but its parser reads UInt32; the doc now follows
   the parser and notes the discrepancy.
5. Doc section 1.10 had a "platform Int16 >= 0" validation rule that would
   reject every macOS metallib (0x8001 is negative as Int16). Dropped; the
   platform stamp is informational only. Added the same note to section 1.9.
6. Doc section 3.1 said the MetalLibraryArchive package license was not
   stated. It is MIT (LICENSE file in the repo root, GitHub lists MIT).
   Fixed 3.1 and the section 3 summary table.
7. Lane B's "2015 reconstruction" claim was unsupported: no reconstruction
   existed in the tree. Added `tests/host/rebuild_2015.py` (embeds the
   printed hex rows 0x00-0x19F verbatim, zero-fills to 0x1532) and
   `tests/host/ml_2015_check.c` (49 assertions), wired into run_tests.sh.
8. scan.py did not verify SHA-256 against HASH, although doc section 4.8
   step 3 said it did. Added hashlib verification (MATCH/MISMATCH per
   function, plus a `hash_match` field in JSON output).
9. Lane B's "0xc0 row misprint (VERS at 0xc8)" claim was wrong against the
   live page: the printed 0xc0 row already has VERS at 0xcc, exactly the
   "corrected" row. No doc fix needed; the doc does not quote the row.
   (The reconstruction confirms it: ml_2015_check passes with VERS at 0xcc.)

## What works

- Container parsing, bitcode walking, trivial-pair SPIR-V emission,
  spirv-val validation, scan tool with hash verification, 2015
  reconstruction against real printed bytes.

## What was NOT tested

- No real device .metallib has been parsed (no iOS 26 file in hand; the
  only real bytes are the 2015/2018 printed dumps, and only the 2015 one
  is rebuilt here).
- No real AIR bitcode has been walked; the walker is exercised on
  synthetic bitcode only.
- The translator emits a trivial pair only; no real AIR function has been
  translated.
- The first device run is the acceptance test.

## Known limits (stated in the doc)

- scan.py's intrinsic listing is a string heuristic, not a decode.
- SPIR-V emission is version 1.0 in this first path; the doc's stage plan
  targets 1.5 later.
- ml_open is lenient by design (missing OFFT/MDSZ fall back to sequential
  layout; TYPE payloads longer than 1 byte read payload[0]); it is a
  robustness choice for hand-built and older files, not a missing limit.
- The doc's `[guess]` count is 36 (Lane A claimed 17; the doc itself never
  stated a count).

## 087 (Wave 13): Flutter Impeller metallibs and framebuffer fetch

- Metadata reflection: `a2s_inspect_air` now decodes METADATA_STRINGS/VALUE/NODE
  records and flags an argument node `{i32 argIndex, !"air.render_target", ...}`
  as a consumed `[[color(n)]]` input (`A2S_FEAT_FB_FETCH`, component count and
  half/int type). `air.compile.framebuffer_fetch_enable` alone is only
  `A2S_FEAT_FB_FETCH_ENABLE` (permission, no descriptor).
- `a2s_translate_air` returns the typed reject `A2S_TR_ERR_UNSUPPORTED` for a
  fetch-consuming fragment instead of emitting the textured/constant template.
- `a2s_emit_subpass_fetch_fragment`: SPIR-V input-attachment building block
  (InputAttachment, Dim=SubpassData, Sampled=2, InputAttachmentIndex 0,
  OpImageRead at ivec2(0,0)); spirv-val clean.
- `tests/host/flutter_corpus.c` + run_tests.sh walk locally extracted
  `/tmp/opencode/flutter-metallib-*.metallib` (never committed), plain and
  ASan/UBSan with identical output, spirv-val on every emitted module.
- run_tests.sh: `NDK_CLANG` is overridable; `metallib_scan.py` is found at the
  repo-root `tools/`.
