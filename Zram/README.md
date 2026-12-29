# Zram

`Zram.kext`: compressed RAM swap for NextBSD, as a GEOM class providing
`/dev/zram0` that the kext enables as swap itself.

Status: compression works (lz4 by default, zstd level 1 selectable) and the
kext loads and enables swap at boot on a Pi Zero 2 W; the pressure hardening
(reserve for pageout, real-memory cap, soft limit) is not yet tested on a box.

## Needs

nextbsd-kernel patch 0136 (nextbsd/nextbsd-kernel#485: `swapon_path()`, `swapoff_path()`, and a callback
for freed swap blocks, because the swap pager sends no BIO_DELETE). CI builds
against the kernel SDK and fails until that patch is in the SDK. For a kernel
without it, `make ZRAM_NO_SWAPON_EXPORT=1` builds a module that only provides
the device; run `swapon /dev/zram0` yourself.

## Defaults and tunables

Nothing needs configuring. At load the kext decides from the root file
system: on when the root is `ufs` (the Pi image, UFS installs) or `unionfs`
(the live ISO), off on `zfs` and anything else, because ZFS installs have no
swap by design and swap there lets the pager push app pages out while the ARC
still holds memory. dmesg (and `/var/log/system.log`) says which way it went,
e.g. `zram: on (root is ufs)` or `zram: off (root is zfs; kern.zram.enable=1
turns it on)`. `kern.zram.enable=1` forces it on, `0` forces it off.

When on, the device is created with a size of 200% of RAM (at most 16 GB) and a cap of 50% of RAM on the memory its
data may use. Storage is taken page by page when written, so an idle device
costs only its page table (8 bytes per 4 KB of device).

Set before loading (kenv, `loader.conf`, or `cmdline.txt` on the Pi as
`kern.zram.name=value`); all are also visible in `sysctl kern.zram`:

| name | default | meaning |
| --- | --- | --- |
| `enable` | -1 | -1 automatic (on when the root is `ufs` or `unionfs`), 0 off, 1 on |
| `size_pct` | 200 | device size, percent of RAM |
| `size_max_mb` | 16384 | largest device size derived from `size_pct` |
| `mem_limit_pct` | 50 | cap on memory for stored data, percent of RAM |
| `soft_limit_pct` | 90 | above this percent of the cap only pages that compress to half a page or better are accepted; 100 turns it off |
| `reserve_kb` | 0 | memory held back for the pageout daemon; 0 = RAM/256, at least 1536 and at most 4096 KB |
| `size_mb`, `mem_limit_mb` | 0 | absolute sizes in MB, override the percentages |
| `algorithm` | lz4 | `lz4` or `zstd`; changeable at run time, affects new writes only (each stored page remembers its algorithm) |

Statistics: `stored_pages` (compressed or raw), `zero_pages`, `raw_pages`,
`lz4_pages`, `zstd_pages`, `compressed_bytes` (what stored pages occupy,
raw pages count 4096), `orig_data_bytes` (`stored_pages` * 4096; the ratio is
`orig_data_bytes / compressed_bytes`), `mem_used` (bytes of the size classes
really taken plus the page table), `rejected_writes`, `device_size`,
`mem_limit`.

`mem_used` is what the cap is measured on: every item is charged
size * 10 / 9, because UMA slabs are at least 90% full of items (UMA picks
multi-page slabs for sizes that would waste more) and the kernel cannot tell
the pages a zone holds. It errs on the safe side. `item_bytes` is the sum of
the plain class sizes and `slab_overhead` the difference. `mem_used_total` is
`mem_used` plus the pageout reserve (`reserve_bytes`), so it is the most the
device holds. `reserve_uses` counts items the pageout daemon had to take from
the reserve (it grows only under real pressure), `soft_rejected` writes
refused only by the soft limit; `rejected_writes` includes both.

## How it stores

Zero pages cost nothing. A page that compresses to at most 3068 bytes goes
into a UMA zone for its 128 byte size class (4 byte header with length and
algorithm); anything else is stored raw in a 4096 byte class. The cap counts
the class sizes. Compressor scratch memory (lz4 state, zstd contexts, a
buffer) is allocated once per CPU at load and guarded by a mutex; nothing is
allocated in the I/O path. lz4 is vendored (`lz4.c`, v1.10.0, BSD-2-Clause);
zstd comes from the kernel (`zram_zstd.h` declares the entry points used).

Freed swap slots stay stored until overwritten on kernels without patch 0136.

Under pressure: each size-class zone keeps a reserve of items
(`uma_zone_reserve()`, filled at load). A swap pager write (BIO_SWAP, or any
thread of the pageout process) that cannot get an item or slab normally retries
with `M_USE_RESERVE`, so pageout can still hand pages to the device when free
memory is almost gone; the next normal allocation refills the reserve. Above
the soft limit raw pages and poor compressions are refused first.

A write that would exceed the cap fails with EIO (ENOMEM would make GEOM
retry forever) and the swap pager keeps every page of that cluster (it treats a
failed 128 KB cluster as failed in whole); zram then drops the copies it had
already stored for that request, so no memory sits in dead slots. Unloading swaps the device off first and refuses (EBUSY/ENOMEM) if
its contents do not fit back in memory.

## Loading at boot

`Zram` has no hardware, so its personality uses `IOProviderClass`
`IOResources` (Darwin's always-present nub). kextd pushes it at boot and the
kernel asks kextd to load the bundle at once; nothing to configure. Needs
the kextd and kernel IOResources support (nextbsd/nextbsd-userland#781 and
nextbsd/nextbsd-kernel#486). `IOResourceMatch` is accepted
but not interpreted. The bundle must sit in `/System/Library/Extensions`.

## Building

Built like the other kexts with their own Makefile (`KEXT_MODULE=local` in
`kext.env`), against the kernel SDK. Its personality comes from
`tools/gen-resources-personality.sh`.
