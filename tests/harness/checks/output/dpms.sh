#!/usr/bin/env bash
# harness: outputs=2
# DPMS is compositor-owned output power, not output removal. A named action must
# remain in effect while another monitor is awake. A bare action must affect
# every configured monitor, ignore the input release that triggered it, then
# wake every monitor on genuinely new input. Two monitors are the whole point,
# which the header directive above asks the harness for.
set -euo pipefail

POINTER=${UMBRIEL_POINTER_CLIENT:-./build-debug/tests/pointer-client}
readonly KEY_O=24

cat >> "$UMBRIEL_CONFIG" <<'EOF'

[keybinds]
"Mod+O" = { action = "dpms-off", repeat = false }
EOF
"$UMBRIEL" msg config-reload > /dev/null

log_mark() { wc -l < "$UMBRIEL_LOG"; }

wait_for_log_since() {
  local mark=$1 pattern=$2
  for _ in $(seq 40); do
    if tail -n +"$((mark + 1))" "$UMBRIEL_LOG" | grep -q "$pattern"; then
      return 0
    fi
    sleep 0.1
  done
  echo "timed out waiting for log: $pattern"
  tail -12 "$UMBRIEL_LOG" | sed 's/^/  | /'
  return 1
}

failures=0

assert_no_log_since() {
  local mark=$1 pattern=$2 message=$3
  sleep 0.1
  if tail -n +"$((mark + 1))" "$UMBRIEL_LOG" | grep -q "$pattern"; then
    echo "$message"
    failures=$((failures + 1))
  fi
}

wait_for_power() {
  local name=$1 expected=$2
  for _ in $(seq 40); do
    if "$UMBRIEL" outputs --json | jq -e --arg name "$name" --argjson power "$expected" \
      'any(.[]; .name == $name and .enabled and .powered == $power)' > /dev/null \
      && "$UMBRIEL" color --json | jq -e --arg name "$name" --argjson power "$expected" \
        'any(.outputs[]; .name == $name and .enabled == $power)' > /dev/null; then
      return 0
    fi
    sleep 0.1
  done
  echo "expected $name logically enabled and physical power $expected: $("$UMBRIEL" outputs --json)"
  return 1
}

wait_for_output() {
  local expected=$1 actual=
  for _ in $(seq 40); do
    actual=$("$UMBRIEL" windows --json | jq -r 'if length > 0 and (.[0].workspace // "") != "" then .[0].output else "" end')
    [[ $actual == "$expected" ]] && return 0
    sleep 0.1
  done
  echo "expected output '$expected', got '$actual'"
  return 1
}

wait_for_output_slot() {
  local expected=$1 actual=
  for _ in $(seq 40); do
    actual=$("$UMBRIEL" windows --json | jq -r 'if length > 0 and (.[0].workspace // "") != "" then "\(.[0].output):\(.[0].workspace)" else "" end')
    [[ $actual == "$expected" ]] && return 0
    sleep 0.1
  done
  echo "expected output/workspace '$expected', got '$actual'"
  return 1
}

bounce() {
  "$UMBRIEL" output-destroy "$1" > /dev/null
  "$UMBRIEL" output-create "$1" > /dev/null
}

# A DPMS keybind runs on the key press. Its release and the trailing modifier
# change belong to that same input sequence, so neither may wake the outputs.
mark=$(log_mark)
"$POINTER" 2560 720 mod logo tap "$KEY_O" mod none
wait_for_log_since "$mark" "output 'HEADLESS-1': powered off"
wait_for_log_since "$mark" "output 'HEADLESS-2': powered off"
assert_no_log_since "$mark" "output 'HEADLESS-1': applied mode=" \
  "the key or modifier release that triggered DPMS immediately woke HEADLESS-1"
assert_no_log_since "$mark" "output 'HEADLESS-2': applied mode=" \
  "the key or modifier release that triggered DPMS immediately woke HEADLESS-2"

# Restore a known state even if the assertion above failed and both outputs are
# already awake.
"$UMBRIEL" msg dpms-on > /dev/null

# A named action is case-insensitive, changes only the requested monitor, and
# stays in effect during activity on the monitor that remains awake.
mark=$(log_mark)
"$UMBRIEL" msg dpms-off headless-2 > /dev/null
wait_for_log_since "$mark" "output 'HEADLESS-2': powered off"
if tail -n +"$((mark + 1))" "$UMBRIEL_LOG" | grep -q "output 'HEADLESS-1': powered off"; then
  echo "named DPMS action also powered off HEADLESS-1"
  exit 1
fi

mark=$(log_mark)
"$POINTER" 2560 720 move 10 10
assert_no_log_since "$mark" "output 'HEADLESS-2': applied mode=" \
  "input on the remaining awake monitor woke named DPMS output HEADLESS-2"

# Reapply the named off state so the explicit on transition below is observable
# even during the pre-fix sensitivity run, where pointer motion already woke it.
"$UMBRIEL" msg dpms-off headless-2 > /dev/null
mark=$(log_mark)
"$UMBRIEL" msg dpms-on headless-2 > /dev/null
wait_for_log_since "$mark" "output 'HEADLESS-2': applied mode="

# A bare action changes all configured monitors.
mark=$(log_mark)
"$UMBRIEL" msg dpms-off > /dev/null
wait_for_log_since "$mark" "output 'HEADLESS-1': powered off"
wait_for_log_since "$mark" "output 'HEADLESS-2': powered off"

# Pointer motion wakes both without an explicit dpms-on command.
mark=$(log_mark)
"$POINTER" 2560 720 move 20 20
wait_for_log_since "$mark" "output 'HEADLESS-1': applied mode="
wait_for_log_since "$mark" "output 'HEADLESS-2': applied mode="

# Same-connector recreation must start dark, not enable briefly and turn off
# again. Once evacuated, the window stays in the exact refuge workspace through
# every pulse; only a successful wake makes its home eligible again.
foot --title=dpms-bounce sh -c 'sleep 120' > /dev/null 2>&1 &
wait_for_output 'HEADLESS-2'
"$UMBRIEL" msg dpms-off HEADLESS-2 > /dev/null
mark=$(log_mark)
"$UMBRIEL" output-destroy HEADLESS-2 > /dev/null
for _ in $(seq 40); do
  refuge=$("$UMBRIEL" windows --json | jq -r 'if length > 0 and .[0].output != null then "\(.[0].output):\(.[0].workspace)" else "" end')
  [[ $refuge == HEADLESS-1:* ]] && break
  sleep 0.1
done
[[ $refuge == HEADLESS-1:* ]] || { echo "window was not evacuated: $refuge"; exit 1; }
"$UMBRIEL" output-create HEADLESS-2 > /dev/null
for pulse in 1 2 3; do
  wait_for_power HEADLESS-2 false
  wait_for_output_slot "$refuge"
  "$POINTER" 2560 720 move "$((30 + pulse))" 30
  wait_for_power HEADLESS-2 false
  assert_no_log_since "$mark" "output 'HEADLESS-2': applied mode=" \
    "remembered-off reconnect transiently enabled HEADLESS-2"
  assert_no_log_since "$mark" 'restored .* displaced windows' \
    "remembered-off reconnect restored displaced windows"
  [[ $pulse == 3 ]] || bounce HEADLESS-2
done
"$UMBRIEL" msg dpms-on HEADLESS-2 > /dev/null
wait_for_power HEADLESS-2 true
wait_for_output 'HEADLESS-2'
bounce HEADLESS-2
wait_for_power HEADLESS-2 true
wait_for_output 'HEADLESS-2'

# Input during an HPD gap ends the global off request, including the absent
# monitor's memory. It must return lit even though the other monitor is awake.
"$UMBRIEL" msg dpms-off > /dev/null
"$UMBRIEL" output-destroy HEADLESS-2 > /dev/null
"$POINTER" 2560 720 move 40 40
wait_for_power HEADLESS-1 true
"$UMBRIEL" output-create HEADLESS-2 > /dev/null
wait_for_power HEADLESS-2 true
wait_for_output 'HEADLESS-2'

# With every backend object gone, reconnects remain dark and cannot restore
# windows. All-dark input still wakes both and recovers the original home.
"$UMBRIEL" msg dpms-off > /dev/null
"$UMBRIEL" output-destroy HEADLESS-1 > /dev/null
"$UMBRIEL" output-destroy HEADLESS-2 > /dev/null
wait_for_output_slot ''
"$UMBRIEL" output-create HEADLESS-1 > /dev/null
"$UMBRIEL" output-create HEADLESS-2 > /dev/null
wait_for_power HEADLESS-1 false
wait_for_power HEADLESS-2 false
wait_for_output_slot ''
"$POINTER" 2560 720 tap 30
wait_for_power HEADLESS-1 true
wait_for_power HEADLESS-2 true
wait_for_output 'HEADLESS-2'

# Bare dpms-on with no connected outputs clears dormant memory too, so later
# reconnects start lit and restore their windows.
"$UMBRIEL" msg dpms-off > /dev/null
"$UMBRIEL" output-destroy HEADLESS-1 > /dev/null
"$UMBRIEL" output-destroy HEADLESS-2 > /dev/null
"$UMBRIEL" msg dpms-on > /dev/null
"$UMBRIEL" output-create HEADLESS-1 > /dev/null
"$UMBRIEL" output-create HEADLESS-2 > /dev/null
wait_for_power HEADLESS-1 true
wait_for_power HEADLESS-2 true
wait_for_output 'HEADLESS-2'

if ((failures > 0)); then
  exit 1
fi

echo "DPMS ignores triggering releases, preserves named power state, and wakes globally on new input"
