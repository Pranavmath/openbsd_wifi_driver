#!/bin/sh
# Runs inside the build VM. Builds the RTWB test kernel from /usr/src/sys
# (with this repo's sys/ overlay already copied in) into /usr/obj/rtwb/bsd.
#
# The RTWB config is GENERIC.MP + rtwb, with root fixed to sd0a (the test VM
# loads the kernel over PXE, so the kernel can't infer its root disk from
# the boot device) and without GPU drivers.

set -eu

SYS=/usr/src/sys
CONF=$SYS/arch/amd64/conf
OBJ=/usr/obj/rtwb
JOBS=$(sysctl -n hw.ncpuonline)

# Register the driver with config(8): files.pci includes our files.rtwb.
# (Older versions of this script appended the rules inline; drop those.)
if grep -q '^device[[:space:]]*rtwb' $SYS/dev/pci/files.pci; then
	sed -i '/^# Realtek RTL8852BE 802.11ax (rtwb test driver)$/,/^file.*if_rtwb\.c/d' \
	    $SYS/dev/pci/files.pci
fi
grep -q 'files.rtwb' $SYS/dev/pci/files.pci ||
	echo 'include "dev/pci/files.rtwb"' >> $SYS/dev/pci/files.pci

# GPU drivers are dropped: irrelevant in the VM, and they are half the
# kernel's size, which matters because the test VM loads it over TFTP.
sed -E -e 's/^config[[:space:]]+bsd[[:space:]].*/config bsd root on sd0a swap on sd0b/' \
    -e '/inteldrm|radeondrm|amdgpu|intagp/d' \
    $CONF/GENERIC > $CONF/RTWB_GENERIC.new
cat > $CONF/RTWB.new <<'EOF'
include "arch/amd64/conf/RTWB_GENERIC"

option	MULTIPROCESSOR
cpu*	at mainbus?

option	RTWB_DEBUG

rtwb*	at pci?
EOF

# Re-run config(8) only when the configuration actually changed; it
# regenerates headers and would otherwise force a large rebuild.
stamp=$(cat $CONF/RTWB_GENERIC.new $CONF/RTWB.new $SYS/dev/pci/files.pci \
    $SYS/dev/pci/files.rtwb $SYS/conf/files | sha256)
for f in RTWB_GENERIC RTWB; do mv $CONF/$f.new $CONF/$f; done
if [ ! -f $OBJ/.config-stamp ] || [ "$(cat $OBJ/.config-stamp)" != "$stamp" ]; then
	mkdir -p $OBJ
	config -b $OBJ -s $SYS $CONF/RTWB
	# Options may have changed; objects built with old flags are stale.
	make -C $OBJ clean >/dev/null
	echo "$stamp" > $OBJ/.config-stamp
fi

cd $OBJ
if ! make -j"$JOBS" >make.log 2>&1; then
	grep -E -A4 'error:|warning:|\*\*\* ' make.log | grep -v '^cc ' | head -80
	exit 1
fi
grep -E 'warning:' make.log || true
# Boot copy without DWARF (ddb symbols and CTF are kept).
ctfstrip -o $OBJ/bsd.boot $OBJ/bsd
ls -l $OBJ/bsd $OBJ/bsd.boot
