#!/usr/bin/env bash
# Private RemoteDesktop bridge consent, EI sender injection, emergency Ctrl+Alt+Esc,
# lock-screen teardown, combined-session restore confirmation, output-change teardown,
# and IPC permission listing/revocation.
set -Eeuo pipefail
trap 'echo "remote desktop check failed at line $LINENO: $BASH_COMMAND" >&2' ERR
source "$UMBRIEL_HARNESS_LIB"

readonly COMPOSITOR=${UMBRIEL_INPUT_CAPTURE_COMPOSITOR:-./build-debug/tests/input-capture-compositor}
readonly RD_CLIENT=${UMBRIEL_REMOTE_DESKTOP_CLIENT:-./build-debug/tests/remote-desktop-client}
readonly POINTER_CLIENT=${UMBRIEL_POINTER_CLIENT:-./build-debug/tests/pointer-client}
readonly SEAT_LOG_CLIENT=${UMBRIEL_SEAT_LOG_CLIENT:-./build-debug/tests/seat-log-client}
readonly LOCK_CLIENT=${UMBRIEL_LOCK_CLIENT:-./build-debug/tests/lock-client}
readonly GLOBAL_CLIENT=${UMBRIEL_GLOBAL_CLIENT:-./build-debug/tests/global-client}
readonly SECURITY_CONTEXT_CLIENT=${UMBRIEL_SECURITY_CONTEXT_CLIENT:-./build-debug/tests/security-context-client}

for bin in "$COMPOSITOR" "$RD_CLIENT" "$POINTER_CLIENT" "$SEAT_LOG_CLIENT" "$LOCK_CLIENT" "$GLOBAL_CLIENT" "$SECURITY_CONTEXT_CLIENT"; do
  if [[ ! -x $bin ]]; then
    echo "required harness client missing: $bin"
    exit 1
  fi
done

# 1. Verify global visibility on the harness instance: visible to unrestricted same-UID
#    clients and hidden from security-context clients.
"$GLOBAL_CLIENT" umbriel_remote_desktop_manager_v1 present
"$SECURITY_CONTEXT_CLIENT" "$GLOBAL_CLIENT" umbriel_remote_desktop_manager_v1 absent

# 2. Boot an isolated compositor with real backend-boundary physical keyboard & pointer
#    so physical consent vs virtual/held-key rejection and emergency Ctrl+Alt+Esc are tested.
readonly ISOLATED="$UMBRIEL_RUNTIME_DIR/rd-isolated"
mkdir -p "$ISOLATED/state"
cat > "$ISOLATED/config.toml" << 'EOF'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
[animation]
enabled = false
[input.keyboard]
layout = "us"
numlock_toggle = false
EOF

mkfifo "$ISOLATED/physical.fifo"
exec {PHYSICAL_FD}<> "$ISOLATED/physical.fifo"
readonly COMP_LOG="$ISOLATED/compositor.log"
env -u WAYLAND_DISPLAY -u DISPLAY -u DBUS_SESSION_BUS_ADDRESS \
  XDG_RUNTIME_DIR="$ISOLATED" \
  XDG_STATE_HOME="$ISOLATED/state" \
  DBUS_SYSTEM_BUS_ADDRESS="unix:path=$ISOLATED/no-system-bus" \
  WLR_BACKENDS=headless \
  WLR_HEADLESS_OUTPUTS=1 \
  "$COMPOSITOR" "$ISOLATED/config.toml" <&"$PHYSICAL_FD" > "$COMP_LOG" 2>&1 &
COMP_PID=$!

cleanup_isolated() {
  printf 'quit\n' >&"$PHYSICAL_FD" 2>/dev/null || true
  kill "$COMP_PID" 2>/dev/null || true
  wait "$COMP_PID" 2>/dev/null || true
}
trap cleanup_isolated EXIT

await_events "$COMP_LOG" 'ready display=' 1 "isolated physical-input compositor"
readonly ISO_DISPLAY=$(sed -n 's/^ready display=\([^ ]*\).*/\1/p' "$COMP_LOG" | head -1)
readonly ISO_SOCKET=$(sed -n 's/^ready .*socket=\([^ ]*\).*/\1/p' "$COMP_LOG" | head -1)

iso_umbriel() {
  UMBRIEL_SOCKET="$ISO_SOCKET" XDG_RUNTIME_DIR="$ISOLATED" XDG_STATE_HOME="$ISOLATED/state" "$UMBRIEL" "$@"
}
physical() { printf '%s\n' "$@" >&"$PHYSICAL_FD"; }

wait_rd_confirm() {
  local want=$1
  local prev
  prev=$(events "$COMP_LOG" "rd-status confirmation=.*rd_confirm=$want")
  for _ in $(seq 100); do
    physical rd-status
    if (($(events "$COMP_LOG" "rd-status confirmation=.*rd_confirm=$want") > prev)); then
      return 0
    fi
    sleep 0.02
  done
  echo "timed out waiting for rd_confirm=$want"
  tail -n 10 "$COMP_LOG"
  return 1
}

readonly LOCAL_LOG="$ISOLATED/local.log"
mkfifo "$ISOLATED/observer.fifo"
exec {OBSERVER_FD}<> "$ISOLATED/observer.fifo"
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" LOG_POINTER_INPUT=1 LOG_MODIFIERS=1 \
  "$SEAT_LOG_CLIENT" rd-observer <&"$OBSERVER_FD" > "$LOCAL_LOG" 2>&1 &
await_events "$LOCAL_LOG" keyboard-enter 1 "local observer"

readonly CLIENT_LOG="$ISOLATED/client.log"
mkfifo "$ISOLATED/client.fifo"
exec {CLIENT_FD}<> "$ISOLATED/client.fifo"
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$RD_CLIENT" <&"$CLIENT_FD" > "$CLIENT_LOG" 2>&1 &
await_events "$CLIENT_LOG" 'ready outputs=' 1 "remote desktop client"
send_rd() { printf '%s\n' "$@" >&"$CLIENT_FD"; }

# --- Test A: Virtual keyboard Enter & virtual pointer click cannot answer confirmation ---
send_rd 'application voxl' 'scope :1.42' 'persistence 2' 'prepare 3'
wait_rd_confirm 1

# Virtual Enter must NOT confirm.
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1280 720 keyboard-only tap 28
# Virtual pointer click must NOT dismiss.
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1280 720 move 640 360 click 272
wait_rd_confirm 1
if (($(events "$CLIENT_LOG" 'prepared session=s0 ') != 0)); then
  echo "virtual input answered remote desktop confirmation"
  cat "$CLIENT_LOG"
  exit 1
fi

# Physical Escape denies.
physical 'tap 1'
await_events "$CLIENT_LOG" 'prepared session=s0 .* status=1 devices=0' 1 "physical Escape denial"
await_events "$CLIENT_LOG" 'closed session=s0 reason=3' 1 "closed with denied"

# --- Test B: Held physical Enter cannot confirm; fresh physical Enter approves once ---
send_rd 'new-session s1' 'application voxl' 'persistence 0'
await_events "$CLIENT_LOG" 'ready-session session=s1' 1 "s1 created"
# Hold Enter BEFORE prepare!
physical 'press 28'
send_rd 'prepare 3'
wait_rd_confirm 1
# Duplicate press while still held (not fresh) must be swallowed.
physical 'press 28'
wait_rd_confirm 1
if (($(events "$CLIENT_LOG" 'prepared session=s1 ') != 0)); then
  echo "held Enter confirmed remote desktop dialog"
  cat "$CLIENT_LOG"
  exit 1
fi
# Release Enter, then fresh press approves!
physical 'release 28' 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s1 .* status=0 devices=3' 1 "fresh physical Enter approval"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s1 .* status=0 devices=3' 1 "s1 started"

# Connect EIS, verify sender handshake and real injected input!
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'eis-fd session=s1' 1 "s1 eis_fd"
await_events "$CLIENT_LOG" 'ei-connected session=s1' 1 "s1 ei connected"
await_events "$CLIENT_LOG" 'ei-device-resumed session=s1' 3 "s1 keyboard + rel + abs devices"

# Duplicate connect_eis must fail with invalid_state (1) and not mint a second FD.
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'failed session=s1 .* reason=1' 1 "duplicate connect_eis rejected"

# Inject key 'a' (evdev 30) and relative motion via EI, observe in local seat-log-client!
send_rd 'ei-key 30 1' 'ei-key 30 0' 'ei-motion 25 15'
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=pressed' 1 "EI key press observed"
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=released' 1 "EI key release observed"
await_events "$LOCAL_LOG" 'pointer-enter' 2 "EI pointer enter observed"
send_rd 'ei-motion 10 5'
await_events "$LOCAL_LOG" 'pointer-motion' 1 "EI pointer motion observed"

# --- Test C: Emergency stop Ctrl+Alt+Esc (physical only!) releases held EI key and consumes Escape ---
send_rd 'ei-key 42 1'
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed' 1 "EI held Shift observed"

# Virtual Ctrl+Alt+Esc must NOT stop control.
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1280 720 keyboard-only key-press 29 key-press 56 tap 1 key-release 56 key-release 29
if (($(events "$CLIENT_LOG" 'closed session=s1') != 0)); then
  echo "virtual Ctrl+Alt+Esc triggered emergency stop"
  cat "$CLIENT_LOG"
  exit 1
fi

esc_before=$(events "$LOCAL_LOG" 'keyboard-key code=1 ')
physical 'press 29' 'press 56' 'tap 1' 'release 56' 'release 29'
await_events "$CLIENT_LOG" 'closed session=s1 reason=8' 1 "emergency_stop close"
await_events "$CLIENT_LOG" 'ei-disconnected session=s1' 1 "s1 ei disconnected on emergency stop"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=released' 1 "held EI Shift released on emergency stop"
# Verify Escape press/release was NOT leaked to the local window.
if (($(events "$LOCAL_LOG" 'keyboard-key code=1 ') != esc_before)); then
  echo "emergency stop leaked Escape to focused window"
  cat "$LOCAL_LOG"
  exit 1
fi

# --- Test D: Remembered grant (R), IPC permissions listing (no token!), input-only restore ---
readonly GRANT_FILE="$ISOLATED/grant.token"
send_rd 'new-session s2' 'application voxl' 'scope :1.42' 'persistence 2' 'prepare 3'
wait_rd_confirm 1
# Physical R (evdev 19) remembers durably!
physical 'tap 19'
await_events "$CLIENT_LOG" 'prepared session=s2 .* status=0 devices=3' 1 "s2 R remembered approval"
send_rd 'commit'
await_events "$CLIENT_LOG" 'grant session=s2 .* mode=2 token=1' 1 "s2 durable grant emitted"
await_events "$CLIENT_LOG" 'started session=s2 .* status=0 devices=3' 1 "s2 started"
send_rd "save-grant $GRANT_FILE"
await_events "$CLIENT_LOG" 'grant-saved session=s2' 1 "s2 grant saved"

# Verify IPC remote-desktop-permissions (--json and table) never exposes the token!
readonly PERMS_JSON="$ISOLATED/perms.json"
iso_umbriel remote-desktop-permissions --json > "$PERMS_JSON"
jq -e 'length == 1 and .[0].application == "voxl" and .[0].capabilities == 3 and .[0].persist_mode == 2 and (.[0] | has("token") | not)' \
  "$PERMS_JSON" > /dev/null
if grep -F -f "$GRANT_FILE" "$PERMS_JSON" > /dev/null; then
  echo "remote-desktop-permissions --json exposed secret token"
  exit 1
fi
readonly GRANT_ID=$(jq -er '.[0].id' "$PERMS_JSON")
readonly PERMS_TABLE=$(iso_umbriel remote-desktop-permissions)
if ! grep -Fq "$GRANT_ID" <<< "$PERMS_TABLE" || grep -F -f "$GRANT_FILE" <<< "$PERMS_TABLE" > /dev/null; then
  echo "remote-desktop-permissions table output invalid: $PERMS_TABLE"
  exit 1
fi
send_rd 'close'
await_events "$CLIENT_LOG" 'destroyed session=s2' 1 "s2 closed"

# Input-only restore proceeds directly to Prepared WITHOUT confirmation!
send_rd 'new-session s3' 'application voxl' "persistence-file 2 $GRANT_FILE" 'prepare 3'
await_events "$CLIENT_LOG" 'prepared session=s3 .* status=0 devices=3' 1 "s3 input-only restore skipped prompt"
send_rd 'commit'
await_events "$CLIENT_LOG" 'grant session=s3 .* mode=2 token=1' 1 "s3 rotated grant"
await_events "$CLIENT_LOG" 'started session=s3 .* status=0 devices=3' 1 "s3 started"
send_rd "save-grant $GRANT_FILE"
await_events "$CLIENT_LOG" 'grant-saved session=s3' 1 "s3 rotated grant saved"
send_rd 'close'
await_events "$CLIENT_LOG" 'destroyed session=s3' 1 "s3 closed"

# --- Test E: Combined session with restored input STILL requires physical confirmation, and closes on layout change ---
send_rd 'new-session s4' 'application voxl' "persistence-file 2 $GRANT_FILE" 'add-monitor HEADLESS-1 0 0 1280 720' 'prepare 3'
wait_rd_confirm 1
physical 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s4 .* status=0 devices=3' 1 "s4 combined restored confirm"
send_rd 'commit'
await_events "$CLIENT_LOG" 'grant session=s4 .* mode=2 token=1' 1 "s4 rotated grant"
await_events "$CLIENT_LOG" 'started session=s4 .* status=0 devices=3' 1 "s4 started"
send_rd "save-grant $GRANT_FILE"
await_events "$CLIENT_LOG" 'grant-saved session=s4' 1 "s4 rotated grant saved"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s4' 1 "s4 ei connected"

# Resizing selected monitor closes combined session with layout_changed (6).
physical 'output-mode 1024 768'
await_events "$CLIENT_LOG" 'closed session=s4 reason=6' 1 "s4 closed on layout change"
await_events "$CLIENT_LOG" 'ei-disconnected session=s4' 1 "s4 ei disconnected on layout change"

# --- Test F: Lock screen closes live session with locked_or_inactive (5) ---
send_rd 'new-session s5' 'application voxl' "persistence-file 2 $GRANT_FILE" 'prepare 3'
await_events "$CLIENT_LOG" 'prepared session=s5 .* status=0 devices=3' 1 "s5 restored"
send_rd 'commit'
await_events "$CLIENT_LOG" 'grant session=s5 .* mode=2 token=1' 1 "s5 rotated grant"
await_events "$CLIENT_LOG" 'started session=s5 .* status=0 devices=3' 1 "s5 started"
send_rd "save-grant $GRANT_FILE"
await_events "$CLIENT_LOG" 'grant-saved session=s5' 1 "s5 grant saved"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s5' 1 "s5 ei connected"

mkfifo "$ISOLATED/lock.fifo"
exec {LOCK_FD}<> "$ISOLATED/lock.fifo"
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$LOCK_CLIENT" <&"$LOCK_FD" > "$ISOLATED/lock.log" 2>&1 &
LOCK_PID=$!
await_events "$ISOLATED/lock.log" locked 1 "session lock activated"
await_events "$CLIENT_LOG" 'closed session=s5 reason=5' 1 "s5 closed on session lock"
await_events "$CLIENT_LOG" 'ei-disconnected session=s5' 1 "s5 ei disconnected on session lock"
printf 'unlock\n' >&"$LOCK_FD"
wait "$LOCK_PID"
await_events "$ISOLATED/lock.log" unlocked 1 "session unlocked"

# --- Test G: IPC remote-desktop-revoke <id> and remote-desktop-revoke all ---
send_rd 'new-session s6' 'application voxl' "persistence-file 2 $GRANT_FILE" 'prepare 3'
await_events "$CLIENT_LOG" 'prepared session=s6 .* status=0 devices=3' 1 "s6 restored"
send_rd 'commit'
await_events "$CLIENT_LOG" 'grant session=s6 .* mode=2 token=1' 1 "s6 rotated grant"
await_events "$CLIENT_LOG" 'started session=s6 .* status=0 devices=3' 1 "s6 started"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s6' 1 "s6 ei connected"

iso_umbriel remote-desktop-revoke "$GRANT_ID" > /dev/null
await_events "$CLIENT_LOG" 'closed session=s6 reason=4' 1 "s6 closed by revoke id"
await_events "$CLIENT_LOG" 'ei-disconnected session=s6' 1 "s6 ei disconnected by revoke id"
iso_umbriel remote-desktop-permissions --json | jq -e 'length == 0' > /dev/null

# One-time session stopped by remote-desktop-revoke all!
send_rd 'new-session s7' 'application one-time' 'persistence 0' 'prepare 1'
wait_rd_confirm 1
physical 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s7 .* status=0 devices=1' 1 "s7 approved once"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s7 .* status=0 devices=1' 1 "s7 started"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s7' 1 "s7 ei connected"

iso_umbriel remote-desktop-revoke all > /dev/null
await_events "$CLIENT_LOG" 'closed session=s7 reason=4' 1 "s7 closed by revoke all"
await_events "$CLIENT_LOG" 'ei-disconnected session=s7' 1 "s7 ei disconnected by revoke all"

# --- Test H: Emergency Ctrl+Alt+Esc stops a pending review, and disk-error revoke still stops live control ---
send_rd 'new-session s8' 'application pending-esc' 'persistence 0' 'prepare 3'
wait_rd_confirm 1
physical 'press 29' 'press 56' 'tap 1' 'release 56' 'release 29'
await_events "$CLIENT_LOG" 'prepared session=s8 .* status=2 devices=0' 1 "s8 failed on emergency stop during review"
await_events "$CLIENT_LOG" 'closed session=s8 reason=8' 1 "s8 closed with emergency_stop"

send_rd 'new-session s9' 'application disk-err' 'persistence 2' 'prepare 1'
wait_rd_confirm 1
physical 'tap 19'
await_events "$CLIENT_LOG" 'prepared session=s9 .* status=0 devices=1' 1 "s9 remembered"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s9 .* status=0 devices=1' 1 "s9 started"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s9' 1 "s9 ei connected"
readonly ERR_ID=$(iso_umbriel remote-desktop-permissions --json | jq -er '.[0].id')
chmod 0644 "$ISOLATED/state/umbriel/remote-desktop-permissions.json"
if iso_umbriel remote-desktop-revoke "$ERR_ID" > /dev/null 2>&1; then
  echo "remote-desktop-revoke unexpectedly succeeded on insecure 0644 store"
  exit 1
fi
await_events "$CLIENT_LOG" 'closed session=s9 reason=4' 1 "s9 live session still closed on disk error"
await_events "$CLIENT_LOG" 'ei-disconnected session=s9' 1 "s9 ei disconnected on disk error"
chmod 0600 "$ISOLATED/state/umbriel/remote-desktop-permissions.json"
iso_umbriel remote-desktop-revoke "$ERR_ID" > /dev/null

send_rd 'quit'
physical 'quit'
wait "$COMP_PID"
trap - EXIT

echo "remote desktop bridge: consent, EI handoff, emergency stop, lock, layout change, persistence and IPC revocation passed"
