#!/bin/sh
# End-to-end tests of bleconsole without Bluetooth: its client and its server, joined by
# tests/mock-bluez.py, which plays bluetoothd and the radio. Needs dbus-daemon and python3 with
# dbus-next; run from anywhere, after "make". What it can't show: anything about a real link.
set -u
cd "$(dirname "$0")/.."
BLE=$PWD/bleconsole
T=$(mktemp -d)
export HOME=$T/home BLECONSOLE_ATT_SOCKET=$T/att
mkdir -p "$HOME" "$T/bt/00:11:22:33:44:55/AA:BB:CC:00:00:01"
fails=0
pids=

cleanup() { kill $pids 2>/dev/null; wait 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT

cat > "$T/bus.conf" <<CONF
<busconfig><type>system</type><listen>unix:path=$T/bus</listen>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/><allow user="*"/></policy>
</busconfig>
CONF
dbus-daemon --config-file="$T/bus.conf" --nofork 2>"$T/bus.log" &
pids="$pids $!"
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=$T/bus
i=0; while [ ! -S "$T/bus" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done

check() {	# NAME FILE PATTERN: the pattern has to be in the file
	if grep -q -e "$3" "$2"; then echo "ok    $1"; else echo "FAIL  $1 (no \"$3\")"; tail -n 12 "$2" | sed 's/^/        /'; fails=$((fails + 1)); fi
}
absent() {
	if grep -q -e "$3" "$2"; then echo "FAIL  $1 (\"$3\")"; tail -n 12 "$2" | sed 's/^/        /'; fails=$((fails + 1)); else echo "ok    $1"; fi
}
mock() {	# [--dongle KIND]
	python3 tests/mock-bluez.py "$T/att" "$@" >"$T/mock.log" 2>&1 &
	mockpid=$!
	pids="$pids $mockpid"
	i=0; while ! grep -q ready "$T/mock.log" && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
}
stop() { kill "$1" 2>/dev/null; wait "$1" 2>/dev/null; }

# ---- the server, and the client against it ----
mock
"$BLE" serve --storage "$T/bt" -- /bin/sh >"$T/serve.log" 2>&1 &
serve=$!
pids="$pids $serve"
sleep 1
check "serve: service registered" "$T/mock.log" "app registered: service 6e400001-b5a3-f393-e0a9-e50e24dcca9e, rx \['write', 'write-without-response', 'encrypt-write'\], tx \['notify', 'encrypt-notify'\] acquired=True"
check "serve: advertising" "$T/mock.log" "advertising peripheral \['6e400001-b5a3-f393-e0a9-e50e24dcca9e'\] \['local-name'\]"

(sleep 1) | "$BLE" AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "an unpaired device is refused" "$T/serve.log" "refused: not paired"
check "... and the client says so" "$T/out" "refused by the device"

printf '[LongTermKey]\nKey=00\n' > "$T/bt/00:11:22:33:44:55/AA:BB:CC:00:00:01/info"
(sleep 1; echo 'echo "sum-$((40 + 2))"'; sleep 1; echo 'seq 1 400 | tr "\n" " "; echo end-of-seq'; sleep 2; echo exit; sleep 2) |
	"$BLE" AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "session: connected" "$T/out" "connected to AA:BB:CC:00:00:01 (nus, 182 bytes a packet)"
check "session: a command's output" "$T/out" "sum-42"
check "session: 1.5 kB of output in order" "$T/out" " 398 399 400 end-of-seq"
check "session: closed by the server at logout" "$T/out" "connection closed"
absent "session: no packet over the MTU" "$T/mock.log" "ERROR"
check "serve: advertising withdrawn for the session" "$T/mock.log" "advertising off"
check "serve: link dropped after logout" "$T/mock.log" "Disconnect"
check "serve: session logged" "$T/serve.log" "AA:BB:CC:00:00:01: session over"
sleep 0.5

"$BLE" ping AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "ping: pong" "$T/out" "pong in .* ms: host .*, 0 sessions open"
sleep 0.5

"$BLE" scan -t 1 >"$T/out" 2>&1
check "scan: finds the server" "$T/out" "nanopi  *AA:BB:CC:00:00:01  public *-52  nus"

(sleep 1; echo exit; sleep 1) | "$BLE" nano >"$T/out" 2>&1
check "by name: found and saved" "$T/out" "saved as \"nanopi\""
check "by name: in the hosts file" "$HOME/.bleconsole/hosts" "^nanopi  *AA:BB:CC:00:00:01 public nus"
sleep 0.5

# input from a device that doesn't have the session is refused
(sleep 1; echo 'echo "in-$((1 + 1))"'; sleep 1) | "$BLE" nanopi >"$T/out" 2>&1 &
c=$!
sleep 0.3
stop "$mockpid"; stop "$serve"; wait $c 2>/dev/null
MOCK_WRITER=/org/bluez/hci0/dev_AA_BB_CC_00_00_02 mock
"$BLE" serve --storage "$T/bt" -- /bin/sh >"$T/serve.log" 2>&1 &
serve=$!
pids="$pids $serve"
sleep 1
(sleep 1; echo 'echo "in-$((1 + 1))"'; sleep 1) | "$BLE" nanopi >"$T/out" 2>&1
check "another device's writes are refused" "$T/mock.log" "WriteValue refused: org.bluez.Error.NotPermitted"
absent "... and don't reach the session" "$T/out" "in-2"
stop "$serve"; stop "$mockpid"

# ---- serial adapters ----
mock --dongle hm10
(sleep 0.5; echo 'show version'; sleep 0.5) | "$BLE" AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "HM-10: found by its service" "$T/out" "(hm10, 182 bytes a packet)"
check "HM-10: data both ways" "$T/out" "SHOW VERSION"
stop "$mockpid"

mock --dongle airconsole
(sleep 0.5; printf 'enable\377x\r'; sleep 0.5) | "$BLE" -b 9600 AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "Airconsole: found, 20 bytes a write" "$T/out" "(airconsole, 20 bytes a packet)"
check "Airconsole: data both ways, 0xff intact" "$T/out" "$(printf 'ENABLE\377X')"
check "Airconsole: Telnet options offered" "$T/mock.log" "telnet: fffb2c"
check "Airconsole: 9600 baud asked for" "$T/mock.log" "telnet: fffa2c0100002580fff0"
stop "$mockpid"

mock --dongle odd
(sleep 0.5; echo 'hello'; sleep 0.5) | "$BLE" AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "unknown adapter: its service is tried" "$T/out" "trying its service 12345678-1234-5678-1234-56789abcdef0"
check "unknown adapter: writes with a response, indications" "$T/out" "HELLO"
(sleep 0.5; echo 'hello'; sleep 0.5) | "$BLE" --service 12345678-1234-5678-1234-56789abcdef0 \
	--write 12345678-1234-5678-1234-56789abcdef1 --notify 12345678-1234-5678-1234-56789abcdef2 AA:BB:CC:00:00:01 >"$T/out" 2>&1
check "--service --write --notify" "$T/out" "HELLO"
stop "$mockpid"

[ $fails = 0 ] && echo "all passed" || echo "$fails failed"
exit $fails
