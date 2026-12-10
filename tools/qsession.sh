# Sourced by the shell harnesses before opening any run files. Re-exec once
# for a standalone launch; nested launches already have the bound socket.
if [ -z "${IOSWINE_QLOCK_FD:-}" ] || ! python3 "$REPO/tools/qhost_lock.py" --held; then
  exec python3 "$REPO/tools/qhost_lock.py" "$SCRIPT" "$@"
fi
D=${QSTAGE:-/data/local/tmp/ioswine}

# A signal between `command &` and saving $! must not orphan the child.
# Record it during startup, then act once the EXIT trap can reap the child.
defer_run_signals() {
  pending_exit=0
  trap 'pending_exit=130' INT
  trap 'pending_exit=143' TERM HUP
}

handle_run_signals() {
  trap 'exit 130' INT
  trap 'exit 143' TERM HUP
  [ "$pending_exit" -eq 0 ] || exit "$pending_exit"
}
