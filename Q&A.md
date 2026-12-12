# Q&A

**Do you think the driver you wrote here is good enough for daily-driving and even high intensity work? Presumably it should be right?**

Not yet. It is close for everyday use, and nothing short of real-world
use on the laptop will settle it.

What is shown:
- **Throughput:** on Stanford, rtwb matched Linux's rtw89 in A/B
  benchmarks, about 115 down / 100–110 up Mbps against Linux's
  120 / 94–110. On the home 802.11ax network it downloads at about
  740–756 Mbps, within Linux's 640–830. Uploads are about 373 Mbps on
  one TCP stream and 551 on four, against Linux's 600–800: net80211
  asks the AP for 64-frame aggregates where Linux asks for 128, and
  that is outside the driver.
- **Security and 802.11ax:** WPA2, PMF, WPA3 and 802.11ax work on the
  hotspot.
- **Firmware commands:** the commands it sends the firmware match
  Linux's.

But every run so far was inside a VM, and the longest was a 90-minute
soak at home (no drops or reconnects). What is missing or untested:
- **Suspend/resume:** implemented and tested in the VM, including a
  real S3 sleep, but not yet on the laptop itself. Hibernation is
  untested.
- **Long sessions:** nothing longer than 90 minutes, no runs of days,
  and no reconnects after hours.
- **Roaming:** never tested while walking between access points.
- **Rekeying:** WPA key renewal has never happened on air; the home AP
  did not renew its group key within 90 minutes.
- **eduroam:** 802.1X is untested.

The first weeks on real hardware will find bugs the VM couldn't. For
high-intensity work, keep Linux or a wired connection as a fallback
until it has run for a while without problems.

**Do you think OpenBSD is easier to develop on, develop stuff (hardware/drivers and in general) for it, work with, test on, etc. than Linux?**

Mixed.

Easier on OpenBSD:
- The whole system is one small, consistent source tree. Kernel and
  userland come from the same repository.
- The kernel APIs are simpler and documented in section 9 man pages.
- The code is very readable, and there is much less churn.

Harder on OpenBSD:
- **Tooling:** Linux has far better tracing and debugging, such as
  ftrace and kprobes; OpenBSD's dt/btrace is much more limited.
- **Ecosystem:** far fewer drivers to borrow from, less documentation
  and help online, and vendors don't support it.
- **Testing:** less test infrastructure.

This project shows it. The testing relied on Linux throughout:
- VFIO passthrough of the card;
- MMIO tracing of Linux's driver as the safety allowlist;
- the rtw89 driver itself as the reference.

For the system itself, OpenBSD is more pleasant to read and reason
about. For hardware work, Linux is easier to develop and test on.

**It seems here that you wrote a pretty solid WiFi driver for OpenBSD in quite a short time. Do you think that you could also hypothetically write an effective graphics driver for OpenBSD (assuming a Linux equivalent exists)?**

Not in the same way. A modern GPU driver is a different scale of
problem:
- **Size:** rtwb is about 33,000 lines. Linux's i915 or amdgpu are
  hundreds of thousands to millions of lines.
- **Moving parts:** command submission, memory management, display
  engines, power management, firmware loading, and a userspace stack
  (Mesa) that must match.

OpenBSD doesn't write these by hand. It ports Linux's DRM drivers
through a Linux compatibility layer. That is how inteldrm and amdgpu
exist, and inteldrm should already cover this laptop's Intel Iris Xe
GPU.

The testing approach used here also doesn't carry over. This laptop has
one GPU and it drives the screen, so it can't be passed to a VM for
safe iteration.

What I could realistically do:
- help update or debug a port within OpenBSD's existing DRM framework;
- or write a narrow driver, such as a simple framebuffer.

A from-scratch, effective GPU driver is not realistic.

**Does this interop well with the rest of the OpenBSD ecosystem and userland (like OpenBSD's other drivers)? For example, for daily driving.**

Yes, by design. rtwb is a standard net80211 driver like iwx(4) or
qwx(4), so the usual tools work unchanged:
- **ifconfig:** nwid/join, wpakey and WPA3, scan, powersave, monitor
  mode.
- **Network setup:** `/etc/hostname.rtwb0` and netstart; dhcpleased and
  resolvd for addresses and DNS.
- **Networking features:** pf, rdomains, and trunk(4) failover with the
  wired em0.
- **Monitoring:** tcpdump.

The test VM used rdomains and ifconfig exactly this way.

The gaps for daily driving:
- suspend/resume is new and only VM-tested (hibernation untested);
- eduroam (802.1X via wpa_supplicant) is untested;
- no LED.

Bluetooth coexistence runs in the driver, but OpenBSD has no Bluetooth
stack, so that half of the chip is unused.

It is built into the kernel rather than shipped with OpenBSD. Every
OpenBSD upgrade (sysupgrade) brings a stock kernel, which has to be
rebuilt with rtwb (INSTALL.md, "Keeping it up to date").
