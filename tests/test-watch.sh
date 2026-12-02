#!/bin/sh
# Exercise the watcher of mtk-fe-dump.sh on a router, without any real reset
# or reboot: eth0's counters, the pause counter, the FE reset and the reboot
# are simulated (MTKFD_TEST). The captures themselves are real, so the
# module must be loaded.
# Usage: sh tests/test-watch.sh /path/to/mtk-fe-dump.sh

S=${1:?usage: $0 /path/to/mtk-fe-dump.sh}
T=/tmp/mtkfd-test
H=$T/state/history.log
export MTKFD_TEST=$T MTKFD_RESET_WAIT=6 MTKFD_DEADMAN=40
OK=0; KO=0

[ -d /sys/kernel/debug/mtk_fe_dump ] || { echo "load the module first"; exit 1; }

put() { echo "$2" > "$T/$1"; }
get() { cat "$T/$1" 2>/dev/null; }
add() { local f=$T/eth0/statistics/$1; echo $(($(cat "$f") + $2)) > "$f"; }

setup() {
	rm -rf "$T"
	mkdir -p "$T/eth0/statistics" "$T/state/captures"
	echo 1000 > "$T/eth0/statistics/rx_packets"
	echo 1000 > "$T/eth0/statistics/tx_packets"
	put eth0/carrier 1
	put pauses 0
	put mode normal
}

# Counters move every second according to $T/mode.
simulate() {
	while [ -d "$T" ]; do
		case "$(get mode)" in
		normal)   add rx_packets 10; add tx_packets 10 ;;
		hang)     add tx_packets 10; put pauses $(($(get pauses) + 75)) ;;
		no_pause) add tx_packets 10 ;;
		esac
		if [ -f "$T/fe-reset" ] && [ "$(get reset-heals)" = 1 ]; then
			rm -f "$T/fe-reset"; put mode normal
		fi
		sleep 1
	done
}

start() { sh "$S" watch > "$T/out.txt" 2>&1 & PID=$!; }

stop() {
	local c
	for c in $(pgrep -P "$PID"); do
		pkill -P "$c" 2>/dev/null; kill "$c" 2>/dev/null
	done
	kill "$PID" 2>/dev/null
	sleep 1
}

alive() { kill -0 "$PID" 2>/dev/null; }

wait_for() {
	local t=0
	while [ "$t" -lt "$2" ]; do
		grep -q "$1" "$H" 2>/dev/null && return 0
		sleep 1; t=$((t + 1))
	done
	return 1
}

check() {
	if eval "$2"; then
		echo "  OK  $1"; OK=$((OK + 1))
	else
		echo "  KO  $1"; KO=$((KO + 1))
	fi
}

scenario() { echo; echo "== $1"; : > "$H"; }
config() { echo "auto_reboot=$1" > "$T/state/config"; }
archive() { ls -t "$T"/state/captures/*[0-9].tar.gz 2>/dev/null | head -1; }
in_archive() { tar -xzOf "$(archive)" 2>/dev/null | grep -q "$1"; }

setup
simulate &
SIM=$!

scenario "1. normal traffic (20 s): nothing happens"
config 1; start; sleep 20
check "no hang reported" '! grep -q "RX hang\|capturing" "$H"'
check "still running" alive
stop

scenario "2. capture-only mode: one capture, no reset, no reboot"
config 0; start; sleep 3; put mode hang
check "capture" 'wait_for "saved .*tar.gz" 40'
check "no reset" '[ ! -f "$T/fe-reset" ] && ! grep -q "FE reset" "$H"'
check "no reboot" '! grep -q "simulated reboot" "$H"'
put mode normal
check "rearmed when RX resumes" 'wait_for "RX is back" 45'
check "still running" alive
stop

scenario "3. auto-reboot, RX frozen but no pause frames: not the hang"
config 1; put mode no_pause; start; sleep 20
check "nothing done" '! grep -q "RX hang\|capturing" "$H"'
stop

scenario "4. auto-reboot, RX frozen but eth0 has no carrier: not the hang"
put eth0/carrier 0; put mode hang; start; sleep 20
check "nothing done" '! grep -q "RX hang\|capturing" "$H"'
stop
put eth0/carrier 1

scenario "5. auto-reboot, the FE reset clears the hang"
printf '#!/bin/sh\necho extra > "$1/extra.txt"\n' > "$T/state/capture-extra.sh"; chmod +x "$T/state/capture-extra.sh"
rm -f "$T/state/resets"; put reset-heals 1; put mode normal; export MTKFD_TEST_STACKS=1; start; unset MTKFD_TEST_STACKS; sleep 3; put mode hang
check "hang detected" 'wait_for "RX hang" 30'
check "reset requested" 'wait_for "requesting the driver" 30'
check "cleared without reboot" 'wait_for "cleared by the FE reset" 30'
check "no reboot" '! grep -q "simulated reboot" "$H"'
check "still running" alive
check "capture holds both snapshots" 'in_archive "mtk_fe_dump state" && in_archive "RX path summary"'
check "capture records the outcome" 'in_archive "came back"'
check "NAPI thread stacks captured" 'in_archive "task:napi/mtk_eth" && in_archive "Call trace"'
check "private extras in their own archive" 'tar -xzOf "$(ls "$T"/state/captures/*-private.tar.gz)" | grep -q extra && ! in_archive "^extra$"'
stop
rm -f "$T/state/capture-extra.sh"

scenario "6. auto-reboot, the reset doesn't help: reboot"
rm -f "$T/state/resets"; put reset-heals 0; put mode normal; start; sleep 3; put mode hang
check "RX still frozen" 'wait_for "still frozen" 60'
check "reboot" 'wait_for "TEST: simulated reboot" 30'
check "watcher stopped" 'sleep 2; ! alive'
check "reboot counted" '[ "$(wc -l < "$T/state/reboots")" = 1 ]'
check "last capture recorded" '[ -f "$T/state/last" ]'
stop

scenario "7. after the reboot: message with the capture"
put mode normal; start
check "boot message" 'wait_for "rebooted after an RX hang" 15'
check "last cleared" '[ ! -f "$T/state/last" ]'
stop

scenario "8. new hang less than 10 min after a reset: reboot without retrying"
start; sleep 3; put mode hang
check "reset skipped" 'wait_for "not trying again" 40'
check "reboot" 'wait_for "TEST: simulated reboot" 30'
stop

scenario "9. three reboots in 24 h: capture, no reboot"
n=$(date +%s); printf '%s\n%s\n%s\n' "$n" "$n" "$n" > "$T/state/reboots"; rm -f "$T/state/resets"
put mode normal; start; sleep 3; put mode hang
check "no reboot (loop guard)" 'wait_for "NOT rebooting" 60'
put mode normal
check "RX back detected" 'wait_for "back without a reboot" 45'
check "still running" alive
check "no simulated reboot" '! grep -q "simulated reboot" "$H"'
stop

scenario "10. the capture hangs: the deadman reboots"
rm -f "$T/state/reboots" "$T/state/resets"
put mode normal; export MTKFD_TEST_BLOCK=1; start; unset MTKFD_TEST_BLOCK; sleep 3; put mode hang
check "deadman fired" 'wait_for "forced reboot" 70'
check "reboot" 'wait_for "TEST: simulated reboot" 10'
check "watcher stopped" 'sleep 2; ! alive'
stop
# The blocked capture outlives the watcher the deadman stopped: end it
# before its sleep, or it would carry on once the sleep is gone.
for p in $(pgrep -f "^sh $S watch$"); do kill "$p" 2>/dev/null; done
for p in $(pgrep -f "^sleep 3600$"); do kill "$p" 2>/dev/null; done

scenario "11. auto-reboot without a pause counter: capture only"
put pauses -1; put mode normal; start
check "falls back to capture only" 'wait_for "capture only" 15'
stop

kill "$SIM" 2>/dev/null
rm -rf "$T"
echo
echo "RESULT: $OK OK, $KO KO"
[ "$KO" = 0 ]
