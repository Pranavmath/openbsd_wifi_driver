# Installing OpenBSD with rtwb next to Linux

The plan:
1. Make free space on the disk.
2. Prepare the kernel sources with rtwb, the firmware and a GRUB entry
   on Linux.
3. Install a stock OpenBSD snapshot into the free space.
4. On OpenBSD, build and install a kernel with rtwb, the regular OpenBSD
   way.
5. Fix the boot so GRUB offers both systems.

Paths used below (adjust them to yours):

- `~/openbsd-src`: your clone of upstream OpenBSD (github.com/openbsd/src)
- `~/openbsd_wifi_driver`: this repository

The laptop is a ThinkBook 14 G4 IAP. It boots UEFI, with Secure Boot
already off, which OpenBSD needs. Its disk is the 256 GB KIOXIA NVMe:

| Linux name | Size | What |
|---|---|---|
| nvme0n1p1 | 512 MB | EFI system partition (ESP) |
| nvme0n1p2 | 4 GB | Linux swap |
| nvme0n1p3 | 234 GB | Alpine root, ext4, ~22 GB used |

There is no free space yet.

You need two USB sticks: one for the OpenBSD installer, one (FAT32) to
carry files from Linux to OpenBSD.

## Why there is no custom .iso/.img

A custom install image would need a full OpenBSD release build:
- userland plus a ramdisk kernel with rtwb, which takes hours, see
  release(8);
- and the firmware file added to the image.

It buys nothing. The stock install image carries all the install sets,
so installing needs no network at all. rtwb is only a kernel driver, so
it can be added after the install by building a kernel. That is the
supported way to run a modified kernel on OpenBSD.

## 1. Back up

Back up anything in Linux you can't lose: resizing a partition is the
one risky step here. Also back up the ESP, as root:

    cp -a /boot/efi /root/esp-backup

## 2. Make room: shrink the Linux partition

An ext4 root can only be shrunk while it is not mounted, so this is done
from a live USB system. GParted Live (gparted.org) is the simplest: it
shrinks the filesystem and the partition together.

1. Boot GParted Live (F12 at power-on gives the Lenovo boot menu).
2. Select `/dev/nvme0n1p3` > Resize/Move.
3. Make it smaller from the right end, so free space appears *after* it.
   Don't move its start. For example, 150 GiB for Linux leaves about
   84 GiB for OpenBSD; 30 GiB or more is plenty for OpenBSD with the
   kernel sources.
4. Apply, reboot into Linux, and check it still boots normally.

## 3. Prepare on Linux

### 3a. Pick the snapshot and matching sources

rtwb needs OpenBSD -current: WPA3 is not in 8.0, and the driver was
developed and tested on the 2026-12-07 snapshot, src commit 674bbb69.
The kernel you build must come from about the same source date as the
installed snapshot, because the kernel and userland change together.

Download the installer and its checksums (any mirror works):

    cd ~/Downloads
    for f in install80.img SHA256 BUILDINFO; do
        wget https://cdn.openbsd.org/pub/OpenBSD/snapshots/amd64/$f
    done
    sha256sum -c --ignore-missing SHA256     # must say install80.img: OK
    cat BUILDINFO                            # "Build date: ... <date>"

The set number in the file name (80) is what the snapshot uses right
now. If the mirror lists a different `install*.img`, use that one.

Put your source clone on the last commit before that build date:

    cd ~/openbsd-src
    git fetch origin
    git log -1 --format='%h %cd' --before='<BUILDINFO date>' origin/master
    git switch -c rtwb <that hash>

### 3b. Add the driver to the sources

Copy the driver: 25 files, all new in upstream.

    cd ~/openbsd_wifi_driver/sys/dev/pci
    cp files.rtwb if_rtwb.c if_rtwbreg.h if_rtwbvar.h rtwb_*.c rtwb_*.h \
        ~/openbsd-src/sys/dev/pci/

Tell config(8) about it: add this line at the end of
`~/openbsd-src/sys/dev/pci/files.pci`:

    include "dev/pci/files.rtwb"

Attach it in the kernel configuration: in
`~/openbsd-src/sys/arch/amd64/conf/GENERIC`, below the line
`qwx*	at pci?	...# Qualcomm 802.11ax`, add:

    rtwb*	at pci?				# Realtek RTL8852BE 802.11ax

GENERIC.MP (the multiprocessor kernel OpenBSD uses on this laptop)
includes GENERIC, so it gets rtwb too.

Optionally, also add `option RTWB_DEBUG` to GENERIC. It makes the
driver print link statistics when the interface goes down, and more
with `ifconfig rtwb0 debug`. That helps if you send me logs.

Check and commit:

    cd ~/openbsd-src
    git status        # 25 new files in sys/dev/pci
    git diff          # the two one-line additions
    git add sys/dev/pci sys/arch/amd64/conf/GENERIC
    git commit -m "Add rtwb(4)"

### 3c. Put the files on the FAT32 stick

Format a stick as FAT32 if needed, mount it (here at /mnt/usb), and
copy two things:

- the kernel source tree;
- the stock Realtek firmware, decompressed but otherwise unmodified.

    tar -czf /mnt/usb/rtwb-sys.tar.gz -C ~/openbsd-src sys
    zstd -dc /lib/firmware/rtw89/rtw8852b_fw-2.bin.zst > /mnt/usb/rtw8852b_fw-2.bin
    sha256sum /mnt/usb/rtw8852b_fw-2.bin
    # 0b8b054e2e4ac0a5643bb13ad4618d0f1f369a02720602afb9ff0c8ec987aaba
    cp ~/openbsd_wifi_driver/INSTALL.md /mnt/usb/    # to read on OpenBSD
    umount /mnt/usb

### 3d. Add OpenBSD to GRUB now

GRUB will chainload OpenBSD's own boot loader, which is put at
`\EFI\OpenBSD\BOOTX64.EFI` on the ESP in step 5. Append this to
`/etc/grub.d/40_custom` (as root; keep the lines already in it):

    menuentry "OpenBSD" {
        insmod part_gpt
        insmod fat
        insmod chain
        search --no-floppy --file --set=root /EFI/OpenBSD/BOOTX64.EFI
        chainloader /EFI/OpenBSD/BOOTX64.EFI
    }

In `/etc/default/grub`, set `GRUB_TIMEOUT=5`. It is 1 now, which is
too short to pick an entry. Then regenerate the menu:

    grub-mkconfig -o /boot/grub/grub.cfg

The entry won't work until step 5; Linux stays the default.

### 3e. Write the installer stick

Find the stick's device (`dmesg | tail` after plugging it in, or
`ls -l /dev/disk/by-id/ | grep usb`). Make **sure** it is the stick,
not `nvme0n1`:

    dd if=install80.img of=/dev/sdX bs=1M conv=fsync

## 4. Install OpenBSD

Boot the installer stick (F12) and choose (I)nstall. Most questions
have good defaults; these matter:

- **Network:** the installer's kernel has no rtwb. Configure `em0` if
  an ethernet cable is plugged in, otherwise answer `done`. The install
  does not need a network.
- **Root disk:** `sd0` is the NVMe disk; check the size it shows
  (256 GB). The FAT32 stick may also show up as an sd device: don't
  pick it.
- **"Use (W)hole disk GPT or (E)dit the GPT?": answer `E`.**
  **`W` would erase Linux.** Then, in the fdisk editor:
  - `p` shows the partitions: the ESP, Linux swap and Linux root are
    numbered 0-2, followed by the free space you made.
  - `e 3` edits the first unused entry (if 3 is in use, pick the first
    free number). For the type, enter `A6` (OpenBSD). Accept the
    default offset and size if they are the start and size of the free
    space (compare with `p`). Name it `OpenBSD`.
  - `p` again: the three Linux-era partitions must be unchanged.
  - `w` writes the table, `q` leaves.
- **Disklabel:** `A` (auto layout) is fine. It only uses the OpenBSD
  partition; the "OpenBSD area" it prints should match it. With 30 GB
  or more it includes /usr/src and /usr/obj, which the kernel build
  uses.
- **Sets:** location `disk`, "already mounted?" `no`. The install
  media is the installer stick: pick its sd device and partition `a`,
  and accept the default path. Keep the default set selection. The
  `comp` set (the compiler) is needed to build the kernel.

When the installer installs the boot loader, it writes OpenBSD's
loader to `\EFI\BOOT\BOOTX64.EFI` on the ESP. That file was GRUB's
copy, and it is what the firmware boots. So after the install the
laptop boots straight into OpenBSD; step 5 puts GRUB back. Linux
itself is untouched.

Reboot, removing the installer stick.

## 5. On OpenBSD: restore GRUB, add the driver

Log in as root.

### 5a. Boot loaders

The ESP is the GPT partition disklabel shows as `MSDOS`, normally
`sd0i`:

    disklabel sd0 | grep -i msdos        # e.g. "i: ... MSDOS"
    mount_msdos /dev/sd0i /mnt
    ls /mnt/efi/*                        # alpine/grubx64.efi, boot/bootx64.efi
    mkdir /mnt/efi/openbsd
    cp /mnt/efi/boot/bootx64.efi /mnt/efi/openbsd/bootx64.efi   # OpenBSD's loader
    cp /mnt/efi/alpine/grubx64.efi /mnt/efi/boot/bootx64.efi    # GRUB back
    umount /mnt

FAT is case-insensitive, so `efi/openbsd/bootx64.efi` is what GRUB
finds as `/EFI/OpenBSD/BOOTX64.EFI`.

### 5b. Firmware and sources

Plug in the FAT32 stick and find its device (`dmesg | tail`, say
`sd1`) and its MSDOS partition (`disklabel sd1`, usually `i`):

    mount_msdos /dev/sd1i /mnt
    install -m 644 /mnt/rtw8852b_fw-2.bin /etc/firmware/
    sha256 /etc/firmware/rtw8852b_fw-2.bin     # same value as in 3c
    rm -rf /usr/src/sys
    tar -xzpf /mnt/rtwb-sys.tar.gz -C /usr/src
    umount /mnt

### 5c. Build and install the kernel

This is the standard procedure from release(8). `/sys` is a link to
`/usr/src/sys`.

    cd /sys/arch/amd64/compile/GENERIC.MP
    make obj
    make config
    make -j$(sysctl -n hw.ncpuonline)
    make install        # new /bsd; the previous kernel is kept as /obsd
    reboot

The boot now goes through GRUB: pick "OpenBSD". Alpine is still the
default entry.

On every boot OpenBSD prints "Failed to verify /bsd's checksum,
therefore a randomly linked kernel (KARL) is not being built". This is
expected with a self-built kernel. **Don't run the `sha256 -h` command
it suggests**: the next boot would then relink the stock kernel, without
rtwb, over yours.

If the new kernel misbehaves, the old one is still there: at the
`boot>` prompt, type `boot /obsd`.

## 6. Use it

    dmesg | grep rtwb          # rtwb0 at pci... address xx:xx:...

Open network:

    ifconfig rtwb0 nwid Stanford
    ifconfig rtwb0 inet autoconf up

WPA2/WPA3:

    ifconfig rtwb0 join "Network Name" wpakey "passphrase"
    ifconfig rtwb0 inet autoconf up

To connect at boot, put the configuration in `/etc/hostname.rtwb0`:

    join Stanford
    inet autoconf

Then run `sh /etc/netstart rtwb0`, or reboot.

**Suspend is not supported by rtwb yet.** OpenBSD suspends on lid
close by default (`machdep.lidaction=1`). After a resume, the driver
would assume the chip still runs its firmware, but the chip was powered
off. Until that is handled, turn lid suspend off:

    sysctl machdep.lidaction=0
    echo machdep.lidaction=0 >> /etc/sysctl.conf

Don't use `zzz`/`ZZZ` either, or do `ifconfig rtwb0 down` first.

Once the network works, run `fw_update`. It fetches firmware for other
devices, e.g. the Intel graphics. It does not touch rtwb's firmware.

## Keeping it up to date

- **A newer OpenBSD (sysupgrade -s):** it installs a stock kernel. Bring
  `~/openbsd-src` to the new snapshot's date, keep the rtwb commit on
  top (`git rebase`), and redo 3c, 5b and 5c.
- **A newer rtwb:** copy the files of step 3b again, commit, and redo
  3c, 5b (the tar part) and 5c.

## If something goes wrong

The driver is the code tested in the VM against the real chip:
- It never writes the chip's efuse or flash.
- It uses only Realtek's stock firmware.
- Its TX power stays at or below Linux's, including this laptop's ACPI
  limits.

If the interface acts strangely, do `ifconfig rtwb0 down`, then save
`dmesg` (and, with RTWB_DEBUG, the output after `ifconfig rtwb0 debug
up`). A full power-off resets the chip.
