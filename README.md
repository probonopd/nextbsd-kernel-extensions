# nextbsd-kernel-extensions-zram

`Zram.kext`: compressed RAM swap for NextBSD, as a GEOM class providing
`/dev/zram0` that the kext enables as swap itself.

Status: compression works (lz4 by default, zstd level 1 selectable); the
behavior under heavy memory pressure is not hardened yet (see Open items).

## Needs

nextbsd-kernel patch 0136 (`swapon_path()`, `swapoff_path()`, and a callback
for freed swap blocks, because the swap pager sends no BIO_DELETE). CI builds
against the kernel SDK and fails until that patch is in the SDK. For a kernel
without it, `make ZRAM_NO_SWAPON_EXPORT=1` builds a module that only provides
the device; run `swapon /dev/zram0` yourself.

## Defaults and tunables

Nothing needs configuring. At load the device is created when RAM is at most
2 GB, with a size of 100% of RAM and a cap of 25% of RAM on the memory its
data may use. Storage is taken page by page when written, so an idle device
costs only its page table (8 bytes per 4 KB of device).

Set before loading (kenv, `loader.conf`, or `cmdline.txt` on the Pi as
`kern.zram.name=value`); all are also visible in `sysctl kern.zram`:

| name | default | meaning |
| --- | --- | --- |
| `enable` | 2 | 0 off, 1 on, 2 on if RAM <= `auto_max_mb` |
| `auto_max_mb` | 2048 | limit for `enable=2` |
| `size_pct` | 100 | device size, percent of RAM |
| `mem_limit_pct` | 25 | cap on memory for stored data, percent of RAM |
| `size_mb`, `mem_limit_mb` | 0 | absolute sizes in MB, override the percentages |
| `algorithm` | lz4 | `lz4` or `zstd`; changeable at run time, affects new writes only (each stored page remembers its algorithm) |

Statistics: `stored_pages` (compressed or raw), `zero_pages`, `raw_pages`,
`lz4_pages`, `zstd_pages`, `compressed_bytes` (what stored pages occupy,
raw pages count 4096), `orig_data_bytes` (`stored_pages` * 4096; the ratio is
`orig_data_bytes / compressed_bytes`), `mem_used` (bytes of the size classes
really taken plus the page table), `rejected_writes`, `device_size`,
`mem_limit`.

## How it stores

Zero pages cost nothing. A page that compresses to at most 3068 bytes goes
into a UMA zone for its 128 byte size class (4 byte header with length and
algorithm); anything else is stored raw in a 4096 byte class. The cap counts
the class sizes. Compressor scratch memory (lz4 state, zstd contexts, a
buffer) is allocated once per CPU at load and guarded by a mutex; nothing is
allocated in the I/O path. lz4 is vendored (`lz4.c`, v1.10.0, BSD-2-Clause);
zstd comes from the kernel (`zram_zstd.h` declares the entry points used).

Open items for pressure hardening: UMA slab waste is not in `mem_used`;
freed swap slots stay stored until overwritten on kernels without patch 0136.

A write that would exceed the cap fails with ENOMEM and the swap pager keeps
the page. Unloading swaps the device off first and refuses (EBUSY/ENOMEM) if
its contents do not fit back in memory.

## Loading at boot

`Zram` has no hardware, so its personality uses `IOProviderClass`
`IOResources` (Darwin's always-present nub). kextd pushes it at boot and the
kernel asks kextd to load the bundle at once; nothing to configure. Needs
the kextd and kernel IOResources support (nextbsd-userland and
nextbsd-kernel, branch `ioresources-match`). `IOResourceMatch` is accepted
but not interpreted. The bundle must sit in `/System/Library/Extensions`.

## Building

CI (`.github/workflows/build.yml`) builds `Zram.kext` for amd64 and arm64
against the kernel SDK. `tools/box-build.sh` builds the module directly on a
running NextBSD arm64 system from the installed headers, for development.
