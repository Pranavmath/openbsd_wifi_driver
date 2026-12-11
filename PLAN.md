# RTL8852BE OpenBSD Driver — Plan

Status: agreed 2026-12-07. Living document; update as facts change.

## 1. Goal

A native OpenBSD driver for the laptop's Realtek RTL8852BE
(PCI `10ec:b852`, Lenovo subsystem `17aa:4853`, host slot `0000:2b:00.0`).

Priorities, in order:

0. **Never damage the hardware** (see §2). This overrides everything below.
1. **It works**: reliable scan, connect, roam/reconnect, suspend not required initially.
2. **It is fast**: target is Linux `rtw89` throughput on the same network
   (~100 Mbps measured by the user; FreeBSD gets ~20 Mbps).
3. **Code quality**: clean, idiomatic OpenBSD kernel code. Pragmatic, not slop.

Scope: personal laptop use only; no upstreaming. Networks that must work:

| Network | Security | Milestone |
|---|---|---|
| "Stanford" (campus) | Open, MAC registration | First target |
| Home / phone hotspot | WPA2-PSK (CCMP) | Required, after speed work |

802.11ax (HE) and WPA3 were added later at the user's request (see
"HE progress"). Out of scope for now: 802.1X/eduroam, Bluetooth (separate USB function), AP mode. Suspend/resume: done 2026-12-10 (see "Suspend/resume").
Any of these can be revisited later.

## 2. Hardware safety rules

The laptop has exactly one WiFi chip. Bricking it ≈ bricking the laptop.

Hard rules:

- **Never write efuse.** It is one-time-programmable and holds the MAC,
  calibration and board data. Efuse is read-only for us; no code path that
  issues an efuse write command may exist in the driver.
- **Never touch flash** of any kind (none is expected on this chip; firmware
  is loaded into RAM on every power-up).
- **Only Realtek's stock firmware blob**, unmodified, from linux-firmware
  (`rtw89/rtw8852b_fw*.bin`), version matched to the code we port.
- **TX power and regulatory limits ≤ what Linux rtw89 uses** for the same
  channel/country. Power tables are ported verbatim, never hand-tuned upward.
- **No improvised register writes.** PHY/RF/MAC init sequences are ported
  faithfully from rtw89. The Linux MMIO trace (§5.3) is used as an allowlist:
  writes our driver makes that Linux never makes are flagged and reviewed.
- **When unsure whether something is persistent or risky, don't do it — ask.**

Why the test setup is itself safe:

- The card runs inside a VM behind the IOMMU (VFIO), so a buggy driver
  cannot DMA into host memory.
- The card supports PCIe Function Level Reset; QEMU resets it on VM start
  and stop, returning it to power-on state.
- Realistic worst case: the card wedges and needs a host reboot (full power
  cycle). Nothing in our process writes persistent state on the chip.

## 3. Facts established

- Host: Alpine Linux, i5-1235U (12 threads), 23 GiB RAM, VT-d active,
  `/dev/kvm` and `qemu-system-x86_64` present.
- The WiFi card is **alone in its IOMMU group** and supports `flr` and
  `bus` reset → clean VFIO passthrough.
- Host has wired ethernet (`eth0`), so passing the card to a VM does not cut
  connectivity.
- Campus network as seen by Linux rtw89: 5 GHz, channel 36, **20 MHz**,
  open (no RSN IE), link rate **VHT MCS8, 2 spatial streams, short GI =
  173.3 Mbps**, signal ~-57 dBm.
- Consequence: speed comes from **2x2 MIMO + A-MPDU aggregation + short GI**,
  not from 11ax or wide channels. 2x2 HT at 20 MHz tops out at 144 Mbps PHY;
  VHT gives 173 Mbps. Both are within reach of OpenBSD net80211.
- OpenBSD has **no loadable kernel modules**: every driver change means a
  kernel rebuild and reboot. The test loop is designed around that.

To verify early (assumptions, not yet facts):

- Current OpenBSD release and the exact state of net80211 VHT and Tx
  A-MPDU support (believed present via iwm/iwx work).
- The campus network allows routed traffic from the WiFi subnet to the
  host's ethernet address (would enable iperf3, see §5.4).

## 4. Driver architecture

A native OpenBSD driver on net80211, structured like `iwx(4)`. No LinuxKPI
shim — that shim is the likely reason FreeBSD is slow, and it fights
OpenBSD's model. Chip logic is ported from Linux `rtw89` (dual BSD/GPL).

Working name: `rtwb(4)` (device `rtwb0`).

Layers, bottom to top:

1. **PCI / DMA** — BAR mapping, TX rings (per AC + management + firmware
   command ring), RX ring(s), buffer descriptors, interrupt handling and
   mitigation, power-state handling (ASPM/LPS disabled initially, as a
   simplification, enabled later only as rtw89 does).
2. **Firmware / MAC** — firmware download, H2C (host→chip) command and
   C2H (chip→host) event channel, MAC init, efuse **read**, MAC address,
   port/role configuration, hardware crypto keys (CCMP).
3. **PHY / RF / BB** — init tables, channel switching, TX power tables,
   calibration triggers. Mostly data tables plus sequencing; ported as
   verbatim as possible. This is the highest-risk layer and gets the most
   scrutiny against the Linux trace.
4. **net80211 glue** — attach, scan, state machine (auth/assoc/run), HT/VHT
   capability advertisement, Block Ack sessions (RX reordering, TX
   aggregation), rate reporting, ifmedia, WPA2 key install.

Design decisions:

- **Let the firmware do the work it already does**: rate adaptation and
  calibration run in firmware on this chip. We report rates from C2H events
  rather than running net80211's software rate control. Less code, better
  speed.
- **Hardware crypto** for CCMP, matching rtw89, so WPA2 costs no CPU and
  doesn't limit throughput.
- **One chip, one variant**: only the 8852B code paths are ported. The rtw89
  multi-chip abstraction (chip_info ops tables) is flattened where it adds
  nothing, but data tables keep rtw89's layout so they can be diffed and
  refreshed against upstream.
- Source tree: driver lives in this repo (e.g. `sys/dev/pci/if_rtwb*.c`,
  `if_rtwbreg.h`, tables in separate files) and is overlaid onto an OpenBSD
  `sys/` tree at build time.

## 5. Test platform

Requirement: the agent can iterate autonomously, quickly, with no reboots of
the laptop and no human in the loop.

### 5.1 Components

- **Build VM** (OpenBSD, no card): holds the OpenBSD source tree, builds
  kernels. Always runs a known-good kernel, so a broken driver never breaks
  the build environment.
- **Test VM** (OpenBSD, card passed through via `vfio-pci`): boots the
  freshly built kernel. Disk is a disposable overlay (`-snapshot`), so every
  run starts from the same clean state. Kernel delivered by PXE from QEMU's
  built-in TFTP server, or by copying into the overlay (whichever proves more
  reliable).
- **Linux reference VM** (Alpine, card passed through, stock rtw89): used to
  record the reference register/command trace (§5.3).
- **Host scripts** (`./t`, in this repo): orchestrate everything. Serial
  consoles of all VMs are captured to log files; management traffic uses a
  separate virtio-net NIC so ssh never depends on the driver under test.

### 5.2 The loop: `./t run`

1. Sync driver sources to the build VM, incremental kernel build.
2. Rebind the card to `vfio-pci` if needed; boot the test VM with the new
   kernel.
3. A test script runs in the guest: attach → firmware load → scan → join
   Stanford → DHCP → ping → throughput.
4. Collect serial console, `dmesg`, driver debug output, results.
   Kernel panics drop into ddb, which auto-dumps a backtrace over serial,
   then the VM is killed.
5. Summarize pass/fail per stage plus throughput numbers.

Target: about a minute per cycle. Sub-commands for partial steps (`./t build`,
`./t boot`, `./t console`, `./t trace-linux`, `./t bench`, `./t host-restore`
to give the card back to Linux rtw89).

### 5.3 Linux reference trace (differential testing)

Boot the Linux reference VM with QEMU's VFIO BAR mmap disabled
(`x-no-mmap=on`) and VFIO region trace events enabled, so **every MMIO read
and write rtw89 performs is logged** with offset, size and value. Uses:

- Debugging: diff our driver's register sequence against Linux's at each
  stage (power-on, firmware download, MAC init, channel switch, connect).
- Safety: Linux's set of written registers is an allowlist. Any write
  outside it is flagged before it reaches hardware again.
- Ground truth when rtw89 source is ambiguous (which code path runs for this
  exact chip/board/efuse).

Same trick can trace our own driver in the test VM for the diff.

### 5.4 Throughput measurement (no LAN iperf server)

- **A/B against Linux, interleaved**: run the identical benchmark from the
  Linux host over `wlan0` and from the OpenBSD test VM, alternating runs, so
  time-of-day load on the campus network cancels out. The target is a
  ratio (OpenBSD / Linux), not an absolute number.
- **Benchmark**: multi-stream HTTP download and upload against a public CDN
  speed endpoint, repeated N times, median reported.
- **Better if available**: iperf3 from the test VM over WiFi to an iperf3
  server on the host's ethernet address, routed through the campus network.
  Needs verification (§3).
- Also record link-level metrics from the driver (PHY rate, NSS, retries,
  A-MPDU sizes) — these explain *why* throughput differs.

WPA2 testing: requires a WPA2 network nearby (e.g. user's phone hotspot)
when we get there; will ask the user at that point.

## 6. Milestones

| # | Milestone | Done when |
|---|---|---|
| M0 | Test platform | `./t run` boots a stock OpenBSD kernel in the test VM with the card visible in `pcidump`; Linux reference trace recorded; `./t host-restore` gives the card back to Linux cleanly |
| M1 | Attach + firmware | Driver attaches, powers on the chip, loads stock firmware, firmware responds to H2C, efuse MAC read correctly (matches Linux) |
| M2 | Scan | `ifconfig rtwb0 scan` lists nearby APs on 2.4 and 5 GHz |
| M3 | Connect | Joins "Stanford", DHCP lease, ping and HTTP work; survives reconnect |
| M4 | Speed | 2x2 HT/VHT, short GI, RX reordering + TX A-MPDU, hardware rate control; throughput within reach of Linux in interleaved A/B |
| M5 | WPA2-PSK | Hardware CCMP; connects to home/hotspot WPA2 networks with full speed |
| M6 | Install on host | Instructions/build for running the driver on the laptop's real OpenBSD install |

Each milestone ends with a short note in this file: what works, numbers,
known issues.

### M0 status (2026-12-07): done

Commands:

| Command | What it does |
|---|---|
| `./t fetch` | Download + verify the `RTWB_OBSD` version's sets and kernel source (added 2026-12-08) |
| `./t make-base` | One-time unattended OpenBSD install → `vm/obsd/<version>/base.qcow2` (~4 min; was `vm/base.qcow2` for 8.0 before 2026-12-08) |
| `./t build` | Sync `sys/` into the build VM, incremental kernel build (~13 s; first build ~4 min) |
| `./t boot [--stock] [--no-card] [--trace] [--shell]` | Boot snapshot test VM with the card, show attach/pcidump (~21 s) |
| `./t trace-linux` | Stock Linux rtw89 in a RAM-only VM: scan, connect, DHCP, ping; records every MMIO + config access |
| `./t host-restore` | Give the card back to Linux rtw89 (host WiFi reconnects by itself) |
| `./t build-down` | Shut down the build VM |

Verified:

- OpenBSD test VM sees the card behind a PCIe root port; the stub `rtwb0`
  attaches (no hardware access).
- Linux reference VM fully works through passthrough: 5 GHz ch36,
  VHT-MCS7 2SS, DHCP, 0% ping loss. Reference trace saved under
  `vm/ref/traces/` (~38k reads, ~31k writes, 2951 distinct registers).
- Card moves host ↔ VM repeatedly without issues; host WiFi recovers.
- Firmware in use by Linux: `rtw8852b_fw-2.bin`, version 0.29.29.19.
  Chip: CV 1, RFE 1.
- Host Linux upload baseline: 85–108 Mbps (Cloudflare `__up`). Download
  method still open (Cloudflare `__down` refuses curl's user agent).

Notes: test kernel is GENERIC.MP minus GPU drivers (half the size, faster
TFTP boot). The card stays bound to vfio-pci between runs; use
`./t host-restore` to return it to Linux.

### M1 status (2026-12-07): done

`rtwb0: CV 1, ACV 1, RFE 1, 2T2R, firmware 0.29.29.19, address d0:39:57:bc:70:c5`

Probe sequence, in rtw89 order (`rtw89_chip_info_setup`): power on →
load `rtw8852b_fw-2.bin` (MFW container, cut-1 NORMAL_CE image) →
partial init (HCI DMA, DLE in firmware-download layout, H2C flow control,
PCIe PHY/MAC pre-init, all 9 DMA rings) → firmware download over the CH12
H2C ring (header + 3 sections, 165 packets) → firmware reports
`WCPU_FW_INIT_RDY` → efuse parse → GET_FEATURE over H2C/C2H registers
(firmware answers: 2T2R) → power off.

Verified:

- `./t tracecheck`: every register written is one Linux writes.
- The full write sequence diffs equal to Linux's probe trace except for DMA
  ring addresses and Linux's rfkill GPIO setup at the end (not ported yet).
- Repeatable across consecutive boots, traced and untraced.

Harness additions: the test template gets the stock firmware in
`/etc/firmware` automatically (decompressed from the host's
linux-firmware, sha256-stamped). `tools/genregs.py` now handles
multi-line macros and implicitly numbered enums.

### M2 progress (2026-12-07)

- Full `rtw89_mac_init` port (sys_init, DLE/HFC in SCC mode, DMAC and
  CMAC init, IMRs, PCIe post-init, firmware offload config H2C). On
  hardware: the mac_init write segment matches Linux interface-up write
  for write (436/436).
- Incident: an early stub assumed "no factory power calibration", so the
  driver wrote rtw89's uncalibrated-chip regulator trims (SPS
  `0x200`, HCI LDO `0x7a`). These are rtw89's own values for other
  8852B units, so nothing is out of spec. But the registers are always-on
  and persist until the laptop is fully powered off. Fixed by porting
  `rtw8852bx_phycap_parsing_power_cal`. `./t tracecheck` now also
  compares the regulator register's power-up value with Linux's and
  fails until a cold power-off clears the drift.
- Next: PHY (BB/RF tables, gain, TX power unit), BTC/DM/RFK, interrupts
  and RX/C2H, then net80211 attach and scanning.

### M2 status (2026-12-07): receive works

- Full bring-up port: PHY tables, coex init, DM init, RFK (DACK/RCK/
  RX DCK/IQK/DPK/TSSI), interface up/down, MSI interrupts, RX/RPQ rings,
  C2H dispatch (every init H2C that requests an ack is acked, ret 0),
  vif setup, set_channel on 2.4 and 5 GHz, per-channel TX power
  registers.
- Monitor mode on hardware: beacons and data from Stanford, eduroam,
  Stanford Visitor and others on ch1/6/36/149..., with radiotap
  rate/channel/RSSI. Stress test of channel switches plus up/down is
  clean.
- TX power registers (byrate, limits, RU limits, txpwr_diff) are
  identical to Linux's on every channel compared (regulatory domain WW,
  same as Linux in the VM).
- Done since: ACPI SAR (rtwb_sar.c: RWRD/RWSI/RWGS of the card's node,
  injected into the test VMs by tools/rtwbt/sarssdt.py; 19/15 dBm caps
  as on bare metal), regulatory selection (rtwb_regd.c: efuse country,
  else the AP's Country element after association via an
  ic_recv_mgmt hook, back to world on disconnect) and the channel list
  derived from cfg80211's world domain. With regd forced to US on ch36
  (temporary hook), the limit registers equal Linux's post-association
  values, with SAR (0x1e) and without (0x27).
- Before anything transmits:
  3. TSSI alignment (`_tssi_alimentk`): rtw89 runs it on every channel
     switch and it sends PMAC test packets, so it was deferred while
     the driver was receive-only.
  4. Coex BT-report handling (the firmware reports BT on; we still treat
     BT as off).

### M3 progress (2026-12-08): scanning

- Coex runtime (BT scoreboard/reports, TDMA reports, reruns), TSSI
  alignment (final ALIM/PA_K values equal Linux's), hardware scan
  offload integrated with net80211 (iwx-style).
- `ifconfig rtwb0 scan` lists Stanford/eduroam/Stanford Visitor on 2.4
  and 5 GHz. Scan firmware commands: same count, order and channel list
  as Linux.
- Deliberately stricter than rtw89: no probe requests on passive/no-IR/
  DFS channels (rtw89 lets the firmware probe there after hearing a
  beacon), and none in passive scans.
- Next: TX data path, authentication/association with Stanford (open),
  DHCP, ping; then throughput (M4).

### M3 status (2026-12-08): connects

- `./t boot --trace --connect N`: N cycles of scan → auth → assoc (VHT,
  2SS) → DHCP → 20 pings to 1.1.1.1 → down. Passes (0% loss, 6 ms avg).
  `./t connectcmp` diffs the join/leave H2C and register sequences
  against `linux-connect-h2c.log`; core join sequence is identical.
- After association, TX power limits equal Linux with the SAR caps
  (d2f0=0x1e001e, d318=0x1e1e001e, d344=d34c=0x1e).
- Firmware RA picks VHT MCS6–8 NSS2; RSSI −58..−61 dBm (Linux −57..−59).
- tracecheck has one source-cited exception (R_DPK_CFG3, a DPK branch
  the Linux runs never hit). New exceptions need the same justification.

### M4 progress (2026-12-08): near Linux on Stanford

Benchmark: `./t bench [--rounds N] [--full] [--only obsd|linux]`. The host
connects to `nc -l` listeners in the guest (the campus network drops TCP
from WiFi clients to wired hosts, but passes host to WiFi) and measures
on its own side. The OpenBSD test VM and the Linux reference VM
(untraced) alternate. It also prints the sender's TCP_INFO, net80211/TCP
counters, vmstat, and rtwb's link statistics (RX MCS/NSS/GI histogram,
MPDUs per PPDU, TX status; printed on `down` with RTWB_DEBUG).

Traffic budget: the campus network is shared, so the default run is light:
one stream down and one up, 10 s each, 1 round (~300 MB per driver at
full speed), and each run reports the traffic it moved. `--full` adds 4
parallel streams each way; use it and more rounds only when a decision
depends on them, not as a routine regression check. (The table below
came from 3 `--full`-style rounds, ~4 GB; don't repeat that routinely.)
For diagnosis prefer the link statistics and single short runs.

Metrics (user's list, SOME_METRICS.md): besides throughput, each run
pings the guest from the host, 5/s: 10 s idle (latency, jitter, loss)
and during each phase's steady part (latency under load). The link line
compares signal (mac80211's "signal avg" vs rtwb's same average of the
same per-frame value), TX rate (RA report) and RX rate in Mbit/s; SNR is
rtwb's only (Alpine's rtw89 has no debugfs). Coverage consistency needs
the real laptop moved around (M6). First results: signal matches Linux
(-57 vs -57 dBm); idle RTT 3 ms vs Linux 60 ms (mac80211 power save
wakes per beacon; rtwb had no LPS yet, see M4 step 3), loaded RTT p50 ~20 ms vs ~70 ms
(Linux queues more). Single-stream throughput varies a lot run to run
on this network (same rtwb build: 65/68 then 87/80 Mbps down/up, an
hour apart); judge throughput changes over several rounds, not one.

| Mbps, median of 3 interleaved | down x1 | down x4 | up x1 | up x4 |
|---|---|---|---|---|
| rtwb before M4 | 42 | 43 | 35 | 38 |
| rtwb now | 115 | 114 | 99 | 110 |
| Linux rtw89 (same VM setup) | 124 | 120 | 94 | 110 |

What closed the gap, in order of effect:
1. TX A-MPDU (net80211 TX Block Ack + rtw89 agg fields in the TX
   descriptor, RA aggregation limit). On open networks net80211 refuses
   TX aggregation (aggr-inject policy); rtwb requests the BE session
   itself there, as Linux does. The user approved this deviation; it
   lives in `rtwb_tx_open_addba()`. Setting `IEEE80211_C_TX_AMPDU` also
   enabled WMM/QoS in net80211 (previously rtwb associated without it).
2. HT capabilities: SM power save "disabled" (mac80211 fills it in). The
   0 rtwb sent meant static SMPS, so the AP sent one spatial stream.
3. RX: frames go to the stack once per ring poll; the per-PPDU "parse phy
   sts failed" console flood (debug-only in rtw89) is gone.

Notes:
- The air is noisy: both drivers show occasional multi-second stalls
  with the AP dropping to MCS 4-7. Compare medians of interleaved runs,
  never single runs.
- The CPU is ~95 % idle in the guest during benchmarks; the remaining
  download gap is not CPU.
- net80211 ignores the ADDBA response's buffer size and keeps 64, so
  rtwb aggregates up to 64 (this AP accepts 64).

### M4 status (2026-12-08): done

Throughput matches Linux on Stanford (light bench 112-114 down, 94-98
up Mbps; Linux's VHT-MCS 8 2SS link is the same as ours), with 0% loss
and Linux-like idle latency now that power save is ported. The work
after the table above, in order (details under "Done since M4
progress" below): rtw89's track_work, 40/80 MHz channels, power save,
default EDCA, HT/VHT in probe requests.

### M5 progress (2026-12-09): WPA2 with hardware CCMP

On the iPhone hotspot ("Pranav Phone", ch 149, VHT80): `./t boot --trace
--connect 2 --wpa` passes, 0% loss over 5 pings per cycle, tracecheck
clean. The station link runs at 80 MHz (RA bw 2, VHT MCS 7-9 2SS), so
that is the first on-air check of the 40/80 MHz station path too.

- rtwb_cam.c: the security CAM half of rtw89 cam.c, in place of
  rtw89_ops_set_key. Every key is loaded for net80211's software crypto
  as well (mac80211 keeps its own copy too); a task writes it to the
  chip (SEC_UPD, then the address CAM entry) and the hardware takes
  over once it has it. Keys work as soon as net80211 sets them, without
  iwx's deferred port opening (EBUSY), and frames the hardware did not
  handle fall back to software. TKIP and BIP stay software only, as in
  rtw89 for the 8852B (hw_tkip_crypto false; BIP: see PMF).
- TX: data frames whose key is in the CAM get the CCMP header from the
  driver (hw_sec_hdr false) and the hardware encrypts; management frames
  never use the hardware (hw_mgmt_tx_encrypt false). RX: hardware-
  decrypted frames lose the MIC and get IEEE80211_RXI_HWDEC, so net80211
  checks the PN after reordering. rtw89's PN/SN check (dropping frames
  whose PN is new but SN old, on TIDs with an RX BA session) is ported.
- Link statistics print `crypto: rx H hw S sw, tx H hw S sw` (frames
  of the BSS by who en/decrypted them). On the hotspot all of them are
  hardware; the only software-path frames are other BSSs' during scans.
- Against `./t trace-linux --wpa` (vm/ref/traces/linux-wpa.*, Linux with
  HE at 80 MHz): SEC_UPD (entries 0 and 1, type CCMP) and the address
  CAM key fields (W9-W11) equal Linux's; word 8 differs in the HE
  trigger bit only. Linux runs coex for each key (PACKET_EAPOL_END);
  so does rtwb since the coex packet notifications are ported (below).
  On leaving, the PTK goes with the station and the
  GTK after the BSSID clear; Linux's GTK stays until interface down,
  but that is wpa_supplicant deleting it on exit, not mac80211.
- Not tested on air: GTK/PTK rekeying (the hotspot's interval is
  unknown; the slot logic handles a key replaced in place or under a
  new ID) and throughput under WPA2 (the hotspot is metered; needs the
  home network).
- Harness: `./t boot --connect N --wpa`, `./t trace-linux --wpa|--pmf`,
  `./t connectcmp --wpa`. The passphrase reaches the guests only over
  ssh's stdin or a mode-600 initramfs; SEC_UPD key words are zeroed in
  rtwb's H2C debug dump and when H2C logs are parsed. The Linux VM
  needs the ccm/ctr/gcm/cmac modules for any key (mac80211 sets up its
  software crypto for every key).
- Stanford unchanged: connect x2 0% loss, light bench 114/106 Mbps.
- Coex packet notifications (rtw89_core_tx_btc_spec_pkt_notify,
  rtw89_btc_ntfy_specific_packet): EAPOL and DHCP frames sent put coex
  in BTC_WLINKING until act1 a second later, a key install ends the
  4-way state, ICMP frames only leave deep power save, ARP is only
  counted by rtw89 and skipped. Stanford: connect x2, tracecheck clean,
  light bench 100/105 Mbps.
- PMF (IEEE80211_C_MFP), on the hotspot: negotiated, connect x2 0%
  loss, tracecheck clean. SEC_UPD equals Linux's PMF connect
  (vm/ref/traces/linux-wpa-pmf.*, `./t connectcmp --pmf`): PTK and GTK
  as CCMP, the IGTK as BIP_CCMP128 in address CAM entry 5, as rtw89
  does; BIP itself is checked by net80211 in software (mac80211 too).
  The chip leaves protected management frames to software (sw_dec
  set), as it does for rtw89; their TX is software (hw_mgmt_tx_encrypt
  false).
- Found on the hotspot and fixed (both affect open networks too):
  - rtwb_stop sent no deauth (iwx has iwx_mfp_leave; mac80211 always
    sends one). Under PMF the AP kept its security association and met
    every reassociation with an SA Query, then a deauth. Now a deauth
    goes out and rtwb waits up to 500 ms until it is sent.
  - LPS started at RUN, during the 4-way handshake; mac80211 allows it
    only once the station is authorized and a beacon came after
    association (ieee80211_powersave_allowed). ADDBA responses sent
    right after the handshake were lost in LPS and the hotspot
    re-requested every second. Now gated like mac80211 (no port check
    without RSN: net80211 never sets ni_port_valid there). Stanford's
    join now matches Linux's H2C count (48/48), LPS entries 10 vs 9.
- netstat -W "ccmp decryption errors" (0-18 per run) are a net80211
  quirk, not our BSS: ic_bss keeps IEEE80211_NODE_RXPROT after leaving
  (cleared only at the next auth, "XXX not here!" in
  ieee80211_proto.c), so during the next scan other BSSs' protected
  frames are software-decrypted and fail. Runs without such frames in
  the second scan show 0.
- Stanford after all of it: connect 0% loss, tracecheck clean, light
  bench 115/107 Mbps, idle RTT 60 ms (LPS, Linux 65 ms).
- WPA3-SAE (hash-to-element; `./t boot --connect 2 --wpa3`) works on
  the hotspot with no driver change beyond PMF: net80211 runs SAE in
  the kernel ("SAE authentication success"), connect x2 0% loss,
  tracecheck clean. Against Linux's SAE connect (`./t trace-linux
  --wpa3`, vm/ref/traces/linux-wpa3.*; `./t connectcmp --wpa3`) the keys
  are identical (SEC_UPD PTK/GTK/IGTK, address CAM key words); the join
  differs only in when the coex reports of LPS entry fall (SAE takes
  longer in net80211).

### M5 status (2026-12-09): done

WPA2 (hardware CCMP), PMF and WPA3-SAE work on the hotspot; open
networks unchanged. Not tested on air: GTK/PTK rekeying, throughput
under WPA2/WPA3 (the hotspot is metered).

### HE progress (2026-12-09): phase 1 (association parity)

The user asked for 802.11ax. net80211 (8.0 and -current) has HE station
support: capabilities and operation parsing, IEEE80211_MODE_11AX,
ieee80211_he_negotiate. It does not keep the AP's PPE thresholds or MU
EDCA parameters, and has one set of HE capabilities for both bands. What
rtwb does:
- Capabilities: rtw89_init_he_cap's bytes for this chip (MAC `01 08 0a 10
  60 80`, PHY `04/02 70 1e 1f 0d c0 27 0e 91 bd 00`, MCS 0-11 for 2 SS,
  no PPE thresholds), the same as Linux's on the air. PHY byte 0 (the
  widths) is set for the BSS's band at join; probe requests carry the
  band's own. HE channels: every HT channel (CHANX_HE).
- HE only with an HE AP, as mac80211: net80211 would put HE capabilities
  in every association request on an HE channel, and Stanford's (non-HE)
  APs refuse that with status 10. rtwb clears IEEE80211_F_HEON for the
  join of a BSS without HE and restores it afterwards (if the media mode
  still allows HE).
- Station: the AP's HE PHY capabilities (160/80+80 bits cleared), the
  MCS map intersection, the HE NSS, and the PPE thresholds parsed from
  the association response (rtwb_recv_mgmt).
- rtw89's HE paths: RA (HE mode, MCS 0-11 masks, 2xHE08 fixed GI/LTF, DCM,
  ER from the second RA update on, as in rtw89), CMAC table (nominal
  packet padding / PPE-derived padding, BSR queue size format), trigger
  flag (join info TGR, address CAM TF_TRS), BSS color (address CAM, port
  register, BB BSS color map with the AID), UL TB power offset at
  association, HE beamformee (CSI parameters, RRSC), coex WL mode HE.
- UL TB control (rtw89_phy_ul_tb_assoc / _ctrl_track) is now ported for
  all connections, with trigger frame counting on RX (Basic and MU-BAR
  with our AID); with few trigger frames it rewrites the default TX shape
  (and on 5 GHz >= 40 MHz the band edge default), as Linux does.

Results: hotspot (WPA2/PMF and WPA3-SAE) associates in HE; the firmware's
RA reports HE MCS 9, 2 SS, 2xHE08, 80 MHz; 0% ping loss. Against Linux's
HE join (connectcmp --pmf): CMAC table, join info and address CAM are
identical in content; the RA H2C differs only by the RSSI floor mask
(one HE 1SS MCS3 bit); the remaining differences (coex policies,
SET_REPORT_EN, FW_OFLD 0xf/0x1f values, leave-time key map) are the
pre-HE ones. tracecheck clean. Stanford (VHT): connects, join H2Cs as
before; light bench 119.6/110.7 Mbps, idle RTT 68 ms. Monitor mode
unchanged.

Hotspot throughput (2026-12-10, `./t bench --hotspot`: the guest
downloads 20 MB from and uploads 10 MB to a public speed test server
over HTTPS, since the host can't reach a guest behind the phone): the
phone's cellular link is the bottleneck, about 0.6 Mbps at the time,
for both drivers (rtwb 6.9 MB, Linux 7.2 MB in the 100 s limit; neither
upload finished). So the hotspot can't measure WiFi throughput; the
WiFi side ran HE-MCS 7-9 2SS 80 MHz in both directions on both. rtwb
saw no trigger frames from the phone (its RX filter is Linux's), so
the phone does not schedule uplink OFDMA, and the BSR item below would
change nothing on it.

Not ported (phase 2 or later):
- HE HT Control in TX QoS data (rtw89_core_tx_update_he_qos_htc: HE
  variant A-control with BSR, hardware-filled; skipped for EAPOL/ARP/DHCP
  and when the RA report might fall back to legacy). Means editing the
  MAC header ahead of the hardware CCMP header.
- 2.4 GHz 40 MHz UL OFDMA disable (OM control in that HT Control field).
- MU EDCA parameters (net80211 does not parse them; MU EDCA stays off).
  The hotspot sends none.
- OBSS narrow-bandwidth RU tolerance on radar channels.
- mac80211 narrows its HE capabilities to the connection's width
  (ieee80211_get_adjusted_he_cap); rtwb always sends 40/80.
- The HE GI/LTF and ER of RX rates in radiotap.

## Handoff (2026-12-08, after M4; harness on -current)

Start of a new session: read this file, `AGENTS.md`, and the memory
notes. Hardware rules in §2 are absolute.

**Verify the current state:**
`./t check && ./t build && ./t boot --trace --connect 2 && ./t tracecheck`,
then a light `./t bench --only obsd` (~3 min). Also `--scan 2`/`scancmp`,
`--monitor`/`chancmp`, `--updown 3`/`updowncmp` for regressions.
All of these run on the OpenBSD selected by `RTWB_OBSD`: `snapshot`
(default, -current of 2026-12-07, which has WPA3/SAE in net80211) or
`8.0` (the release, kept for comparison). Each version lives under
`vm/obsd/<version>/` (downloads, base/build/test images, `src/sys` for
`./t check`, `tftp-test/bsd`); `./t fetch` downloads and verifies a
version, then `./t make-base` installs it. Only one build VM runs at a
time (`./t build` shuts down the other version's).

**Resume here:** the "Paused 2026-12-08" paragraph under Next below:
WPA2 (sec_cam hardware keys) on the user's iPhone hotspot, then PMF,
then WPA3. Ask the user to open the iPhone's Personal Hotspot screen
before any test that needs it, and keep hotspot traffic to connect
tests and a few pings (their data plan).

**Done since M4 progress** (kept for the record):
1. rtw89's 2 s `track_work`. Step 1a: traffic
   stats + TP offload (FW_OFLD 0x20), interrupt-mitigation recalc on
   traffic-level change, periodic RA update, SAR; plus the beacon filter
   (FW_OFLD 0x1e at assoc/disassoc) and per-beacon RSSI offload (0x1f).
   The firmware rejects 0x1f/0x20 with ret 4 unless the beacon filter is
   on: check C2H done-ack return codes, not just H2C counts (Linux's
   are in the connect-h2c console's c2h kprobe lines). Step 1b done:
   coex WL status (btc_ntfy_wl_sta on traffic-level change: busy,
   direction, RSSI level, WLBUSY scoreboard, CXDRVINFO_ROLE, coex rerun).
   The idle ping phase never changes the traffic level, so connectcmp
   cannot show it; Linux's extra DRV_INFO/CX_POLICY there all come from
   LPS enter/leave (radio-state notify). Checked under bench traffic with
   a temporary print. Step 2 done: phy_stat_track (thermal, RSSI min
   and the 3 dB coex trigger), env monitor (IFS-CLM false alarms, 1.9 s
   windows) and DIG (PD threshold, CCK PD, SDAGC follow; no IGI on the
   8852B). The IFS-CLM trigger writes match Linux's exactly. Linux
   re-inits the env monitor on every LPS exit (rtw89_phy_dm_reinit),
   which zeroes ccx_period, so its idle DIG sees a 0 false-alarm ratio;
   ours sees the real one. The PD threshold is capped by the AP's RSSI
   either way. Step 3 done: DPK thermal track (DPD power scaling
   factor per path, R_DPD_BND); inputs checked with a temporary print,
   the values follow the thermal drift exactly as Linux's do. Step 4
   done: CFO track (IE01 FD CFO samples, crystal steps through the XTAL
   SI, DCFO compensation, the 250 ms timer while TX >= 100 Mbps). The
   decoded XTAL SI writes match Linux's (same offsets; SC_XI/XO
   0x44->0x59 in the same steps) and the DCFO values track Linux's.
   The laptop's crystal sits ~58 kHz off the AP at its efuse default.
   One light bench right after the port collapsed (0.1 Mbps, 25% ping
   loss from the idle phase on); its log was lost and three runs since
   were clean, so the CFO state (xcap, lock, mode) is now printed in
   every bench's link statistics. If a bad run recurs, check it first.
   Step 5 done: EDCCA threshold from RSSI (values match Linux's) and
   the BF monitor (inactive with this AP in both drivers). The port of
   track_work is complete: what is left out (beacon tracking and the
   LPS entry, which need LPS; TX path and antenna diversity; UL TB
   control, a no-op without HE trigger frames; rfkill, chanctx and MLO)
   is listed at rtwb_track_task. Light bench after step 5: 104/105 Mbps,
   0% loss, CFO's 250 ms mode active during the upload.
2. 40/80 MHz: done (2026-12-08), except an on-air station test. The
   set_channel bandwidth paths were already faithful ports; what was
   missing was the glue. Channels get net80211's 40/80 MHz flags from
   the world rules' maximum bandwidth. The HT capabilities gain
   rtw89's 20/40 MHz, SGI40 and DSSS/CCK40 (MCS 32 is left out).
   rtwb_bss_chan picks the BSS channel the way mac80211 does: the AP's
   HT/VHT operation, both sides' capabilities, every subchannel
   enabled. It does this at join, from the beacon, as mac80211 does
   before auth; at association it rechecks against what net80211
   negotiated. ic_updatechan retunes when the AP changes its HT width
   and pushes the new bandwidth to RA (IEEE80211_RC_BW_CHANGED). RA
   uses the channel width: MCS9 VHT mask, SGI40/SGI80, csi_bw.
   Verification: `./t trace-linux --wide` (Linux monitor on 36 HT40+,
   44 VHT80, 6 HT40+, then 1; vm/ref/traces/linux-wide.log) against
   `./t boot --trace --monitor --wide`, which uses a RTWB_DEBUG-only
   hook (link0 = 40 MHz, link1 = 80 MHz monitor; rtwb_monitor_width).
   `./t chancmp --wide` shows the same kinds of difference as the
   20 MHz chancmp (interrupt/ring bookkeeping, H2C counters, indirect
   RF reads, Linux's periodic track writes, TSSI/thermal measurements).
   With addresses that also differ at 20 MHz filtered out, nothing is
   left except TSSI alignment noise, so the 40/80 MHz BB/RF/MAC/TX
   power programming is Linux's write for write. Frames are received
   on all three wide channels. Stanford is 20 MHz only, and the one
   40 MHz AP nearby (GL-SFT1200-3af-5G, 36 HT40+) is WPA2. So the
   station path (rtwb_bss_chan, RA at 40/80) is untested on air
   until M5. Stanford connect, tracecheck and bench are unchanged
   (103/103 Mbps, RA bw 20).
   (A suspected monitor-mode RX gap on 5 GHz was a test artefact: the
   capture summary counted only frames with a signal, and most 5 GHz
   frames are ACK/CTS, which have no PHY status. Plain tcpdump sees
   ~680 frames/s on channel 36; the summary now counts all frames.)
3. Power save (LPS): done (2026-12-08). rtwb_ps.c ports rtw89 ps.c, the
   RPWM/CPWM handshake of mac.c and the LPS entry checks of core.c. For
   the 8852B with firmware 0.29.29.19 the deep power mode is clock
   gating (NO_LPS_PG), with no PCIe mode switch (low_power_hci_modes 0)
   and TX_WAKE for management frames. As with mac80211, LPS is allowed
   on an associated station with power save on; that is
   IEEE80211_F_PMGTON (`ifconfig rtwb0 [-]powersave`), on by default as
   for iwx, and toggling it takes effect without a reset. It enters
   below the MID traffic level every 100 ms (track_ps_work) and at the
   end of every 2 s track_work, which leaves LPS first. Every task that
   touches the chip leaves the deep power mode first, as the mac80211
   ops do. Verification: the LPS_PARM H2Cs (enter 0x1110100/0, leave
   0x1110000/0x600 with done ack) match Linux's exactly, every leave
   is acked, the RPWM writes (0x8005/0xa005, 0x5000/0x7000) are the
   ones in Linux's trace, and tracecheck is clean. Light bench:
   112/94 Mbps, 0% loss, idle RTT median 67 ms (Linux 60 ms; 3 ms
   before, when the radio never slept).
4. Default EDCA: done (2026-12-08). mac80211's ieee80211_set_wmm_default
   is ported (rtwb_set_wmm_default): DCF defaults at interface up and
   at disconnect, and QoS defaults when associating with a BSS without
   WMM parameters. Linux sends the USR_EDCA H2C in a few transient
   rounds as well (all-zero parameters at interface up, from
   BSS_CHANGED_ERP_SLOT before mac80211's defaults; the AP's parameters
   with the long slot just before the short-slot ones at association
   and again at disconnect); rtwb sends only the final values. These
   match Linux's exactly (0xa432 at up, the AP's at association,
   0xa438 at disconnect). The no-WMM path is untested on air (no such
   AP nearby).
5. Probe requests: done (2026-12-08). The firmware's probe requests now
   carry the HT capabilities and, on 5 GHz, the VHT capabilities, as
   mac80211's do (built with net80211's ieee80211_add_htcaps and
   _vhtcaps, so they match our association requests). Against Linux's:
   the same elements except HE, and the HT capabilities differ only in
   MCS 32, which rtwb leaves out. VHT is identical. Scan results
   unchanged.

**Paused 2026-12-08 (resume here):** WPA2/WPA3 on the user's iPhone
hotspot ("Pranav Phone", ch 149 VHT80, WPA2/WPA3 transition, MFP capable,
BIP-CMAC, SAE H2E advertised, HE). PSK only in vm/secrets/hotspot-psk
(gitignored; never commit or print it). Tiny traffic only over the
hotspot (user's data plan). The harness now selects the OpenBSD version
with RTWB_OBSD (default "snapshot" = -current of 2026-12-07 with WPA3,
kernel source openbsd/src 674bbb69; "8.0" = the release), each under
vm/obsd/<version>; `./t fetch` downloads and verifies a version. On the
snapshot everything checked matches 8.0: connect x2 0% loss, tracecheck
clean, scancmp/chancmp/updowncmp same as 8.0. Light benches (2 each,
interleaved): snapshot 113/93 and 115/113 Mbps down/up, idle RTT 67 ms;
8.0 113/113 and 116/110, idle RTT 58-66 ms; signal -51 dBm, TX/RX
173.3 Mbit/s on both. No difference beyond run-to-run noise.
Next steps: (1) WPA2: port rtw89 sec_cam (hardware CCMP keys) +
net80211 set_key/delete_key; record a Linux WPA2 reference connect to
the hotspot for the register allowlist; (2) PMF (IEEE80211_C_MFP);
(3) WPA3/SAE on the snapshot (H2E only in OpenBSD).

### Suspend/resume (2026-12-10)

As mac80211 without WoWLAN plus rtw89's PCI PM ops (`rtwb_activate`):
- QUIESCE is `ifconfig down`: deauth to the AP, the chip powers off;
  then a taskq barrier.
- SUSPEND/RESUME are rtw89_pci_suspend/_resume (8852B branch): the
  RSV_CTRL R_DIS_PRST and PCIE_INIT_CFG1 PERST/TRAIN keep bits, HCI LDO,
  and rtw89_pci_l2_hci_ldo's config space write. rtw89_pci_basic_cfg
  (ASPM/L1SS, TLP filter, completion timeout) is skipped, as at attach.
- WAKEUP brings an interface that was up back up, so it scans and
  reconnects.
- The chip is always off across the sleep, whatever the platform does
  with its power. OpenBSD's PCI layer restores the config header and MSI.

Testing: `./t boot --suspend N [--wpa]`.
- It connects, then runs N suspend/resume cycles. Each must reconnect
  and ping.
- Then one cycle with rtwb0 down: it must stay down and come up after.

The VM needed changes for S3, all only in suspend runs (Qemu `s3`):
- ICH9-LPC.disable_s3=0.
- A test-only `_PRW` on the card's injected ACPI node. OpenBSD suspends
  only with an ACPI wakeup device.
- AHCI and e1000e instead of virtio: OpenBSD's virtio drivers can't
  resume.
- No virtio-rng: viornd hung the resume.

The first suspend of a boot is a real S3, and QEMU resets the card on
waking. Later ones are usually aborted by QEMU ("acpi_sleep_pm failed"):
the drivers suspend and resume, but nothing is reset. The harness says
which happened.

Linux reference: `./t trace-linux --suspend` (real S3, "deep"), saved
as vm/ref/traces/linux-suspend.log and added to tracecheck's
allowlist. It adds one register, RSV_CTRL.

Results:
- Stanford: suspend x2-3 per boot, all reconnected (0-4 s after ssh
  was back) with 0% ping loss; the down cycle stayed down, and came up.
  Plain connect x2 unchanged. tracecheck clean.
- rtwb's suspend writes (RSV_CTRL, SDIO_CTRL, INIT_CFG1) equal Linux's.
  On resume they match too, except RSV_CTRL's read-back status bits.
- WPA2 hotspot, suspend x2: OK. The real S3 reconnected at once. After
  the aborted one, the iPhone ignored the first auth after our deauth;
  the retry joined (26 s). tracecheck clean, PSK in no log.

Review (own, plus an independent read-only reviewer agent), fixed in
d39b23e:
- `ifconfig up` could run between QUIESCE and SUSPEND (userland still
  runs while the kernel syncs). It would start the chip just before
  power-down, and WAKEUP would then skip init on a chip that lost
  power. Now RTWB_F_SUSPENDED makes rtwb_init a no-op until WAKEUP,
  which starts the interface if IFF_UP is set.
- If a later device fails SUSPEND, the kernel skips RESUME but still
  sends WAKEUP. WAKEUP now runs rtwb_pci_resume if RESUME didn't, so the
  PERST/TRAIN keep bits never stay set.
- Config space byte access: refuse offsets beyond pci_conf_size(). On
  amd64 without MCFG the legacy mechanism would alias 0xB48 or 0x719
  onto another function's offset 0x48 or 0x19. Skip the RMW when the
  read gives 0xffffffff.
- Still open: rtw89 writes 0xB48 (RST_MSTATE) as one config byte; rtwb
  does a dword RMW (OpenBSD has no byte-wide pci_conf_write). Bytes
  0xB49-B4B get back what was read. In the VM neither Linux's nor
  rtwb's 0xB48 access reaches vfio (traced: no config access there
  at all), so the write is unexercised in the VM; it is volatile.

Notes:
- Hibernation (ZZZ) is untested.
- After the real S3, net80211 answered the AP's leftover block-ack
  frames with ~37 DELBAs (reason "setup required") during the
  reconnect scan, while ic_bss still held the AP's address. That is
  net80211's normal reaction to frames under an agreement it no longer
  has; a plain down/up shows none.

**Next:**
1. HE phase 2 (see "HE progress"): HE HT Control/BSR in TX, then the
   smaller items. Throughput under HE can only be measured on an
   unmetered HE network (the user's home router).
2. M6: install and run on the laptop's real OpenBSD. INSTALL.md (no
   scripts, at the user's request): stock snapshot installed next to
   Alpine (shrink ext4 root, GPT A6 partition, GRUB chainloads
   \EFI\OpenBSD\BOOTX64.EFI after restoring GRUB's fallback copy), then
   GENERIC.MP + rtwb built on OpenBSD from upstream src at the
   snapshot's date. GENERIC.MP + rtwb (with the GPU drivers, without
   RTWB_DEBUG) was build-checked in the build VM on 2026-12-10, no
   warnings. Suspend/resume added before the install (2026-12-10).
   Install rehearsed end to end on 2026-12-10 in a UEFI VM (OVMF; NVMe
   disk with the laptop's GPT layout, GRUB on the ESP; that day's
   snapshot and upstream src 71bff18b plus rtwb). It found and fixed in
   INSTALL.md:
   - busybox sha256sum can't check OpenBSD's SHA256 format.
   - The disk prompt is "(W)hole disk MBR, whole disk (G)PT or (E)dit?
     [gpt]": the default erases the disk too.
   - Snapshot images have no SHA256.sig.
   - installboot now writes \EFI\OpenBSD\BOOTX64.EFI itself and prepends
     an "OpenBSD" boot entry to BootOrder. OpenBSD at securelevel 1
     can't write EFI variables, so the order is fixed from Linux with
     efibootmgr.
   - `make install` now updates /usr/share/relink/kernel and
     kernel.SHA256, so KARL relinks the custom kernel (the old "don't
     run sha256 -h" warning was wrong).
   Linux partitions unchanged byte for byte. GRUB → OpenBSD chainload
   works, and with the card passed through rtwb0 joined Stanford and
   pinged. Waiting for the user's results on real hardware.
3. Done: M5 on the hotspot (WPA2, PMF, WPA3) and HE phase 1.
4. Low value, not planned: LED (laptops usually have none wired to the
   chip; it would mean GPIO writes for nothing visible) and cfg80211
   beacon hints (lift passive-scan flags where APs are seen; matters
   little once the AP's country IE is applied).

**Beacon loss:** the firmware reports 60 missed beacons (BCNFLTR_RPT);
rtwb sends a directed probe as iwx/iwm do, and net80211's management
timer (now driven by `rtwb_watchdog`; before 2026-12-08 there was no
if_watchdog, so a lost auth/assoc frame hung the join forever) drops to
SCAN if the AP is gone.

**Tooling debt:** `tools/genregs.py` no longer reproduces the committed
`if_rtwbreg.h` (earlier hand fixes, e.g. RTW89_COEX_BT_DEVINFO_WORK_PERIOD
in seconds, and macros only referenced through other macros are dropped).
Add new definitions by hand until it is fixed.

**Not ported yet** (Linux does these, we don't): IPS (rtw89 enters it
only with no interface up; rtwb powers the chip off instead), LED, the
HE items listed under "HE progress", cfg80211 beacon hints. Not needed: BAR
on TX failure (mac80211 sends one only when the driver reports
IEEE80211_TX_STAT_AMPDU_NO_BACK, which rtw89 never does). Coex runs;
its BT-enabled state depends on how many BT scoreboard C2Hs arrive
before radio-off (same logic as rtw89).

**Known deviations:** TX A-MPDU on open networks (approved, see M4);
the rest are conservative: no probes on passive/DFS channels; channel
flags stay world after a country switch; regdb country list frozen at
port time. The interrupt handler
always claims the interrupt (fine with MSI).

## 7. Risks and open questions

- **VFIO quirks**: some Realtek PCIe devices misbehave after reset in
  passthrough. Mitigation: FLR is supported; fallback is host reboot.
- **Calibration / PHY complexity** is the bulk of rtw89 8852B code. Porting
  verbatim and diffing against the trace is the mitigation; reinventing it
  is not an option (both for safety and correctness).
- **net80211 limits**: VHT/Tx-aggregation maturity to be verified. Not a
  blocker for the 173 Mbps campus link. The early "no 11ax" assumption
  was wrong for OpenBSD 8.0: net80211 has HE station support (HE
  capabilities/operation parsing, IEEE80211_MODE_11AX, ieee80211_add_hecaps
  in probe and association requests), though no in-tree driver enables
  it yet (qwx/qwz don't). rtwb now uses it (see "HE progress"); its
  gaps (one capability set for both bands, HE capabilities sent to
  non-HE APs, no PPE thresholds or MU EDCA kept) are handled or listed
  there.
- **Firmware/version coupling**: firmware H2C formats change across
  versions. Pin one firmware version and port the matching rtw89 revision.
- **Campus MAC registration**: driver must use the efuse MAC (no
  randomization) so the network recognizes the device.
