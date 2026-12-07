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

# Register the driver with config(8), once.
if ! grep -q '^device[[:space:]]*rtwb' $SYS/dev/pci/files.pci; then
	cat >> $SYS/dev/pci/files.pci <<'EOF'

# Realtek RTL8852BE 802.11ax (rtwb test driver)
device	rtwb: ifnet, wlan, firmload
attach	rtwb at pci
file	dev/pci/if_rtwb.c		rtwb
EOF
fi

# GPU drivers are dropped: irrelevant in the VM, and they are half the
# kernel's size, which matters because the test VM loads it over TFTP.
sed -E -e 's/^config[[:space:]]+bsd[[:space:]].*/config bsd root on sd0a swap on sd0b/' \
    -e '/inteldrm|radeondrm|amdgpu|intagp/d' \
    $CONF/GENERIC > $CONF/RTWB_GENERIC.new
cat > $CONF/RTWB.new <<'EOF'
include "arch/amd64/conf/RTWB_GENERIC"

option	MULTIPROCESSOR
cpu*	at mainbus?

rtwb*	at pci?
EOF

# Re-run config(8) only when the configuration actually changed; it
# regenerates headers and would otherwise force a large rebuild.
stamp=$(cat $CONF/RTWB_GENERIC.new $CONF/RTWB.new $SYS/dev/pci/files.pci \
    $SYS/conf/files | sha256)
for f in RTWB_GENERIC RTWB; do mv $CONF/$f.new $CONF/$f; done
if [ ! -f $OBJ/.config-stamp ] || [ "$(cat $OBJ/.config-stamp)" != "$stamp" ]; then
	mkdir -p $OBJ
	config -b $OBJ -s $SYS $CONF/RTWB
	echo "$stamp" > $OBJ/.config-stamp
fi

cd $OBJ
make -j"$JOBS" >make.log 2>&1 || { tail -60 make.log; exit 1; }
grep -E 'warning:' make.log || true
# Boot copy without DWARF (ddb symbols and CTF are kept).
ctfstrip -o $OBJ/bsd.boot $OBJ/bsd
ls -l $OBJ/bsd $OBJ/bsd.boot
