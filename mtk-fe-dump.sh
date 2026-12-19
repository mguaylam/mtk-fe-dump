#!/bin/sh
# mtk-fe-dump.sh: install mtk_fe_dump and capture the frame engine state
# during the MT7981/MT7986 silent RX hang (openwrt/openwrt#26976).
# https://github.com/mguaylam/mtk-fe-dump
#
#   mtk-fe-dump.sh install [--auto-reboot]
#                                   download the module for this OpenWrt release,
#                                   load it at every boot, start the watcher
#   mtk-fe-dump.sh capture          capture the state now (during a hang, before rebooting)
#   mtk-fe-dump.sh capture --reset  same, then try the driver's FE reset and
#                                   record whether wired RX comes back
#   mtk-fe-dump.sh status
#   mtk-fe-dump.sh uninstall
#
# The watcher captures when the frame engine's RX interrupt has not fired
# for 30 s while its TX interrupt keeps firing. With --auto-reboot, it then
# tries the driver's FE reset and reboots if RX doesn't come back; this also
# needs the switch CPU port's pause counter (ethtool) to be rising.
#
# An executable $DIR/capture-extra.sh, if present, is run with a directory
# as argument at each capture; whatever it writes there goes to a separate
# mtk-fe-<date>-private.tar.gz, meant for you, not for posting.

REPO=mguaylam/mtk-fe-dump
TAG=@TAG@                       # set by the release workflow
DIR=/root/mtk-fe-dump
KO=$DIR/mtk_fe_dump.ko
SELF=$DIR/mtk-fe-dump.sh
CONF=$DIR/config
CAPTURES=$DIR/captures
KEEP=5                          # captures kept
DBG=/sys/kernel/debug/mtk_fe_dump
FE_RESET=$DBG/reset
STALL=$DBG/stall
INIT=/etc/init.d/mtk-fe-dump
NET=/sys/class/net/eth0
ISSUE=https://github.com/openwrt/openwrt/issues/26976

INTERVAL=5                      # seconds between two watcher samples
THRESHOLD=6                     # frozen samples before acting (30 s)
RESET_WAIT=30                   # seconds for RX to come back after a reset
RESET_GAP=600                   # no second reset attempt within 10 min
MAX_REBOOTS=3                   # per 24 h; beyond that, capture only
DEADMAN=180                     # forced reboot if the sequence hangs that long

# Test mode (tests/test-watch.sh): fake counters, simulated reset and reboot.
if [ -n "$MTKFD_TEST" ]; then
	NET=$MTKFD_TEST/eth0
	DIR=$MTKFD_TEST/state
	CONF=$DIR/config
	CAPTURES=$DIR/captures
	FE_RESET=$MTKFD_TEST/fe-reset
	INTERVAL=1
	RESET_WAIT=${MTKFD_RESET_WAIT:-6}
	DEADMAN=${MTKFD_DEADMAN:-40}
fi
# Fire drill (MTKFD_DRILL=1 mtk-fe-dump.sh watch): RX is reported frozen and
# the pause counter rising, so the real handling runs: capture, FE reset,
# reboot. Only to check that recovery works on your router.

say() { echo "mtk-fe-dump: $*"; }
log() { logger -t mtk-fe-dump "$*"; say "$*"; [ -d "$DIR" ] && echo "$(date '+%F %T') $*" >> "$DIR/history.log"; }
die() { logger -t mtk-fe-dump "$*"; say "$*" >&2; exit 1; }

fetch() {
	if command -v curl >/dev/null 2>&1; then
		curl -fsSL -o "$2" "$1"
	else
		wget -q -O "$2" "$1"
	fi
}

check_device() {
	. /etc/openwrt_release
	[ "$DISTRIB_TARGET" = mediatek/filogic ] ||
		die "this is for mediatek/filogic (MT7981/MT7986), not $DISTRIB_TARGET"
	grep -qs -e mediatek,mt7986-eth -e mediatek,mt7981-eth \
		/sys/bus/platform/devices/15100000.ethernet/of_node/compatible ||
		die "no MT7981/MT7986 frame engine found"
}

load() {
	[ -d "$DBG" ] && return 0
	[ -f "$KO" ] || die "$KO is missing, run: $0 install"
	grep -qs " /sys/kernel/debug " /proc/mounts || mount -t debugfs debugfs /sys/kernel/debug
	insmod "$KO" 2>/dev/null ||
		die "the module doesn't load on this kernel ($(uname -r)); after a firmware upgrade, run: $SELF install"
}

auto_reboot() { grep -qs '^auto_reboot=1$' "$CONF"; }

do_install() {
	local ver base tmp auto=0
	[ "$1" = --auto-reboot ] && auto=1
	check_device
	ver=$DISTRIB_RELEASE
	[ "$TAG" != "@TAG@" ] || die "use the script attached to a release: https://github.com/$REPO/releases"
	base=https://github.com/$REPO/releases/download/$TAG
	tmp=$(mktemp -d)
	fetch "$base/SHA256SUMS" "$tmp/SHA256SUMS" || die "download failed: $base/SHA256SUMS"
	grep -q " mtk_fe_dump-$ver.ko\$" "$tmp/SHA256SUMS" ||
		die "no module for OpenWrt $ver in $TAG (supported: $(sed -n 's/.* mtk_fe_dump-\(.*\)\.ko$/\1/p' "$tmp/SHA256SUMS" | tr '\n' ' '))"
	fetch "$base/mtk_fe_dump-$ver.ko" "$tmp/mtk_fe_dump-$ver.ko" || die "download failed: mtk_fe_dump-$ver.ko"
	(cd "$tmp" && grep " mtk_fe_dump-$ver.ko\$" SHA256SUMS | sha256sum -c -s) || die "checksum mismatch"

	mkdir -p "$DIR" "$CAPTURES"
	[ -x "$INIT" ] && "$INIT" stop
	if [ -d "$DBG" ]; then
		rmmod mtk_fe_dump || die "cannot unload the module currently loaded"
	fi
	mv "$tmp/mtk_fe_dump-$ver.ko" "$KO"
	[ "$(readlink -f "$0")" = "$SELF" ] || cp "$0" "$SELF"
	chmod 755 "$SELF"
	rm -rf "$tmp"
	echo "auto_reboot=$auto" > "$CONF"
	load

	cat > "$INIT" <<EOF
#!/bin/sh /etc/rc.common
# mtk_fe_dump: load the module and watch for the RX hang.
START=99
USE_PROCD=1
start_service() {
	$SELF load || return 0
	procd_open_instance
	procd_set_param command $SELF watch
	procd_set_param respawn 3600 5 0
	procd_close_instance
}
EOF
	chmod 755 "$INIT"
	grep -qxF "$DIR/" /etc/sysupgrade.conf 2>/dev/null || echo "$DIR/" >> /etc/sysupgrade.conf
	grep -qxF "$INIT" /etc/sysupgrade.conf || echo "$INIT" >> /etc/sysupgrade.conf
	"$INIT" enable
	"$INIT" start
	sleep 2
	say "installed $TAG for OpenWrt $ver"
	if [ "$auto" = 1 ] && [ "$(pauses)" = -1 ]; then
		say "WARNING: --auto-reboot needs ethtool (apk add ethtool, or opkg install ethtool); until then the watcher only captures"
	fi
	do_status
}

do_uninstall() {
	[ -x "$INIT" ] && { "$INIT" stop; "$INIT" disable; }
	rm -f "$INIT"
	[ -d "$DBG" ] && rmmod mtk_fe_dump
	sed -i "\\#^$DIR/\$#d; \\#^$INIT\$#d" /etc/sysupgrade.conf
	rm -f "$KO" "$SELF" "$CONF"
	if [ -n "$(ls -A "$CAPTURES" 2>/dev/null)" ]; then
		say "uninstalled; captures kept in $CAPTURES"
	else
		rm -rf "$DIR"
		say "uninstalled"
	fi
}

do_status() {
	. /etc/openwrt_release
	say "OpenWrt $DISTRIB_RELEASE, kernel $(uname -r), script $TAG"
	if [ -d "$DBG" ]; then
		say "module loaded"
		grep -E '^(function check|layout check failed|eth0 )' "$DBG/state" | sed 's/^/  /'
	else
		say "module not loaded"
	fi
	if pgrep -f "$SELF watch" >/dev/null 2>&1; then say "watcher running"; else say "watcher not running"; fi
	if grep -qs '^armed=1' "$STALL"; then
		say "early PPE snapshot armed ($(sed -n 's/.* count=/stalls seen: /p' "$STALL"))"
	else
		say "early PPE snapshot not armed"
	fi
	if auto_reboot; then
		say "auto-reboot on (pause counter: $([ "$(pauses)" = -1 ] && echo 'missing, install ethtool' || echo ok))"
	else
		say "auto-reboot off (capture only)"
	fi
	say "$(ls "$CAPTURES"/*.tar.gz 2>/dev/null | wc -l) capture(s) in $CAPTURES"
}

# RX and TX interrupt counts of the frame engine, summed over the CPUs. The
# driver requests TX before RX, so RX has the higher number. They count
# what the CPU really gets, unlike eth0's hardware counters.
fe_irqs() {
	awk 'NR == 1 {n = NF; next}
	     /15100000\.ethernet/ {s = 0; for (i = 2; i <= n + 1; i++) s += $i
	                            k++; irq[k] = $1 + 0; v[k] = s}
	     END {if (k == 2) print (irq[1] > irq[2] ? v[1] " " v[2] : v[2] " " v[1])}' /proc/interrupts
}

rx() {
	[ -n "$MTKFD_TEST" ] && { cat "$NET/statistics/rx_packets"; return; }
	[ -n "$MTKFD_DRILL" ] && { echo 0; return; }
	fe_irqs | cut -d' ' -f1
}

tx() {
	[ -n "$MTKFD_TEST" ] && { cat "$NET/statistics/tx_packets"; return; }
	fe_irqs | cut -d' ' -f2
}

# Pause frames the switch CPU port (p05/p06 on MT7531) received from the
# SoC: 0 in normal operation, rising during the hang. -1 if unavailable.
pauses() {
	if [ -n "$MTKFD_TEST" ]; then
		cat "$MTKFD_TEST/pauses"
		return
	fi
	[ -n "$MTKFD_DRILL" ] && { date +%s; return; }
	command -v ethtool >/dev/null 2>&1 || { echo -1; return; }
	ethtool -S eth0 2>/dev/null |
		awk '/p0[56]_RxPause:/ {s += $2; f = 1} END {print f ? s : -1}'
}

# The module samples RX ten times a second and, as soon as it stops, keeps a
# copy of the PPE entry of the frame it stopped on. That copy is gone from the
# hardware long before this script notices the hang.
arm_stall() {
	[ -z "$MTKFD_TEST" ] && [ -w "$STALL" ] && echo 1 > "$STALL"
}

stalled() {
	[ -z "$MTKFD_TEST" ] && grep -qs '^armed=1 stalled=1 ' "$STALL"
}

snap() {
	[ -r "$STALL" ] && cat "$STALL" > "$1/stall-$2.txt"
	cat "$DBG/state" > "$1/state-$2.txt"
	cat "$DBG/regs" > "$1/regs-$2.txt"
	cat /proc/interrupts > "$1/interrupts-$2.txt"
	cat /proc/softirqs > "$1/softirqs-$2.txt"
	cat /proc/net/softnet_stat > "$1/softnet_stat-$2.txt"
	cat /proc/net/dev > "$1/net-dev-$2.txt"
	if command -v ethtool >/dev/null 2>&1; then
		for i in eth0 eth1 $(switch_ports); do echo "## $i"; ethtool -S "$i"; done > "$1/ethtool-$2.txt" 2>&1
	fi
}

# The switch ports behind eth0 (DSA user ports).
switch_ports() {
	local i idx
	idx=$(cat /sys/class/net/eth0/ifindex 2>/dev/null) || return
	for i in /sys/class/net/*; do
		[ "$(cat "$i/iflink" 2>/dev/null)" = "$idx" ] && [ "${i##*/}" != eth0 ] &&
			[ ! -d "$i/bridge" ] && echo "${i##*/}"
	done
}

# Number of lines of $1 (timestamps) less than $2 seconds old.
recent() {
	local limit n=0 t
	limit=$(($(date +%s) - $2))
	[ -f "$DIR/$1" ] || { echo 0; return; }
	while read -r t; do
		[ "$t" -ge "$limit" ] 2>/dev/null && n=$((n + 1))
	done < "$DIR/$1"
	echo "$n"
}

# Kernel stacks of the frame engine's NAPI threads, from a SysRq task dump:
# where they sleep tells a lost wakeup from an idle thread. Raw addresses
# (no kallsyms on release images): see tools/symbolize.sh.
# The dump runs to thousands of lines, and console output is synchronous: at a
# serial console's speed it holds a CPU for seconds, long enough for the Wi-Fi
# firmware to miss a deadline and mt7915 to reset the whole chip. So the dump
# (KERN_INFO) goes to the log only, while warnings still reach the console. The
# sleep lets the console pass over the dump before its level comes back.
# Read with cat: ash's read takes a byte at a time, and a sysctl file read past
# its first byte returns nothing.
stacks() {
	local con
	if [ -n "$MTKFD_TEST" ] && [ -z "$MTKFD_TEST_STACKS" ]; then
		return
	fi
	if [ ! -w /proc/sysrq-trigger ]; then
		echo "no /proc/sysrq-trigger" > "$1/stacks.txt"
		return
	fi
	con=$(cat /proc/sys/kernel/printk)
	con=${con%%[!0-9]*}
	[ "$con" -gt 5 ] && echo 5 > /proc/sys/kernel/printk
	echo t > /proc/sysrq-trigger
	sleep 1
	[ "$con" -gt 5 ] && echo "$con" > /proc/sys/kernel/printk
	dmesg | awk '/sysrq: Show State/ {buf = ""}
		/ task:/ {p = /task:napi\/mtk_eth/}
		p {buf = buf $0 "\n"}
		END {printf "%s", buf}' > "$1/stacks.txt"
}

# Ask the driver for an FE reset; 0 if RX came back.
try_reset() {
	local d=$1 rx0 t=0 back=
	rx0=$(rx)
	date +%s >> "$DIR/resets"
	log "requesting the driver's FE reset"
	if ! echo 1 > "$FE_RESET" 2>/dev/null; then
		echo "reset refused (see dmesg)" > "$d/reset.txt"
		log "reset refused (see dmesg)"
		return 1
	fi
	while [ "$t" -lt "$RESET_WAIT" ]; do
		sleep 2; t=$((t + 2))
		[ "$(rx)" != "$rx0" ] && { back=1; break; }
	done
	if [ -n "$back" ]; then
		echo "RX came back $t s after the reset" > "$d/reset.txt"
	else
		echo "RX still frozen $RESET_WAIT s after the reset" > "$d/reset.txt"
	fi
	log "$(cat "$d/reset.txt")"
	snap "$d" after-reset
	[ -n "$back" ]
}

# Hint from the two snapshots; see "Reading the result" in the README.
verdict() {
	local s1=$1/state-1.txt s2=$1/state-2.txt d1 d2
	d1=$(sed -n 's/.* hw crx=[0-9]* drx=\([0-9]*\).*/\1/p' "$s1" | head -1)
	d2=$(sed -n 's/.* hw crx=[0-9]* drx=\([0-9]*\).*/\1/p' "$s2" | head -1)
	if ! grep -q "^rx_napi" "$s2"; then
		echo "no driver state (layout check failed)"
	elif [ "$d1" != "$d2" ]; then
		echo "the RX DMA index moved between the two snapshots: RX is not hung"
	elif grep -q "^rx_napi:.* SCHED " "$s2" && grep -q "mask=0)" "$1/regs-2.txt"; then
		echo "NAPI is scheduled and the RX interrupt is masked: the driver stopped servicing RX"
	elif grep -q "done=0/" "$s2" && grep -q "mask=1)" "$1/regs-2.txt"; then
		echo "the ring is empty and the RX interrupt is enabled: the RX DMA stopped in hardware"
	else
		echo "unclear, see the files"
	fi
}

# Capture into $CAPTURES/mtk-fe-<date>.tar.gz. $1=1 also tries the FE
# reset; the return code is then 0 if RX came back. Prints the archive.
capture() {
	local reset=$1 ts d rc=1
	ts=$(date +%Y%m%d-%H%M%S)
	d=$CAPTURES/$ts
	mkdir -p "$d"
	[ -n "$MTKFD_TEST_BLOCK" ] && sleep 3600   # test of the deadman
	{ cat /etc/openwrt_release; uname -a; uptime; } > "$d/system.txt"
	snap "$d" 1
	sleep 5
	snap "$d" 2
	# Only the wired network lines: no MAC or IP addresses from elsewhere.
	dmesg | grep -iE 'mtk|eth[0-9]|15100000|mt753|dsa|lan[0-9]|wan|link is|timed out|reset' |
		grep -viE '([0-9a-f]{2}:){5}[0-9a-f]{2}' > "$d/dmesg.txt"
	if [ -x "$DIR/capture-extra.sh" ]; then
		mkdir -p "$d-private"
		"$DIR/capture-extra.sh" "$d-private" > "$d-private/capture-extra.log" 2>&1
		tar -C "$CAPTURES" -czf "$CAPTURES/mtk-fe-$ts-private.tar.gz" "$ts-private" && rm -rf "$d-private"
	fi
	# After the full dmesg was saved: the task dump floods the kernel log.
	stacks "$d"
	if [ "$reset" = 1 ] && try_reset "$d" >&2; then rc=0; fi
	verdict "$d" > "$d/hint.txt"
	tar -C "$CAPTURES" -czf "$CAPTURES/mtk-fe-$ts.tar.gz" "$ts" && rm -rf "$d"
	ls -1 "$CAPTURES"/mtk-fe-*[0-9].tar.gz 2>/dev/null | sort -r | tail -n +$((KEEP + 1)) | xargs -r rm -f
	ls -1 "$CAPTURES"/mtk-fe-*-private.tar.gz 2>/dev/null | sort -r | tail -n +$((KEEP + 1)) | xargs -r rm -f
	echo "$CAPTURES/mtk-fe-$ts.tar.gz"
	return $rc
}

do_capture() {
	local f
	load
	mkdir -p "$CAPTURES"
	f=$(capture "$([ "$1" = --reset ] && echo 1)")
	say "hint: $(tar -xzOf "$f" "$(basename "$f" .tar.gz | sed 's/^mtk-fe-//')/hint.txt")"
	say "saved $f"
	[ -f "${f%.tar.gz}-private.tar.gz" ] && say "and ${f%.tar.gz}-private.tar.gz (yours, not for posting)"
	say "please attach $(basename "$f") to $ISSUE"
}

reboot_now() {
	sync
	if [ -n "$MTKFD_TEST" ]; then
		log "TEST: simulated reboot"
		kill -TERM $$ 2>/dev/null
		exit 0
	fi
	reboot
	sleep 90
	reboot -f
}

# Reboot anyway if what follows (capture, reset) hangs.
arm_deadman() {
	(
		sleep "$DEADMAN"
		date +%s >> "$DIR/reboots"
		log "the hang handling has been stuck for $DEADMAN s: forced reboot"
		reboot_now
	) &
	DEADMAN_PID=$!
}

disarm_deadman() {
	[ -n "$DEADMAN_PID" ] && kill "$DEADMAN_PID" 2>/dev/null
	DEADMAN_PID=
}

handle_hang() {
	local auto=$1 f rx_frozen may_reboot=
	if [ "$auto" != 1 ]; then
		log "no RX interrupt for $((THRESHOLD * INTERVAL)) s while TX keeps going: capturing"
		f=$(capture 0)
		log "saved $f"
		return
	fi
	[ "$(recent reboots 86400)" -lt "$MAX_REBOOTS" ] && may_reboot=1
	log "RX hang: no RX interrupt for $((THRESHOLD * INTERVAL)) s while TX keeps going and the switch gets pause frames; capturing"
	[ -n "$may_reboot" ] && arm_deadman
	if [ "$(recent resets "$RESET_GAP")" -gt 0 ]; then
		log "reset already tried less than $RESET_GAP s ago: not trying again"
		f=$(capture 0)
	elif f=$(capture 1); then
		disarm_deadman
		log "RX hang cleared by the FE reset, no reboot; capture: $f"
		return
	fi
	if [ -z "$may_reboot" ]; then
		log "already $MAX_REBOOTS reboots in 24 h: NOT rebooting; capture: $f"
		rx_frozen=$(rx)
		while [ "$(rx)" = "$rx_frozen" ]; do sleep 30; done
		log "RX is back without a reboot"
		return
	fi
	disarm_deadman
	date +%s >> "$DIR/reboots"
	echo "$f" > "$DIR/last"
	log "rebooting; capture: $f"
	reboot_now
}

do_watch() {
	local auto=0 n=0 rx0 tx0 pa0 r t p
	mkdir -p "$CAPTURES"
	if [ -f "$DIR/last" ]; then
		log "rebooted after an RX hang; capture: $(cat "$DIR/last")"
		rm -f "$DIR/last"
	fi
	if auto_reboot; then
		if [ "$(pauses)" = -1 ]; then
			log "auto-reboot needs ethtool and the switch CPU port's pause counter: capture only"
		else
			auto=1
		fi
	fi
	if [ -z "$MTKFD_TEST$MTKFD_DRILL" ] && [ -z "$(fe_irqs)" ]; then
		log "cannot find the frame engine's RX and TX interrupts: watcher stopped"
		exit 1
	fi
	arm_stall
	log "watching the frame engine ($([ "$auto" = 1 ] && echo 'auto-reboot' || echo 'capture only'))$([ -n "$MTKFD_DRILL" ] && echo ', FIRE DRILL')"
	rx0=$(rx); tx0=$(tx); pa0=$(pauses)
	while sleep "$INTERVAL"; do
		r=$(rx); t=$(tx); p=$(pauses)
		if [ "$r" != "$rx0" ] || [ "$(cat "$NET/carrier" 2>/dev/null)" != 1 ]; then
			n=0; rx0=$r; tx0=$t; pa0=$p
			continue
		fi
		n=$((n + 1))
		[ "$n" -lt "$THRESHOLD" ] && continue
		# Not the hang if nothing is sent either (an idle link), unless the
		# module saw RX stop, or, for a reboot, if the switch isn't being
		# paused.
		if { [ "$t" -le "$tx0" ] && ! stalled; } || { [ "$auto" = 1 ] && [ "$p" -le "$pa0" ]; }; then
			n=0; rx0=$r; tx0=$t; pa0=$p
			continue
		fi
		handle_hang "$auto"
		if [ "$auto" != 1 ]; then
			# One capture per hang: rearm once RX moves again.
			while [ "$(rx)" = "$r" ]; do sleep 30; done
			log "RX is back"
		fi
		n=0; rx0=$(rx); tx0=$(tx); pa0=$(pauses)
	done
}

case "$1" in
	install)   do_install "$2" ;;
	uninstall) do_uninstall ;;
	status)    do_status ;;
	capture)   do_capture "$2" ;;
	load)      load ;;
	watch)     [ -n "$MTKFD_TEST" ] || load; do_watch ;;
	*)         sed -n '2,18s/^# \{0,1\}//p' "$0"; exit 1 ;;
esac
