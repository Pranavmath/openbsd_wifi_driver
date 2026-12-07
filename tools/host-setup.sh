#!/bin/sh
# One-time host setup for the rtwb test platform. Run as root:
#     doas sh tools/host-setup.sh
#
# 1. Installs the OpenSSH client (to control the OpenBSD VMs).
# 2. Installs tools/rtwb-vfio to /usr/local/sbin, root-owned.
# 3. Lets the invoking user run exactly that helper via doas, no password.
#
# Undo: doas rm /usr/local/sbin/rtwb-vfio /etc/doas.d/rtwb.conf

set -eu

[ "$(id -u)" = 0 ] || { echo "run as root: doas sh $0" >&2; exit 1; }
USER_NAME=${DOAS_USER:?run via doas}
HERE=$(cd "$(dirname "$0")" && pwd)

apk add openssh-client-default

mkdir -p /usr/local/sbin
install -o root -g root -m 0755 "$HERE/rtwb-vfio" /usr/local/sbin/rtwb-vfio

mkdir -p /etc/doas.d
cat > /etc/doas.d/rtwb.conf <<EOF
permit nopass $USER_NAME as root cmd /usr/local/sbin/rtwb-vfio
EOF
chmod 0400 /etc/doas.d/rtwb.conf
doas -C /etc/doas.d/rtwb.conf

echo "host setup done"
