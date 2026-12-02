#!/bin/sh
# mtk-fe-dump.sh: install mtk_fe_dump and capture the frame engine state
# during the MT7981/MT7986 silent RX hang (openwrt/openwrt#26976).
# https://github.com/mguaylam/mtk-fe-dump
#
#   mtk-fe-dump.sh install          download the module for this OpenWrt release,
#                                   load it at every boot, start the watcher
#   mtk-fe-dump.sh capture          capture the state now (during a hang, before rebooting)
#   mtk-fe-dump.sh capture --reset  same, then try the driver's FE reset and
#                                   record whether wired RX comes back
#   mtk-fe-dump.sh status
#   mtk-fe-dump.sh uninstall
#
# The watcher only captures: when eth0 has received nothing for 30 s while
# still sending, it saves one capture, then waits for RX to come back. It
# never resets or reboots anything.

REPO=mguaylam/mtk-fe-dump
TAG=@TAG@                       # set by the release workflow
DIR=/root/mtk-fe-dump
KO=$DIR/mtk_fe_dump.ko
SELF=$DIR/mtk-fe-dump.sh
CAPTURES=$DIR/captures
KEEP=5                          # captures kept
DBG=/sys/kernel/debug/mtk_fe_dump
INIT=/etc/init.d/mtk-fe-dump
NET=/sys/class/net/eth0
ISSUE=https://github.com/openwrt/openwrt/issues/26976

say() { echo "mtk-fe-dump: $*"; }
log() { logger -t mtk-fe-dump "$*"; say "$*"; }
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

do_install() {
	local ver base tmp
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
	if [ -d "$DBG" ]; then
		rmmod mtk_fe_dump || die "cannot unload the module currently loaded"
	fi
	mv "$tmp/mtk_fe_dump-$ver.ko" "$KO"
	[ "$(readlink -f "$0")" = "$SELF" ] || cp "$0" "$SELF"
	chmod 755 "$SELF"
	rm -rf "$tmp"
	load

	cat > "$INIT" <<EOF
#!/bin/sh /etc/rc.common
# mtk_fe_dump: load the module and watch for the RX hang (capture only).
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
	"$INIT" restart
	say "installed $TAG for OpenWrt $ver"
	do_status
}

do_uninstall() {
	[ -x "$INIT" ] && { "$INIT" stop; "$INIT" disable; }
	rm -f "$INIT"
	[ -d "$DBG" ] && rmmod mtk_fe_dump
	sed -i "\\#^$DIR/\$#d; \\#^$INIT\$#d" /etc/sysupgrade.conf
	rm -f "$KO" "$SELF"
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
	say "$(ls "$CAPTURES"/*.tar.gz 2>/dev/null | wc -l) capture(s) in $CAPTURES"
}

rx() { cat "$NET/statistics/rx_packets" 2>/dev/null; }
tx() { cat "$NET/statistics/tx_packets" 2>/dev/null; }

snap() {
	cat "$DBG/state" > "$1/state-$2.txt"
	cat "$DBG/regs" > "$1/regs-$2.txt"
	cat /proc/interrupts > "$1/interrupts-$2.txt"
	cat /proc/net/dev > "$1/net-dev-$2.txt"
	if command -v ethtool >/dev/null 2>&1; then
		for i in eth0 eth1; do echo "## $i"; ethtool -S "$i"; done > "$1/ethtool-$2.txt" 2>&1
	fi
}

try_reset() {
	local d=$1 rx0 t=0 back=
	rx0=$(rx)
	log "requesting the driver's FE reset"
	if ! echo 1 > "$DBG/reset" 2>/dev/null; then
		echo "reset refused (see dmesg)" > "$d/reset.txt"
		return
	fi
	while [ "$t" -lt 30 ]; do
		sleep 2; t=$((t + 2))
		[ "$(rx)" != "$rx0" ] && { back=1; break; }
	done
	if [ -n "$back" ]; then
		echo "eth0 RX came back $t s after the reset" > "$d/reset.txt"
	else
		echo "eth0 RX still frozen 30 s after the reset" > "$d/reset.txt"
	fi
	log "$(cat "$d/reset.txt")"
	snap "$d" after-reset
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

do_capture() {
	local reset=$1 ts d
	load
	ts=$(date +%Y%m%d-%H%M%S)
	d=$CAPTURES/$ts
	mkdir -p "$d"
	{ cat /etc/openwrt_release; uname -a; uptime; } > "$d/system.txt"
	snap "$d" 1
	sleep 5
	snap "$d" 2
	# Only the wired network lines: no MAC or IP addresses from elsewhere.
	dmesg | grep -iE 'mtk|eth[0-9]|15100000|mt753|dsa|lan[0-9]|wan|link is|timed out|reset' |
		grep -viE '([0-9a-f]{2}:){5}[0-9a-f]{2}' > "$d/dmesg.txt"
	[ "$reset" = 1 ] && try_reset "$d"
	verdict "$d" > "$d/hint.txt"
	tar -C "$CAPTURES" -czf "$CAPTURES/mtk-fe-$ts.tar.gz" "$ts" && rm -rf "$d"
	ls -1 "$CAPTURES"/mtk-fe-*.tar.gz 2>/dev/null | sort -r | tail -n +$((KEEP + 1)) | xargs -r rm -f
	say "hint: $(tar -xzOf "$CAPTURES/mtk-fe-$ts.tar.gz" "$ts/hint.txt")"
	say "saved $CAPTURES/mtk-fe-$ts.tar.gz"
	say "please attach it to $ISSUE"
}

do_watch() {
	local n=0 rx0 tx0 r t
	rx0=$(rx); tx0=$(tx)
	while sleep 5; do
		r=$(rx); t=$(tx)
		if [ "$r" != "$rx0" ] || [ "$(cat "$NET/carrier" 2>/dev/null)" != 1 ]; then
			n=0; rx0=$r; tx0=$t
			continue
		fi
		n=$((n + 1))
		[ "$n" -lt 6 ] && continue
		if [ "$t" -le "$tx0" ]; then
			# Nothing sent either: an idle link, not the hang.
			n=0; tx0=$t
			continue
		fi
		log "eth0 has received nothing for 30 s while still sending: capturing"
		do_capture 0 2>&1 | logger -t mtk-fe-dump
		# One capture per hang: rearm once RX moves again.
		while [ "$(rx)" = "$r" ]; do sleep 30; done
		log "eth0 is receiving again"
		n=0; rx0=$(rx); tx0=$(tx)
	done
}

case "$1" in
	install)   do_install ;;
	uninstall) do_uninstall ;;
	status)    do_status ;;
	capture)   do_capture "$([ "$2" = --reset ] && echo 1)" ;;
	load)      load ;;
	watch)     load && do_watch ;;
	*)         sed -n '2,17s/^# \{0,1\}//p' "$0"; exit 1 ;;
esac
