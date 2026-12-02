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

This downloads the module built for your OpenWrt release, checks its checksum, loads it at every boot, and keeps it across firmware upgrades. It also starts a watcher. When eth0 has received nothing for 30 s while still sending, the watcher saves a capture on its own, in case you reboot before thinking of it. By default the watcher only captures: it never resets or reboots anything.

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

**When the hang happens**, before rebooting, connect over Wi-Fi and run:

```sh
/root/mtk-fe-dump/mtk-fe-dump.sh capture --reset
```

It takes two snapshots 5 s apart, then asks the driver to reset the frame engine and records whether wired RX comes back. If it does, you might not even need to reboot. Without `--reset`, it only captures.

Every capture is saved as a `.tar.gz` in `/root/mtk-fe-dump/captures/`, which survives a reboot. Please attach it to the issue and say whether the reset brought the network back. Each capture also includes a one-line hint (see [Reading the result](#reading-the-result)).

Other commands: `status`, and `uninstall` (keeps the captures). Running `install` again, with or without `--auto-reboot`, switches the mode or updates the module, for example after a firmware upgrade.

### Privacy

A capture holds frame engine registers, driver state, `/proc/interrupts`, `/proc/net/dev` (interface names and counters), `ethtool -S` counters, and the wired-network lines of `dmesg` with any line containing a MAC address left out. It contains no logs, IP addresses or configuration. Kernel pointers do appear in it; they change at every boot. You can unpack it and check before posting.

## Compatibility

- **OpenWrt releases** 24.10.0 to 24.10.8 and 25.12.0 to 25.12.6, target mediatek/filogic. The [release](../../releases/latest) lists them. The kernel refuses a module built for another release (vermagic).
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

Apart from `reset`, the module never writes to the hardware or to the driver. It does nothing until one of the files is accessed.

## Reading the result

| | Driver stopped servicing RX (e.g. lost NAPI wakeup) | RX DMA stopped in hardware |
|---|---|---|
| `rx_napi` in `state` | `SCHED` set, thread sleeping (`S`) | not scheduled |
| `PDMA irq_status/irq_mask` in `regs` | `mask=0` (masked, waiting for NAPI) | `mask=1` |
| `done=` in `rx_ring[0]` | close to `dma_size` (ring full) | 0, `drx` not moving |
| Where to look next | | `PSE iq/oq_sta`, `cdm/gdm_fsm`, `ADMA rx_dbg0/1`, `FE int_status` |

Comparing the two snapshots shows which indexes and state machines still move.

## Building it yourself

```sh
# Both from https://downloads.openwrt.org/releases/<version>/targets/mediatek/filogic/
tar xf openwrt-sdk-<version>-mediatek-filogic_*.tar.zst
mkdir kdbg && tar -C kdbg -xf kernel-debug.tar.zst
./build.sh openwrt-sdk-<version>-mediatek-filogic_* kdbg/debug/vmlinux
```

You need `gdb` with aarch64 support (`gdb-multiarch` on Debian/Ubuntu).

`tests/test-watch.sh` exercises the watcher on a router, with the module loaded. It simulates eth0's counters, the pause counter, the reset and the reboot, and goes through 11 scenarios: false alarms, reset that works or not, loop guard, deadman, and so on.

## License

GPL-2.0
