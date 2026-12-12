# RTL8852BE OpenBSD Driver — Plan

Agreed 2026-12-07; a living document, updated as facts change. Start of a
new session: read this file, `AGENTS.md` and the memory notes. The
hardware rules in §2 are absolute.

## Status (2026-12-11)

`rtwb(4)` works in the VM test platform with the laptop's real card:

| Area | State |
|---|---|
| Open network (Stanford) | Connects. ~115/107 Mbps down/up, at Linux's speed (M4) |
| WPA2 / PMF / WPA3-SAE | Work on the phone hotspot, hardware CCMP (M5); WPA2+PMF on the home AP (its WPA3 has no hash-to-element, which OpenBSD needs) |
| 802.11ax (HE) | Associates in HE, HE-MCS 11 2SS 80 MHz at home; HT Control/BSR in TX and MU EDCA ported; two minor items not planned (§7 "HE") |
| Home network (HE80, WPA2+PMF) | With driver TX A-MSDU: ~740-756 down / 373 (1 stream) and 551 (4 streams) up Mbps vs Linux ~640-830 / ~600-800; 90 min soak clean (§7 "Home network", "Driver TX A-MSDU") |
| Single-stream upload | Below Linux, much more so on busy air (100-150 vs 670 Mbps one evening). Diagnosed as OpenBSD's TCP: UDP from rtwb reaches 600-700 Mbps (§7 "Evening re-measurement") |
| 40/80 MHz, power save, track_work | Done (M4) |
| Suspend/resume | Done; tested in the VM, including a real S3 (§7 "Suspend/resume") |
| Install on the laptop (M6) | INSTALL.md, rehearsed end to end in a UEFI VM; waiting for the user's run |
| Test platform | Rebuilds from an empty `vm/` (TESTING.md); three networks (`RTWB_NET`: stanford, home, hotspot) |

Next steps are in §8; deviations from Linux and open items in §9.

## 1. Goal and scope

A native OpenBSD driver for the laptop's Realtek RTL8852BE
(PCI `10ec:b852`, Lenovo subsystem `17aa:4853`, host slot `0000:2b:00.0`).

Priorities, in order:

0. **Never damage the hardware** (§2). This overrides everything below.
1. **It works**: reliable scan, connect, roam/reconnect.
2. **It is fast**: the target is Linux `rtw89` throughput on the same
   network (~100 Mbps measured by the user; FreeBSD gets ~20 Mbps).
3. **Code quality**: clean, idiomatic OpenBSD kernel code. Pragmatic, not
   slop.

Scope: personal laptop use only; no upstreaming. Networks that must work:

| Network | Security | Milestone |
|---|---|---|
| "Stanford" (campus) | Open, MAC registration | First target (M3, M4) |
| Home / phone hotspot | WPA2-PSK (CCMP) | Required, after speed work (M5; home AP tested 2026-12-11) |

Added later at the user's request: 802.11ax (HE) and WPA3; suspend/resume
(done 2026-12-10). Out of scope for now: 802.1X/eduroam, Bluetooth (a
separate USB function), AP mode. Any of these can be revisited.

## 2. Hardware safety rules

The laptop has exactly one WiFi chip. Bricking it ≈ bricking the laptop.

Hard rules:

- **Never write efuse.** It is one-time-programmable and holds the MAC,
  calibration and board data. Efuse is read-only for us; no code path that
  issues an efuse write command may exist in the driver.
- **Never touch flash** of any kind (none is expected on this chip; the
  firmware is loaded into RAM on every power-up).
- **Only Realtek's stock firmware blob**, unmodified, from linux-firmware
  (`rtw89/rtw8852b_fw*.bin`), version matched to the code we port.
- **TX power and regulatory limits ≤ what Linux rtw89 uses** for the same
  channel/country. Power tables are ported verbatim, never hand-tuned
  upward.
- **No improvised register writes.** PHY/RF/MAC init sequences are ported
  faithfully from rtw89. The Linux MMIO trace (§5.3) is the allowlist:
  `./t tracecheck` flags any write Linux never makes. Each exception must
  cite the rtw89 code that writes it (one so far, see M3).
- **When unsure whether something is persistent or risky, don't do it —
  ask.**

Why the test setup is itself safe:

- The card runs inside a VM behind the IOMMU (VFIO), so a buggy driver
  cannot DMA into host memory.
- The card supports PCIe Function Level Reset; QEMU resets it on VM start
  and stop, returning it to its power-on state.
- Realistic worst case: the card wedges and needs a host reboot (full
  power cycle). Nothing in our process writes persistent state on the
  chip. The one exception found, always-on regulator trims, is
  described under M2; tracecheck now guards it.

## 3. Facts established

- Host: Alpine Linux, i5-1235U (12 threads), 23 GiB RAM, VT-d active,
  `/dev/kvm` and `qemu-system-x86_64` present.
- The WiFi card is **alone in its IOMMU group** and supports `flr` and
  `bus` reset, so VFIO passthrough is clean.
- The host has wired ethernet (`eth0`), so passing the card to a VM does
  not cut its connectivity.
- Campus network as seen by Linux rtw89: 5 GHz, channel 36, **20 MHz**,
  open (no RSN IE), link rate **VHT MCS8, 2 spatial streams, short GI =
  173.3 Mbps**, signal ~-57 dBm.
- So speed comes from **2x2 MIMO + A-MPDU aggregation + short GI**, not
  from 11ax or wide channels. 2x2 HT at 20 MHz tops out at 144 Mbps PHY;
  VHT gives 173 Mbps.
- net80211 has VHT and TX A-MPDU (iwm/iwx work), and also HE station
  support (see "HE"). Confirmed by M4/HE.
- The campus network drops TCP from WiFi clients to wired hosts, but
  passes host → WiFi. The benchmark is built on that (§5.4).
- OpenBSD has **no loadable kernel modules**: every driver change means a
  kernel rebuild and reboot. The test loop is designed around that.
- Firmware used by Linux and rtwb: `rtw8852b_fw-2.bin`, 0.29.29.19. Chip:
  CV 1, ACV 1, RFE 1, 2T2R, MAC d0:39:57:bc:70:c5.
- The laptop's ACPI limits WiFi TX power through its SAR methods (RWRD):
  19 dBm on 2.4 GHz, 15 dBm on 5 GHz. The test VMs get these methods
  through an injected SSDT (`tools/rtwbt/sarssdt.py`).
- The phone hotspot ("Pranav Phone"): ch 149, VHT80, WPA2/WPA3
  transition, MFP capable, BIP-CMAC, SAE H2E advertised, HE. It goes
  over the user's cellular data plan, so tests on it stay tiny. The PSK
  is only in `vm/secrets/hotspot-psk` (gitignored; never commit or
  print it).
- The home AP ("NETGEAR63", `RTWB_NET=home`): ch 157, HE 80 MHz,
  WPA2/WPA3 transition, MFP capable, signal -27 to -30 dBm in the VM.
  Its SAE has no hash-to-element, so OpenBSD can't do WPA3 on it. The
  host's ethernet is on the same LAN, so benches there measure WiFi
  directly and may be heavy. The PSK is only in `vm/secrets/home-psk`.
- OpenBSD's TCP is NewReno and grows the congestion window per ACK, not
  per byte acknowledged. That limits single-stream upload on a lossy
  link (§7 "Evening re-measurement"); it is outside the driver.

## 4. Driver architecture

A native OpenBSD driver on net80211, structured like `iwx(4)`. No LinuxKPI
shim: that shim is the likely reason FreeBSD is slow, and it fights
OpenBSD's model. Chip logic is ported from Linux `rtw89` (dual BSD/GPL).
Name: `rtwb(4)` (device `rtwb0`).

Layers, bottom to top:

1. **PCI / DMA**: BAR mapping, TX rings (per AC + management + firmware
   command ring), RX rings, buffer descriptors, interrupts and
   mitigation, power states (ASPM/LPS as rtw89 does them).
2. **Firmware / MAC**: firmware download, H2C (host→chip) commands and
   C2H (chip→host) events, MAC init, efuse **read**, MAC address,
   port/role configuration, hardware crypto keys (CCMP).
3. **PHY / RF / BB**: init tables, channel switching, TX power tables,
   calibration. Mostly data tables plus sequencing; ported as verbatim
   as possible. The highest-risk layer, and the one most checked against
   the Linux trace.
4. **net80211 glue**: attach, scan, state machine (auth/assoc/run),
   HT/VHT/HE capabilities, Block Ack sessions (RX reordering, TX
   aggregation), rate reporting, ifmedia, key install.

Design decisions:

- **Let the firmware do the work it already does**: rate adaptation and
  calibration run in firmware on this chip. Rates are reported from C2H
  events rather than by net80211's software rate control. Less code,
  better speed.
- **Hardware crypto** for CCMP, as in rtw89, so WPA2 costs no CPU.
- **One chip, one variant**: only the 8852B code paths are ported. The
  rtw89 multi-chip abstraction (chip_info ops tables) is flattened where
  it adds nothing, but data tables keep rtw89's layout so they can be
  diffed and refreshed against upstream.
- The driver lives in this repo (`sys/dev/pci/if_rtwb*`, `rtwb_*.c`,
  `files.rtwb`) and is overlaid onto an OpenBSD `sys/` tree at build
  time.

## 5. Test platform

Requirement: the agent iterates autonomously and quickly, with no reboots
of the laptop and no human in the loop. Setting it all up from an empty
`vm/` is in TESTING.md.

### 5.1 Components

- **Build VM** (OpenBSD, no card): holds the OpenBSD source tree and
  builds kernels. It always runs a known-good kernel, so a broken driver
  never breaks the build environment. The test kernel is GENERIC.MP +
  rtwb + RTWB_DEBUG, minus the GPU drivers (half the size, faster TFTP
  boot).
- **Test VM** (OpenBSD, card passed through with `vfio-pci` behind a PCIe
  root port, as on the laptop): PXE-boots the freshly built kernel from
  QEMU's TFTP server. Its disk is a disposable overlay, so every run
  starts from the same clean state. The test template gets the stock
  firmware in `/etc/firmware`, decompressed from the host's
  linux-firmware and sha256-stamped.
- **Linux reference VM**: the host's own kernel and stock rtw89 in a tiny
  RAM-only initramfs, card passed through; it records the reference
  traces (§5.3).
- **Host scripts** (`./t`, `tools/rtwbt/`): orchestrate everything. Serial
  consoles of all VMs go to log files. Management traffic uses a separate
  NIC (virtio, or e1000e in suspend runs), so ssh never depends on the
  driver under test.
- **Card helper** (`tools/rtwb-vfio`, installed by `tools/host-setup.sh`):
  the only root part. It moves the card between Linux rtw89 and vfio-pci
  and raises the memlock limit; it never writes to the device. The card
  stays on vfio-pci between runs; `./t host-restore` gives it back to
  Linux.
- **OpenBSD version**: `RTWB_OBSD` selects `snapshot` (the default,
  -current, which has WPA3/SAE in net80211) or `8.0` (the release, kept
  for comparison). Each lives under `vm/obsd/<version>/` (downloads,
  base/build/test images, `src/sys` for `./t check`, `tftp-test/bsd`).
  Only one build VM runs at a time.
  - The switch to the snapshot was made on 2026-12-08, with -current of
    2026-12-07 (kernel source openbsd/src 674bbb69).
  - On it, everything checked matched 8.0: connect x2 0% loss,
    tracecheck clean, scancmp/chancmp/updowncmp the same.
  - Light benches, 2 each, interleaved:

    | | Down/up, run 1 (Mbps) | Down/up, run 2 (Mbps) | Idle RTT |
    |---|---|---|---|
    | snapshot | 113/93 | 115/113 | 67 ms |
    | 8.0 | 113/113 | 116/110 | 58-66 ms |

    Signal was -51 dBm and TX/RX 173.3 Mbit/s on both. No difference
    beyond run-to-run noise.

### 5.2 Commands

The loop is `./t check` (seconds), `./t build` (~13 s incremental),
`./t boot --trace ...` (~1 min), then a compare command.

| Command | What it does |
|---|---|
| `./t fetch` | Download and verify the selected OpenBSD's sets and kernel source, and the Linux rtw89 source (signatures checked on the host) |
| `./t make-base` | One-time unattended OpenBSD install into `vm/obsd/<version>/base.qcow2` (~2 min); generates the harness ssh key |
| `./t check` | Compile-check the driver on the host against the OpenBSD headers |
| `./t build` | Sync `sys/` into the build VM, incremental kernel build (~1.5 min the first time) |
| `./t boot [--stock] [--no-card] [--trace] [--shell]` | Boot the test VM with the card, show attach and pcidump (~21 s) |
| `./t boot --connect N [--wpa3]` | N × scan, auth, assoc, DHCP, 20 pings over the air (5 on the hotspot), down; WPA2 (+PMF) on a WPA network, `--wpa3` for SAE |
| `./t boot --updown N`, `--scan N`, `--monitor [--wide]`, `--suspend N` | The other scripted scenarios |
| `./t boot --soak MIN [--soak-quiet]` | Stay associated MIN minutes with light traffic and broadcast probes (TESTING.md) |
| `./t trace-linux [mode] [--save]` | The same scenario under stock Linux rtw89, every MMIO and config access recorded |
| `./t tracecheck` | Last test trace against the Linux allowlist, plus the regulator trim check |
| `./t updowncmp`, `scancmp`, `chancmp [--wide]`, `connectcmp [--wpa\|--wpa3]` | Last test trace against Linux's, write by write or H2C by H2C |
| `./t bench [--full] [--rounds N] [--only obsd\|linux] [--udp] [--cpu]` | Interleaved A/B throughput, rtwb vs Linux (§5.4) |
| `./t host-restore` | Give the card back to Linux rtw89 (host WiFi reconnects by itself) |
| `./t build-down` | Shut down the build VM |

Commands that join a network take `--net stanford|home|hotspot`
(default `RTWB_NET`, else stanford; `config.NETWORKS`). tracecheck and
the compare commands must use the same network as the boot they check.

Kernel panics drop into ddb, which dumps a backtrace over serial; then
the VM is killed.

### 5.3 Linux reference traces (differential testing)

The Linux reference VM runs with QEMU's VFIO BAR mmap disabled
(`x-no-mmap=on`) and the VFIO region and config trace events on, so
**every MMIO read and write rtw89 performs is logged** with offset, size
and value. The same trick traces our driver in the test VM. Uses:

- Debugging: diff our register sequence against Linux's at each stage
  (power-on, firmware download, MAC init, channel switch, connect).
- Safety: Linux's set of written registers is the allowlist (§2).
- Ground truth when the rtw89 source is ambiguous (which code path runs
  for this exact chip/board/efuse).

The scripted Linux scenarios use the same timing and channel order as the
matching `./t boot` ones, so traces line up. The connect, scan and WPA
scenarios also record H2C/C2H contents through kprobes
(`rtw89_h2c_tx`, `rtw89_fw_c2h_irqsafe`). `--save` keeps a completed run
in `vm/ref/traces/<name>.{log,console}`:

| Mode | Reference | Used by |
|---|---|---|
| `--probe-only` | linux-probe | tracecheck (also the trim check's baseline) |
| (none: connect) | linux-NET-connect | tracecheck, connectcmp |
| `--updown` | linux-updown | tracecheck, updowncmp |
| `--suspend` | linux-NET-suspend | tracecheck |
| `--scan` | linux-scan | scancmp |
| `--monitor`, `--wide` | linux-monitor, linux-wide | chancmp |
| `--wpa`, `--pmf`, `--wpa3` | linux-NET-wpa, linux-NET-pmf, linux-NET-wpa3 | tracecheck, connectcmp |

NET is the network (`linux-home-pmf`). Names before the network
registry (2026-12-11) were linux-connect-h2c, linux-suspend, linux-wpa,
linux-wpa-pmf and linux-wpa3. linux-connect and linux-connect-2
(earlier recordings of the connect scenario, before the kprobes and the
SAR SSDT) were used too where they existed. The first reference trace
(2026-12-07) had ~38k reads, ~31k writes and 2951 distinct registers;
the full set now allows 2961.

### 5.4 Throughput measurement

`./t bench [--rounds N] [--full] [--only obsd|linux] [--udp] [--cpu]`:
- The host connects to `nc -l` listeners in the guest and measures on its
  own side.
- `--udp` (rtwb only) adds 10 s of UDP from the guest at full speed: the
  upload capacity of driver and air without TCP. `--cpu` shows the
  guest's per-CPU load and busy kernel threads.
- The OpenBSD test VM and the Linux reference VM (untraced) alternate, so
  time-of-day load on the campus network cancels out. The target is a
  ratio, not an absolute number.
- It also prints the sender's TCP_INFO, net80211/TCP counters, vmstat,
  and rtwb's link statistics: RX MCS/NSS/GI histogram, MPDUs per PPDU,
  TX status, crypto counts, CFO state (printed on `down` with
  RTWB_DEBUG).

Traffic budget (Stanford; at home heavy runs are fine): the campus
network is shared, so the default run is light: one stream down and
one up, 10 s each, 1 round (~300 MB per driver at full speed), and
each run reports the traffic it moved. `--full` adds 4 parallel
streams each way; use it and more rounds only when a decision
depends on them, not as a routine regression check. For diagnosis prefer
the link statistics and single short runs.

Metrics (the user's list, SOME_METRICS.md):
- Each run pings the guest from the host, 5/s: 10 s idle (latency,
  jitter, loss) and during each phase's steady part (latency under
  load).
- The link line compares signal (mac80211's "signal avg" vs rtwb's same
  average of the same per-frame value), TX rate (RA report) and RX rate
  in Mbit/s.
- SNR is rtwb's only: Alpine's rtw89 has no debugfs.
- Coverage consistency needs the real laptop moved around (M6).

Single-stream throughput varies a lot run to run on this network (same
rtwb build: 65/68, then 87/80 Mbps down/up, an hour apart). Judge
changes over several interleaved rounds, never single runs.

`./t bench --net hotspot`: the host can't reach a guest behind the phone,
so the guest downloads 20 MB from, and uploads 10 MB to, a public speed
test server over HTTPS, ~30 MB per driver.

Superseded early ideas: a public CDN speed endpoint (Cloudflare `__down`
refuses curl's user agent; host upload baseline 85–108 Mbps via `__up`)
and iperf3 from the guest to the host (the campus network blocks
WiFi → wired).

## 6. Milestones

| # | Milestone | Done when | State |
|---|---|---|---|
| M0 | Test platform | Stock OpenBSD kernel in the test VM sees the card in `pcidump`; Linux reference trace recorded; `./t host-restore` returns the card cleanly | Done 2026-12-07 |
| M1 | Attach + firmware | Driver attaches, powers on the chip, loads stock firmware, firmware answers H2C, efuse MAC matches Linux | Done 2026-12-07 |
| M2 | Scan | `ifconfig rtwb0 scan` lists nearby APs on 2.4 and 5 GHz | Done 2026-12-08 |
| M3 | Connect | Joins "Stanford", DHCP lease, ping and HTTP work; survives reconnect | Done 2026-12-08 |
| M4 | Speed | 2x2 HT/VHT, short GI, RX reordering + TX A-MPDU, hardware rate control; throughput near Linux in interleaved A/B | Done 2026-12-08 |
| M5 | WPA2-PSK | Hardware CCMP; connects to home/hotspot WPA2 networks | Done 2026-12-09 (with PMF, WPA3); home AP 2026-12-11 |
| M6 | Install on host | Instructions/build for running the driver on the laptop's real OpenBSD install | INSTALL.md rehearsed; waiting for the user |

## 7. Progress log

### M0 (2026-12-07): test platform

- The OpenBSD test VM sees the card behind a PCIe root port; the stub
  `rtwb0` attached (no hardware access).
- The Linux reference VM fully works through passthrough: 5 GHz ch36,
  VHT-MCS7 2SS, DHCP, 0% ping loss.
- The card moves host ↔ VM repeatedly without issues; host WiFi
  recovers.

### M1 (2026-12-07): attach + firmware

`rtwb0: CV 1, ACV 1, RFE 1, 2T2R, firmware 0.29.29.19, address d0:39:57:bc:70:c5`

Probe sequence, in rtw89 order (`rtw89_chip_info_setup`):
1. Power on.
2. Load `rtw8852b_fw-2.bin` (MFW container, cut-1 NORMAL_CE image).
3. Partial init: HCI DMA, DLE in firmware-download layout, H2C flow
   control, PCIe PHY/MAC pre-init, all 9 DMA rings.
4. Firmware download over the CH12 H2C ring (header + 3 sections, 165
   packets); the firmware reports `WCPU_FW_INIT_RDY`.
5. Efuse parse; GET_FEATURE over the H2C/C2H registers (firmware answers
   2T2R).
6. Power off.

Verified:
- tracecheck: every register written is one Linux writes.
- The full write sequence equals Linux's probe trace except for DMA ring
  addresses and Linux's rfkill GPIO setup at the end (not ported).
- Repeatable across consecutive boots, traced and untraced.

`tools/genregs.py` (register definitions from rtw89's headers) gained
multi-line macros and implicitly numbered enums.

### M2 (2026-12-07): receive

- Full `rtw89_mac_init` port: sys_init, DLE/HFC in SCC mode, DMAC and
  CMAC init, IMRs, PCIe post-init, firmware offload config H2C. The
  mac_init write segment matches Linux's interface-up write for write
  (436/436).
- Full bring-up: PHY tables, coex init, DM init, RFK (DACK/RCK/RX DCK/
  IQK/DPK/TSSI), interface up/down, MSI interrupts, RX/RPQ rings, C2H
  dispatch (every init H2C that requests an ack is acked, ret 0), vif
  setup, set_channel on 2.4 and 5 GHz, per-channel TX power registers.
- Monitor mode on hardware: beacons and data from Stanford, eduroam,
  Stanford Visitor and others on ch1/6/36/149..., with radiotap
  rate/channel/RSSI. A stress test of channel switches plus up/down is
  clean.
- TX power registers (byrate, limits, RU limits, txpwr_diff) are identical
  to Linux's on every channel compared (regulatory domain WW, as Linux's
  in the VM).
- ACPI SAR (rtwb_sar.c: RWRD/RWSI/RWGS of the card's node; 19/15 dBm caps
  as on bare metal).
- Regulatory (rtwb_regd.c): the efuse country, else the AP's Country
  element after association (an ic_recv_mgmt hook), back to world on
  disconnect. The channel list comes from cfg80211's world domain. With
  regd forced to US on ch36 (a temporary hook), the limit registers
  equal Linux's post-association values, with SAR (0x1e) and without
  (0x27).

**Regulator trim incident.** An early stub assumed "no factory power
calibration", so the driver wrote rtw89's uncalibrated-chip regulator
trims (SPS `0x200`, HCI LDO `0x7a`).
- These are rtw89's own values for other 8852B units, so nothing was out
  of spec.
- But the registers are always-on and persist until the laptop is fully
  powered off.
- Fixed by porting `rtw8852bx_phycap_parsing_power_cal`.
- tracecheck now also compares the regulator register's power-up value
  with Linux's, and fails until a cold power-off clears any drift.
- The drift cleared after the user's cold power-off.

### M3 (2026-12-08): scan and connect

Scanning:
- Coex runtime (BT scoreboard/reports, TDMA reports, reruns).
- TSSI alignment (`_tssi_alimentk`), deferred while the driver was
  receive-only because it sends PMAC test packets; final ALIM/PA_K values
  equal Linux's.
- Hardware scan offload integrated with net80211 (iwx-style).
- `ifconfig rtwb0 scan` lists Stanford/eduroam/Stanford Visitor on 2.4
  and 5 GHz. Scan firmware commands: same count, order and channel list
  as Linux.
- Deliberately stricter than rtw89: no probe requests on passive/no-IR/
  DFS channels (rtw89 lets the firmware probe there after hearing a
  beacon), and none in passive scans.

Connect:
- `./t boot --trace --connect N` passes (0% loss, 6 ms avg).
  `./t connectcmp` against linux-connect-h2c: the core join sequence is
  identical.
- After association, TX power limits equal Linux's with the SAR caps
  (d2f0=0x1e001e, d318=0x1e1e001e, d344=d34c=0x1e).
- Firmware RA picks VHT MCS6–8 NSS2; RSSI −58..−61 dBm (Linux −57..−59).
- tracecheck's one source-cited exception: R_DPK_CFG3 (BB 0x80c0),
  written by `_dpk_pas_read()` from `_dpk_agc()` only when the measured
  gain-loss index is 0, a branch the Linux runs never hit. New exceptions
  need the same justification.

### M4 (2026-12-08): speed

| Mbps, median of 3 interleaved | down x1 | down x4 | up x1 | up x4 |
|---|---|---|---|---|
| rtwb before M4 | 42 | 43 | 35 | 38 |
| rtwb after steps 1-3 below | 115 | 114 | 99 | 110 |
| Linux rtw89 (same VM setup) | 124 | 120 | 94 | 110 |

(From 3 `--full`-style rounds, ~4 GB; don't repeat that routinely.)

What closed the gap, in order of effect:
1. TX A-MPDU: net80211 TX Block Ack, plus rtw89's aggregation fields in
   the TX descriptor and the RA aggregation limit.
   - On open networks net80211 refuses TX aggregation (aggr-inject
     policy); rtwb requests the BE session itself there, as Linux does.
   - The user approved this deviation; it lives in
     `rtwb_tx_open_addba()`.
   - Setting `IEEE80211_C_TX_AMPDU` also enabled WMM/QoS in net80211
     (before, rtwb associated without it).
2. HT capabilities: SM power save "disabled" (mac80211 fills it in). The
   0 rtwb sent meant static SMPS, so the AP sent one spatial stream.
3. RX: frames go to the stack once per ring poll. The per-PPDU "parse phy
   sts failed" console flood (debug-only in rtw89) is gone.

First metrics: signal matched Linux (-57 vs -57 dBm). Idle RTT was 3 ms vs
Linux's 60 ms, because rtwb had no LPS yet and mac80211's power save
wakes per beacon. Loaded RTT p50 was ~20 ms vs ~70 ms (Linux queues
more).

Then, in order:

1. **rtw89's 2 s `track_work`** (complete; what is left out is listed at
   `rtwb_track_task`: beacon tracking and the LPS entry, which need LPS;
   TX path and antenna diversity; UL TB control, a no-op without HE
   trigger frames; rfkill, chanctx and MLO).
   - Step 1a: traffic stats + TP offload (FW_OFLD 0x20),
     interrupt-mitigation recalc on traffic-level change, periodic RA
     update, SAR; plus the beacon filter (FW_OFLD 0x1e at
     assoc/disassoc) and per-beacon RSSI offload (0x1f).
     - The firmware rejects 0x1f/0x20 with ret 4 unless the beacon filter
       is on.
     - Lesson: check C2H done-ack return codes, not just H2C counts.
       Linux's are in the connect-h2c console's c2h kprobe lines.
   - Step 1b: coex WL status (btc_ntfy_wl_sta on traffic-level change:
     busy, direction, RSSI level, WLBUSY scoreboard, CXDRVINFO_ROLE, coex
     rerun).
     - The idle ping phase never changes the traffic level, so connectcmp
       cannot show it; it was checked under bench traffic with a
       temporary print.
     - Linux's extra DRV_INFO/CX_POLICY in that phase all come from LPS
       enter/leave (radio-state notify).
   - Step 2: phy_stat_track (thermal, RSSI min and the 3 dB coex
     trigger), env monitor (IFS-CLM false alarms, 1.9 s windows) and DIG
     (PD threshold, CCK PD, SDAGC follow; no IGI on the 8852B).
     - The IFS-CLM trigger writes match Linux's exactly.
     - Linux re-inits the env monitor on every LPS exit
       (rtw89_phy_dm_reinit), which zeroes ccx_period, so its idle DIG
       sees a 0 false-alarm ratio; ours sees the real one. The PD
       threshold is capped by the AP's RSSI either way.
   - Step 3: DPK thermal track (DPD power scaling factor per path,
     R_DPD_BND). Inputs checked with a temporary print; the values follow
     the thermal drift exactly as Linux's do.
   - Step 4: CFO track (IE01 FD CFO samples, crystal steps through the
     XTAL SI, DCFO compensation, the 250 ms timer while TX >= 100 Mbps).
     - The decoded XTAL SI writes match Linux's (same offsets; SC_XI/XO
       0x44->0x59 in the same steps), and the DCFO values track Linux's.
     - The laptop's crystal sits ~58 kHz off the AP at its efuse default.
     - One light bench right after the port collapsed (0.1 Mbps, 25% ping
       loss from the idle phase on). Its log was lost and three runs
       since were clean, so the CFO state (xcap, lock, mode) is now
       printed in every bench's link statistics. If a bad run recurs,
       check it first.
   - Step 5: EDCCA threshold from RSSI (values match Linux's) and the BF
     monitor (inactive with this AP in both drivers). Light bench after
     it: 104/105 Mbps, 0% loss, CFO's 250 ms mode active during the
     upload.
2. **40/80 MHz.** The set_channel bandwidth paths were already faithful
   ports; what was missing was the glue.
   - Channels get net80211's 40/80 MHz flags from the world rules'
     maximum bandwidth.
   - The HT capabilities gain rtw89's 20/40 MHz, SGI40 and DSSS/CCK40
     (MCS 32 is left out).
   - rtwb_bss_chan picks the BSS channel the way mac80211 does: the AP's
     HT/VHT operation, both sides' capabilities, every subchannel
     enabled. It does this at join, from the beacon, as mac80211 does
     before auth, and at association rechecks against what net80211
     negotiated.
   - ic_updatechan retunes when the AP changes its HT width and pushes
     the new bandwidth to RA (IEEE80211_RC_BW_CHANGED). RA uses the
     channel width: MCS9 VHT mask, SGI40/SGI80, csi_bw.
   - Verification: `./t trace-linux --wide` (Linux monitor on 36 HT40+,
     44 VHT80, 6 HT40+, then 1) against `./t boot --trace --monitor
     --wide`, which uses a RTWB_DEBUG-only hook (link0 = 40 MHz,
     link1 = 80 MHz monitor; rtwb_monitor_width).
     - `./t chancmp --wide` shows the same kinds of difference as the
       20 MHz chancmp: interrupt/ring bookkeeping, H2C counters,
       indirect RF reads, Linux's periodic track writes, TSSI/thermal
       measurements.
     - With the addresses that also differ at 20 MHz filtered out,
       nothing is left except TSSI alignment noise. So the 40/80 MHz
       BB/RF/MAC/TX power programming is Linux's, write for write.
     - Frames are received on all three wide channels.
   - The station path at 40/80 MHz was first tested on air in M5 (the
     hotspot is VHT80). Stanford is 20 MHz only, and the one 40 MHz AP
     nearby (GL-SFT1200-3af-5G, 36 HT40+) is WPA2. Stanford connect,
     tracecheck and bench were unchanged (103/103 Mbps, RA bw 20).
   - A suspected monitor-mode RX gap on 5 GHz was a test artefact: the
     capture summary counted only frames with a signal, and most 5 GHz
     frames are ACK/CTS, which have no PHY status. Plain tcpdump sees
     ~680 frames/s on channel 36; the summary now counts all frames.
3. **Power save (LPS).** rtwb_ps.c ports rtw89 ps.c, the RPWM/CPWM
   handshake of mac.c and the LPS entry checks of core.c.
   - For the 8852B with firmware 0.29.29.19 the deep power mode is clock
     gating (NO_LPS_PG), with no PCIe mode switch (low_power_hci_modes 0)
     and TX_WAKE for management frames.
   - As with mac80211, LPS is allowed on an associated station with power
     save on: IEEE80211_F_PMGTON (`ifconfig rtwb0 [-]powersave`), on by
     default as for iwx; toggling it takes effect without a reset.
   - It enters below the MID traffic level every 100 ms (track_ps_work)
     and at the end of every 2 s track_work, which leaves LPS first.
     Every task that touches the chip leaves the deep power mode first,
     as the mac80211 ops do.
   - Verification: the LPS_PARM H2Cs (enter 0x1110100/0, leave
     0x1110000/0x600 with done ack) match Linux's exactly, every leave
     is acked, the RPWM writes (0x8005/0xa005, 0x5000/0x7000) are the
     ones in Linux's trace, and tracecheck is clean.
   - Light bench: 112/94 Mbps, 0% loss, idle RTT median 67 ms (Linux
     60 ms; 3 ms before, when the radio never slept).
4. **Default EDCA.** mac80211's ieee80211_set_wmm_default is ported
   (rtwb_set_wmm_default): DCF defaults at interface up and at
   disconnect, QoS defaults when associating with a BSS without WMM
   parameters.
   - Linux also sends the USR_EDCA H2C in a few transient rounds:
     all-zero parameters at interface up, from BSS_CHANGED_ERP_SLOT
     before mac80211's defaults; and the AP's parameters with the long
     slot just before the short-slot ones, at association and again at
     disconnect.
   - rtwb sends only the final values, which match Linux's exactly
     (0xa432 at up, the AP's at association, 0xa438 at disconnect).
   - The no-WMM path is untested on air (no such AP nearby).
5. **Probe requests.** The firmware's probe requests now carry the HT
   capabilities and, on 5 GHz, the VHT capabilities, as mac80211's do.
   They are built with net80211's ieee80211_add_htcaps and _vhtcaps, so
   they match our association requests. Against Linux's: the same
   elements except HE; the HT capabilities differ only in MCS 32, which
   rtwb leaves out, and VHT is identical. Scan results unchanged.

Status: throughput matches Linux on Stanford (light bench 112-114 down,
94-98 up Mbps; Linux's VHT-MCS 8 2SS link is the same as ours), with 0%
loss and Linux-like idle latency now that power save is ported.

Notes:
- The air is noisy: both drivers show occasional multi-second stalls with
  the AP dropping to MCS 4-7.
- The CPU is ~95% idle in the guest during benchmarks; the remaining
  download gap is not CPU.
- net80211 ignores the ADDBA response's buffer size and keeps 64, so rtwb
  aggregates up to 64 (this AP accepts 64).
- Beacon loss: the firmware reports 60 missed beacons (BCNFLTR_RPT).
  rtwb sends a directed probe, as iwx/iwm do, and net80211's management
  timer drops to SCAN if the AP is gone. The timer is driven by
  `rtwb_watchdog`; before 2026-12-08 there was no if_watchdog, so a lost
  auth/assoc frame hung the join forever.

### M5 (2026-12-09): WPA2, PMF, WPA3

On the hotspot (ch 149, VHT80), `./t boot --trace --connect 2 --wpa`
passes: 0% loss over 5 pings per cycle, tracecheck clean. The station
link runs at 80 MHz (RA bw 2, VHT MCS 7-9 2SS), the first on-air check of
the 40/80 MHz station path.

Hardware keys (rtwb_cam.c, the security CAM half of rtw89 cam.c, in place
of rtw89_ops_set_key):
- Every key is also loaded for net80211's software crypto (mac80211 keeps
  its own copy too). A task writes it to the chip (SEC_UPD, then the
  address CAM entry), and the hardware takes over once it has it.
- Keys work as soon as net80211 sets them, without iwx's deferred port
  opening (EBUSY). Frames the hardware did not handle fall back to
  software.
- TKIP and BIP stay software only, as in rtw89 for the 8852B
  (hw_tkip_crypto false; BIP: see PMF).
- TX: data frames whose key is in the CAM get the CCMP header from the
  driver (hw_sec_hdr false), and the hardware encrypts. Management frames
  never use the hardware (hw_mgmt_tx_encrypt false).
- RX: hardware-decrypted frames lose the MIC and get IEEE80211_RXI_HWDEC,
  so net80211 checks the PN after reordering. rtw89's PN/SN check is
  ported: it drops frames whose PN is new but SN old, on TIDs with an RX
  BA session.
- Link statistics print `crypto: rx H hw S sw, tx H hw S sw` (frames of
  the BSS by who en/decrypted them). On the hotspot all of them are
  hardware; the only software-path frames are other BSSs' during scans.

Against `./t trace-linux --wpa` (Linux with HE at 80 MHz):
- SEC_UPD (entries 0 and 1, type CCMP) and the address CAM key fields
  (W9-W11) equal Linux's; word 8 differs in the HE trigger bit only.
- Linux runs coex for each key (PACKET_EAPOL_END); so does rtwb, since
  the coex packet notifications are ported (below).
- On leaving, the PTK goes with the station and the GTK after the BSSID
  clear. Linux's GTK stays until interface down, but that is
  wpa_supplicant deleting it on exit, not mac80211.

Coex packet notifications (rtw89_core_tx_btc_spec_pkt_notify,
rtw89_btc_ntfy_specific_packet):
- EAPOL and DHCP frames sent put coex in BTC_WLINKING until act1 a second
  later; a key install ends the 4-way state.
- ICMP frames only leave deep power save; ARP is only counted by rtw89,
  and skipped.
- Stanford: connect x2, tracecheck clean, light bench 100/105 Mbps.

PMF (IEEE80211_C_MFP), on the hotspot: negotiated, connect x2 0% loss,
tracecheck clean.
- SEC_UPD equals Linux's PMF connect (linux-wpa-pmf, `./t connectcmp
  --pmf`): PTK and GTK as CCMP, the IGTK as BIP_CCMP128 in address CAM
  entry 5, as rtw89 does.
- BIP itself is checked by net80211 in software (mac80211 too).
- The chip leaves protected management frames to software (sw_dec set),
  as it does for rtw89; their TX is software (hw_mgmt_tx_encrypt false).

Found on the hotspot and fixed (both affect open networks too):
- rtwb_stop sent no deauth (iwx has iwx_mfp_leave; mac80211 always sends
  one). Under PMF the AP kept its security association and met every
  reassociation with an SA Query, then a deauth. Now a deauth goes out,
  and rtwb waits up to 500 ms until it is sent.
- LPS started at RUN, during the 4-way handshake. mac80211 allows it only
  once the station is authorized and a beacon came after association
  (ieee80211_powersave_allowed). ADDBA responses sent right after the
  handshake were lost in LPS, and the hotspot re-requested every second.
  - Now gated like mac80211 (no port check without RSN: net80211 never
    sets ni_port_valid there).
  - Stanford's join now matches Linux's H2C count (48/48); LPS entries
    10 vs 9.

netstat -W "ccmp decryption errors" (0-18 per run) are a net80211 quirk,
not our BSS:
- ic_bss keeps IEEE80211_NODE_RXPROT after leaving; it is cleared only at
  the next auth ("XXX not here!" in ieee80211_proto.c).
- So during the next scan, other BSSs' protected frames are
  software-decrypted and fail.
- Runs without such frames in the second scan show 0.

WPA3-SAE (hash-to-element; `./t boot --connect 2 --wpa3`) works on the
hotspot with no driver change beyond PMF.
- net80211 runs SAE in the kernel ("SAE authentication success").
- Connect x2 0% loss, tracecheck clean.
- Against Linux's SAE connect (linux-wpa3, `./t connectcmp --wpa3`) the
  keys are identical (SEC_UPD PTK/GTK/IGTK, address CAM key words). The
  join differs only in when the coex reports of LPS entry fall (SAE takes
  longer in net80211).

Harness:
- The passphrase reaches the guests only over ssh's stdin or a mode-600
  initramfs.
- SEC_UPD key words are zeroed in rtwb's H2C debug dump and when H2C logs
  are parsed.
- The Linux VM needs the ccm/ctr/gcm/cmac modules for any key (mac80211
  sets up its software crypto for every key).

Stanford after all of it: connect 0% loss, tracecheck clean, light bench
115/107 Mbps, idle RTT 60 ms (LPS; Linux 65 ms).

Not tested on air: GTK/PTK rekeying (the hotspot's interval is unknown;
the slot logic handles a key replaced in place or under a new ID), and
throughput under WPA2/WPA3 (the hotspot is metered; needs the home
network).

### HE (2026-12-09 to 12-11): association parity, then phases 2-3

net80211 (8.0 and -current) has HE station support: capabilities and
operation parsing, IEEE80211_MODE_11AX, ieee80211_he_negotiate,
ieee80211_add_hecaps in probe and association requests. No in-tree driver
enables it yet (qwx/qwz don't). Its gaps: no PPE thresholds or MU EDCA
parameters kept, one set of HE capabilities for both bands, and HE
capabilities sent to non-HE APs.

What rtwb does:
- Capabilities: rtw89_init_he_cap's bytes for this chip (MAC `01 08 0a 10
  60 80`, PHY `04/02 70 1e 1f 0d c0 27 0e 91 bd 00`, MCS 0-11 for 2 SS,
  no PPE thresholds), the same as Linux's on the air.
  - PHY byte 0 (the widths) is set for the BSS's band at join; probe
    requests carry the band's own.
  - HE channels: every HT channel (CHANX_HE).
- HE only with an HE AP, as mac80211. net80211 would put HE capabilities
  in every association request on an HE channel, and Stanford's (non-HE)
  APs refuse that with status 10. rtwb clears IEEE80211_F_HEON for the
  join of a BSS without HE and restores it afterwards (if the media mode
  still allows HE).
- Station: the AP's HE PHY capabilities (160/80+80 bits cleared), the MCS
  map intersection, the HE NSS, and the PPE thresholds parsed from the
  association response (rtwb_recv_mgmt).
- rtw89's HE paths:
  - RA: HE mode, MCS 0-11 masks, 2xHE08 fixed GI/LTF, DCM, and ER from
    the second RA update on, as in rtw89.
  - CMAC table: nominal packet padding / PPE-derived padding, BSR queue
    size format.
  - Trigger flag: join info TGR, address CAM TF_TRS.
  - BSS color: address CAM, port register, BB BSS color map with the AID.
  - UL TB power offset at association.
  - HE beamformee: CSI parameters, RRSC.
  - Coex WL mode HE.
- UL TB control (rtw89_phy_ul_tb_assoc / _ctrl_track), ported for all
  connections, with trigger frame counting on RX (Basic and MU-BAR with
  our AID). With few trigger frames it rewrites the default TX shape (and
  on 5 GHz >= 40 MHz the band edge default), as Linux does.
- Link statistics show the HE RX histogram and trigger frames (from the
  BSS, and for us). ifconfig's media line shows the firmware's TX rate
  (ni_txmcs/ni_vht_ss/ni_he_ss from the RA report).

Results:
- The hotspot (WPA2/PMF and WPA3-SAE) associates in HE. The firmware's
  RA reports HE MCS 9, 2 SS, 2xHE08, 80 MHz; 0% ping loss.
- Against Linux's HE join (connectcmp --pmf):
  - CMAC table, join info and address CAM are identical in content.
  - The RA H2C differs only by the RSSI floor mask (one HE 1SS MCS3 bit).
  - The remaining differences (coex policies, SET_REPORT_EN, FW_OFLD
    0xf/0x1f values, leave-time key map) are the pre-HE ones.
- tracecheck clean.
- Stanford (VHT): connects, join H2Cs as before; light bench 119.6/110.7
  Mbps, idle RTT 68 ms. Monitor mode unchanged.

Hotspot throughput (2026-12-10, `./t bench --hotspot`):
- The phone's cellular link is the bottleneck, about 0.6 Mbps at the
  time, for both drivers: rtwb 6.9 MB, Linux 7.2 MB in the 100 s limit;
  neither upload finished. So the hotspot can't measure WiFi throughput.
- The WiFi side ran HE-MCS 7-9 2SS 80 MHz in both directions on both.
- rtwb saw no trigger frames from the phone (its RX filter is Linux's).
  So the phone does not schedule uplink OFDMA, and the BSR item below
  would change nothing on it.

Phase 2 (2026-12-11, details under "Home network"): HE HT Control in
TX QoS data (rtw89_core_tx_update_he_qos_htc), including the 2.4 GHz
40 MHz OM control (rtw89_core_get_no_ul_ofdma_htc).

Phase 3 (2026-12-11):
- MU EDCA (____rtw89_conf_tx_mu_edca): the MU EDCA Parameter Set of the
  association response, and of beacons when its count changes, parsed
  in rtwb_recv_mgmt; written with the EDCA parameters on an HE
  connection. At home the registers, their order and the enable bits
  match Linux's join. Linux writes them twice per association (mac80211
  applies the association response's parameters twice), rtwb once. The
  AP changes the MU EDCA timer between sessions without changing the
  set's count (0x40 when Linux was traced, 0x10 and 0x20 later; within a
  session the association response and every beacon agree), so the
  timer field differs from the reference trace.
- ieee80211_get_adjusted_he_cap: for this chip the connection's limit is
  40 MHz on 2 GHz and 80 MHz on 5 GHz, so the only change is DCM up to a
  484-tone RU in 2 GHz association requests (996 on 5 GHz, as before).

Not ported, and not planned:
- OBSS narrow-bandwidth RU tolerance on radar channels
  (rtw89_mac_set_he_obss_narrow_bw_ru): needs the Extended Capabilities
  of every BSS overlapping ours, which net80211 does not keep; only for
  HE on DFS channels; can't be tested at home.
- The HE GI/LTF and ER of RX rates in radiotap: OpenBSD's radiotap has
  no HE (or VHT) fields.

### Suspend/resume (2026-12-10)

Design: mac80211 without WoWLAN plus rtw89's PCI PM ops (`rtwb_activate`).
- QUIESCE is `ifconfig down`: a deauth to the AP, the chip powers off;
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
- It connects, then runs N suspend/resume cycles; each must reconnect and
  ping.
- Then one cycle with rtwb0 down: it must stay down, and come up after.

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

Linux reference: `./t trace-linux --suspend` (real S3, "deep"); it adds
one register to the allowlist, RSV_CTRL. With S3 offered, QEMU ignores
the guest's power-off, so the harness stops the VM itself.

Results:
- Stanford: suspend x2-3 per boot, all reconnected (0-4 s after ssh was
  back) with 0% ping loss. The down cycle stayed down, and came up after.
  Plain connect x2 unchanged. tracecheck clean.
- rtwb's suspend writes (RSV_CTRL, SDIO_CTRL, INIT_CFG1) equal Linux's.
  On resume they match too, except RSV_CTRL's read-back status bits.
- WPA2 hotspot, suspend x2: OK. The real S3 reconnected at once. After
  the aborted one, the iPhone ignored the first auth after our deauth;
  the retry joined (26 s). tracecheck clean, PSK in no log.

Review (my own, plus an independent read-only reviewer agent); fixed in
d39b23e:
- `ifconfig up` could run between QUIESCE and SUSPEND (userland still
  runs while the kernel syncs). It would start the chip just before
  power-down, and WAKEUP would then skip init on a chip that lost power.
  Now RTWB_F_SUSPENDED makes rtwb_init a no-op until WAKEUP, which starts
  the interface if IFF_UP is set.
- If a later device fails SUSPEND, the kernel skips RESUME but still
  sends WAKEUP. WAKEUP now runs rtwb_pci_resume if RESUME didn't, so the
  PERST/TRAIN keep bits never stay set.
- Config space byte access refuses offsets beyond pci_conf_size(). On
  amd64 without MCFG the legacy mechanism would alias 0xB48 or 0x719
  onto another function's offset 0x48 or 0x19. The RMW is skipped when
  the read gives 0xffffffff.

Open and notes:
- rtw89 writes 0xB48 (RST_MSTATE) as one config byte; rtwb does a dword
  RMW, since OpenBSD has no byte-wide pci_conf_write. Bytes 0xB49-B4B get
  back what was read. In the VM neither Linux's nor rtwb's 0xB48 access
  reaches vfio (traced: no config access there at all), so the write is
  unexercised in the VM. It is volatile.
- Hibernation (ZZZ) is untested.
- After the real S3, net80211 answered the AP's leftover block-ack frames
  with ~37 DELBAs (reason "setup required") during the reconnect scan,
  while ic_bss still held the AP's address. That is net80211's normal
  reaction to frames under an agreement it no longer has; a plain
  down/up shows none.

### M6 (2026-12-10): install on the laptop

INSTALL.md (no scripts, at the user's request):
- A stock snapshot is installed next to Alpine: shrink the ext4 root,
  add a GPT A6 partition.
- GRUB chainloads `\EFI\OpenBSD\BOOTX64.EFI`, after GRUB's fallback copy
  is restored.
- GENERIC.MP + rtwb is built on OpenBSD from upstream src at the
  snapshot's date.

GENERIC.MP + rtwb (with the GPU drivers, without RTWB_DEBUG) was
build-checked in the build VM on 2026-12-10, no warnings.

The install was rehearsed end to end on 2026-12-10 in a UEFI VM:
- OVMF; an NVMe disk with the laptop's GPT layout and GRUB on the ESP.
- That day's snapshot, and upstream src 71bff18b plus rtwb.

It found and fixed in INSTALL.md:
- busybox sha256sum can't check OpenBSD's SHA256 format.
- The disk prompt is "(W)hole disk MBR, whole disk (G)PT or (E)dit?
  [gpt]": the default erases the disk too.
- Snapshot images have no SHA256.sig.
- installboot now writes `\EFI\OpenBSD\BOOTX64.EFI` itself and prepends
  an "OpenBSD" boot entry to BootOrder. OpenBSD at securelevel 1 can't
  write EFI variables, so the order is fixed from Linux with efibootmgr.
- `make install` now updates /usr/share/relink/kernel and kernel.SHA256,
  so KARL relinks the custom kernel (the old "don't run sha256 -h"
  warning was wrong).

Results: the Linux partitions were unchanged byte for byte. The GRUB →
OpenBSD chainload works, and with the card passed through, rtwb0 joined
Stanford and pinged. Waiting for the user's results on real hardware.

### Test platform from scratch (2026-12-10)

`vm/` is gitignored, so it was rebuilt from a fresh clone. Missing
pieces, fixed:
- **Signature checks.** Snapshot signatures were checked in the 8.0
  build VM, which nothing could create from scratch. `./t fetch` now
  checks SHA256.sig on the host: Ed25519 via openssl, with OpenBSD's
  signify keys pinned in `tools/rtwbt/signify.py`. It also handles a
  release's sys.tar.gz.
- **Linux source.** `./t fetch` now fetches the rtw89 and net/wireless
  reference source at the host kernel's tag.
- **ssh key.** `./t make-base` now generates the harness ssh key.
- **Reference traces.** These were hand-copied from `vm/run/linuxref`.
  `./t trace-linux --save` now stores a run as its mode's reference, but
  only a completed one; tracecheck names the commands for missing
  references.

Steps are in TESTING.md.

Run in a fresh clone (`~/rtwb-fresh`; only the hotspot passphrase was
copied in, as an input):
- **fetch** (snapshot and 8.0): both signatures verified on the host. The
  snapshot kernel source is 05bb2cc8. The rtw89 source (v7.3.7) is
  identical to the old copy, and 8.0's sys.tar.gz is byte-identical.
- **make-base** (2 min), **check** and **build** (87 s, no warnings).
- **Seven Linux references re-recorded** (probe, connect, updown,
  suspend, scan, monitor, wide). Together they allow the same 2961
  registers as the old set.
- **rtwb on the fresh setup:**
  - all of these exited 0: connect x2, updown x3 with updowncmp, scan x2
    with scancmp, monitor and wide with chancmp, connectcmp, suspend x2;
  - no write outside the fresh references in the connect and suspend
    traces;
  - light bench: rtwb 124/120, Linux 130/137 Mbps down/up, 0% loss.

Not done from scratch:
- the three WPA references: the hotspot was off, and the first try
  showed `--save` must reject failed runs, which it now does;
- `RTWB_OBSD=8.0 ./t make-base`: the same code path as the snapshot's.

### Home network (2026-12-11)

The first tests on NETGEAR63, the user's home AP:
- HE 80 MHz on channel 157, signal -27 to -30 dBm;
- WPA2/WPA3 transition mode, MFP capable;
- the host's ethernet (1 Gb/s) is on the same LAN, so `./t bench`
  measures WiFi throughput directly.

#### Harness

- A network registry (`config.NETWORKS`) replaces the hard-coded
  Stanford and hotspot setups. `RTWB_NET` or `--net` picks the network
  for boot, bench, trace-linux, tracecheck and connectcmp.
- Reference names now include the network (`linux-home-pmf`).
- `./t bench` works on WPA networks. `--cpu` shows guest CPU load, and
  the per-second interface counters show send-queue drops.
- New `./t boot --soak MIN`: see TESTING.md.
- The `vm/` rebuild (TESTING.md) worked again from an empty `vm/`.
- References re-recorded at home: probe, updown, home-wpa, home-pmf,
  home-suspend, scan, monitor, wide.
- WPA3 is impossible on this AP. Its SAE has no hash-to-element (no
  RSNX), and OpenBSD's SAE is H2E-only, so wpa_supplicant's run of the
  WPA3 reference never tried SAE either. `--wpa3` is refused for
  networks without `sae_h2e`.

#### RX bug found and fixed: HTP Ack frames

First bench (`--full`, 2 rounds, medians, Mbps):

| | rtwb | Linux |
|---|---|---|
| down x1 | 236 | 801 |
| down x4 | 376 | 833 |
| up x1 | 168 | 670 |
| up x4 | 253 | 753 |

It also showed 300-800 ms ping spikes, 1700-4100 host TCP retransmits
per phase, and up to ~1900 "ccmp replayed frames" per run.

Cause, found with a temporary PN-check probe in net80211:
- The AP sends some DL frames with QoS ack policy 0b10. In 802.11ax
  that means HTP Ack (DL MU, acknowledged in a trigger-based PPDU).
  net80211 treats it as "no explicit ack". Combined with A-MSDU, the
  QoS byte is 0xc0.
- net80211 reorders only Normal and Block Ack frames, so it passed
  these up at once. That moved the TID's replay counter past frames
  still held in the reorder buffer, which were then dropped as replays.
- mac80211 reorders every frame of a BA agreement except No Ack.

Fix: rtwb_rx_htp_ack gives such frames (ack policy 0b10, TID with an
agreed RX BA session) the Normal Ack policy before net80211 sees them.
- The hardware has already acknowledged them.
- The ack policy bits are masked out of the CCMP AAD, so decryption is
  unaffected.

Afterwards: 0 replays, 0 frames left missing in the reorder buffer, 1
host retransmit per run.

After the fix (`--full`, 2 rounds, medians, Mbps; loaded ping RTT p50):

| | rtwb | Linux |
|---|---|---|
| down x1 | 631 | 641 |
| down x4 | 646 | 832 |
| up x1 | 416 | 599 |
| up x4 | 479 | 798 |
| loaded RTT | 7-21 ms | 29-86 ms |

Run-to-run spread on this AP is about ±10%. Later rtwb-only runs:
- down x1 590-670, down x4 530-700;
- up x1 340-415, up x4 425-495.

The guest's CPU is not the limit (`--cpu`: at most ~25% sys + 19% intr
on a CPU).

#### HE HT Control/BSR (HE phase 2)

Ported as in rtw89:
- QoS data frames to an HE AP carry the HE CAS A-Control, whose BSR the
  hardware fills (TXWD a_ctrl_bsr), with a descriptor break when that
  changes.
- Not for frames coex tracks (DHCP/ARP/EAPOL/ICMP), nor while the RA
  report says MCS <= 2 / legacy (might_fallback_legacy).
- The field goes between the QoS Control field and the CCMP header;
  hdr_llc_len includes it.
- tracecheck clean, connect OK.

A/B test, three rounds of `--full` each, alternating builds:
- no throughput gain: up x1 mean 367 with vs 398 without, ranges
  overlapping (340-406 vs 377-415); up x4 447 vs 454; down unchanged;
- the AP did not trigger us more (rx trigger frames for us: 970-2800
  per run either way).

The AP schedules almost no uplink OFDMA for a single client, so BSR has
little to act on here. Kept for parity with Linux; it may matter on
busy HE networks.

#### Where the rest went (after the fix)

The gap to Linux after the HTP Ack fix, as analysed then. Item 1 was
resolved and item 2 partly by the driver TX A-MSDU (next section).

1. **Download: send-queue drops.** During downloads the guest drops
   1-2.5k (x1) and 10-15k (x4) outgoing packets per second. That is up
   to a third of its TCP ACKs, plus the bench's ping replies: 2-30% ping
   loss under download.
   - The guest sends ~30-45k ACKs/s, one per two segments, because
     net80211 delivers frames one by one, so there is no LRO/GRO.
   - TX gets roughly one A-MPDU per gap in the AP's long DL PPDUs, at
     most 64 frames each (our BA window). That caps ACK TX near 30k/s.
   - The 256-frame ring fills, the 256-packet if_snd queue overflows,
     and the oqdrops show as Ofail.
   - Linux sends far fewer ACKs (GRO) and aggregates 128-frame A-MPDUs.
   - Upload phases show almost no such drops.
   - Resolved by the driver TX A-MSDU: ~5 ACKs per MPDU, Ofail 0/s.
2. **Upload: no TX A-MSDU, 64-frame BA window.**
   - Linux's mac80211 sends A-MSDUs (8852B max_amsdu_limit 5000) inside
     A-MPDUs of up to 128 subframes (max_tx_agg_num).
   - net80211 has no TX A-MSDU, and ieee80211_addba_request always asks
     for 64 (IEEE80211_BA_MAX_WINSZ). The AP grants 64 to us and asks
     256 for its own TX.
   - So each of our uplink PPDUs carries at most 64 × 1.5 kB, about half
     or less of Linux's.
   - The user decided against changing anything outside the driver, so
     the 64-frame window stays. TX A-MSDU is done in the driver instead
     (below).

#### Regression and soak

Regression suite at home after the HTP Ack fix, all OK:
- connect x2 + tracecheck + connectcmp;
- updown x3 + tracecheck + updowncmp;
- scan x2 + scancmp;
- monitor and wide + chancmp;
- suspend x2 (WPA2+PMF) + tracecheck.

Soak (`./t boot --soak 90`, WPA2+PMF, powersave on, debug on): 360
rounds of pings to the gateway and 1.1.1.1 over 90 minutes, 0 failed;
associated the whole time with no deauth, disassoc, scan, or replayed or
undecryptable frames. The AP did no group rekey within 90 minutes, so
the GTK rekey path is still untested here. 354 of 360 host broadcasts
arrived (1.7% lost): group frames get no ACK or retry and are sent after
DTIM beacons while we doze. The soak's pass mark (at most one lost) was
set before measuring and counted the run as failed. The pass mark is now:
fail if any round fails, if lost probes run for two rounds' worth in a
row (2 × 3), or if more than 5% are lost. The log also showed
~90 "RXD unavailable" interrupts (4 with the RX ring really full) while
the debug output put ~100 lines/s on the serial console from the
interrupt handler.

A 20-minute soak without IFF_DEBUG (`--soak-quiet`, 3 probes per round)
lost 1 of 240 broadcasts (0.4%), never two in a row: within what group
frames lose anywhere. The C2H done-ack lines still print without
IFF_DEBUG (~27 lines/s; RTWB_DEBUG prints regardless), so this was
quieter, not silent.

### Driver TX A-MSDU (2026-12-11)

The user ruled out changes outside the driver, so mac80211's TX A-MSDU
(ieee80211_amsdu_aggregate, which rtw89 enables with TX_AMSDU) is done in
rtwb_tx_amsdu: after ieee80211_encap of a best effort QoS data frame,
frames waiting in if_snd to the same unicast destination go into the same
MPDU (rtwb_tx_amsdu_follower). mac80211 packs frames of one flow; rtwb
packs any best effort frames to that destination, since if_snd has no
flows.
- Limits, as in mac80211 and rtw89:
  - the AP's maximum MPDU size (VHT or HT capability);
  - the rate's limit (rtw89 get_max_amsdu_len, from the RA report: 1200
    to 5000 bytes, the chip's max_amsdu_limit; 5000 until the first
    report);
  - the AP's subframe limit (Extended Capabilities);
  - only when the AP's ADDBA response allows A-MSDUs (snooped in
    rtwb_recv_mgmt).
- Frames coex is told about (DHCP, ARP, EAPOL, ICMP) and frames with a
  non-best-effort DSCP or VLAN tag stay single. Only frames the hardware
  encrypts are packed.
- No register writes: tracecheck is unchanged.

A/B at home, alternating builds (off, on, off; plus one earlier run with
it on), `./t bench --full --rounds 2 --only obsd`, means of the rounds in
Mbps:

| | off (4 rounds) | on (4 rounds) |
|---|---|---|
| down x1 | 636 | 739 |
| down x4 | 657 | 756 |
| up x1 | 323 | 373 |
| up x4 | 446 | 551 |
| ping loss under download | 0-38% | 0% |

- Downloads: about 5 TCP ACKs per MPDU (up to ~60 fit in 5000 bytes), so
  the send queue no longer overflows (Ofail 0/s, was 1-15k/s).
- Uploads: three 1.5 kB segments per MPDU, inside the 64-frame A-MPDUs.
- Upload phases still have occasional 1-2 s dips in both builds (and in
  one Linux reference run), so they are the air or the AP, not A-MSDU.
- Now in Linux's range for downloads (640-830); upload x4 close to
  Linux's low end (600-800); upload x1 still well below it (see
  "Evening re-measurement").

Regression on the A-MSDU kernel (`--trace --updown 3 --connect 2
--suspend 2` + tracecheck): the first run lost ssh (exit 255) on the
first command after the suspend with rtwb0 down; its serial log was
overwritten before it was read. Two reruns (one identical, one
`--suspend 2 --connect 2`) passed, tracecheck OK. Not reproduced, cause
unknown; the harness notes QEMU sometimes waking the guest right after
an S3.

### Evening re-measurement (2026-12-11)

Later the same day the air was worse for both drivers, and much worse
for our uploads. Interleaved, `./t bench --full --rounds 2` (Linux's
second round lost IP connectivity after associating, a harness or VM
problem seen twice tonight):

| Mbps | rtwb r1 | Linux r1 | rtwb r2 |
|---|---|---|---|
| down x1 | 666 | 708 | 503 |
| down x4 | 621 | 748 | 710 |
| up x1 | 138 | 669 | 152 |
| up x4 | 260 | 463 | 503 |

- The afternoon's A-MSDU kernel, re-run in the evening, uploads just as
  poorly (up x1 100), so this isn't from the later changes (MU EDCA,
  DCM, A-MSDU cap); MU EDCA on/off A/B showed no difference either.
- During our single-stream upload only ~8-11k packets/s go out
  (afternoon ~35k), with 1-4 frames per phase lost at the retry limit
  and few TCP retransmissions.

Diagnosis (same evening):
- UDP from the guest at full speed (`./t bench --udp`) reaches 600-700
  Mbps on the host, Linux's TCP upload rate at the time, while a single
  TCP stream in the same session gets 200-320. So the driver and the air
  carry Linux-level upload; the single-stream limit is OpenBSD's TCP.
- OpenBSD's TCP is NewReno and grows snd_cwnd per ACK, not per byte
  acknowledged (tcp_input: maxseg per ACK in slow start, maxseg^2/cwnd
  in congestion avoidance; no RFC 3465 byte counting). The host's GRO
  acknowledges ~4-6 of our segments per ACK, so the window grows that
  much slower, and each loss (a frame failing at the retry limit, 1-4
  per 10 s) costs a halving that takes seconds to win back. In slow
  single-stream runs ping under load stays ~10 ms: little is queued, the
  sender is window-limited. Linux's CUBIC with byte counting is not.
- Ruled out: the send queue. Its overflows are rare (the output failures
  in the per-second counters are mostly the retry-limit drops, which the
  driver also counts as output errors), and a 1024-packet if_snd instead
  of 256 changed nothing measurable (A/B, two rounds each). tcp_output
  does collapse cwnd to one segment on ENOBUFS, so an overflow would be
  costly, but it is not what happens here.
- Fixing it means changing OpenBSD's TCP, outside the driver, which the
  user ruled out. Multiple streams are less affected (up x4 260-500).

## 8. Next

1. M6: the user's install on the laptop; then real-hardware results
   (suspend there, 0xB48, coverage while moving around).
2. Throughput within the driver only (the user's decision: no net80211
   or other kernel changes outside rtwb). Driver TX A-MSDU is done (§7
   "Driver TX A-MSDU"); the 64-frame TX BA window stays.
3. HE: done except two items not planned (§7 "HE").
4. Single-stream upload under busy air (§7 "Evening re-measurement"):
   diagnosed as OpenBSD TCP (per-ACK window growth, NewReno); the driver
   carries 600-700 Mbps of UDP. Nothing left to do in the driver.
5. Back on campus: re-record the Stanford references lost with the old
   `vm/` (linux-stanford-connect, -suspend), then a Stanford regression
   and light bench on the current driver. The hotspot references
   (linux-hotspot-wpa, -pmf, -wpa3) are missing too; record them when the
   hotspot is next used.
6. Untested on air so far: GTK/PTK rekeying (no rekey within 90 min at
   home), the no-WMM EDCA path, hibernation (ZZZ).
7. Low value, not planned: the LED (laptops usually have none wired to the
   chip; it would mean GPIO writes for nothing visible), and cfg80211
   beacon hints (lift passive-scan flags where APs are seen; matters
   little once the AP's country IE is applied).

## 9. Open items and deviations

**Not ported** (Linux does these, rtwb doesn't):
- IPS: rtw89 enters it only with no interface up; rtwb powers the chip
  off instead.
- The LED, cfg80211 beacon hints, and the HE items listed under "HE".
- Linux's rfkill GPIO setup at the end of probe.

Not needed: BAR on TX failure. mac80211 sends one only when the driver
reports IEEE80211_TX_STAT_AMPDU_NO_BACK, which rtw89 never does.

Coex runs; its BT-enabled state depends on how many BT scoreboard C2Hs
arrive before radio-off (the same logic as rtw89).

**Known deviations:**
- TX A-MPDU on open networks (approved by the user, see M4).
- RX: QoS data frames with ack policy 0b10 (HE HTP Ack) in an agreed
  BA session are marked Normal Ack before net80211 sees them, so that
  net80211 reorders them as mac80211 does (rtwb_rx_htp_ack; see "Home
  network"). It works around a net80211 gap, not a hardware one.
- TX A-MSDU is built in the driver (rtwb_tx_amsdu) instead of by the
  stack as in mac80211, and packs any best effort frames to the AP
  rather than one flow's (see "Driver TX A-MSDU").
- MU EDCA is written once per association; Linux writes it twice (the
  same values).
- The rest are conservative:
  - no probes on passive/DFS channels;
  - channel flags stay world after a country switch;
  - the regdb country list is frozen at port time.
- The interrupt handler always claims the interrupt (fine with MSI).

**Tooling debt:** `tools/genregs.py` no longer reproduces the committed
`if_rtwbreg.h`:
- some definitions were fixed by hand earlier, e.g.
  RTW89_COEX_BT_DEVINFO_WORK_PERIOD in seconds;
- it drops macros that are only referenced through other macros.

Add new definitions by hand until it is fixed.

**Harness issues seen, not explained:**
- The Linux reference VM lost IP connectivity after associating in two
  bench rounds on 2026-12-11 ("0 connected"); a rerun works.
- One regression run lost ssh after a suspend with rtwb0 down (see
  "Driver TX A-MSDU"); not reproduced.

## 10. Risks

- **VFIO quirks**: some Realtek PCIe devices misbehave after reset in
  passthrough. FLR is supported; the fallback is a host reboot. None
  seen so far.
- **Calibration / PHY complexity** is the bulk of rtw89's 8852B code.
  Porting verbatim and diffing against the trace is the mitigation;
  reinventing it is not an option, for safety and correctness.
- **Firmware/version coupling**: H2C formats change across firmware
  versions. One firmware version is pinned (0.29.29.19) and the matching
  rtw89 revision ported.
- **Campus MAC registration**: the driver must use the efuse MAC (no
  randomization) so the network recognizes the device.
- **Host kernel upgrades** change the Linux rtw89 behind the reference
  traces. Refetch the source and re-record the references (TESTING.md).
- **net80211 limits**: an early worry. VHT and TX aggregation turned out
  sufficient on Stanford. The early "no 11ax" assumption was wrong
  (net80211 has HE station support); its gaps are handled or listed
  under "HE". At home's speeds its 64-frame BA window and missing TX
  A-MSDU cost upload throughput; the A-MSDU is now in the driver, the
  window stays (no changes outside the driver).
- **OpenBSD TCP**: single-stream upload on a lossy link is limited by
  OpenBSD's congestion control, not the driver (§3, §7 "Evening
  re-measurement").
