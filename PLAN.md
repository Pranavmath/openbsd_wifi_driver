# RTL8852BE OpenBSD Driver — Plan

Agreed 2026-12-07; a living document, updated as facts change. Start of a
new session: read this file, `AGENTS.md` and the memory notes. The
hardware rules in §2 are absolute. The detailed progress log (every
measurement and finding) is in HISTORY.md; add new entries there.

## Status (2026-12-11)

`rtwb(4)` works in the VM test platform with the laptop's real card:

| Area | State |
|---|---|
| Open network (Stanford) | Connects. ~115/107 Mbps down/up, at Linux's speed (M4) |
| WPA2 / PMF / WPA3-SAE | Work on the phone hotspot, hardware CCMP (M5); WPA2+PMF on the home AP (its WPA3 has no hash-to-element, which OpenBSD needs) |
| 802.11ax (HE) | Associates in HE, HE-MCS 11 2SS 80 MHz at home; HT Control/BSR in TX and MU EDCA ported; two minor items not planned (HISTORY.md "HE") |
| Home network (HE80, WPA2+PMF) | With driver TX A-MSDU: ~740-756 down / 373 (1 stream) and 551 (4 streams) up Mbps vs Linux ~640-830 / ~600-800; 90 min soak clean (HISTORY.md "Home network", "Driver TX A-MSDU") |
| Single-stream upload | Below Linux, much more so on busy air (100-150 vs 670 Mbps one evening). Diagnosed as OpenBSD's TCP: UDP from rtwb reaches 600-700 Mbps (HISTORY.md "Evening re-measurement") |
| 40/80 MHz, power save, track_work | Done (M4) |
| Suspend/resume | Done; tested in the VM, including a real S3 (HISTORY.md "Suspend/resume") |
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
  cite the rtw89 code that writes it (one so far, see HISTORY.md M3).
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
  described in HISTORY.md under M2; tracecheck now guards it.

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
  support (HISTORY.md "HE"). Confirmed by M4/HE.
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
  link (HISTORY.md "Evening re-measurement"); it is outside the driver.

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

The full log, with every measurement, comparison against Linux and bug
found, is in HISTORY.md, under these headings:

| Section | Date | What |
|---|---|---|
| M0 | 2026-12-07 | Test platform: card in the test VM, Linux reference VM |
| M1 | 2026-12-07 | Attach, firmware download, efuse; probe trace equals Linux's |
| M2 | 2026-12-07 | Receive: MAC/PHY/RF bring-up, monitor mode, TX power, SAR, regulatory; the regulator trim incident |
| M3 | 2026-12-08 | Scan offload and connect; the one tracecheck exception |
| M4 | 2026-12-08 | Speed: TX A-MPDU, SMPS, track_work, 40/80 MHz, LPS, EDCA, probe requests |
| M5 | 2026-12-09 | WPA2/PMF/WPA3 with hardware CCMP; coex packet notifications; deauth and LPS fixes |
| HE | 2026-12-09 to 12-11 | 802.11ax association parity, HT Control/BSR, MU EDCA, DCM; items not ported |
| Suspend/resume | 2026-12-10 | Design, VM S3 setup, results, review fixes |
| M6 | 2026-12-10 | INSTALL.md and its rehearsal in a UEFI VM |
| Test platform from scratch | 2026-12-10 | Rebuilding `vm/` from a fresh clone |
| Home network | 2026-12-11 | NETGEAR63: harness, HTP Ack RX fix, HE BSR, bottlenecks, regression, soak |
| Driver TX A-MSDU | 2026-12-11 | A-MSDU in rtwb and its A/B |
| Evening re-measurement | 2026-12-11 | Busy-air upload; diagnosed as OpenBSD TCP |

## 8. Next

1. M6: the user's install on the laptop; then real-hardware results
   (suspend there, 0xB48, coverage while moving around).
2. Throughput within the driver only (the user's decision: no net80211
   or other kernel changes outside rtwb). Driver TX A-MSDU is done (§7
   "Driver TX A-MSDU"); the 64-frame TX BA window stays.
3. HE: done except two items not planned (HISTORY.md "HE").
4. Single-stream upload under busy air (HISTORY.md "Evening re-measurement"):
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
- The LED, cfg80211 beacon hints, and the HE items listed in HISTORY.md "HE".
- Linux's rfkill GPIO setup at the end of probe.

Not needed: BAR on TX failure. mac80211 sends one only when the driver
reports IEEE80211_TX_STAT_AMPDU_NO_BACK, which rtw89 never does.

Coex runs; its BT-enabled state depends on how many BT scoreboard C2Hs
arrive before radio-off (the same logic as rtw89).

**Known deviations:**
- TX A-MPDU on open networks (approved by the user, HISTORY.md M4).
- RX: QoS data frames with ack policy 0b10 (HE HTP Ack) in an agreed
  BA session are marked Normal Ack before net80211 sees them, so that
  net80211 reorders them as mac80211 does (rtwb_rx_htp_ack; HISTORY.md
  "Home network"). It works around a net80211 gap, not a hardware one.
- TX A-MSDU is built in the driver (rtwb_tx_amsdu) instead of by the
  stack as in mac80211, and packs any best effort frames to the AP
  rather than one flow's (HISTORY.md "Driver TX A-MSDU").
- MU EDCA is written once per association; Linux writes it twice (the
  same values).
- The rest are conservative:
  - no probes on passive/DFS channels;
  - channel flags stay world after a country switch;
  - the regdb country list is frozen at port time.
- No ACPI SAR tables, no start: rtwb_init refuses (rtw89 would run
  uncapped). Attach always prints the caps found, or that there are
  none (HISTORY.md "Pre-install audit").

**Tooling debt:** `tools/genregs.py` no longer reproduces the committed
`if_rtwbreg.h`:
- some definitions were fixed by hand earlier, e.g.
  RTW89_COEX_BT_DEVINFO_WORK_PERIOD in seconds;
- it drops macros that are only referenced through other macros.

Add new definitions by hand until it is fixed.

**Harness issues seen, not explained:**
- The Linux reference VM lost IP connectivity after associating in two
  bench rounds on 2026-12-11 ("0 connected"); a rerun works.
- One regression run lost ssh after a suspend with rtwb0 down
  (HISTORY.md "Driver TX A-MSDU"); not reproduced.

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
  in HISTORY.md "HE". At home's speeds its 64-frame BA window and missing TX
  A-MSDU cost upload throughput; the A-MSDU is now in the driver, the
  window stays (no changes outside the driver).
- **OpenBSD TCP**: single-stream upload on a lossy link is limited by
  OpenBSD's congestion control, not the driver (§3; HISTORY.md "Evening
  re-measurement").
