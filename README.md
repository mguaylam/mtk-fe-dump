# mtk_fe_dump

Kernel module that snapshots the MediaTek MT7981/MT7986 Ethernet frame engine, written to debug the silent RX hang in [openwrt/openwrt#26976](https://github.com/openwrt/openwrt/issues/26976). In that hang, every wired port stops receiving while TX keeps going. Nothing shows up in the logs and only a reboot helps.

Read during a hang, its output tells whether the RX DMA stopped in hardware or whether the driver stopped servicing it.

## What it exposes

In `/sys/kernel/debug/mtk_fe_dump/`:

| File | Content |
|---|---|
| `regs` | A decoded summary of the RX path, then the register ranges that MediaTek's SDK dumps when it detects a DMA hang (`mtk_dump_netsys_info()`: FE, PDMA, QDMA, WDMA, PPE, GMAC), in the same format. |
| `state` | `mtk_eth_soc` driver state: RX ring indexes and descriptors, NAPI state and threads, IRQ lines. |
| `reset` | `echo 1 > reset` queues the driver's own FE reset (`mtk_pending_work`). This is what the driver's DMA hang monitor does when it detects a hang. |

Apart from `reset`, the module never writes to the hardware or to the driver. It does nothing until one of the files is accessed.

## Compatibility and safety

- It is built for **OpenWrt 25.12.5** (r33051-f5dae5ece4, mediatek/filogic, kernel 6.12.94). The kernel refuses it on any other kernel version (vermagic).
- The module in the [releases](../../releases) is built by GitHub Actions ([`build.yml`](.github/workflows/build.yml)) with the official OpenWrt SDK, after checking that SDK's signature against the OpenWrt Build System key ([`keys/`](keys), fingerprint `8A8B C12F 46B8 36C0 F9CD B36F 1D53 D187 7742 E911`). Each release carries a build provenance attestation, which you can check with `gh attestation verify mtk_fe_dump.ko -R mguaylam/mtk-fe-dump`.
- It refuses to load unless the frame engine is an MT7981 or MT7986.
- The driver struct offsets come from the DWARF of that release's official `kernel-debug.tar.zst`. They are checked on every access against pointers that must match (`eth->dev`, `netdev[]`, `mac[]`, `rx_napi.dev`, the RX ring's CPU index register). If a check fails, `state` and `reset` refuse.
- Before `reset` queues anything, it also checks that the work and NAPI callbacks are `mtk_pending_work` and `mtk_napi_rx`. It does this by comparing their distance from `kfree`, which KASLR doesn't change.
- Tested on a GL.iNet GL-MT6000 (MT7986). On that router, with light traffic and no hang, a reset brought the LAN back in about 1 s and the PPPoE WAN in about 8 s, with no kernel warning.

## Using it during a hang

Load it any time before (it is idle until read):

```sh
insmod /root/mtk_fe_dump.ko
```

When the hang happens, before rebooting (`/root` survives the reboot, `/tmp` doesn't):

```sh
cd /sys/kernel/debug/mtk_fe_dump
cat state regs > /root/fe-1.txt; cat /proc/interrupts > /root/irq-1.txt
sleep 5
cat state regs > /root/fe-2.txt; cat /proc/interrupts > /root/irq-2.txt
ethtool -S eth0 > /root/ethtool-eth0.txt   # if ethtool is installed
```

Then, optionally, try the driver's reset to see whether it recovers without a reboot:

```sh
echo 1 > reset
sleep 15        # does wired RX come back?
cat state regs > /root/fe-after-reset.txt; dmesg > /root/dmesg.txt
```

Please attach the files to the issue, and say whether the reset brought the network back.

## Reading the result

| | Driver stopped servicing RX (e.g. lost NAPI wakeup) | RX DMA stopped in hardware |
|---|---|---|
| `rx_napi` | `SCHED` set, thread sleeping (`S`) | not scheduled |
| `PDMA irq_mask` bit 30 | 0 (masked, waiting for NAPI) | 1 |
| `done=` in `rx_ring[0]` | close to `dma_size` (ring full) | 0, `drx` not moving |
| Where to look next | | `PSE iq/oq_sta`, `cdm/gdm_fsm`, `ADMA rx_dbg0/1`, `FE int_status` |

Comparing `fe-1.txt` and `fe-2.txt` shows which indexes and state machines still move.

## Building

```sh
# SDK from https://downloads.openwrt.org/releases/25.12.5/targets/mediatek/filogic/
tar xf openwrt-sdk-25.12.5-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64.tar.zst
./build.sh openwrt-sdk-25.12.5-mediatek-filogic_gcc-14.3.0_musl.Linux-x86_64
```

For another release, the offsets at the top of `mtk_fe_dump.c` must be checked again, with `gdb -batch -ex 'ptype /o struct mtk_eth' vmlinux` on that release's `kernel-debug.tar.zst`. The `kfree` distances must be re-measured too (`readelf -s vmlinux`).

## License

GPL-2.0
