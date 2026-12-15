# Installing OpenBSD with rtwb next to Linux

The plan:
1. Make free space on the disk.
2. Prepare the kernel sources with rtwb, the firmware and a GRUB entry
   on Linux.
3. Install a stock OpenBSD snapshot into the free space.
4. On OpenBSD, put GRUB back, then build and install a kernel with
   rtwb, the regular OpenBSD way.
5. On Linux, make GRUB the first boot entry again, so it offers both
   systems.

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

That was the layout before step 2. After the shrink (done 2026-12-12),
nvme0n1p3 is 307200000 sectors (146.5 GiB) and the free space after it
starts at sector 316639232, about 87.5 GiB.

You need two USB sticks: one for the OpenBSD installer, one (FAT32) to
carry files from Linux to OpenBSD.

These steps were rehearsed on 2026-12-10, in a UEFI VM (QEMU with
OVMF), with that day's snapshot and sources:
- The VM's NVMe disk had this disk's partition layout, with GRUB on the
  ESP and free space after the Linux partition.
- The steps from 3a to 6 were followed as written. Two exceptions: in
  the VM, the boot order was changed through the same firmware
  interface instead of with efibootmgr, and there was no real Linux
  behind GRUB's Alpine entry.
- Afterwards the Linux partitions and their partition table entries
  were byte-for-byte unchanged.
- GRUB started OpenBSD, KARL relinked the kernel with rtwb, and with
  the laptop's card passed through, rtwb0 joined Stanford and pinged.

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
5. Check that the filesystem really fits in the smaller partition (the
   OpenBSD partition will start right after it). `dumpe2fs` is in the
   e2fsprogs-extra package:

       doas apk add e2fsprogs-extra
       doas dumpe2fs -h /dev/nvme0n1p3 | grep 'Block count'
       cat /sys/block/nvme0n1/nvme0n1p3/size

   The block count (4096-byte blocks) must be at most the partition
   size (512-byte sectors) divided by 8. With the 307200000 sectors
   above, that is 38400000.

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
    grep install80.img SHA256     # SHA256 (install80.img) = <hash>
    sha256sum install80.img       # must print the same <hash>
    cat BUILDINFO                 # Build date: <number> - <date>

(Alpine's busybox `sha256sum -c` can't read OpenBSD's checksum format,
so compare the two hashes by eye.)

The set number in the file name (80) is what the snapshot uses right
now. If the mirror lists a different `install*.img`, use that one.

Put your source clone on the last commit before that build date:

    cd ~/openbsd-src
    git fetch origin
    git log -1 --format='%h %cd' --before='<BUILDINFO date>' origin/master
    git switch -c rtwb <that hash>

For example, with `Build date: 1796927294 - Thu Dec 10 18:28:14 UTC
2026`, use `--before='Thu Dec 10 18:28:14 UTC 2026'`.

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
driver print link statistics when the interface goes down, which helps
if you send me logs. It also prints firmware messages all the time,
tens of lines a second while connected, so leave it out for daily use.

Check and commit:

    cd ~/openbsd-src
    git status        # 25 new files in sys/dev/pci
    git diff          # the two one-line additions
    git add sys/dev/pci sys/arch/amd64/conf/GENERIC
    git commit -m "Add rtwb(4)"

### 3c. Put the files on the FAT32 stick

Format a stick as FAT32 if needed, mount it (here at /mnt/usb), and
copy three things:

- the kernel source tree;
<<<<<<< HEAD
- the stock Realtek firmware, decompressed but otherwise unmodified;
- the ESP backup from step 1.

<<<<<<< HEAD
=======
- the stock Realtek firmware, decompressed but otherwise unmodified
```
>>>>>>> 5c86ae4de64f1cbad672c3fd94e0b3f43e9998ef
=======
```
>>>>>>> 6680a6480e4d633ffd778109b143b8351ab336f4
    tar -czf /mnt/usb/rtwb-sys.tar.gz -C ~/openbsd-src sys
    zstd -dc /lib/firmware/rtw89/rtw8852b_fw-2.bin.zst > /mnt/usb/rtw8852b_fw-2.bin
    sha256sum /mnt/usb/rtw8852b_fw-2.bin
    # 0b8b054e2e4ac0a5643bb13ad4618d0f1f369a02720602afb9ff0c8ec987aaba
    doas cp -r /root/esp-backup /mnt/usb/
    cp ~/openbsd_wifi_driver/INSTALL.md /mnt/usb/    # to read on OpenBSD
    umount /mnt/usb
```

Why the ESP backup goes on the stick: the OpenBSD installer writes its
boot loader to the ESP. If OpenBSD can't mount the ESP, the installer
repairs and then reformats it (installboot), which would delete GRUB.
That is unlikely with a normal FAT32 ESP and didn't happen in the
rehearsal. If it ever does, the backup on the stick can be copied back
from OpenBSD (`mount_msdos` both, then `cp -r`), with no need to boot
Linux first.

If you already made the stick before the driver changed, redo 3b and
this step, so the tarball has the current driver.

### 3d. Add OpenBSD to GRUB now

GRUB will chainload OpenBSD's own boot loader, which the OpenBSD
installer puts at `\EFI\OpenBSD\BOOTX64.EFI` on the ESP. Append this to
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

The entry won't work until OpenBSD is installed; Linux stays the default.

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
- **Root disk:** `sd0` is the NVMe disk; `?` shows each disk's size
  (sd0 is the 238 GB KIOXIA). The installer stick also shows up as an
  sd device: don't pick it.
- **Encrypt the root disk?** `no` (the default).
- The installer then prints the disk's partitions (ESP, Linux swap,
  Linux files, and the free space) and asks
  **"Use (W)hole disk MBR, whole disk (G)PT or (E)dit? [gpt]": type
  `E`.** Both `W` and `G` would erase the whole disk, Linux included,
  and so would just pressing Enter, since `gpt` is the default.
  It then says "You will now create two GPT partitions", one with id
  'EF' and one with id 'A6'. The ESP you already have is the 'EF' one
  (it is big enough); only the 'A6' partition is to be created. In the
  fdisk editor:
  - `p` shows the partitions: the ESP, Linux swap and Linux files are
    numbered 0-2, followed by the free space you made.
  - `e 3` edits the first unused entry (if 3 is in use, pick the first
    free number). For the partition id, enter `A6` (OpenBSD). Accept
    the default offset and size: they are the start and size of the
    free space (the size may be one sector less; that's fine). On this
    disk the default offset must be `316639232` and the size about
    `183478926` sectors (fdisk picks the largest free gap, not the
    small one before the ESP). If the offset is different, don't
    write: `q` without `w` changes nothing. Name it `OpenBSD`.
  - `p` again: entries 0-2 must be unchanged, with `3: OpenBSD` after
    them.
  - `w` writes the table, `q` leaves.
- **Disklabel:** the installer prints its auto-allocated layout; `a`
  (auto layout, the default) is fine. Its filesystems all lie inside the
  OpenBSD partition. The ESP and the Linux root appear in the list as
  `i` (MSDOS) and `j` (ext2fs), but they are only listed, not
  formatted. With 30 GB or more the layout includes /usr/src and
  /usr/obj, which the kernel build uses.
- **Sets:** location `disk`, "already mounted?" `no`. The install
  media is the installer stick: pick its sd device and partition `a`,
  and accept the default path. Keep the default set selection. The
  `comp` set (the compiler) is needed to build the kernel.
- **"Directory does not contain SHA256.sig. Continue without
  verification?": `yes`.** Snapshot install images carry only the
  SHA256 list; you checked the image itself in 3a.
- At the end, `fw_update` fails without a network. That's expected;
  it is run again in step 7.

The installer puts OpenBSD's boot loader on the ESP, which changes how
the laptop boots:
- it copies the loader to `\EFI\OpenBSD\BOOTX64.EFI` (which the GRUB
  entry from 3d chainloads);
- it overwrites `\EFI\BOOT\BOOTX64.EFI`, GRUB's copy, which the
  firmware's "EFI Hard Drive" entry boots;
- it adds a firmware boot entry, "OpenBSD", at the front of the boot
  order.

So from now on the laptop boots straight into OpenBSD, without GRUB.
Steps 5a and 6 undo this. Linux itself is untouched.

Reboot, removing the installer stick.

## 5. On OpenBSD: restore GRUB, add the driver

Log in as root.

### 5a. Put GRUB back at the firmware's default path

The ESP is the GPT partition disklabel shows as `MSDOS`, normally
`sd0i`:

    disklabel sd0 | grep -i msdos        # e.g. "i: ... MSDOS"
    mount_msdos /dev/sd0i /mnt
    ls /mnt/efi/*                        # alpine/, boot/ and openbsd/
    cp /mnt/efi/alpine/grubx64.efi /mnt/efi/boot/bootx64.efi
    umount /mnt

`efi/openbsd/BOOTX64.EFI`, which the installer wrote, stays: that is
what GRUB's "OpenBSD" entry starts. (`efi/boot/BOOTIA32.EFI`, also new,
is for 32-bit firmware and is never used here.)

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

The build takes several minutes. `make install` also hands the new
kernel's object files to KARL (OpenBSD's kernel relinking), so from now
on each boot relinks *your* kernel, with rtwb, in a new random order.
"Kernel has been relinked and is active on next reboot" in the boot
messages is normal.

This boot still goes straight to OpenBSD (the boot order is fixed in
step 6). `dmesg | grep rtwb` should show `rtwb0 at pci...`, and this
line:

    rtwb0: ACPI SAR limits: 2 GHz 19 dBm, 5 GHz 15 dBm

These are the laptop's own TX power caps from its ACPI tables, the ones
Linux applies. If dmesg says `no ACPI SAR limits found` instead, rtwb
refuses to bring the interface up (it would transmit louder than Linux);
send me the full dmesg.

If the new kernel misbehaves, the stock one is still there: at the
`boot>` prompt, type `boot /obsd`.

## 6. On Linux: make GRUB the default again

OpenBSD can't change the firmware's boot order itself: a running
OpenBSD system isn't allowed to write firmware variables. Linux can.

1. Reboot and press F12 for the boot menu. Pick "EFI Hard Drive
   (... KIOXIA)": that now starts GRUB again (step 5a). Boot Alpine.
2. As root, look at the boot entries:

       efibootmgr

   Before the install, `BootOrder` was `0000,2003,2002,2001` (checked
   2026-12-12). Now a new entry `Boot000X* OpenBSD` is in front:
   `BootOrder: 000X,0000,2003,2002,2001`. X is a free number; 0003 is
   already taken by a USB device entry, so it is probably 0004.
3. Put "EFI Hard Drive" back first and OpenBSD's entry last, using
   the number you saw:

       efibootmgr -o 0000,2003,2002,2001,000X

   (This only reorders the list; nothing is deleted.) Run `efibootmgr`
   again and check the BootOrder line.
4. Reboot. GRUB's menu appears with Alpine (the default) and OpenBSD.

If you'd rather not touch the boot order, you can skip this: the
laptop then boots OpenBSD by default, and F12 > "EFI Hard Drive" gets
you to GRUB and Alpine.

## 7. Use it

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

**Suspend** (lid close, `zzz`) works: rtwb disconnects and powers the
chip off before the sleep, and after the resume brings the interface
back up, which scans and reconnects by itself (a few seconds). This was
tested in the VM, including a real ACPI S3 sleep; hibernation (`ZZZ`)
was not tested.

Once the network works, run `fw_update`. It fetches firmware for other
devices, e.g. the Intel graphics. It does not touch rtwb's firmware.

## Keeping it up to date

- **A newer OpenBSD (sysupgrade -s):** it installs a stock kernel. Bring
  `~/openbsd-src` to the new snapshot's date, keep the rtwb commit on
  top (`git rebase`), and redo 3c, 5b and 5c. The upgrade also
  reinstalls the boot loader, overwriting GRUB's copy again, so redo
  5a too (the boot order from step 6 stays).
- **A newer rtwb:** copy the files of step 3b again, commit, and redo
  3c, 5b (the tar part) and 5c.

## If something goes wrong

The driver is the code tested in the VM against the real chip:
- It never writes the chip's efuse or flash.
- It uses only Realtek's stock firmware.
- Its TX power stays at or below Linux's, including this laptop's ACPI
  limits; without those limits it doesn't start (step 5c).

If the interface acts strangely, do `ifconfig rtwb0 down`, then save
`dmesg` (and, with RTWB_DEBUG, the output after `ifconfig rtwb0 debug
up`). A full power-off resets the chip.
