# mtk_fe_dump

Kernel module and helper script that snapshot the MediaTek MT7981/MT7986 Ethernet frame engine, to debug the silent RX hang in [openwrt/openwrt#26976](https://github.com/openwrt/openwrt/issues/26976). In that hang, every wired port stops receiving while TX keeps going. Nothing shows up in the logs and only a reboot helps.

Read during a hang, its output tells whether the RX DMA stopped in hardware or whether the driver stopped servicing it.

## Quick start

On the router (OpenWrt 24.10 or 25.12, mediatek/filogic), over SSH:

```sh
curl -fsSLo /tmp/mtk-fe-dump.sh https://github.com/mguaylam/mtk-fe-dump/releases/latest/download/mtk-fe-dump.sh
sh /tmp/mtk-fe-dump.sh install
```

`curl` is needed (`apk add curl` on 25.12, `opkg install curl` on 24.10): the built-in `wget` can time out on GitHub downloads.

This downloads the module built for your OpenWrt release, checks its checksum, loads it at every boot, and keeps it across firmware upgrades. It also starts a watcher. When the frame engine's RX interrupt hasn't fired for 30 s while its TX interrupt keeps firing (the hang's signature in `/proc/interrupts`), the watcher saves a capture on its own, in case you reboot before thinking of it. By default the watcher only captures: it never resets or reboots anything.

The watcher also arms an early snapshot in the module. Ten times a second, the module checks that RX is moving. Half a second after it stops, it saves the PPE (hardware flow offload) entry of the frame that RX stopped on, as it is in memory and in the PPE cache. Nobody can do this by hand: the hardware ages an idle entry within seconds, and the driver clears the whole cache when a flow expires, 30 s after its last frame. The capture taken later includes what was saved.

### Automatic recovery

```sh
sh /tmp/mtk-fe-dump.sh install --auto-reboot
```

With `--auto-reboot`, the watcher handles a hang by itself:

1. It captures the state.
2. It asks the driver to reset the frame engine.
3. If wired RX hasn't come back after 30 s, it reboots the router.

Your network comes back without you, and the capture is waiting in `/root/mtk-fe-dump/captures/`. The next boot logs which capture belongs to the hang (`logread -e mtk-fe-dump`).

To avoid acting on an idle network, a reboot also needs the switch CPU port's pause counter to be rising. That counter is the hang's signature, and reading it needs `ethtool` (`apk add ethtool` or `opkg install ethtool`). Without `ethtool`, the watcher only captures.

Safeguards:
- at most one reset attempt every 10 minutes;
- at most 3 reboots in 24 hours, after which it only captures;
- a forced reboot if the handling itself gets stuck for 3 minutes.

To check that recovery really works on your router, run a fire drill. It reports RX as frozen and the pause counter as rising, so the real sequence runs: capture, FE reset, **real reboot**.

```sh
/etc/init.d/mtk-fe-dump stop
MTKFD_DRILL=1 /root/mtk-fe-dump/mtk-fe-dump.sh watch
```

After the reboot, `logread -e mtk-fe-dump` should show the capture of the drill. The drill counts toward the 3 reboots per 24 hours.

**When the hang happens**, before rebooting, connect over Wi-Fi and run:

```sh
/root/mtk-fe-dump/mtk-fe-dump.sh capture --reset
```

It takes two snapshots 5 s apart, then asks the driver to reset the frame engine and records whether wired RX comes back. If it does, you might not even need to reboot. Without `--reset`, it only captures.

Every capture is saved as a `.tar.gz` in `/root/mtk-fe-dump/captures/`, which survives a reboot. Please attach it to the issue and say whether the reset brought the network back. Each capture also includes a one-line hint (see [Reading the result](#reading-the-result)).

Other commands: `status`, and `uninstall` (keeps the captures). Running `install` again, with or without `--auto-reboot`, switches the mode or updates the module, for example after a firmware upgrade.

### Privacy

A capture holds the frame engine registers and the driver state. It also holds `/proc/interrupts`, `/proc/softirqs` and `/proc/net/softnet_stat`, plus `/proc/net/dev` (interface names and counters). It adds the `ethtool -S` counters of eth0, eth1 and the switch ports, and the wired-network lines of `dmesg`, leaving out any line that contains a MAC address. It also holds `stacks.txt`, the kernel stacks of the frame engine's NAPI threads, taken from a SysRq task dump (`echo t > /proc/sysrq-trigger`, which adds about 5 s to a capture). It contains no logs, IP addresses or configuration. Kernel addresses do appear in it. You can unpack it and check before posting.

`stall-*.txt` describes the PPE entry of the frame RX stopped on: its state, type, output port and flags, and which words differ between memory and the cache. It doesn't hold the entry's IP or MAC addresses.

### Extra data for yourself

You may want more than what's fit to post, such as logs, PPE entries or firewall state. If `/root/mtk-fe-dump/capture-extra.sh` exists and is executable, every capture runs it with a directory as argument. Whatever it writes there goes to a separate `mtk-fe-<date>-private.tar.gz`, which is meant for you and not for posting. For example:

```sh
#!/bin/sh
logread > "$1/logread.txt"
dmesg > "$1/dmesg.txt"
cat /sys/kernel/debug/ppe0/entries > "$1/ppe0.txt"
```

## Compatibility

- **OpenWrt releases** 24.10.0 to 24.10.8 and 25.12.0 to 25.12.7, target mediatek/filogic. The [release](../../releases/latest) lists them. The kernel refuses a module built for another release (vermagic).
- **Chips** MT7981 and MT7986. The module refuses to load on anything else.
- Tested on a GL.iNet GL-MT6000 (MT7986) running 25.12.5. On that router, with no hang, a reset brought the LAN back in about 1 s and the PPPoE WAN in about 8 s, with no kernel warning.

## How it is built, and why it is safe

- **Built by GitHub Actions.** The modules are built by [`build.yml`](.github/workflows/build.yml) with the official SDK of each OpenWrt release. Before that, the workflow checks the SDK's signature against the OpenWrt Build System key ([`keys/`](keys), fingerprint `8A8B C12F 46B8 36C0 F9CD B36F 1D53 D187 7742 E911`). Each release carries a build provenance attestation: `gh attestation verify <file> -R mguaylam/mtk-fe-dump`.
- **Struct offsets.** [`tools/gen-layout.sh`](tools/gen-layout.sh) takes them, with each field's size, from the DWARF of that release's official `kernel-debug.tar.zst`. A field that is missing or has a different size fails the build for that release.
- **Register map.** The module reads it at run time from the driver (`eth->soc->reg_map`), so it always matches the running kernel.
- **Run-time checks.** Before using anything driver-specific, the module checks pointers that must match: `eth->dev`, `netdev[]`, `mac[]`, `eth->soc` against the device's match data, `rx_napi.dev`, and the RX ring's CPU index register against the register map. If any check fails, `state` and `reset` refuse, and `regs` only dumps the fixed FE, GDM and GMAC blocks.
- **Reset.** Before queueing anything, `reset` also checks that the work and NAPI callbacks are `mtk_pending_work` and `mtk_napi_rx`, by their distance from `kfree`. KASLR doesn't change that distance.

## What the module exposes

In `/sys/kernel/debug/mtk_fe_dump/`:

| File | Content |
|---|---|
| `regs` | A decoded summary of the RX path, then the register ranges that MediaTek's SDK dumps when it detects a DMA hang (`mtk_dump_netsys_info()`: FE, PDMA, QDMA, WDMA, PPE, GMAC), in the same format. |
| `state` | `mtk_eth_soc` driver state: RX ring indexes and descriptors, NAPI state and threads, IRQ lines. |
| `reset` | `echo 1 > reset` queues the driver's own FE reset (`mtk_pending_work`). This is what the driver's DMA hang monitor does when it detects a hang. |
| `stall` | `echo 1 > stall` arms the early snapshot (the watcher does it), `echo 0` disarms it. Reading it shows the last stall and the PPE entry saved then. |

The module does nothing until one of the files is accessed. Apart from `reset`, it never writes to the driver, and it writes to the hardware in one case only: reading the PPE cache takes commands, with the cache and the table scan turned off for that moment, as MediaTek's driver does. `stall` does this once per stall, after RX has stopped, then turns both back on. While RX works, it only reads.

## Reading the result

| | Driver stopped servicing RX (e.g. lost NAPI wakeup) | RX DMA stopped in hardware |
|---|---|---|
| `rx_napi` in `state` | `SCHED` set, thread sleeping (`S`) | not scheduled |
| `PDMA irq_status/irq_mask` in `regs` | `mask=0` (masked, waiting for NAPI) | `mask=1` |
| `done=` in `rx_ring[0]` | close to `dma_size` (ring full) | 0, `drx` not moving |
| Where to look next | | `PSE iq/oq_sta`, `cdm/gdm_fsm`, `ADMA rx_dbg0/1`, `FE int_status` |

Comparing the two snapshots shows which indexes and state machines still move.

If the driver side is suspected, `stacks.txt` shows where the NAPI threads sleep. A thread waiting in `napi_threaded_poll` while `rx_napi` is `SCHED` and the RX interrupt is masked means a wakeup was lost. Release images have no kernel symbols, so the stacks are raw addresses. Translate them with the `kernel-debug.tar.zst` of the same release:

```sh
tools/symbolize.sh kdbg/debug/vmlinux stacks.txt state-1.txt
```

The `kaslr anchor` line of `state-1.txt` corrects for KASLR if your kernel uses it.

### The PPE entry (`stall-*.txt`)

The first hang captured on the issue stopped on a frame that the PPE had marked "multicast to CPU" (`reason=0x18`) and addressed to port 14, although it belonged to an ordinary TCP flow. This file tells where that came from:

| `memory` | `cache` | Meaning |
|---|---|---|
| `multicast 0` | `multicast 1`, or other words differ | the PPE worked from a damaged cache line |
| `multicast 1` | `multicast 1` | the entry was already wrong in memory: look at what the driver wrote |
| `multicast 0` | identical | not conclusive: the line may have been reloaded since, or the fault is elsewhere |

Word 0 (`ib1`) holds a timestamp and the state, which the hardware updates, so a difference there alone means nothing. `line 0` should read `LOCK` in MediaTek's own driver, which reserves that line; Linux doesn't lock it.

`TIMEOUT` means that the cache didn't answer a command. What couldn't be read is then marked `not read`. **Up to v0.5.0, zeros were shown instead**: in a file from that version, if `TIMEOUT` appears, ignore the `line 0`, `cache line`, `cache` and `cache against memory` parts. The `memory` lines are valid.

A count of 0 means that RX never stopped in the way the module looks for, or that the watcher wasn't running.

## Building it yourself

```sh
# Both from https://downloads.openwrt.org/releases/<version>/targets/mediatek/filogic/
tar xf openwrt-sdk-<version>-mediatek-filogic_*.tar.zst
mkdir kdbg && tar -C kdbg -xf kernel-debug.tar.zst
./build.sh openwrt-sdk-<version>-mediatek-filogic_* kdbg/debug/vmlinux
```

You need `gdb` with aarch64 support (`gdb-multiarch` on Debian/Ubuntu).

`tests/test-stall.c` runs the stall detection and the cache commands against a simulated chip, on any machine (the command is at the top of the file).

`tests/test-watch.sh` exercises the watcher on a router, with the module loaded. It simulates eth0's counters, the pause counter, the reset and the reboot, and goes through 11 scenarios: false alarms, reset that works or not, loop guard, deadman, and so on.

## License

GPL-2.0
