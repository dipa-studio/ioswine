#!/usr/bin/env bash
# Build and run every host unit test (plain cc + ASan/UBSan). Sources that include "linux.h" are built from a
# private copy of libsystem_kernel/src with tests/host/host-shim/linux.h in place of the aarch64 one.
#
# ioswine 019 changes (lane 07):
#   - HOSTTEST_VARIANT selects the build flavour: plain, asan, or both (default both).
#     The original script ran ASan/UBSan only; both variants now run and each test
#     binary is named <name>-asan or <name>-plain.
#   - Two pre-existing tests the original script never ran are wired in:
#     snapshot_test (task 046 area) and kevent_pset_test (task 016 area).
#     rt_selftest is NOT a host unit test (it is the loader runtime selftest,
#     built by the Makefile) and is still left out.
#   - Four new 019 gap tests from lanes/07-hosttests/tests/ are wired in:
#     e2e_touch_present_test, snapshot_046_regression_test,
#     pump_workqueue_test, fuzz_touch_damage_utf8_test.
#   - ioswine 020 changes (lane 07): three new tests, wired explicitly
#     below and added to WIRED_TESTS:
#       device_log_replay_test - replays the two 019 device logs
#         (tests/host/fixtures/touch-019-*.txt) and asserts the exact
#         failure signatures; the selftest GATE (part 3) FAILS on the
#         unpatched tree and passes only once lanes 01-03's fixes are
#         merged (see the test header).
#       e2e_touch_window_test - synthetic presenter DOWN/MOVE/UP
#         through the full chain to window hit-test and tab switch;
#         the wire tap gate FAILS on the unpatched tree (lane 01).
#       workloop_race_test - drives the kq/wq state machine through
#         the device crash sequence (slot=0, flags 0x464005,
#         nevents=1); a conformance pin for lane 03, not a red/green
#         gate for the libdispatch trap itself.
#     snapshot_pipeline_test damage-slot race fix: the damage section
#     now reads slot (presents_seen - 1) % 128 after the ack instead
#     of sampling presents_seen before the present (019 fix round
#     flake: 5 damage-rect failures, then green).
#   - Lane discovery: any other lane's host test found under
#     $IOSWINE_019_LANES/*/tests/*_test.c is built and run when it ships a
#     BUILD.txt manifest next to it (SRCS: and DEFS: lines, see below);
#     without a manifest it is reported SKIP so a missing build recipe is
#     visible instead of silently untested. Lane 07 is wired explicitly
#     above and skipped by discovery.
#   - Every run prints one PASS/FAIL/BUILD-FAIL/TIMEOUT/SKIP line per test
#     plus a TOTAL line at the end. The script exits non-zero on any
#     failure. Test binaries that print a check total keep doing so in
#     the PASS line (last output line).
set -euo pipefail
cd "$(dirname "$0")/.."
LANES_DIR="${IOSWINE_019_LANES:-$PWD/../interactive-uikit/lanes}"
LANE07="$LANES_DIR/07-hosttests"
CC="${CC:-cc}"
VARIANT="${HOSTTEST_VARIANT:-both}"
case "$VARIANT" in
  plain|asan|both) ;;
  *) echo "HOSTTEST_VARIANT must be plain, asan, or both (got: $VARIANT)" >&2; exit 2 ;;
esac

fail=0
pass_count=0
fail_count=0
skip_count=0
total_tests=0

# run <name> [-D...|-I...|-l...] <sources...>
# -D, -I and -l arguments are compiler/linker flags; everything else is a source file.
# Set make_dep for a test that needs a separately built helper.
# Uses globals: B (build dir), F (current flags), SUFFIX (variant suffix).
# HOSTTEST_JOBS bounds concurrent compile+run jobs (default 2, max 4 on 8 GB hosts).
JOBS_MAX="${HOSTTEST_JOBS:-2}"
case "$JOBS_MAX" in
  [1-9]|1[0-6]) ;;
  *) echo "HOSTTEST_JOBS must be 1..4 (got: $JOBS_MAX)" >&2; exit 2 ;;
esac
launched=()

# run_one <bin> <name> <defs...> -- <libs...> -- <srcs...>: compile and run, print the
# result lines and record PASS/FAIL in <bin>.status for collect().
run_one() {
  local bin=$1 name=$2 rc=0 status=FAIL
  shift 2
  if { [[ -z ${make_dep:-} ]] || [[ -n ${make_done:-} ]] || make "$make_dep" >"$bin.cc.log" 2>&1; } &&
     $CC $F "${defs[@]}" -o "$bin" "${srcs[@]}" -lpthread "${libs[@]}" 2>"$bin.cc.log"; then
    local out
    if out=$(timeout 60 "$bin" 2>&1); then
      echo "PASS $name$SUFFIX: $(echo "$out" | tail -1)"
      status=PASS
    else
      rc=$?
      if [ "$rc" -eq 124 ]; then echo "TIMEOUT $name$SUFFIX (60s)"; else echo "FAIL $name$SUFFIX"; fi
      echo "$out" | tail -5
    fi
  else
    echo "BUILD-FAIL $name$SUFFIX"
    head -5 "$bin.cc.log"
  fi
  echo "$status" >"$bin.status"
}

# collect: wait for background tests, print their output in launch order and count results.
collect() {
  wait || :
  local bin
  for bin in "${launched[@]}"; do
    [ "$JOBS_MAX" -gt 1 ] && cat "$bin.out"
    if [ "$(cat "$bin.status" 2>/dev/null)" = PASS ]; then
      pass_count=$((pass_count + 1))
    else
      fail=1; fail_count=$((fail_count + 1))
    fi
  done
  launched=()
}

# run <name> [-D...|-I...|-l...] <sources...>
# -D, -I and -l arguments are compiler/linker flags; everything else is a source file.
# Set make_dep for a test that needs a separately built helper.
# Uses globals: B (build dir), F (current flags), SUFFIX (variant suffix).
run() {
  local name=$1
  if [[ -n ${HOSTTEST_ONLY:-} && ! $name =~ ^(${HOSTTEST_ONLY})$ ]]; then return 0; fi
  shift
  local defs=()
  local libs=()
  local srcs=()
  local a
  for a in "$@"; do
    case "$a" in
      -D*|-I*|-f*) defs+=("$a") ;;
      -l*|-Wl,*) libs+=("$a") ;;
      *) srcs+=("$a") ;;
    esac
  done
  local bin="$B/$name$SUFFIX"
  total_tests=$((total_tests + 1))
  launched+=("$bin")
  if [ "$JOBS_MAX" -le 1 ]; then
    run_one "$bin" "$name"
    return 0
  fi
  # Helper builds go through make serially; only the test compile+run is concurrent.
  local make_done=
  if [[ -n ${make_dep:-} ]]; then
    make "$make_dep" >"$bin.cc.log" 2>&1 || { echo FAIL >"$bin.status"; echo "BUILD-FAIL $name$SUFFIX" >"$bin.out"; head -5 "$bin.cc.log" >>"$bin.out"; return 0; }
    make_done=1
  fi
  while [ "$(jobs -rp | wc -l)" -ge "$JOBS_MAX" ]; do wait -n || :; done
  run_one "$bin" "$name" >"$bin.out" 2>&1 &
  return 0
}

skip() {
  local name=$1 reason=$2
  total_tests=$((total_tests + 1))
  skip_count=$((skip_count + 1))
  echo "SKIP $name$SUFFIX: $reason"
}

# run_lane_tests: build + run other lanes' tests from BUILD.txt manifests.
# BUILD.txt format (two lines, paths relative to the tree root; $S is the
# build src dir, $P the present-shim src dir, $C the cadisplay src dir):
#   SRCS: tests/host/foo_test.c $S/foo.c
#   DEFS: -DFOO_HOST_TEST=1
# A discovered test whose basename is already wired explicitly in
# run_suite below is skipped silently (uncounted): the lane copy is a
# pre-merge snapshot and re-running it would double-count the same
# test under a second name. A discovered test with no manifest is
# reported SKIP, never silently ignored; every 019 lane test ships a
# BUILD.txt in its lane dir, so a SKIP here means a missing manifest.
#   - ioswine 021 changes (lane 09): test_server_resize - drives the
#     presenter server's static on_cmd through CONFIG_CHANGED and
#     APP_CMD_WINDOW_RESIZED with stub Android headers; the
#     WINDOW_RESIZED gate FAILS on the unpatched tree (10 failures).
WIRED_TESTS="xpcwire_test dispatch_dump_test bsxpc_test sim_test iokit_test snapshot_test kevent_pset_test runloop_wake_secondary_test ipc_review_test kevent_test workloop_crash_test present_test hostpresent_test touch_test device_log_replay_test e2e_touch_window_test workloop_race_test kevent_workloop_024_test hidevent_test metaldev_test cfprefsd_test notifyd_test hidsys_test mg_test lsd_test container_test csops_test daemons_test pathmap_test timing_plist_test thread_reg_test psynch_mutex_test cadisplay_test metallib_test bitcode_test air2spirv_test bkshid_test bkshid_deferring_test keyboard_test cadamage_test carender_test snapshot_pipeline_test cadisplay_stale_test cadisplaylink_test heap067_mainscreen_test presenter_geometry_test snapshot_geometry_test hacks_removal_test touch_plumbing_test e2e_touch_present_test snapshot_046_regression_test pump_workqueue_test fuzz_touch_damage_utf8_test render_kq_concurrent_test vm_xzone_test heap067_vm_test heap067_agtable_test heap067_repro_vm_locks_test sem_test mach_sem_test necp_test iflist_test cfstream_net_test launchd_listener_test cas_display_test attributegraph_test navigation_test backdrop_test webkit_test test_server_resize device_log_replay_021_test heap067_objc_test heap067_repro_test liquid_glass_test psynch_rwlock_test heap067_lock_test heap067_dict_test heap067_wildwrite_test mem_entry_test heap067_tuikb_validate_test heap067_kblayout_bytes_test uttype_registry_test"
WIRED_TESTS+=" gles_dispatch_test input_geometry_probe_test click_latency_test"
WIRED_TESTS+=" runtime_hook_inherit_test runtime_binding_bugs_test dsc_alias_test tlv_table_test typed_defaults_test loader_dlerror_test"
WIRED_TESTS+=" dnssd_test dnssd_registration_test"
WIRED_TESTS+=" haptics_test haptics_e2e_test audio_bridge_test audio_remoteio_test audiosession_test thread_suspend_test thread_port_rollback_test"
WIRED_TESTS+=" chmod_test utimes_test getattrlist_test bsd_fs_xattr_test nonroot_fs_test appstore_bsd_test commpage_cpulist_test bsd_top25_wave13_test duckduckgo_content_rulelist_test final9_stubs_wave14_bsd_test final9_stubs_wave14_mach_test final9_stubs_wave14_svchost_test final9_stubs_wave14_time_test"
WIRED_TESTS+=" document_picker_placeholder_test document_picker_delivery_test safari_bridge_test export_share_wiring_test keyboard_i18n_test"
WIRED_TESTS+=" trust_helper_proxy_test ipc_crossproc_test webkit_launch_test webkit_beprocess_test vm_remap_trampoline_test net_throughput_test fat_macho_test net_trace_test"
WIRED_TESTS+=" gap_log_test gap_log_weak_test gap_sites_test mach_appstore_apis_test"
WIRED_TESTS+=" ca_prof_test crash_report_test guest_signal_test"
WIRED_TESTS+=" hangwd_test"
WIRED_TESTS+=" bplist_date_test"
WIRED_TESTS+=" review_memory_thread_test review_memory_vm_test"
run_lane_tests() {
  local t
  # Two layouts are recognised: lanes/<lane>/tests/*_test.c and
  # lanes/<lane>/tests/host/*_test.c. Deeper copies (scratch-tree/,
  # patched/, files/ subtrees that mirror the whole tree) are NOT
  # discovered: they are working copies, not lane test submissions,
  # and discovering them would re-run the tree's own tests under a
  # lane name. A lane test lives at one of the two paths above and
  # ships a BUILD.txt manifest next to it.
  for t in "$LANES_DIR"/*/tests/*_test.c "$LANES_DIR"/*/tests/host/*_test.c; do
    [ -e "$t" ] || continue
    case "$t" in
      "$LANE07"/*) continue ;;
      # 020 lane dir is named 07-host-tests, not 07-hosttests.
      "$LANES_DIR/07-host-tests"/*) continue ;;
    esac
    # Lane name is the first path component under $LANES_DIR (not the
    # parent dir of the test: for tests/host/*_test.c that would be
    # "tests").
    local rel="${t#$LANES_DIR/}"
    local lane="${rel%%/*}"
    local name
    name=$(basename "$t" .c)
    # Already wired explicitly in run_suite: same test, do not run twice.
    case " $WIRED_TESTS " in
      *" $name "*) continue ;;
    esac
    local manifest
    manifest="$(dirname "$t")/BUILD.txt"
    if [ ! -f "$manifest" ]; then
      skip "$lane/$name" "no BUILD.txt manifest next to the test"
      continue
    fi
    local srcs_line defs_line
    # The greps must not fail the script: with pipefail + set -e a
    # manifest without an SRCS: line (lane 09's comment-only
    # BUILD.txt) used to abort the whole suite here instead of
    # reaching the SKIP below.
    srcs_line=$(grep '^SRCS:' "$manifest" | head -1 | sed 's/^SRCS: *//' || true)
    defs_line=$(grep '^DEFS:' "$manifest" | head -1 | sed 's/^DEFS: *//' || true)
    if [ -z "$srcs_line" ]; then
      skip "$lane/$name" "BUILD.txt has no SRCS: line"
      continue
    fi
    # Expand $S/$P/$C in the source list, then run with the manifest defines.
    local expanded
    expanded=$(eval "echo $srcs_line")
    local defs_arr=()
    if [ -n "$defs_line" ]; then
      read -r -a defs_arr <<< "$defs_line"
    fi
    run "$lane/$name" "${defs_arr[@]}" $expanded
  done
}

# run_suite: run the whole list once under the current flags (F) and
# build dir (B). Globals S, P, C point at the prepared source copies.
run_suite() {
  local S=$B/src P=$B/srcp C=$B/srcc make_dep=
  run xpcwire_test  tests/host/xpcwire_test.c  $S/xpcwire.c
  run bsxpc_test    tests/host/bsxpc_test.c    $S/xpcwire.c $S/bsxpc.c
  run rbs_audit_test tests/host/rbs_audit_test.c
  run sim_test      tests/host/sim_test.c      $S/xpcwire.c $S/bsxpc.c $S/svchost.c $S/fakeboard.c $S/fakerb.c $S/lsd.c $S/csops.c $S/bplist.c $S/container.c
  run iokit_test    tests/host/iokit_test.c    $S/iokit.c $S/iosurface.c
  local relay_sources="tests/host/ipc_crossproc_support.c $S/ipc.c $S/ipc_relay_io.c $S/iokit.c $S/iosurface.c"
  run ipc_crossproc_test tests/host/ipc_crossproc_test.c $relay_sources
  run trust_helper_proxy_test -Wl,--wrap=trust_bridge_register_service tests/host/trust_helper_proxy_test.c $relay_sources $S/trust_bridge.c $S/xpcwire.c
  run webkit_beprocess_test -DKEVENT_HOST_TEST=1 -Wl,--wrap=ipc_relay_parent tests/host/webkit_beprocess_test.c $relay_sources $S/webkit_relay_api.c $S/xpcwire.c $S/kevent.c
  run snapshot_test -DSNAPSHOT_HOST_TEST=1 tests/host/snapshot_test.c $S/snapshot.c
  run document_picker_placeholder_test tests/apps/DocumentPickerProbe/placeholder_test.c
  run navigation_test -DSNAPSHOT_HOST_TEST=1 tests/host/navigation_test.c $S/snapshot.c
  run backdrop_test -DSNAPSHOT_HOST_TEST=1 tests/host/backdrop_test.c $S/snapshot.c
  run kevent_pset_test -DKEVENT_HOST_TEST=1 tests/host/kevent_pset_test.c $S/kevent.c $S/ipc.c
  # w32: CFRunLoopWakeUp on a secondary thread; one wakeup port in every
  # mode's port set (XNU multi-set membership), insert-after-block wakeups.
  run runloop_wake_secondary_test -DKEVENT_HOST_TEST=1 tests/host/runloop_wake_secondary_test.c $S/kevent.c $S/ipc.c
  # review-ipc: lost knote wakeups (notifyd, kobject send-once replies),
  # stale-size drains destroying the head message, immediate DEAD_NAME /
  # SEND_POSSIBLE, qlimit-1 wakeup coalescing, insert_right under a set
  # name, plus a randomized hook/receive interleaving model check.
  run ipc_review_test -DKEVENT_HOST_TEST=1 tests/host/ipc_review_test.c $S/kevent.c $S/ipc.c
  run gap_log_test -DIOSW_GAP_HOST tests/host/gap_log_test.c $S/gap_log.c
  run gap_log_weak_test tests/host/gap_log_weak_test.c
  run gap_sites_test -DIOSW_GAP_HOST tests/host/gap_sites_test.c $S/svchost.c $S/xpcwire.c $S/gap_log.c
  run ca_prof_test -DCA_PROF_HOST tests/host/ca_prof_test.c $S/ca_prof.c
  run crash_report_test -Iloader tests/host/crash_report_test.c $S/crash_report.c
  run guest_signal_test -DGUEST_SIGNAL_HOST_TEST -Ilibsystem_kernel/src tests/host/guest_signal_test.c
  run hangwd_test -DHANGWD_HOST_TEST -D_GNU_SOURCE tests/host/hangwd_test.c $S/hangwd.c
  run kevent_test      -DKEVENT_HOST_TEST=1 tests/host/kevent_test.c $S/kevent.c
  # 067 lane 09 (phase 1): ipc.c descriptor-walk bounds, OOL range
  # probe, receive-trailer overrun, ipc_msg_destroy deallocate flag.
  # The W1/W2/W3/W5 gates FAIL on the unpatched tree and pass with
  # the fix.
  run heap067_wildwrite_test -DKEVENT_HOST_TEST=1 tests/host/heap067_wildwrite_test.c $S/ipc.c $S/kevent.c $S/vm.c
  run workloop_crash_test -DKEVENT_HOST_TEST=1 tests/host/workloop_crash_test.c $S/kevent.c
  run workloop_race_test -DKEVENT_HOST_TEST=1 tests/host/workloop_race_test.c $S/kevent.c $S/ipc.c
  # 024 lane 07: kevent/workloop traps (a) Invalid wlh and (b) sync-waiter
  # ownership handoff. The DISCOVER / ESTALE gates FAIL on the unpatched
  # tree and pass once the 024 fixes merge (see the test header).
  run kevent_workloop_024_test -DKEVENT_HOST_TEST=1 tests/host/kevent_workloop_024_test.c $S/kevent.c $S/ipc.c
  local F0="$F"
  F="${F/-iquote $B\/src/-iquote $P}"
  run present_test -DPRESENT_TEST tests/host/present_test.c $P/present.c $P/protocol.c
  run hostpresent_test -DPRESENT_TEST -DHOSTPRESENT_LIB -Itools/hostpresent tests/host/hostpresent_test.c tools/hostpresent/hostpresent.c $P/present.c $P/protocol.c $P/touch_input.c
  run document_picker_delivery_test -DPRESENT_TEST -DHOSTPRESENT_LIB -DDOCPICK_HOST_TEST=1 -Itools/hostpresent tests/host/document_picker_delivery_test.c tools/hostpresent/hostpresent.c $P/document_picker_delivery.c $P/container.c $P/present.c $P/protocol.c $P/touch_input.c
  run safari_bridge_test -DPRESENT_TEST -DHOSTPRESENT_LIB -Itools/hostpresent tests/host/safari_bridge_test.c tools/hostpresent/hostpresent.c $P/present.c $P/protocol.c $P/touch_input.c
  run export_share_wiring_test -DPRESENT_TEST -DESB_HOST_TEST=1 tests/host/export_share_wiring_test.c $P/export_share_bridge.c $P/container.c $P/present.c $P/protocol.c
  run haptics_e2e_test -DPRESENT_TEST -DHOSTPRESENT_LIB -DHAPTICS_HOST_TEST -Itools/hostpresent tests/host/haptics_e2e_test.c tools/hostpresent/hostpresent.c $P/haptics.c $P/present.c $P/protocol.c $P/touch_input.c
  run touch_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/touch_test.c $P/touch.c $P/present.c $P/protocol.c $P/touch_input.c
  # Input geometry checks and gesture fuzzer. Every proved bug prints [PROVED].
  run input_geometry_probe_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/input_geometry_probe_test.c $P/touch.c $P/present.c $P/protocol.c $P/touch_input.c $P/hidevent.c -lm
  run click_latency_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/click_latency_test.c $P/touch.c $P/present.c $P/protocol.c $P/touch_input.c
  run device_log_replay_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/device_log_replay_test.c $P/touch.c $P/present.c $P/protocol.c
  run e2e_touch_window_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/e2e_touch_window_test.c $P/touch.c $P/present.c $P/protocol.c
  # 021 lane 10: replay the two 021 device logs (crash B + crash C)
  # through route C with the KIF mock; the tracking gate (part 3)
  # FAILS on the unpatched tree (TouchUpInside hack fires) and
  # passes once lane 04 removes it. -I$C finds cadisplay.h for the
  # part 4 vsync liveness check; $P/touch.c + $P/present.c supply
  # the touch pipeline, $C/cadisplay.c the vsync clock.
  run device_log_replay_021_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 -I$C tests/host/device_log_replay_021_test.c $P/touch.c $P/present.c $P/protocol.c $C/cadisplay.c $S/attributegraph.c
  # 067 lane 04: touch.c route C lifetime fixes (fallback NSSet dangle,
  # UITouch alloc balance, HID event CFRetain balance). The gates FAIL
  # on the unpatched tree and pass with the fix (see the test header).
  run heap067_objc_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/heap067_objc_test.c $P/touch.c $P/present.c $P/protocol.c
  # 067 lane 07 Test A: end-to-end random-tap repro (route C KIF
  # double-retain RED GATE: 2 intended failures on the unpatched
  # tree). Same F swap as device_log_replay_021_test.
  run heap067_repro_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 -DAG_HOST_TEST=1 -I$C tests/host/heap067_repro_test.c $P/touch.c $P/present.c $P/protocol.c $C/cadisplay.c $S/attributegraph.c
  F="$F0"
  run hidevent_test tests/host/hidevent_test.c $S/hidevent.c $S/protocol.c
  run metaldev_test -ldl tests/host/metaldev_test.c $S/metaldev.c $S/vkshim.c
  run haptics_test -DHAPTICS_HOST_TEST tests/host/haptics_test.c $S/haptics.c
  $CC $F -o "$B/audio_probe$SUFFIX" tests/apps/AudioProbe/main.c "$S/audio_bridge.c"
  AUDIO_PROBE_BIN="$B/audio_probe$SUFFIX" run audio_bridge_test -lm tests/host/audio_bridge_test.c $S/audio_bridge.c
  run audio_remoteio_test -lm tests/host/audio_remoteio_test.c $S/audio_remoteio.c $S/audio_bridge.c $S/ipc.c $S/launchd.c $S/xpcwire.c $S/vm.c
  run audiosession_test tests/host/audiosession_test.c $S/audiosession.c $S/xpcwire.c
  run cfprefsd_test tests/host/cfprefsd_test.c $S/cfprefsd.c $S/svchost.c $S/bplist.c $S/bsxpc.c $S/container.c $S/xpcwire.c
  run notifyd_test  tests/host/notifyd_test.c  $S/notifyd.c $S/xpcwire.c $S/bplist.c $S/bsxpc.c
  run hidsys_test   tests/host/hidsys_test.c   $S/hidsys.c
  run mg_test       tests/host/mg_test.c       $S/mg.c $S/bplist.c $S/xpcwire.c $S/container.c $S/svchost.c $S/bsxpc.c
  run lsd_test      tests/host/lsd_test.c      $S/lsd.c $S/svchost.c $S/xpcwire.c $S/bsxpc.c $S/bplist.c $S/container.c $S/csops.c
  run webkit_test   tests/host/webkit_test.c   $S/launchd.c $S/xpcwire.c
  run webkit_launch_test tests/host/webkit_launch_test.c $S/xpcwire.c $S/bsxpc.c $S/svchost.c $S/fakerb.c $S/lsd.c $S/csops.c $S/bplist.c $S/container.c
  run launchd_listener_test tests/host/launchd_listener_test.c $S/launchd.c $S/xpcwire.c
  run dnssd_registration_test tests/host/dnssd_registration_test.c $S/launchd.c $S/dnssd.c $S/iflist.c $S/xpcwire.c
  run dnssd_test tests/host/dnssd_test.c $S/iflist.c $S/xpcwire.c
  run cas_display_test -D_GNU_SOURCE tests/host/cas_display_test.c $S/bks.c $S/ipc.c $S/launchd.c $S/xpcwire.c $S/bplist.c
  run container_test tests/host/container_test.c $S/container.c
  run containermanager_test tests/host/containermanager_test.c $S/containermanager.c $S/container.c $S/xpcwire.c
  run att_tracking_test -DATT_HOST_TEST=1 tests/host/att_tracking_test.c $S/att_tracking.c
  run uttype_registry_test -DUTR_HOST_TEST=1 tests/host/uttype_registry_test.c $S/uttype_registry.c $S/bplist.c $S/xpcwire.c
  run corelocation_test -DCL_HOST_TEST=1 tests/host/corelocation_test.c $S/corelocation_stub.c
  run bg_urlsession_test -DBGUS_HOST_TEST=1 tests/host/bg_urlsession_test.c $S/bg_urlsession.c
  run csops_test    tests/host/csops_test.c    $S/csops.c $S/bplist.c
  run daemons_test  tests/host/daemons_test.c  $S/daemons.c $S/svchost.c $S/bplist.c $S/xpcwire.c
  run pathmap_test  -DPATHMAP_HOST_TEST tests/host/pathmap_test.c $S/pathmap.c
  run chmod_test tests/host/chmod_test.c $S/chmod.c
  run utimes_test -ffunction-sections -Wl,--gc-sections -D_GNU_SOURCE -DPATHMAP_HOST_TEST -Itests/host/utimes-shim tests/host/utimes_test.c $S/utimes.c $S/pathmap.c $S/bsd_io.c
  run appstore_bsd_test -flto -ffunction-sections -Wl,--gc-sections -DPATHMAP_HOST_TEST tests/host/appstore_bsd_test.c $S/pathmap.c $S/bsd_io.c
  run commpage_cpulist_test tests/host/commpage_cpulist_test.c
  run duckduckgo_content_rulelist_test -flto -ffunction-sections -Wl,--gc-sections -DPATHMAP_HOST_TEST tests/host/duckduckgo_content_rulelist_test.c $S/pathmap.c
  run bsd_top25_wave13_test -flto -ffunction-sections -Wl,--gc-sections -DPATHMAP_HOST_TEST tests/host/bsd_top25_wave13_test.c $S/pathmap.c
  run final9_stubs_wave14_bsd_test -flto -ffunction-sections -Wl,--gc-sections -DPATHMAP_HOST_TEST -DFINAL9_BSD tests/host/final9_stubs_wave14_test.c $S/pathmap.c
  run final9_stubs_wave14_mach_test -ffunction-sections -Wl,--gc-sections -DFINAL9_MACH tests/host/final9_stubs_wave14_test.c
  run mach_appstore_apis_test -ffunction-sections -Wl,--gc-sections tests/host/mach_appstore_apis_test.c
  run final9_stubs_wave14_svchost_test -DFINAL9_SVCHOST tests/host/final9_stubs_wave14_test.c $S/svchost.c $S/xpcwire.c
  run final9_stubs_wave14_time_test -DFINAL9_TIME -DTIME_HOST_TEST tests/host/final9_stubs_wave14_test.c $S/time.c
  run getattrlist_test -flto -DPATHMAP_HOST_TEST tests/host/getattrlist_test.c $S/pathmap.c
  run bsd_fs_xattr_test -flto -DPATHMAP_HOST_TEST tests/host/bsd_fs_xattr_test.c $S/pathmap.c
  run nonroot_fs_test -flto -DPATHMAP_HOST_TEST tests/host/nonroot_fs_test.c $S/pathmap.c
  run timing_plist_test -DTIMING_PLIST_PATH='"sysroot-overlay/System/Library/EventTimingProfiles/D47.Default.plist"' tests/host/timing_plist_test.c
  run liquid_glass_test tests/host/liquid_glass_test.c $S/solarium.c
  run thread_reg_test -DTHREAD_HOST_TEST=1 tests/host/thread_reg_test.c $S/thread.c
  run thread_suspend_test -DTHREAD_HOST_TEST=1 -ffunction-sections -fdata-sections -Wl,--gc-sections tests/host/thread_suspend_test.c
  # review-memory: cvwait mutex drop, ULF_DEADLINE, safe-point thread_suspend.
  run review_memory_thread_test -DTHREAD_HOST_TEST=1 -ffunction-sections -fdata-sections -Wl,--gc-sections tests/host/review_memory_thread_test.c
  run thread_port_rollback_test -ffunction-sections -fdata-sections -Wl,--gc-sections tests/host/thread_port_rollback_test.c
  run psynch_mutex_test -DTHREAD_HOST_TEST=1 tests/host/psynch_mutex_test.c $S/thread.c
  run psynch_rwlock_test -DTHREAD_HOST_TEST=1 -latomic tests/host/psynch_rwlock_test.c $S/thread.c
  # 067 lane 01: ulock 64-bit wait lost wakeup (dispatch_once hangs)
  # plus the psynch mutexwait EINTR grant-loss hardening. The H2
  # gates FAIL on the unpatched tree and pass with the fix.
  run heap067_lock_test -DTHREAD_HOST_TEST=1 tests/host/heap067_lock_test.c $S/thread.c
  # 067 lane 05: TUIKBGraphSerialization _deserializationCache race.
  # Phase A expects the race (base behaviour), phase B expects exactly
  # one decode per offset (guarded). `base` mode FAILS by design.
  run heap067_dict_test -DTUIKB_LOCK_HOST_TEST=1 tests/host/heap067_dict_test.c $S/tuikb_lock.c
  F0="$F"
  F="${F/-iquote $B\/src/-iquote $C}"
  run cadisplay_test tests/host/cadisplay_test.c $C/cadisplay.c $S/attributegraph.c
  F="$F0"
  local A=gpu/air2spirv/src
  for t in metallib bitcode air2spirv; do run ${t}_test -I$A gpu/air2spirv/tests/host/${t}_test.c $A/$t.c; done
  local gles_helper=build/gles-helper/gles-helper-host
  make_dep="$gles_helper" IOSWINE_GLES_HELPER_BIN="${IOSWINE_GLES_HELPER_BIN:-$gles_helper}" \
    run gles_dispatch_test -DIOSWINE_GLES_HOST_TEST=1 -Igpu/gles-plugin -Igpu/gles-helper tests/host/gles_dispatch_test.c gpu/gles-plugin/test_video_present.c gpu/gles-plugin/IOSwineGLEngine.c gpu/gles-plugin/gles_dispatch.c gpu/gles-plugin/gles_client.c -lm
  # ioswine 019 lane tests, wired explicitly from tests/host/ (merged
  # tree copies; the lane dirs hold pre-merge snapshots, see
  # run_lane_tests above). Recipes are the lanes' own run lines.
  run bkshid_test -DBKSHID_HOST_TEST=1 tests/host/bkshid_test.c $S/bkshid.c $S/bsxpc.c $S/xpcwire.c $S/svchost.c
  run bkshid_deferring_test -DBKSHID_HOST_TEST=1 tests/host/bkshid_deferring_test.c $S/bkshid.c $S/bsxpc.c $S/xpcwire.c $S/svchost.c
  F0="$F"
  F="${F/-iquote $B\/src/-iquote $P}"
  run keyboard_test -DPRESENT_TEST -DKEYBOARD_HOST_TEST=1 tests/host/keyboard_test.c $P/keyboard.c $P/present.c $P/protocol.c
  run keyboard_i18n_test -DPRESENT_TEST -DKEYBOARD_HOST_TEST=1 tests/host/keyboard_i18n_test.c $P/keyboard.c $P/present.c $P/protocol.c
  run touch_plumbing_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/touch_plumbing_test.c $P/touch.c $P/present.c $P/protocol.c $P/touch_input.c $P/hidevent.c
  run e2e_touch_present_test -DPRESENT_TEST -DTOUCH_HOST_TEST=1 tests/host/e2e_touch_present_test.c $P/touch.c $P/present.c $P/protocol.c
  run fuzz_touch_damage_utf8_test -DTOUCH_HOST_TEST=1 tests/host/fuzz_touch_damage_utf8_test.c $P/touch.c $P/present.c $P/protocol.c
  run snapshot_pipeline_test -DSNAPSHOT_HOST_TEST=1 -DPRESENT_TEST tests/host/snapshot_pipeline_test.c $P/snapshot.c $P/present.c $P/present_api.c $P/protocol.c
  F="$F0"
  run cadamage_test tests/host/cadamage_test.c $S/cadamage.c
  run carender_test -DCARENDER_HOST_TEST=1 tests/host/carender_test.c $S/carender.c $S/cadamage.c
  # 020 lane 09: frames + kq events driven concurrently. All sources
  # build under the $S shim (snapshot.c's presenter calls are weak
  # stubs when present.c is not linked), one cc invocation.
  run render_kq_concurrent_test -DCARENDER_HOST_TEST=1 -DSNAPSHOT_HOST_TEST=1 -DKEVENT_HOST_TEST=1 tests/host/render_kq_concurrent_test.c $S/carender.c $S/cadamage.c $S/snapshot.c $S/kevent.c $S/ipc.c
  run snapshot_geometry_test -DSNAPSHOT_HOST_TEST=1 tests/host/snapshot_geometry_test.c $S/snapshot.c
  run snapshot_046_regression_test -DSNAPSHOT_HOST_TEST=1 tests/host/snapshot_046_regression_test.c $S/snapshot.c
  run hacks_removal_test -DSNAPSHOT_HOST_TEST=1 tests/host/hacks_removal_test.c $S/snapshot.c
  run presenter_geometry_test tests/host/presenter_geometry_test.c $S/protocol.c
  # 021 lane 03: AttributeGraph update-cycle precondition guard.
  run attributegraph_test -DAG_HOST_TEST=1 tests/host/attributegraph_test.c $S/attributegraph.c
  run pump_workqueue_test -DTHREAD_HOST_TEST=1 tests/host/pump_workqueue_test.c $S/thread.c
  # 021 lane 01: VM layer defects behind the xzone SIGTRAP (deallocate
  # rounding leak, FIXED clobber, aligned-allocation over-allocation).
  # vm.c needs no -D flag; the host-shim linux.h supplies sys_mmap /
  # sys_munmap / sys_mprotect and MAP_FIXED_NOREPLACE.
  run vm_xzone_test tests/host/vm_xzone_test.c $S/vm.c
  run review_memory_vm_test tests/host/review_memory_vm_test.c $S/vm.c
  # 067 lane 09 (second round): TUIKB deserializationCache
  # validation swizzle (bisect tool, off by default on device).
  run heap067_tuikb_validate_test -DTUIKB_VALIDATE_HOST_TEST=1 tests/host/heap067_tuikb_validate_test.c $S/tuikb_validate.c
  # 067 lane 02: VM layer defects (vm_region fabrication, remap
  # copy/FIXED handling, vm_copy validation, 16 KiB rounding). The
  # D1-D4 gates FAIL on the unpatched tree and pass with the fix.
  run heap067_vm_test tests/host/heap067_vm_test.c $S/vm.c
  run vm_remap_trampoline_test tests/host/vm_remap_trampoline_test.c $S/vm.c
  # Supply the pinned AttributeGraph call sites and require real, writable
  # aliases after two consecutive grow_region calls.
  run heap067_agtable_test -DAG_VM_HOST_TEST tests/host/heap067_agtable_test.c $S/vm.c
  # 067 lane 07 Test B: VM/locks repro (T1 TUIKB concurrent decode,
  # T2 remap clobber, T5 dict backing UAF, T6 pool/TSD mixing). The
  # 4 remap gates are intended failures on the unpatched tree.
  run heap067_repro_vm_locks_test -DAG_HOST_TEST=1 -DTHREAD_HOST_TEST=1 tests/host/heap067_repro_vm_locks_test.c $S/vm.c $S/thread.c $S/attributegraph.c
  # 067 lane 09: mach_make_memory_entry_64 implemented (task 062);
  # re-enabled. Needs the carender_init stub in the test (024 moved
  # carender_init into ipc.c's 50th-send lazy arm).
  run mem_entry_test tests/host/mem_entry_test.c $S/vm.c $S/ipc.c
  # 067 lane 09 (third round): KBLayouts .dat bytes through lsk_mmap
  # (Solarium lead); skips the real-file part if the sysroot
  # .dat files are absent, synthetic part always runs.
  run heap067_kblayout_bytes_test tests/host/heap067_kblayout_bytes_test.c $S/vm.c
  run sem_test tests/host/sem_test.c $S/sem.c
  run mach_sem_test -ffunction-sections -fdata-sections -Wl,--gc-sections tests/host/mach_sem_test.c
  run necp_test tests/host/necp_test.c $S/necp.c
  # SIGQUIT [lsk DSYNC]: dispatch_sync waiter -> queue chain + dq_state.
  run dispatch_dump_test -DDISPATCH_DUMP_HOST_TEST=1 tests/host/dispatch_dump_test.c $S/dispatch_dump.c
  run net_trace_test -DNET_TRACE_HOST tests/host/net_trace_test.c $S/net_trace.c
  run iflist_test tests/host/iflist_test.c $S/iflist.c
  run cfstream_net_test -DKEVENT_HOST_TEST tests/host/cfstream_net_test.c $S/bsd_io.c $S/select.c $S/kevent.c
  run net_throughput_test -DKEVENT_HOST_TEST -DNET_TRACE_HOST tests/host/net_throughput_test.c $S/bsd_sock.c $S/bsd_io.c $S/kevent.c $S/necp.c $S/net_trace.c
  # 021 lane 09: presenter server resize wiring. The test #includes
  # server.c (white-box access to static on_cmd/g_s), so server.c is
  # not a link source; the Android APIs it calls are stubbed by
  # android/surface/tests/host/stubs (test-only, never in the APK).
  run test_server_resize -DMEB_NO_JNI=1 -DESB_CODEC_ONLY=1 -DPHOTOS_WIRE_ONLY=1 -Iandroid/surface/tests/host/stubs -Iandroid/surface/src/common -Iandroid/surface/src/server android/surface/tests/host/test_server_resize.c android/surface/src/server/sysinfo.c android/surface/src/server/media_export_bridge.c $S/export_share_bridge.c $S/photos_bridge.c android/surface/src/common/protocol.c android/surface/src/common/touch_input.c android/surface/tests/host/stubs/test_server_stubs.c
  F0="$F"
  F="${F/-iquote $B\/src/-iquote $C}"
  run cadisplay_stale_test tests/host/cadisplay_stale_test.c $C/cadisplay.c $S/attributegraph.c
  run cadisplaylink_test -DCADISPLAYLINK_HOST_TEST=1 tests/host/cadisplaylink_test.c $C/cadisplay.c $S/attributegraph.c
  # Review-runtime regression: -[CADisplayLink init] must not replace the inherited -[NSObject init].
  run runtime_hook_inherit_test -DCADISPLAYLINK_HOST_TEST=1 tests/host/runtime_hook_inherit_test.c $C/cadisplay.c
  # 067 lane 06: +[UIScreen mainScreen] nil-screen boot race. The
  # hook waits bounded for the first scene instead of throwing.
  run heap067_mainscreen_test -DMAINSCREEN_HOST_TEST=1 tests/host/heap067_mainscreen_test.c $C/mainscreen.c
  F="$F0"
  run fat_macho_test -DIOSWINE_LOADER_HOST_TEST -Itests/host/loader-plugin -Iloader tests/host/fat_macho_test.c loader/macho.c loader/plugin.c loader/dsc.c loader/dsc_path.c
  # Runtime regressions: chained absolute-0
  # imports, weak_bind locals, block isa, objc isLoaded, NSVersionOf*Library,
  # RTLD_NEXT/SELF, cache alias paths, TLV table exhaustion.
  run runtime_binding_bugs_test -DIOSWINE_LOADER_HOST_TEST -Itests/host/loader-plugin -Iloader tests/host/runtime_binding_bugs_test.c loader/dyld_apis.c loader/macho.c loader/plugin.c loader/dsc.c loader/dsc_path.c loader/swift_opt.c loader/objc_opt.c
  run loader_dlerror_test -DIOSWINE_LOADER_HOST_TEST -Itests/host/loader-plugin -Iloader tests/host/loader_dlerror_test.c
  run dsc_alias_test -DIOSWINE_LOADER_HOST_TEST -Itests/host/loader-plugin -Iloader tests/host/dsc_alias_test.c loader/dsc_path.c
  run tlv_table_test -DTLV_HOST_TEST -DTLV_BITS=4 tests/host/tlv_table_test.c $S/tlv.c
  run typed_defaults_test tests/host/typed_defaults_test.c $S/typed_defaults.c
  run bplist_date_test tests/host/bplist_date_test.c $S/bplist.c
  run_lane_tests
}

# setup_build_dir <dir>: prepare the private source copies for one variant.
setup_build_dir() {
  local dir=$1
  B="$dir"
  rm -rf "$B"
  mkdir -p "$B/src" "$B/srcp" "$B/srcc"
  cp libsystem_kernel/src/*.[ch] "$B/src/"
  cp tests/host/host-shim/linux.h "$B/src/linux.h"
  cp android/surface/src/common/protocol.[ch] "$B/src/"
  cp android/surface/src/common/visibility_socket.h "$B/src/"
  cp android/surface/src/common/touch_input.[ch] "$B/src/"
  cp "$B/src/"*.[ch] "$B/srcp/"
  cp tests/host/host-shim-present/linux.h "$B/srcp/linux.h"
  cp libsystem_kernel/src/cadisplay.[ch] libsystem_kernel/src/present.h libsystem_kernel/src/iosurface.h libsystem_kernel/src/iokit.h "$B/srcc/"
  cp libsystem_kernel/src/screen_geometry.h libsystem_kernel/src/fakeboard_names.h libsystem_kernel/src/lsk_klock.h "$B/srcc/"
  cp libsystem_kernel/src/attributegraph.[ch] "$B/srcc/" # 021 integrator: cadisplay.c includes it for the lane 03 tick wiring
  cp libsystem_kernel/src/mainscreen.[ch] "$B/srcc/" # 067 lane 06: mainScreen hook, wired next to cadisplaylink_test
  cp tests/host/cadisplay-mock/ipc.h android/surface/src/common/protocol.h "$B/srcc/"
}

# HOSTTEST_CHANGED=1: select only tests whose run line names a changed file, or
# whose test source #includes a changed libsystem_kernel source (inner-loop mode).
if [[ ${HOSTTEST_CHANGED:-0} == 1 && -z ${HOSTTEST_ONLY:-} ]]; then
  changed=$( { git diff --name-only HEAD; git ls-files --others --exclude-standard; } 2>/dev/null | sort -u)
  picked=
  while IFS= read -r f; do
    [ -n "$f" ] || continue
    base=${f##*/}
    case "$base" in *.c|*.h) ;; *) continue ;; esac
    pats=("/$base")
    while IFS= read -r t; do pats+=("${t#./}"); done < <(grep -lF "src/$base\"" tests/host/*.c 2>/dev/null || :)
    if [[ $base == *.h ]]; then pats+=("/${base%.h}.c"); fi
    for pat in "${pats[@]}"; do
      picked+=" $(grep -E '^[[:space:]]+run [a-zA-Z0-9_]+ ' "$0" | grep -F -- "$pat" | awk '{ print $2 }' | tr '\n' ' ' || :)"
    done
  done <<<"$changed"
  HOSTTEST_ONLY=$(printf '%s\n' $picked | sort -u | paste -sd'|')
  if [ -z "$HOSTTEST_ONLY" ]; then echo "HOSTTEST_CHANGED: no host tests affected"; exit 0; fi
  echo "HOSTTEST_CHANGED: $HOSTTEST_ONLY"
fi

if [ "$VARIANT" = "plain" ] || [ "$VARIANT" = "both" ]; then
  SUFFIX="-plain"
  setup_build_dir "build/hosttests-plain${HOSTTEST_ONLY:+-selected}"
  F="-std=gnu11 -O1 -g -w -iquote $B/src -iquote tests/host"
  run_suite
  collect
fi
if [ "$VARIANT" = "asan" ] || [ "$VARIANT" = "both" ]; then
  SUFFIX="-asan"
  setup_build_dir "build/hosttests${HOSTTEST_ONLY:+-selected}"
  ASAN_EXTRA=""
  # Clang's -fsanitize=undefined includes -fsanitize=function, which traps on
  # intentional objc_msgSend / GLIFunctionDispatch function-pointer casts.
  if printf 'int main(void){return 0;}\n' | $CC -x c -fsanitize=address,undefined -fno-sanitize=function - -o "$B/.ubsan_probe" 2>/dev/null; then
    ASAN_EXTRA="-fno-sanitize=function"
  fi
  rm -f "$B/.ubsan_probe"
  F="-std=gnu11 -O1 -g -w -fsanitize=address,undefined $ASAN_EXTRA -fno-sanitize-recover=all -iquote $B/src -iquote tests/host"
  run_suite
  collect
fi

echo "TOTAL: $total_tests tests, $pass_count passed, $fail_count failed, $skip_count skipped (variant: $VARIANT)"
exit $fail
