#!/usr/bin/env bash
# Configure the A17 graphics vendor image for the two host-provided Virtio serial ports.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "Usage: $0 graphics-vendor.raw new-serial-vendor.raw" >&2
    exit 2
fi
source_image=$(realpath -e -- "$1")
output=$(realpath -m -- "$2")
[[ ! -e "$output" ]]
work=$(mktemp -d -- "$(dirname "$output")/.openwsa-serial.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
cd "$work"
cp --sparse=always --reflink=auto -- "$source_image" vendor.raw
if debugfs -R stats vendor.raw | grep 'Filesystem features:' | grep -qw shared_blocks; then
    echo "Expected a writable ext4 graphics vendor image without shared blocks" >&2
    exit 1
fi
rc=/etc/ueventd.rc
legacy=/etc/init/openwsa_bridge_relay.rc
debugfs -R "dump $rc ueventd.rc" vendor.raw
debugfs -R "ea_get -f label $rc security.selinux" vendor.raw
debugfs -R "cat $legacy" vendor.raw | grep -Fx 'service openwsa_bridge_relay /vendor/bin/openwsa_bridge_relay'
if grep -Eq '^/dev/vport0p[12][[:space:]]' ueventd.rc; then
    echo "Unexpected existing rules for the OpenWsa serial ports" >&2
    exit 1
fi
cat >> ueventd.rc <<'EOF'

/dev/vport0p1 0600 system system
/dev/vport0p2 0600 system system
EOF
cat > commands <<EOF
rm $legacy
rm /bin/openwsa_bridge_relay
rm $rc
write ueventd.rc $rc
set_inode_field $rc uid 0
set_inode_field $rc gid 0
set_inode_field $rc mode 0100644
ea_set -f label $rc security.selinux
EOF
debugfs -w -f commands vendor.raw
debugfs -R "dump $rc installed.rc" vendor.raw
cmp ueventd.rc installed.rc
debugfs -R "ea_get -f installed.label $rc security.selinux" vendor.raw
cmp label installed.label
debugfs -R 'ls -p /etc/init' vendor.raw > init-files
debugfs -R 'ls -p /bin' vendor.raw > binaries
if grep -Fq '/openwsa_bridge_relay' init-files binaries; then exit 1; fi
e2fsck -fn vendor.raw
ln -- vendor.raw "$output"
