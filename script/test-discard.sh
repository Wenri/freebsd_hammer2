#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
#
# Disposable, isolated FreeBSD VM only. Install the tools and load hammer2.ko,
# then run as root with HAMMER2_DISCARD_TEST=1 sh script/test-discard.sh
# The discard switch is global. Keep all other HAMMER2 filesystems unmounted.
set -eu
PATH=/sbin:/bin:/usr/sbin:/usr/bin:/usr/local/sbin:/usr/local/bin
export PATH

fail() { echo "FAIL: $*" >&2; exit 1; }
counter() { sysctl -n "vfs.hammer2.discard_$1"; }

[ "$#" -eq 0 ] || fail "No arguments accepted"
[ "${HAMMER2_DISCARD_TEST:-}" = 1 ] || fail "Set HAMMER2_DISCARD_TEST=1 in a disposable VM"
[ "$(uname -s)" = FreeBSD ] && [ "$(id -u)" = 0 ] || fail "Requires FreeBSD root"
mounts=$(mount -p)
printf '%s\n' "$mounts" | awk '
	$2 == "/" { root = 1 }
	tolower($3) == "hammer2" { busy = 1 }
	END { exit (!root || busy) }
' || fail "Cannot verify root or a HAMMER2 filesystem is mounted"
original=$(sysctl -n vfs.hammer2.discard)
[ "$original" = 0 ] || fail "Expected discard to be off by default"
[ "$(sysctl -n vfs.hammer2.dedup_enable)" = 0 ] || fail "Deduplication inhibits discard"
cmds=$(counter cmds)
blocks=$(counter blocks)
errors=$(counter errors)

cleanup() {
	rc=$?
	trap - EXIT
	trap '' HUP INT TERM
	if [ "$armed" = 1 ]; then
		sysctl "vfs.hammer2.discard=$original" >/dev/null || rc=1
	fi
	umount "$mnt" 2>/dev/null || :
	if [ -n "$eli" ]; then
		geli detach "$eli" || rc=1
	fi
	case "$unit" in
	''|*[!0-9]*) ;;
	*) mdconfig -d -u "$unit" || rc=1 ;;
	esac
	rmdir "$mnt" || rc=1
	if [ "$rc" -eq 0 ]; then
		echo "PASS: bulkfree discard, reuse and snapshot retention"
	fi
	exit "$rc"
}

armed=0
unit=
eli=
size=256
payload=136
if [ "${HAMMER2_DISCARD_GELI:-0}" = 1 ]; then
	size=96
	payload=48
fi
mnt=$(mktemp -d /tmp/h2-discard.XXXXXXXX)
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
unit=$(mdconfig -a -n -t swap -s "${size}m")
case "$unit" in ''|*[!0-9]*) fail "Invalid md unit" ;; esac
dev=/dev/md$unit
if [ "${HAMMER2_DISCARD_GELI:-0}" = 1 ]; then
	geli onetime -e AES-XTS -l 256 -s 4096 "$dev"
	eli=$dev.eli
	dev=$eli
fi
diskinfo -v "$dev" | grep -q 'Yes.*TRIM/UNMAP support' ||
	fail "$dev does not advertise delete support"
newfs_hammer2 -L DATA "$dev"
mount_hammer2 "$dev@DATA" "$mnt"

write_mib() {
	head -c "$(($2 * 1048576))" /dev/urandom > "$mnt/$1"
	[ "$(stat -f %z "$mnt/$1")" -eq "$(($2 * 1048576))" ] || fail "Short write to $1"
}
remount() {
	umount "$mnt"
	mount_hammer2 "$dev@DATA" "$mnt"
}

# A mode-000 inode must survive until its last link and open descriptor go.
unlink_warnings() {
	messages=$(dmesg) || return 1
	printf '%s\n' "$messages" | awk -v msg="inum $1 unlinked but not disposed" '
		index($0, msg) { ++n }
		END { print n + 0 }
	'
}
echo retained > "$mnt/mode000"
ln "$mnt/mode000" "$mnt/other-link"
inum=$(stat -f %i "$mnt/mode000")
hex=$(printf '%016x' "$inum")
before=$(unlink_warnings "$hex") || fail "Cannot read kernel log before unlink"
(
	exec 3< "$mnt/mode000"
	chmod 000 "$mnt/mode000"
	rm -f "$mnt/mode000"
	[ "$(stat -f '%i %l' "$mnt/other-link")" = "$inum 1" ] ||
		fail "Unlink lost the remaining hard link"
	rm -f "$mnt/other-link"
	[ "$(cat <&3)" = retained ] || fail "Open descriptor lost unlinked data"
)
remount
after=$(unlink_warnings "$hex") || fail "Cannot read kernel log after unlink"
[ "$after" = "$before" ] ||
	fail "Mode-000 inode $hex reached reclaim without disposal"

# Make the disabled control cover actual reclamation, including the second pass.
write_mib control 8
remount
rm "$mnt/control"
hammer2 bulkfree "$mnt"
hammer2 bulkfree "$mnt"
[ "$(counter cmds)" = "$cmds" ] && [ "$(counter blocks)" = "$blocks" ] ||
	fail "Discard ran while disabled"

write_mib held 4
held=$(sha256 -q "$mnt/held")
hammer2 snapshot "$mnt" SNAP
rm "$mnt/held"
write_mib keep 4
keep=$(sha256 -q "$mnt/keep")
write_mib victim "$payload"
remount
rm "$mnt/victim"
hammer2 bulkfree "$mnt"		# allocated -> staged
[ "$(counter cmds)" = "$cmds" ] && [ "$(counter blocks)" = "$blocks" ] ||
	fail "Unexpected discard before enabling"
armed=1
sysctl vfs.hammer2.discard=1 >/dev/null
hammer2 bulkfree "$mnt"		# staged -> free
sysctl "vfs.hammer2.discard=$original" >/dev/null
armed=0
[ "$(counter errors)" = "$errors" ] || fail "Delete command failed"
[ "$(counter cmds)" -gt "$cmds" ] && [ "$(counter blocks)" -gt "$blocks" ] ||
	fail "No successful discard on $dev (skipped total $(counter skipped))"

# Two full payloads plus the filesystem reserves cannot fit together.
write_mib replacement "$payload"
replacement=$(sha256 -q "$mnt/replacement")
remount
[ "$(sha256 -q "$mnt/keep")" = "$keep" ] || fail "Live file changed"
[ "$(sha256 -q "$mnt/replacement")" = "$replacement" ] || fail "Reused storage corrupt"
umount "$mnt"
mount_hammer2 -o ro "$dev@SNAP" "$mnt"
[ "$(sha256 -q "$mnt/held")" = "$held" ] || fail "Snapshot data changed"
umount "$mnt"
