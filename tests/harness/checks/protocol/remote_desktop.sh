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

# --- Test I: Legacy Notify* input (motion, absolute + OOB rejection, button, smooth & discrete axis,
#             keycode, shifted & overlapping keysyms), atomic EIS handoff releasing held legacy input,
#             and post-EIS Notify* rejection ---
# HEADLESS-1 was resized to 1024x768 in Test E.
send_rd 'new-session s10' 'application legacy-notify' 'persistence 0' 'add-monitor HEADLESS-1 0 0 1024 768' 'prepare 3'
wait_rd_confirm 1
physical 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s10 .* status=0 devices=3' 1 "s10 approved once"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s10 .* status=0 devices=3' 1 "s10 started"

# 1. Absolute motion on selected monitor (index 0) and relative motion.
# First motion re-enters the focused surface (emitting pointer-enter); second emits pointer-motion.
motion_before=$(events "$LOCAL_LOG" 'pointer-motion ')
send_rd 'notify-motion-abs 0 320 240' 'notify-motion-abs 0 420 340' 'sync abs-ok'
await_events "$CLIENT_LOG" 'sync abs-ok' 1 "abs-ok synced"
await_events "$LOCAL_LOG" 'pointer-motion ' $((motion_before + 1)) "legacy absolute motion observed"

# Out-of-bounds absolute motion (x == width, negative x, and invalid monitor_index) must be rejected.
motion_oob_before=$(events "$LOCAL_LOG" 'pointer-motion ')
send_rd 'notify-motion-abs 0 1024 240' 'notify-motion-abs 0 -1 240' 'notify-motion-abs 1 100 100' 'sync abs-oob'
await_events "$CLIENT_LOG" 'sync abs-oob' 1 "abs-oob synced"
if (($(events "$LOCAL_LOG" 'pointer-motion ') != motion_oob_before)); then
  echo "out-of-bounds legacy absolute motion was not rejected"
  tail -n 20 "$LOCAL_LOG"
  exit 1
fi

# Relative motion moves the pointer further.
motion_rel_before=$(events "$LOCAL_LOG" 'pointer-motion ')
send_rd 'notify-motion 25 15' 'sync rel-ok'
await_events "$CLIENT_LOG" 'sync rel-ok' 1 "rel-ok synced"
await_events "$LOCAL_LOG" 'pointer-motion ' $((motion_rel_before + 1)) "legacy relative motion observed"

# 2. Pointer button press & release.
btn_press_before=$(events "$LOCAL_LOG" 'pointer-button code=272 state=pressed')
btn_rel_before=$(events "$LOCAL_LOG" 'pointer-button code=272 state=released')
send_rd 'notify-button 272 1' 'notify-button 272 0' 'sync btn-ok'
await_events "$CLIENT_LOG" 'sync btn-ok' 1 "btn-ok synced"
await_events "$LOCAL_LOG" 'pointer-button code=272 state=pressed' $((btn_press_before + 1)) "legacy button press observed"
await_events "$LOCAL_LOG" 'pointer-button code=272 state=released' $((btn_rel_before + 1)) "legacy button release observed"

# 3. Smooth axis (with finish=1) and discrete axis (horizontal, -2 steps -> -30.000).
send_rd 'notify-axis 0 12.5 1' 'notify-axis-discrete 1 -2' 'sync axis-ok'
await_events "$CLIENT_LOG" 'sync axis-ok' 1 "axis-ok synced"
await_events "$LOCAL_LOG" 'pointer-axis axis=0 value=12\.500' 1 "legacy smooth axis observed"
await_events "$LOCAL_LOG" 'pointer-axis axis=1 value=-30\.000' 1 "legacy discrete axis observed"

# 4. Evdev keycode (evdev 31 = 's', no XKB +8).
send_rd 'notify-keycode 31 1' 'notify-keycode 31 0' 'sync kc-ok'
await_events "$CLIENT_LOG" 'sync kc-ok' 1 "kc-ok synced"
await_events "$LOCAL_LOG" 'keyboard-key code=31 state=pressed' 1 "legacy keycode press observed"
await_events "$LOCAL_LOG" 'keyboard-key code=31 state=released' 1 "legacy keycode release observed"

# 5. Shifted keysym ('!' = 0x21 -> Shift 42 + KEY_1 2) and overlapping '?' (0x3f -> KEY_SLASH 53).
shift_press_before=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed')
shift_rel_before=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=released')
mod_shift_before=$(events "$LOCAL_LOG" 'keyboard-modifiers depressed=1 ')
send_rd 'notify-keysym 0x21 1' 'sync ks-bang-down'
await_events "$CLIENT_LOG" 'sync ks-bang-down' 1 "ks-bang-down synced"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed' $((shift_press_before + 1)) "shifted keysym Shift press observed"
await_events "$LOCAL_LOG" 'keyboard-modifiers depressed=1 ' $((mod_shift_before + 1)) "shifted keysym Shift modifier observed"
await_events "$LOCAL_LOG" 'keyboard-key code=2 state=pressed' 1 "shifted keysym KEY_1 press observed"

# Press '?' while '!' is held, then release '!' -> Shift must stay held (no release yet).
send_rd 'notify-keysym 0x3f 1' 'notify-keysym 0x21 0' 'sync ks-overlap'
await_events "$CLIENT_LOG" 'sync ks-overlap' 1 "ks-overlap synced"
await_events "$LOCAL_LOG" 'keyboard-key code=53 state=pressed' 1 "overlapping '?' press observed"
await_events "$LOCAL_LOG" 'keyboard-key code=2 state=released' 1 "overlapping '!' release observed"
if (($(events "$LOCAL_LOG" 'keyboard-key code=42 state=released') != shift_rel_before)); then
  echo "Shift was released prematurely while overlapping '?' was still held"
  tail -n 20 "$LOCAL_LOG"
  exit 1
fi
# Release '?' -> KEY_SLASH released and Shift finally released.
send_rd 'notify-keysym 0x3f 0' 'sync ks-done'
await_events "$CLIENT_LOG" 'sync ks-done' 1 "ks-done synced"
await_events "$LOCAL_LOG" 'keyboard-key code=53 state=released' 1 "overlapping '?' release observed"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=released' $((shift_rel_before + 1)) "Shift released after last shifted keysym"

# Unmappable keysym (Greek alpha 0x07e1 on US layout) must be rejected cleanly.
keys_before=$(events "$LOCAL_LOG" 'keyboard-key ')
send_rd 'notify-keysym 0x07e1 1' 'notify-keysym 0x07e1 0' 'sync ks-unmappable'
await_events "$CLIENT_LOG" 'sync ks-unmappable' 1 "ks-unmappable synced"
if (($(events "$LOCAL_LOG" 'keyboard-key ') != keys_before)); then
  echo "unmappable keysym unexpectedly emitted keyboard events"
  tail -n 20 "$LOCAL_LOG"
  exit 1
fi

# 6. Atomic EIS handoff: hold a legacy keycode (32 = 'd'), shifted keysym ('@' = 0x40 -> Shift 42 + KEY_2 3),
#    and pointer button (273 = BTN_RIGHT), then call connect-eis -> all held legacy inputs release atomically!
shift_rel_before_handoff=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=released')
send_rd 'notify-keycode 32 1' 'notify-keysym 0x40 1' 'notify-button 273 1' 'sync pre-handoff'
await_events "$CLIENT_LOG" 'sync pre-handoff' 1 "pre-handoff synced"
await_events "$LOCAL_LOG" 'keyboard-key code=32 state=pressed' 1 "held legacy keycode 32 observed"
await_events "$LOCAL_LOG" 'keyboard-key code=3 state=pressed' 1 "held legacy keysym '@' (KEY_2) observed"
await_events "$LOCAL_LOG" 'pointer-button code=273 state=pressed' 1 "held legacy button 273 observed"

send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'eis-fd session=s10' 1 "s10 eis_fd"
await_events "$LOCAL_LOG" 'keyboard-key code=32 state=released' 1 "legacy keycode 32 released atomically on EIS handoff"
await_events "$LOCAL_LOG" 'keyboard-key code=3 state=released' 1 "legacy keysym '@' released atomically on EIS handoff"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=released' $((shift_rel_before_handoff + 1)) "legacy Shift released atomically on EIS handoff"
await_events "$LOCAL_LOG" 'pointer-button code=273 state=released' 1 "legacy button 273 released atomically on EIS handoff"
await_events "$CLIENT_LOG" 'ei-connected session=s10' 1 "s10 ei connected"
await_events "$CLIENT_LOG" 'ei-device-resumed session=s10' 3 "s10 ei devices resumed"

# 7. Notify* sent AFTER connect-eis must be ignored cleanly while EIS continues to work!
keys_post_eis=$(events "$LOCAL_LOG" 'keyboard-key ')
btns_post_eis=$(events "$LOCAL_LOG" 'pointer-button ')
motions_post_eis=$(events "$LOCAL_LOG" 'pointer-motion ')
send_rd 'notify-keycode 33 1' 'notify-keysym 0x21 1' 'notify-button 272 1' 'notify-motion 20 20' 'sync post-eis-notify'
await_events "$CLIENT_LOG" 'sync post-eis-notify' 1 "post-eis-notify synced"
if (($(events "$LOCAL_LOG" 'keyboard-key ') != keys_post_eis)) \
    || (($(events "$LOCAL_LOG" 'pointer-button ') != btns_post_eis)) \
    || (($(events "$LOCAL_LOG" 'pointer-motion ') != motions_post_eis)); then
  echo "Notify* after connect_eis was not ignored"
  tail -n 20 "$LOCAL_LOG"
  exit 1
fi

# EIS continues to deliver input after ignored post-EIS Notify*.
send_rd 'ei-key 34 1' 'ei-key 34 0'
await_events "$LOCAL_LOG" 'keyboard-key code=34 state=pressed' 1 "EIS key press works after ignored post-EIS Notify"
await_events "$LOCAL_LOG" 'keyboard-key code=34 state=released' 1 "EIS key release works after ignored post-EIS Notify"

send_rd 'close'
await_events "$CLIENT_LOG" 'destroyed session=s10' 1 "s10 closed"

# --- Test J: Consent usable-area and measured-fit gate ---
# 1. Small 480x180 logical output cannot fit the consent prompt: prepare fails cleanly without showing review.
physical 'output-mode 480 180'
sleep 0.05
send_rd 'new-session s11' 'application small-out' 'persistence 0' 'prepare 1'
await_events "$CLIENT_LOG" 'prepared session=s11 .* status=2 devices=0' 1 "s11 rejected on 480x180 output"
await_events "$CLIENT_LOG" 'closed session=s11 reason=2' 1 "s11 closed unavailable on 480x180 output"
wait_rd_confirm 0

# 2. Scale increase causing logical overflow during active review cancels pending review cleanly.
physical 'output-mode 1024 768'
sleep 0.05
send_rd 'new-session s12' 'application scale-overflow' 'persistence 0' 'prepare 1'
wait_rd_confirm 1
# 1024x768 at scale 5 -> 205x154 logical: panel no longer fits -> relayout cancels review!
physical 'output-scale 5'
await_events "$CLIENT_LOG" 'prepared session=s12 .* status=2 devices=0' 1 "s12 cancelled when scale overflowed prompt"
await_events "$CLIENT_LOG" 'closed session=s12 reason=2' 1 "s12 closed unavailable on scale overflow"
wait_rd_confirm 0

# 3. Restore normal scale, then disable the only output: keyboard-only prepare fails cleanly with zero enabled outputs.
physical 'output-scale 1'
sleep 0.05
physical 'output-enabled 0'
sleep 0.05
send_rd 'new-session s13' 'application no-output' 'persistence 0' 'prepare 1'
await_events "$CLIENT_LOG" 'prepared session=s13 .* status=2 devices=0' 1 "s13 rejected with zero enabled outputs"
await_events "$CLIENT_LOG" 'closed session=s13 reason=2' 1 "s13 closed unavailable with zero enabled outputs"
wait_rd_confirm 0
physical 'output-enabled 1'
sleep 0.05

# --- Test K: Pre-review virtual button & key releases balance cleanly while review clicks stay swallowed ---
physical 'output-mode 1024 768'
sleep 0.05

# 1. Virtual pointer: Device A holds button 272 BEFORE review; Device B presses 272 DURING review and
#    releases AFTER dismissal; Device A releases DURING review.
btn272_press_before=$(events "$LOCAL_LOG" 'pointer-button code=272 state=pressed')
btn272_rel_before=$(events "$LOCAL_LOG" 'pointer-button code=272 state=released')

mkfifo "$ISOLATED/vptr_a.fifo" "$ISOLATED/vptr_b.fifo"
exec {VPTR_A_FD}<> "$ISOLATED/vptr_a.fifo"
exec {VPTR_B_FD}<> "$ISOLATED/vptr_b.fifo"
readonly VPTR_A_LOG="$ISOLATED/vptr_a.log"
readonly VPTR_B_LOG="$ISOLATED/vptr_b.log"

XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1024 768 move 500 380 press 272 mark a-down hold release 272 mark a-up \
  <&"$VPTR_A_FD" > "$VPTR_A_LOG" 2>&1 &
VPTR_A_PID=$!
await_events "$VPTR_A_LOG" 'a-down' 1 "virtual pointer A pressed 272"
await_events "$LOCAL_LOG" 'pointer-button code=272 state=pressed' $((btn272_press_before + 1)) "observer saw pre-review press 272"

send_rd 'new-session s14' 'application btn-balance' 'persistence 0' 'prepare 3'
wait_rd_confirm 1

# Device B presses button 272 DURING review (must be swallowed and must NOT dismiss review).
XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1024 768 move 500 380 press 272 mark b-down hold release 272 mark b-up \
  <&"$VPTR_B_FD" > "$VPTR_B_LOG" 2>&1 &
VPTR_B_PID=$!
await_events "$VPTR_B_LOG" 'b-down' 1 "virtual pointer B pressed 272 during review"
wait_rd_confirm 1

# Release Device A DURING review -> must balance observer's press WITHOUT dismissing review!
printf '\n' >&"$VPTR_A_FD"
await_events "$VPTR_A_LOG" 'a-up' 1 "virtual pointer A released 272 during review"
wait "$VPTR_A_PID"
await_events "$LOCAL_LOG" 'pointer-button code=272 state=released' $((btn272_rel_before + 1)) "observer saw balanced release 272 during review"
wait_rd_confirm 1

# Deny physically, then release Device B AFTER dismissal -> Device B must contribute 0 presses and 0 releases!
physical 'tap 1'
await_events "$CLIENT_LOG" 'prepared session=s14 .* status=1 devices=0' 1 "s14 denied physically"
await_events "$CLIENT_LOG" 'closed session=s14 reason=3' 1 "s14 closed denied"
wait_rd_confirm 0

printf '\n' >&"$VPTR_B_FD"
await_events "$VPTR_B_LOG" 'b-up' 1 "virtual pointer B released 272 after dismissal"
wait "$VPTR_B_PID"

# Synchronize observer via a harmless pointer motion and assert exact press/release counts (+1 press, +1 release total).
sync_motion_before=$(events "$LOCAL_LOG" 'pointer-motion ')
physical 'move 5 5'
await_events "$LOCAL_LOG" 'pointer-motion ' $((sync_motion_before + 1)) "observer synchronized after pointer test"
if (($(events "$LOCAL_LOG" 'pointer-button code=272 state=pressed') != btn272_press_before + 1)) \
    || (($(events "$LOCAL_LOG" 'pointer-button code=272 state=released') != btn272_rel_before + 1)); then
  echo "virtual pointer button balance mismatch across review"
  tail -n 30 "$LOCAL_LOG"
  exit 1
fi

# 2. Virtual keyboard: Device A holds key 30 ('a') BEFORE review; Device B presses key 31 ('s') DURING review
#    and releases AFTER dismissal; Device A releases key 30 DURING review.
key30_press_before=$(events "$LOCAL_LOG" 'keyboard-key code=30 state=pressed')
key30_rel_before=$(events "$LOCAL_LOG" 'keyboard-key code=30 state=released')
key31_press_before=$(events "$LOCAL_LOG" 'keyboard-key code=31 state=pressed')
key31_rel_before=$(events "$LOCAL_LOG" 'keyboard-key code=31 state=released')

mkfifo "$ISOLATED/vkbd_a.fifo" "$ISOLATED/vkbd_b.fifo"
exec {VKBD_A_FD}<> "$ISOLATED/vkbd_a.fifo"
exec {VKBD_B_FD}<> "$ISOLATED/vkbd_b.fifo"
readonly VKBD_A_LOG="$ISOLATED/vkbd_a.log"
readonly VKBD_B_LOG="$ISOLATED/vkbd_b.log"

XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1024 768 keyboard-only key-press 30 mark ka-down hold key-release 30 mark ka-up \
  <&"$VKBD_A_FD" > "$VKBD_A_LOG" 2>&1 &
VKBD_A_PID=$!
await_events "$VKBD_A_LOG" 'ka-down' 1 "virtual keyboard A pressed 30"
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=pressed' $((key30_press_before + 1)) "observer saw pre-review key 30 press"

send_rd 'new-session s15' 'application key-balance' 'persistence 0' 'prepare 3'
wait_rd_confirm 1

XDG_RUNTIME_DIR="$ISOLATED" WAYLAND_DISPLAY="$ISO_DISPLAY" \
  "$POINTER_CLIENT" 1024 768 keyboard-only key-press 31 mark kb-down hold key-release 31 mark kb-up \
  <&"$VKBD_B_FD" > "$VKBD_B_LOG" 2>&1 &
VKBD_B_PID=$!
await_events "$VKBD_B_LOG" 'kb-down' 1 "virtual keyboard B pressed 31 during review"
wait_rd_confirm 1

printf '\n' >&"$VKBD_A_FD"
await_events "$VKBD_A_LOG" 'ka-up' 1 "virtual keyboard A released 30 during review"
wait "$VKBD_A_PID"
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=released' $((key30_rel_before + 1)) "observer saw balanced key 30 release during review"
wait_rd_confirm 1

physical 'tap 1'
await_events "$CLIENT_LOG" 'prepared session=s15 .* status=1 devices=0' 1 "s15 denied physically"
await_events "$CLIENT_LOG" 'closed session=s15 reason=3' 1 "s15 closed denied"
wait_rd_confirm 0

printf '\n' >&"$VKBD_B_FD"
await_events "$VKBD_B_LOG" 'kb-up' 1 "virtual keyboard B released 31 after dismissal"
wait "$VKBD_B_PID"

# Synchronize observer with a physical key tap (code 35 = 'h') and verify key 30 balanced (+1/+1) and key 31 stayed (0/0).
physical 'tap 35'
await_events "$LOCAL_LOG" 'keyboard-key code=35 state=released' 1 "observer synchronized after keyboard test"
if (($(events "$LOCAL_LOG" 'keyboard-key code=30 state=pressed') != key30_press_before + 1)) \
    || (($(events "$LOCAL_LOG" 'keyboard-key code=30 state=released') != key30_rel_before + 1)) \
    || (($(events "$LOCAL_LOG" 'keyboard-key code=31 state=pressed') != key31_press_before)) \
    || (($(events "$LOCAL_LOG" 'keyboard-key code=31 state=released') != key31_rel_before)); then
  echo "virtual keyboard key balance mismatch across review"
  tail -n 30 "$LOCAL_LOG"
  exit 1
fi

# --- Test L: Synchronous consent host output invalidation on two-head hotplug ---
# 1. Create a second headless output (HEADLESS-2), move cursor onto HEADLESS-2 so the input-only
#    consent prompt is hosted on HEADLESS-2, then atomically destroy HEADLESS-2 and deliver
#    physical Enter in the same event-loop turn before any frame relayout can run.
physical 'output-create HEADLESS-2 1280 720'
await_events "$COMP_LOG" 'output-created name=HEADLESS-2' 1 "HEADLESS-2 created"
physical 'cursor-to-output HEADLESS-2'
await_events "$COMP_LOG" 'cursor-on-output name=HEADLESS-2' 1 "cursor moved onto HEADLESS-2"

send_rd 'new-session s16' 'application hotplug-host' 'scope :1.99' 'persistence 2' 'prepare 3'
wait_rd_confirm 1
host2_before=$(events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-2')
physical 'rd-status'
await_events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-2' $((host2_before + 1)) "s16 hosted on HEADLESS-2"

# Atomically destroy HEADLESS-2 and tap physical Enter (keycode 28) before any frame relayout.
physical 'output-destroy-and-tap HEADLESS-2 28'
await_events "$COMP_LOG" 'output-destroyed-and-tapped name=HEADLESS-2 code=28' 1 "HEADLESS-2 destroyed + Enter tapped"
await_events "$CLIENT_LOG" 'prepared session=s16 .* status=2 devices=0' 1 "s16 failed synchronously on host output removal"
await_events "$CLIENT_LOG" 'closed session=s16 reason=2' 1 "s16 closed unavailable on host output removal"
wait_rd_confirm 0

# Verify no grant was created and no active/pending RemoteDesktop session remains.
iso_umbriel remote-desktop-permissions --json | jq -e 'length == 0' > /dev/null
rd_status_before=$(events "$COMP_LOG" 'rd-status confirmation=0 rd_confirm=0 rd_active=0 ')
physical 'rd-status'
await_events "$COMP_LOG" 'rd-status confirmation=0 rd_confirm=0 rd_active=0 ' $((rd_status_before + 1)) "no active remote desktop session after host removal"

# Subsequent input-only request succeeds cleanly on the remaining head (HEADLESS-1).
send_rd 'new-session s17' 'application hotplug-recovery' 'persistence 0' 'prepare 3'
wait_rd_confirm 1
physical 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s17 .* status=0 devices=3' 1 "s17 approved on remaining head"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s17 .* status=0 devices=3' 1 "s17 started on remaining head"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s17' 1 "s17 ei connected on remaining head"

# Removing a second head while a live input-only session is active must NOT cancel the live session.
physical 'output-create HEADLESS-2 1280 720'
await_events "$COMP_LOG" 'output-created name=HEADLESS-2' 2 "HEADLESS-2 recreated during live input-only session"
physical 'output-destroy HEADLESS-2'
await_events "$COMP_LOG" 'output-destroyed name=HEADLESS-2' 1 "HEADLESS-2 destroyed during live input-only session"
send_rd 'sync live-after-hotplug'
await_events "$CLIENT_LOG" 'sync live-after-hotplug' 1 "synced after hotplug during live input-only session"
if (($(events "$CLIENT_LOG" 'closed session=s17') != 0)); then
  echo "live input-only session was unexpectedly closed when an output disappeared"
  tail -n 20 "$CLIENT_LOG"
  exit 1
fi
send_rd 'close'
await_events "$CLIENT_LOG" 'destroyed session=s17' 1 "s17 closed cleanly"

# 2. With two heads again, host the input-only review on HEADLESS-1 and destroy the unrelated
#    output HEADLESS-2 during review -> the original prompt stays live and approves cleanly with Enter.
physical 'output-create HEADLESS-2 1280 720'
await_events "$COMP_LOG" 'output-created name=HEADLESS-2' 3 "HEADLESS-2 created for unrelated removal"
physical 'cursor-to-output HEADLESS-1'
await_events "$COMP_LOG" 'cursor-on-output name=HEADLESS-1' 1 "cursor moved onto HEADLESS-1"

send_rd 'new-session s18' 'application hotplug-unrelated' 'persistence 0' 'prepare 3'
wait_rd_confirm 1
host1_before=$(events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-1')
physical 'rd-status'
await_events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-1' $((host1_before + 1)) "s18 hosted on HEADLESS-1"

physical 'output-destroy HEADLESS-2'
await_events "$COMP_LOG" 'output-destroyed name=HEADLESS-2' 2 "unrelated HEADLESS-2 destroyed during review"
host1_after=$(events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-1')
physical 'rd-status'
await_events "$COMP_LOG" 'rd-status confirmation=1 rd_confirm=1 .* host=HEADLESS-1' $((host1_after + 1)) "s18 remains hosted on HEADLESS-1"
if (($(events "$CLIENT_LOG" 'prepared session=s18 ') != 0)); then
  echo "removing unrelated output cancelled pending remote desktop review"
  tail -n 20 "$CLIENT_LOG"
  exit 1
fi

physical 'tap 28'
await_events "$CLIENT_LOG" 'prepared session=s18 .* status=0 devices=3' 1 "s18 approved after unrelated output removal"
send_rd 'commit'
await_events "$CLIENT_LOG" 'started session=s18 .* status=0 devices=3' 1 "s18 started after unrelated output removal"
send_rd 'connect-eis'
await_events "$CLIENT_LOG" 'ei-connected session=s18' 1 "s18 ei connected after unrelated output removal"
send_rd 'close'
await_events "$CLIENT_LOG" 'destroyed session=s18' 1 "s18 closed cleanly"

send_rd 'quit'
physical 'quit'
wait "$COMP_PID"
trap - EXIT

echo "remote desktop bridge: consent, legacy notify, atomic EIS handoff, emergency stop, lock, layout change, persistence, hotplug and IPC revocation passed"
