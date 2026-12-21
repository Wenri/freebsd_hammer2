FreeBSD [HAMMER2](https://gitweb.dragonflybsd.org/dragonfly.git/blob/HEAD:/sys/vfs/hammer2/DESIGN)
========

## Requirements

+ FreeBSD 14.x

+ src tree under /usr/src

## Build

        $ cd freebsd_hammer2
        $ make

## Install

        $ cd freebsd_hammer2
        $ make install

## Uninstall

        $ cd freebsd_hammer2
        $ make uninstall

## Optional bulkfree discard

With the patched kernel module, `vfs.hammer2.discard=1` enables TRIM/UNMAP
during privileged `hammer2 bulkfree` passes. The switch is global and defaults
to **off**. This follows the [RAID6 bulkfree discard design](https://github.com/bzenowich/hammer2-raid6/commit/4c9d12b30360656ac05b8020e296bf7a4aa84ccb)
using FreeBSD's existing freemap and GEOM providers. It requires no disk
format or userland ABI change.

The second pass discards newly reclaimed whole 64 KiB buffers. A pass cannot
retroactively trim old free space. Before each request the kernel rechecks
the allocation map and buffer cache, then holds the freemap leaf exclusively
until the request completes. Rate limiting runs after the leaf is released.
See `hammer2(8)` for the controls, counters and conditions that inhibit
discard. On encrypted storage, discard can expose which regions are unused.

### Tests

On FreeBSD, run the unprivileged test from the repository root. It uses
the actual discard code with an in-memory freemap and a simulated provider.

    cc -O2 -Wall -Wextra -Werror -o /tmp/test-discard script/test-discard.c
    /tmp/test-discard

For the kernel test, boot a disposable FreeBSD VM with a non-HAMMER2 root,
load the patched module, and install the HAMMER2 tools. As root in the VM,
run the following command with no other HAMMER2 mounts present.

    HAMMER2_DISCARD_TEST=1 sh script/test-discard.sh

The script creates a temporary memory disk, checks the disabled and enabled
paths, then verifies live files, a snapshot and newly written data after
remounting. It accepts no device arguments.
Set `HAMMER2_DISCARD_GELI=1` as well to test the same sequence through
a temporary AES-XTS GELI provider with 4 KiB sectors.
