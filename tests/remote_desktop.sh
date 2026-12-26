#!/usr/bin/env bash
# Joint public RemoteDesktop v2 portal integration test.
# Uses a private D-Bus session, isolated permission store, isolated PipeWire
# daemon (for the combined phase only), real xdg-desktop-portal frontend, built
# xdg-desktop-portal-umbriel backend, and a real compositor with backend-boundary
# physical input devices. Leaves host input, config, and session services untouched.
set -euo pipefail
umask 077

readonly BUILD=$(realpath "${1:?usage: remote_desktop.sh UMBRIEL_BUILD PORTAL_BUILD [XDG_DESKTOP_PORTAL]}")
readonly PORTAL_BUILD=$(realpath "${2:?portal build directory required}")
readonly COMPOSITOR=${UMBRIEL_RD_COMPOSITOR:-$BUILD/tests/input-capture-compositor}
readonly PORTAL_SERVER=${UMBRIEL_RD_PORTAL:-$PORTAL_BUILD/xdg-desktop-portal-umbriel}
readonly RD_CLIENT=${UMBRIEL_RD_TEST_CLIENT:-$PORTAL_BUILD/remote-desktop-test-client}
FRONTEND=${3:-$(command -v xdg-desktop-portal || true)}
if [[ -z $FRONTEND && -x /usr/libexec/xdg-desktop-portal ]]; then
  FRONTEND=/usr/libexec/xdg-desktop-portal
fi
readonly FRONTEND
readonly REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [[ -n ${UMBRIEL_PORTAL_REPO:-} ]]; then
  PORTAL_REPO=$UMBRIEL_PORTAL_REPO
elif [[ -f $(dirname "$PORTAL_BUILD")/protocols/umbriel-remote-desktop-v1.xml ]]; then
  PORTAL_REPO=$(dirname "$PORTAL_BUILD")
else
  PORTAL_REPO=$(dirname "$REPO")/xdg-desktop-portal-umbriel
fi
readonly PORTAL_REPO

if [[ ! -x $FRONTEND ]]; then
  echo "Pass the xdg-desktop-portal executable as the third argument."
  exit 2
fi
readonly PERMISSION_STORE=${UMBRIEL_RD_PERMISSION_STORE:-$(dirname "$(realpath "$FRONTEND")")/xdg-permission-store}
if [[ ! -x $PERMISSION_STORE ]]; then
  echo "The portal frontend package must provide xdg-permission-store for persistence tests."
  exit 2
fi
for executable in "$BUILD/umbriel" "$COMPOSITOR" "$PORTAL_SERVER" "$RD_CLIENT" \
  "$BUILD/tests/seat-log-client" "$BUILD/tests/pointer-client"; do
  if [[ ! -x $executable ]]; then
    echo "Missing executable: $executable"
    exit 2
  fi
done
for command in dbus-daemon dbus-send python3; do
  if ! command -v "$command" > /dev/null; then
    echo "Missing test command: $command"
    exit 2
  fi
done
readonly SKIP_PIPEWIRE=${SKIP_PIPEWIRE:-0}
if [[ $SKIP_PIPEWIRE != 1 ]]; then
  for command in pipewire pw-link; do
    if ! command -v "$command" > /dev/null; then
      echo "Missing test command: $command (install PipeWire tools or set SKIP_PIPEWIRE=1 to skip combined PipeWire phases)"
      exit 2
    fi
  done
fi
readonly PYTHON3=$(python3 -c 'import sys; print(sys.executable)')

# 0. Verify byte-for-byte protocol XML parity between both repositories.
readonly UMBRIEL_XML=$REPO/protocols/umbriel-remote-desktop-v1.xml
readonly PORTAL_XML=$PORTAL_REPO/protocols/umbriel-remote-desktop-v1.xml
if [[ ! -f $UMBRIEL_XML || ! -f $PORTAL_XML ]]; then
  echo "Missing protocol XML: $UMBRIEL_XML or $PORTAL_XML"
  exit 1
fi
if ! cmp -s "$UMBRIEL_XML" "$PORTAL_XML"; then
  echo "Protocol XML mismatch between $UMBRIEL_XML and $PORTAL_XML"
  diff -u "$UMBRIEL_XML" "$PORTAL_XML" || true
  exit 1
fi
if ! grep -Fq 'org.freedesktop.impl.portal.RemoteDesktop;' "$PORTAL_REPO/data/umbriel.portal"; then
  echo "$PORTAL_REPO/data/umbriel.portal does not advertise org.freedesktop.impl.portal.RemoteDesktop;"
  exit 1
fi

readonly RUNTIME=$(mktemp -d "${TMPDIR:-/tmp}/umbriel-remote-desktop.XXXXXXXX")
chmod 700 "$RUNTIME"
PIDS=()
SUCCESS=0
cleanup() {
  local pid
  for pid in "${PIDS[@]}"; do kill "$pid" 2> /dev/null || true; done
  for pid in "${PIDS[@]}"; do wait "$pid" 2> /dev/null || true; done
  if ((SUCCESS)) && [[ ${UMBRIEL_RD_KEEP_LOGS:-0} != 1 ]]; then
    rm -rf "$RUNTIME"
  else
    echo "RemoteDesktop logs retained in $RUNTIME"
  fi
}
trap cleanup EXIT

export XDG_RUNTIME_DIR=$RUNTIME
export XDG_CONFIG_HOME=$RUNTIME/config
export XDG_DATA_HOME=$RUNTIME/data-home
export XDG_CACHE_HOME=$RUNTIME/cache
export XDG_STATE_HOME=$RUNTIME/state
export XDG_DATA_DIRS=$RUNTIME/data
export XDG_CONFIG_DIRS=$RUNTIME/config-dirs
export XDG_CURRENT_DESKTOP=umbriel
export XDG_SESSION_TYPE=wayland
export GSETTINGS_BACKEND=memory
if [[ -z ${GSETTINGS_SCHEMA_DIR:-} && -d /usr/share/glib-2.0/schemas ]]; then
  export GSETTINGS_SCHEMA_DIR=/usr/share/glib-2.0/schemas
fi
export NO_AT_BRIDGE=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=$RUNTIME/bus
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$RUNTIME/no-system-bus
export PIPEWIRE_RUNTIME_DIR=$RUNTIME
export PIPEWIRE_REMOTE=pipewire-0
unset DISPLAY WAYLAND_SOCKET NOTIFY_SOCKET SYSTEMD_EXEC_PID PIPEWIRE_CONFIG_DIR PIPEWIRE_CONFIG_NAME

mkdir -p \
  "$XDG_CONFIG_HOME/xdg-desktop-portal" \
  "$XDG_CONFIG_HOME/xdg-desktop-portal-umbriel" \
  "$RUNTIME/portals" \
  "$RUNTIME/data" \
  "$XDG_DATA_HOME" \
  "$XDG_CACHE_HOME" \
  "$XDG_STATE_HOME"

cp "$PORTAL_REPO/data/umbriel.portal" "$RUNTIME/portals/umbriel.portal"
export XDG_DESKTOP_PORTAL_DIR=$RUNTIME/portals
cat > "$XDG_CONFIG_HOME/xdg-desktop-portal/portals.conf" << 'CONFIG'
[preferred]
default=umbriel
org.freedesktop.impl.portal.RemoteDesktop=umbriel
org.freedesktop.impl.portal.ScreenCast=umbriel
CONFIG

cat > "$RUNTIME/choose" << 'CHOOSER'
#!/usr/bin/env bash
cat > /dev/null
printf '%s\n' '{"selections":[{"kind":"monitor","output":"HEADLESS-1"}],"dynamic":false}'
CHOOSER
chmod +x "$RUNTIME/choose"
cat > "$XDG_CONFIG_HOME/xdg-desktop-portal-umbriel/config.toml" << CONFIG
[screencast]
chooser_cmd = "$RUNTIME/choose"
max_fps = 30
CONFIG

cat > "$RUNTIME/config.toml" << 'CONFIG'
[general]
xwayland = false
show_cheatsheet = false
autostart = []
[animation]
enabled = false
[input.keyboard]
layout = "us"
numlock_toggle = false
CONFIG

cat > "$RUNTIME/bus.conf" << EOF
<busconfig>
  <type>session</type>
  <listen>$DBUS_SESSION_BUS_ADDRESS</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow own="*"/>
    <allow send_destination="*"/>
    <allow receive_sender="*"/>
  </policy>
</busconfig>
EOF
dbus-daemon --nofork --config-file="$RUNTIME/bus.conf" > "$RUNTIME/bus.log" 2>&1 &
PIDS+=("$!")
for _ in $(seq 100); do
  [[ -S $RUNTIME/bus ]] && break
  sleep 0.025
done
[[ -S $RUNTIME/bus ]] || {
  cat "$RUNTIME/bus.log"
  exit 1
}

mkfifo "$RUNTIME/physical.fifo"
exec {PHYSICAL_FD}<> "$RUNTIME/physical.fifo"
WAYLAND_DISPLAY=remote-desktop-isolated-parent WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
  "$COMPOSITOR" "$RUNTIME/config.toml" <&"$PHYSICAL_FD" > "$RUNTIME/compositor.log" 2>&1 &
COMPOSITOR_PID=$!
PIDS+=("$COMPOSITOR_PID")

source "$REPO/tests/harness/lib.sh"
await_lines "$RUNTIME/compositor.log" 'ready display=' 1 0.3
export WAYLAND_DISPLAY
WAYLAND_DISPLAY=$(sed -n 's/^ready display=\([^ ]*\).*/\1/p' "$RUNTIME/compositor.log" | head -1)
export UMBRIEL_SOCKET
UMBRIEL_SOCKET=$(sed -n 's/^ready .*socket=\([^ ]*\).*/\1/p' "$RUNTIME/compositor.log" | head -1)
export UMBRIEL=$BUILD/umbriel

readonly LOCAL_LOG=$RUNTIME/local.log
mkfifo "$RUNTIME/observer.fifo"
exec {OBSERVER_FD}<> "$RUNTIME/observer.fifo"
LOG_POINTER_INPUT=1 LOG_MODIFIERS=1 POINTER_CONSTRAINT_CONTROL=1 \
  "$BUILD/tests/seat-log-client" remote-desktop-observer <&"$OBSERVER_FD" > "$LOCAL_LOG" 2>&1 &
PIDS+=("$!")
await_events "$LOCAL_LOG" keyboard-enter 1 "local input observer"

physical() { printf '%s\n' "$@" >&"$PHYSICAL_FD"; }
wait_rd_confirm() {
  local want=$1 prev
  prev=$(events "$RUNTIME/compositor.log" "rd-status confirmation=.*rd_confirm=$want")
  for _ in $(seq 100); do
    physical rd-status
    if (($(events "$RUNTIME/compositor.log" "rd-status confirmation=.*rd_confirm=$want") > prev)); then
      return 0
    fi
    sleep 0.025
  done
  echo "timed out waiting for rd_confirm=$want"
  tail -n 15 "$RUNTIME/compositor.log"
  return 1
}
wait_rd_active() {
  local want=$1 prev
  prev=$(events "$RUNTIME/compositor.log" "rd-status .*rd_active=$want")
  for _ in $(seq 100); do
    physical rd-status
    if (($(events "$RUNTIME/compositor.log" "rd-status .*rd_active=$want") > prev)); then
      return 0
    fi
    sleep 0.025
  done
  echo "timed out waiting for rd_active=$want"
  tail -n 15 "$RUNTIME/compositor.log"
  return 1
}
no_rd_confirmation() {
  local description=$1 prev
  prev=$(events "$RUNTIME/compositor.log" 'rd-status ')
  physical rd-status
  await_events "$RUNTIME/compositor.log" 'rd-status ' "$((prev + 1))" "$description"
  if ! grep '^rd-status ' "$RUNTIME/compositor.log" | tail -1 | grep -q 'rd_confirm=0'; then
    echo "$description opened an unexpected RemoteDesktop confirmation panel"
    tail -n 10 "$RUNTIME/compositor.log"
    exit 1
  fi
}
assert_count() {
  local actual
  actual=$(events "$1" "$2")
  if ((actual != $3)); then
    echo "expected $3 '$2' events in $1, got $actual"
    tail -n 30 "$1"
    return 1
  fi
}
sync_local() {
  local previous
  previous=$(events "$LOCAL_LOG" pointer-position)
  printf p >&"$OBSERVER_FD"
  await_events "$LOCAL_LOG" pointer-position "$((previous + 1))" "local observer roundtrip"
}

wait_owner() {
  local name=$1
  for _ in $(seq 200); do
    if dbus-send --session --print-reply --dest=org.freedesktop.DBus /org/freedesktop/DBus \
      org.freedesktop.DBus.NameHasOwner "string:$name" 2> /dev/null | grep -q 'boolean true'; then
      return 0
    fi
    sleep 0.025
  done
  echo "bus service did not claim ownership: $name" >&2
  return 1
}

"$PERMISSION_STORE" > "$RUNTIME/permission-store.log" 2>&1 &
PIDS+=("$!")
wait_owner org.freedesktop.impl.portal.PermissionStore

"$PORTAL_SERVER" > "$RUNTIME/portal.log" 2>&1 &
PORTAL_PID=$!
PIDS+=("$PORTAL_PID")
wait_owner org.freedesktop.impl.portal.desktop.umbriel

"$FRONTEND" > "$RUNTIME/frontend.log" 2>&1 &
PIDS+=("$!")
wait_owner org.freedesktop.portal.Desktop

mkfifo "$RUNTIME/client.fifo"
exec {CLIENT_FD}<> "$RUNTIME/client.fifo"
send() { printf '%s\n' "$@" >&"$CLIENT_FD"; }

# ==============================================================================
# 1 & 2. Discovery + Input-only RemoteDesktop session with NO PipeWire running
# ==============================================================================
if [[ -S $RUNTIME/pipewire-0 ]]; then
  echo "expected no PipeWire socket during input-only phase"
  exit 1
fi

readonly INPUT_ONLY_LOG=$RUNTIME/input-only.log
"$RD_CLIENT" <&"$CLIENT_FD" > "$INPUT_ONLY_LOG" 2>&1 &
client_pid=$!
PIDS+=("$client_pid")

await_events "$INPUT_ONLY_LOG" 'properties version=2 devices=3' 1 "RemoteDesktop v2 discovery"
await_events "$INPUT_ONLY_LOG" 'ready session=' 1 "input-only session creation"

send 'select-devices 3 0'
await_events "$INPUT_ONLY_LOG" 'response SelectDevices status=0' 1 "SelectDevices(types=3)"

send start
wait_rd_confirm 1

# Virtual keyboard input must not approve confirmation.
"$BUILD/tests/pointer-client" 1280 720 keyboard-only tap 28
wait_rd_confirm 1
assert_count "$INPUT_ONLY_LOG" 'started ' 0

# Physical Enter approves once.
physical 'tap 28'
await_events "$INPUT_ONLY_LOG" 'started devices=3 restore=0 clipboard=0 streams=0' 1 "input-only physical approval"

# Legacy NotifyPointerMotion and NotifyKeyboardKeysym('!') before EIS handoff.
motion_before=$(events "$LOCAL_LOG" 'pointer-motion ')
send 'notify-motion 25 15' 'notify-motion 10 5'
await_events "$LOCAL_LOG" 'pointer-motion ' "$((motion_before + 1))" "legacy NotifyPointerMotion observed"

shift_press_before=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed')
shift_rel_before=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=released')
send 'notify-keysym 0x21 1' 'notify-keysym 0x21 0'
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed' "$((shift_press_before + 1))" "legacy shifted keysym Shift press"
await_events "$LOCAL_LOG" 'keyboard-key code=2 state=pressed' 1 "legacy keysym '!' KEY_1 press"
await_events "$LOCAL_LOG" 'keyboard-key code=2 state=released' 1 "legacy keysym '!' KEY_1 release"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=released' "$((shift_rel_before + 1))" "legacy shifted keysym Shift release"

# ConnectToEIS handshake + observed EI keyboard & pointer events.
send connect
await_events "$INPUT_ONLY_LOG" 'eis-connected-fd' 1 "ConnectToEIS fd"
await_events "$INPUT_ONLY_LOG" 'ei-connected' 1 "libei sender connected"
await_events "$INPUT_ONLY_LOG" 'ei-keyboard-ready' 1 "libei keyboard device ready"
await_events "$INPUT_ONLY_LOG" 'ei-pointer-rel-ready' 1 "libei relative pointer ready"
await_events "$INPUT_ONLY_LOG" 'ei-pointer-abs-ready' 1 "libei absolute pointer ready"

ei_motion_before=$(events "$LOCAL_LOG" 'pointer-motion ')
send 'ei-key 30 1' 'ei-key 30 0' 'ei-motion 15 10'
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=pressed' 1 "EI key press observed"
await_events "$LOCAL_LOG" 'keyboard-key code=30 state=released' 1 "EI key release observed"
await_events "$LOCAL_LOG" 'pointer-motion ' "$((ei_motion_before + 1))" "EI pointer motion observed"

# Post-EIS Notify* must NOT deliver input.
sync_local
keys_post_eis=$(events "$LOCAL_LOG" 'keyboard-key ')
motions_post_eis=$(events "$LOCAL_LOG" 'pointer-motion ')
send 'notify-keycode 33 1' 'notify-keycode 33 0' 'notify-keysym 0x21 1' 'notify-keysym 0x21 0' 'notify-motion 20 20'
await_events "$INPUT_ONLY_LOG" 'notify-\(ok\|error\) method=NotifyPointerMotion' 3 "post-EIS Notify calls returned"
sync_local
assert_count "$LOCAL_LOG" 'keyboard-key ' "$keys_post_eis"
assert_count "$LOCAL_LOG" 'pointer-motion ' "$motions_post_eis"

send close
await_events "$INPUT_ONLY_LOG" 'requested close' 1 "input-only Session.Close"
await_events "$INPUT_ONLY_LOG" 'ei-disconnected' 1 "EI disconnected on Session.Close"
send quit
wait "$client_pid"

# ==============================================================================
# 3. Combined RemoteDesktop + ScreenCast session with isolated PipeWire
# ==============================================================================
if [[ $SKIP_PIPEWIRE != 1 ]]; then
  pipewire > "$RUNTIME/pipewire.log" 2>&1 &
  PIDS+=("$!")
  for _ in $(seq 200); do
    [[ -S $RUNTIME/pipewire-0 ]] && break
    sleep 0.025
  done
  [[ -S $RUNTIME/pipewire-0 ]] || {
    cat "$RUNTIME/pipewire.log"
    exit 1
  }

  wait_pw_port_gone() {
    local pattern=$1 description=$2
    for _ in $(seq 200); do
      if ! pw-link -o | grep -Fq "$pattern"; then
        return 0
      fi
      sleep 0.025
    done
    echo "timed out waiting for PipeWire port removal ($description): $pattern"
    pw-link -o || true
    return 1
  }

  readonly COMBINED_LOG=$RUNTIME/combined.log
  "$RD_CLIENT" <&"$CLIENT_FD" > "$COMBINED_LOG" 2>&1 &
  combined_pid=$!
  PIDS+=("$combined_pid")

  await_events "$COMBINED_LOG" 'ready session=' 1 "combined session creation"
  send 'select-devices 3 0'
  await_events "$COMBINED_LOG" 'response SelectDevices status=0' 1 "combined SelectDevices"
  send 'select-sources 1 0'
  await_events "$COMBINED_LOG" 'response SelectSources status=0' 1 "combined ScreenCast.SelectSources(types=1)"

  send start
  wait_rd_confirm 1
  physical 'tap 28'
  await_events "$COMBINED_LOG" 'started devices=3 restore=0 clipboard=0 streams=1' 1 "combined Start succeeded"
  await_events "$COMBINED_LOG" 'stream node=[1-9][0-9]* mapping_id=HEADLESS-1 ' 1 "combined stream mapping_id"

  stream_line=$(grep '^stream node=' "$COMBINED_LOG" | head -1)
  stream_node=$(sed -n 's/^stream node=\([0-9]*\) .*/\1/p' <<< "$stream_line")
  stream_mapping=$(sed -n 's/^stream node=[0-9]* mapping_id=\([^ ]*\) .*/\1/p' <<< "$stream_line")
  stream_width=$(sed -n 's/.* width=\([0-9]*\) .*/\1/p' <<< "$stream_line")
  stream_height=$(sed -n 's/.* height=\([0-9]*\) .*/\1/p' <<< "$stream_line")
  if [[ $stream_mapping != HEADLESS-1 || -z $stream_node || $stream_width -le 0 || $stream_height -le 0 ]]; then
    echo "unexpected combined stream metadata: '$stream_line'"
    cat "$COMBINED_LOG"
    exit 1
  fi

  send 'consume-pipewire --require-shm-seal'
  await_events "$COMBINED_LOG" 'pipewire-fd ok=1' 1 "ScreenCast.OpenPipeWireRemote"
  await_events "$COMBINED_LOG" "pw-consumer-ready node=$stream_node" 1 "PipeWire consumer connected on portal FD"

  pw_ports_ready=0
  for _ in $(seq 200); do
    if pw-link -o | grep -Fq 'umbriel-screen-capture:capture_1' \
      && pw-link -i | grep -Fq 'umbriel-rd-test-consumer:input_1'; then
      pw_ports_ready=1
      break
    fi
    sleep 0.025
  done
  if ((pw_ports_ready == 0)); then
    echo "PipeWire capture/consumer ports did not appear"
    pw-link -o || true
    pw-link -i || true
    cat "$COMBINED_LOG"
    exit 1
  fi
  pw-link 'umbriel-screen-capture:capture_1' 'umbriel-rd-test-consumer:input_1'
  await_events "$COMBINED_LOG" \
    "pw-frame=${stream_width}x${stream_height} number=[1-9][0-9]* node=${stream_node} pixels=.*3388cc.* nonzero=1 data_type=MemFd seals=0x[0-9a-f][0-9a-f]* format=[^ ][^ ]* stride=[1-9][0-9]*" \
    1 "real sealed SHM PipeWire video frame on portal FD"

  pw_frame_line=$(grep '^pw-frame=' "$COMBINED_LOG" | head -1)
  pw_seals=$(sed -n 's/.* seals=\(0x[0-9a-fA-F]*\).*/\1/p' <<< "$pw_frame_line")
  if [[ -z $pw_seals ]] || (( (pw_seals & 2) == 0 )); then
    echo "received PipeWire MemFd frame missing F_SEAL_SHRINK bit: '$pw_frame_line'"
    cat "$COMBINED_LOG"
    exit 1
  fi
  echo "verified combined PipeWire frame: $pw_frame_line"

  send connect
  await_events "$COMBINED_LOG" 'ei-connected' 1 "combined EI connected"
  await_events "$COMBINED_LOG" 'ei-pointer-abs-ready' 1 "combined EI absolute pointer ready"

  send 'regions combined'
  await_events "$COMBINED_LOG" 'ei-regions label=combined count=1' 1 "combined EI region snapshot"
  ei_mapping=$(sed -n 's/^ei-region label=combined .* mapping_id=\([^ ]*\)$/\1/p' "$COMBINED_LOG" | head -1)
  if [[ $ei_mapping != "$stream_mapping" ]]; then
    echo "EI region mapping_id ('$ei_mapping') does not match stream mapping_id ('$stream_mapping')"
    cat "$COMBINED_LOG"
    exit 1
  fi

  abs_motion_before=$(events "$LOCAL_LOG" 'pointer-motion ')
  send 'ei-motion-abs 320 240' 'ei-motion-abs 420 340'
  await_events "$LOCAL_LOG" 'pointer-motion ' "$((abs_motion_before + 1))" "combined EI absolute pointer motion observed"

  send close
  await_events "$COMBINED_LOG" 'ei-disconnected' 1 "combined EI disconnected on Session.Close"
  send quit
  wait "$combined_pid"
  wait_pw_port_gone 'umbriel-screen-capture:' "combined session close"

  # ============================================================================
  # 3b. Pre-handshake EIS FD drop must close the combined session promptly
  # ============================================================================
  readonly EARLY_DROP_LOG=$RUNTIME/early-drop.log
  "$RD_CLIENT" --drop-eis-before-handshake <&"$CLIENT_FD" > "$EARLY_DROP_LOG" 2>&1 &
  drop_pid=$!
  PIDS+=("$drop_pid")

  await_events "$EARLY_DROP_LOG" 'ready session=' 1 "early-drop session creation"
  send 'select-devices 3 0'
  await_events "$EARLY_DROP_LOG" 'response SelectDevices status=0' 1 "early-drop SelectDevices"
  send 'select-sources 1 0'
  await_events "$EARLY_DROP_LOG" 'response SelectSources status=0' 1 "early-drop SelectSources"

  send start
  wait_rd_confirm 1
  physical 'tap 28'
  await_events "$EARLY_DROP_LOG" 'started devices=3 restore=0 clipboard=0 streams=1' 1 "early-drop Start succeeded"
  await_events "$EARLY_DROP_LOG" 'stream node=[1-9][0-9]* mapping_id=HEADLESS-1 ' 1 "early-drop stream created"
  wait_rd_active 1

  pw_capture_ready=0
  for _ in $(seq 200); do
    if pw-link -o | grep -Fq 'umbriel-screen-capture:'; then
      pw_capture_ready=1
      break
    fi
    sleep 0.025
  done
  if ((pw_capture_ready == 0)); then
    echo "expected umbriel-screen-capture PipeWire port before early EIS FD drop"
    pw-link -o || true
    exit 1
  fi

  send connect
  await_events "$EARLY_DROP_LOG" 'eis-dropped-before-handshake' 1 "pre-handshake EIS FD dropped"
  # Client stays connected on D-Bus and exits 0 only when Session.Closed fires once within its timeout.
  wait "$drop_pid"
  assert_count "$EARLY_DROP_LOG" 'session-closed$' 1
  wait_rd_active 0
  wait_pw_port_gone 'umbriel-screen-capture:' "pre-handshake EIS FD drop"
fi

# ==============================================================================
# 4. Persistence (persist_mode=2), IPC inspection/revocation, and Ctrl+Alt+Esc
# ==============================================================================
readonly PERSIST_LOG=$RUNTIME/persist.log
"$RD_CLIENT" <&"$CLIENT_FD" > "$PERSIST_LOG" 2>&1 &
persist_pid=$!
PIDS+=("$persist_pid")

await_events "$PERSIST_LOG" 'ready session=' 1 "persistent grant session creation"
send 'select-devices 3 2'
await_events "$PERSIST_LOG" 'response SelectDevices status=0' 1 "SelectDevices(types=3, persist_mode=2)"
send start
wait_rd_confirm 1
# Physical R (evdev 19) remembers durably.
physical 'tap 19'
await_events "$PERSIST_LOG" 'started devices=3 restore=1 clipboard=0 streams=0' 1 "durable grant returned restore_token"
send "save-token $RUNTIME/rd.token"
await_events "$PERSIST_LOG" 'restore-token-saved' 1 "saved public restore_token"
send close quit
wait "$persist_pid"

# Second input-only session restores without prompting!
readonly RESTORE_LOG=$RUNTIME/restore.log
"$RD_CLIENT" <&"$CLIENT_FD" > "$RESTORE_LOG" 2>&1 &
restore_pid=$!
PIDS+=("$restore_pid")

await_events "$RESTORE_LOG" 'ready session=' 1 "restore session creation"
send "load-token $RUNTIME/rd.token" 'select-devices 3 2'
await_events "$RESTORE_LOG" 'response SelectDevices status=0' 1 "restore SelectDevices"
send start
await_events "$RESTORE_LOG" 'started devices=3 restore=1 clipboard=0 streams=0' 1 "restored input-only session without prompt"
no_rd_confirmation "input-only restore"

send connect
await_events "$RESTORE_LOG" 'ei-connected' 1 "restored session EI connected"

# Verify remote-desktop-permissions --json lists the grant with no secret token.
"$UMBRIEL" remote-desktop-permissions --json > "$RUNTIME/rd-permissions.json"
"$PYTHON3" - "$RUNTIME/rd-permissions.json" "$XDG_STATE_HOME/umbriel/remote-desktop-permissions.json" "$RUNTIME/rd.token" << 'PY'
import json
import pathlib
import sys

listing = pathlib.Path(sys.argv[1]).read_text()
entries = json.loads(listing)
assert isinstance(entries, list) and len(entries) == 1, f'expected 1 grant, got {entries!r}'
entry = entries[0]
assert entry.get('capabilities') == 3, f'unexpected capabilities: {entry!r}'
assert entry.get('persist_mode') == 2, f'unexpected persist_mode: {entry!r}'
assert 'token' not in entry and 'restore_token' not in entry, f'unexpected secret key: {entry!r}'

stored = json.loads(pathlib.Path(sys.argv[2]).read_text())
public_token = pathlib.Path(sys.argv[3]).read_text().strip()

def secrets(value):
    if isinstance(value, dict):
        for key, item in value.items():
            if key in ('token', 'restore_token', 'secret', 'credential') and isinstance(item, str):
                yield item
            else:
                yield from secrets(item)
    elif isinstance(value, list):
        for item in value:
            yield from secrets(item)

stored_secrets = list(secrets(stored))
assert stored_secrets, 'no durable remote desktop grants were stored'
assert public_token and public_token not in listing, 'listing leaked public restore token'
assert all(s not in listing for s in stored_secrets), 'listing leaked stored credential'
PY

# remote-desktop-revoke all closes the live session and emits Session.Closed!
"$UMBRIEL" remote-desktop-revoke all > "$RUNTIME/revoke.log"
await_events "$RESTORE_LOG" 'session-closed' 1 "remote-desktop-revoke all emitted Session.Closed"
await_events "$RESTORE_LOG" 'ei-disconnected' 1 "remote-desktop-revoke all disconnected EI"
"$UMBRIEL" remote-desktop-permissions --json > "$RUNTIME/rd-permissions-after.json"
"$PYTHON3" - "$RUNTIME/rd-permissions-after.json" << 'PY'
import json
import pathlib
import sys

entries = json.loads(pathlib.Path(sys.argv[1]).read_text())
assert entries == [], f'expected empty grant list after revoke all, got {entries!r}'
PY
send quit
wait "$restore_pid"

# Physical Ctrl+Alt+Esc stops an active session, releases held keys, and emits Session.Closed!
readonly ESC_LOG=$RUNTIME/emergency-stop.log
"$RD_CLIENT" <&"$CLIENT_FD" > "$ESC_LOG" 2>&1 &
esc_pid=$!
PIDS+=("$esc_pid")

await_events "$ESC_LOG" 'ready session=' 1 "emergency stop session creation"
send 'select-devices 3 0'
await_events "$ESC_LOG" 'response SelectDevices status=0' 1 "emergency stop SelectDevices"
send start
wait_rd_confirm 1
physical 'tap 28'
await_events "$ESC_LOG" 'started devices=3 restore=0 clipboard=0 streams=0' 1 "emergency stop session approved"
send connect
await_events "$ESC_LOG" 'ei-connected' 1 "emergency stop EI connected"
await_events "$ESC_LOG" 'ei-keyboard-ready' 1 "emergency stop EI keyboard ready"

shift_press_esc=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed')
shift_rel_esc=$(events "$LOCAL_LOG" 'keyboard-key code=42 state=released')
send 'ei-key 42 1'
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=pressed' "$((shift_press_esc + 1))" "EI held Shift before Ctrl+Alt+Esc"

physical 'press 29' 'press 56' 'tap 1' 'release 56' 'release 29'
await_events "$ESC_LOG" 'session-closed' 1 "Ctrl+Alt+Esc emitted Session.Closed"
await_events "$ESC_LOG" 'ei-disconnected' 1 "Ctrl+Alt+Esc disconnected EI"
await_events "$LOCAL_LOG" 'keyboard-key code=42 state=released' "$((shift_rel_esc + 1))" "Ctrl+Alt+Esc released held EI Shift"

send quit
wait "$esc_pid"

physical quit
wait "$COMPOSITOR_PID"
if [[ $SKIP_PIPEWIRE == 1 ]]; then
  echo "RemoteDesktop v2 (SKIP_PIPEWIRE=1, input-only; combined PipeWire phases skipped): parity, discovery, input-only (no PipeWire), Notify/EIS handoff, persistence, revocation, and Ctrl+Alt+Esc passed"
else
  echo "RemoteDesktop v2: parity, discovery, input-only (no PipeWire), Notify/EIS handoff, combined ScreenCast+EI mapping_id and PipeWire frame delivery, early EIS FD-drop cleanup, persistence, revocation, and Ctrl+Alt+Esc passed"
fi
SUCCESS=1
