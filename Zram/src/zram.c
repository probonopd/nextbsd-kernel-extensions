/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * zram0: a swap device that lives in RAM, holding its pages compressed.
 *
 * On a machine with 1 or 2 GB, swapping to an SD card makes the desktop
 * stall for seconds; swapping to a slice of RAM that holds the pages
 * compressed is far faster and effectively enlarges the memory.
 *
 * The write path runs in the pageout thread when memory is short, so it must
 * not sleep and must not wait for memory. Storage therefore comes from UMA
 * zones taken with M_NOWAIT, and the compressors work in buffers allocated at
 * load; when memory or the cap is exhausted the write completes with EIO and
 * the swap pager keeps the page. It must not be ENOMEM: GEOM resubmits a bio
 * that fails with ENOMEM forever, which livelocks the pageout path (and the
 * whole machine) once the cap is reached and nothing is ever freed.
 *
 * Page table: one word per 4 KB sector of the device. 0 is an empty slot, 1
 * a page of zeros (no storage), otherwise a pointer to an item, with bit 1
 * set when the item is the page uncompressed. A compressed item starts with
 * a 4 byte header holding the compressed length and the algorithm that made
 * it, so the algorithm may be switched at run time and old pages still read.
 *
 * The cap is charged with each item's class size plus an estimate of slab
 * waste (see zram_class_charge()); the pageout daemon has a reserve of items
 * in every zone (see zram_item_alloc()).
 *
 * Items come from one zone per size class (128 byte steps up to 3072, plus
 * a 4096 byte class for pages that do not compress to 3/4 of a page). A page
 * that would not save at least a quarter is stored as is: the time spent
 * decompressing it later would buy nothing.
 *
 * Compressor state: lz4 and zstd need tens of KB of scratch each, far too
 * much for the kernel stack, and must not be allocated in the I/O path. So
 * there is one set of buffers (a "worker context") per CPU, allocated at
 * load. A context is guarded by a mutex rather than by pinning the thread or
 * a critical section: zstd takes over 100 us per page on a Cortex-A53, which
 * is too long to keep preemption off, and a thread that is preempted while
 * holding its context only makes a thread of the same CPU try another one.
 * Callers start at the context of their own CPU (no contention in the common
 * case) and take the first free one.
 *
 * The swap pager sends no BIO_DELETE, so the kernel (patch 0136) calls
 * zram_free_range() when it frees swap blocks; without it a swapped-in page
 * would keep its copy here until the slot was overwritten.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/lock.h>
#include <sys/bio.h>
#include <sys/sysctl.h>
#include <sys/limits.h>
#include <sys/proc.h>
#include <sys/pcpu.h>
#include <sys/smp.h>
#include <sys/types.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <machine/atomic.h>

#include <vm/vm.h>
#include <vm/uma.h>
#include <vm/swap_pager.h>

#include <geom/geom.h>

#include "lz4.h"
#include "zram_zstd.h"

#define	ZRAM_NAME	"zram0"
#define	ZRAM_PATH	"/dev/" ZRAM_NAME
#define	ZRAM_NSTRIPES	64
#define	ZRAM_ALGO_MAX	16

/* Page table words. */
#define	ZRAM_ZERO	((uintptr_t)1)
#define	ZRAM_RAW	((uintptr_t)2)
#define	ZRAM_TAGS	((uintptr_t)7)

/*
 * Size classes. Item sizes include the header; the last class (index
 * ZRAM_NCLASS) holds raw pages and has no header.
 */
#define	ZRAM_CLASS_STEP	128
#define	ZRAM_NCLASS	24
#define	ZRAM_MAX_ITEM	(ZRAM_CLASS_STEP * ZRAM_NCLASS)	/* 3072 */
#define	ZRAM_HDR	4
#define	ZRAM_MAX_CLEN	(ZRAM_MAX_ITEM - ZRAM_HDR)

#define	ZRAM_LZ4	1
#define	ZRAM_ZSTD	2
#define	ZRAM_ZSTD_LEVEL	1

struct zram_hdr {
	uint16_t	clen;
	uint8_t		algo;
	uint8_t		pad;
};

CTASSERT(sizeof(struct zram_hdr) == ZRAM_HDR);

static MALLOC_DEFINE(M_ZRAM, "zram", "compressed RAM swap");

/* One set of compressor buffers; see the comment at the top. */
struct zram_ctx {
	struct mtx	mtx;
	void		*lz4;		/* LZ4_stream_t */
	ZSTD_CCtx	*zcctx;
	ZSTD_DCtx	*zdctx;
	char		*buf;		/* one header plus ZRAM_MAX_CLEN */
	void		*zcmem;
	void		*zdmem;
};

/*
 * Tunables. They are read when the module loads (kenv, so loader.conf or
 * cmdline.txt on the Pi); all but the algorithm only take effect at the next
 * load.
 */
static SYSCTL_NODE(_kern, OID_AUTO, zram, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "Compressed RAM swap");

/*
 * Automatic by default, decided from the root file system: live media and
 * UFS installs (the Pi image) have no swap and benefit, while ZFS installs
 * have no swap by design and, with swap present, the pager would push app
 * pages out while the ARC still holds memory.
 */
#define	ZRAM_ENABLE_AUTO	(-1)
static int zram_enable = ZRAM_ENABLE_AUTO;
SYSCTL_INT(_kern_zram, OID_AUTO, enable, CTLFLAG_RWTUN, &zram_enable, 0,
    "-1 = automatic (on when root is ufs or unionfs), 0 = off, 1 = on");

/*
 * Twice RAM: desktop pages compress about 3-5:1, so a cap of half of RAM
 * holds far more than RAM's worth of pages; a smaller device would run
 * out of slots ("out of swap space") long before the cap is reached. The
 * swap pager also keeps the slot of a page it has read back. Unused slots
 * cost only their page table entry (8 bytes per 4 KB).
 */
static u_int zram_size_pct = 200;
SYSCTL_UINT(_kern_zram, OID_AUTO, size_pct, CTLFLAG_RWTUN, &zram_size_pct, 0,
    "Device size in percent of RAM");

/*
 * The page table grows with the device and is always allocated, so on a
 * machine with much RAM the percentage alone would cost tens of MB for
 * slots that are never used.
 */
static u_int zram_size_max_mb = 16384;
SYSCTL_UINT(_kern_zram, OID_AUTO, size_max_mb, CTLFLAG_RWTUN,
    &zram_size_max_mb, 0, "Largest device size in MB derived from size_pct");

/*
 * Half of RAM: on a small machine with a desktop the cap, not the device,
 * was what ran out first at 25%, and the OOM killer then took apps while
 * half of RAM still held reclaimable data. More than half would leave too
 * little for the page cache and the working set.
 */
static u_int zram_mem_limit_pct = 50;
SYSCTL_UINT(_kern_zram, OID_AUTO, mem_limit_pct, CTLFLAG_RWTUN,
    &zram_mem_limit_pct, 0, "Most RAM the stored data may use, in percent");

static u_int zram_soft_limit_pct = 90;
SYSCTL_UINT(_kern_zram, OID_AUTO, soft_limit_pct, CTLFLAG_RWTUN,
    &zram_soft_limit_pct, 0,
    "Above this percent of the memory cap only pages that compress to half a page or better are accepted; 100 = off");

static u_int zram_size_mb;
SYSCTL_UINT(_kern_zram, OID_AUTO, size_mb, CTLFLAG_RWTUN, &zram_size_mb, 0,
    "Device size in MB; overrides size_pct when not 0");

static u_int zram_mem_limit_mb;
SYSCTL_UINT(_kern_zram, OID_AUTO, mem_limit_mb, CTLFLAG_RWTUN,
    &zram_mem_limit_mb, 0, "Memory cap in MB; overrides mem_limit_pct when not 0");

/*
 * The algorithm for new writes. The string is what the user sees; the
 * number is what the write path reads, so a write never parses text.
 */
/*
 * Memory held back for the pageout daemon, see zram_item_alloc(). 0 = chosen
 * at load: 1/256 of RAM, at least 1.5 MB (one full 32 page cluster of any
 * size class) and at most 4 MB.
 */
static u_int zram_reserve_kb;
SYSCTL_UINT(_kern_zram, OID_AUTO, reserve_kb, CTLFLAG_RWTUN,
    &zram_reserve_kb, 0,
    "Memory kept free for pageout writes, in KB; 0 = automatic (RAM/256, 1.5 to 4 MB)");

static char zram_algorithm[ZRAM_ALGO_MAX] = "lz4";
static u_int zram_algo = ZRAM_LZ4;

static int
zram_parse_algo(const char *name)
{
	if (strcmp(name, "lz4") == 0) {
		return (ZRAM_LZ4);
	}
	if (strcmp(name, "zstd") == 0) {
		return (ZRAM_ZSTD);
	}
	return (0);
}

static int
sysctl_algorithm(SYSCTL_HANDLER_ARGS)
{
	char name[ZRAM_ALGO_MAX];
	int algo, error;

	strlcpy(name, zram_algorithm, sizeof(name));
	error = sysctl_handle_string(oidp, name, sizeof(name), req);
	if (error != 0 || req->newptr == NULL) {
		return (error);
	}
	algo = zram_parse_algo(name);
	if (algo == 0) {
		return (EINVAL);
	}
	strlcpy(zram_algorithm, name, sizeof(zram_algorithm));
	atomic_store_int(&zram_algo, algo);
	return (0);
}
SYSCTL_PROC(_kern_zram, OID_AUTO, algorithm,
    CTLTYPE_STRING | CTLFLAG_RWTUN | CTLFLAG_MPSAFE, zram_algorithm,
    sizeof(zram_algorithm), sysctl_algorithm, "A",
    "Compression algorithm for new writes (lz4 or zstd)");

struct zram_softc {
	struct g_geom	*gp;
	struct g_provider *pp;
	uma_zone_t	zone[ZRAM_NCLASS + 1];
	char		zname[ZRAM_NCLASS + 1][12];
	uintptr_t	*table;
	struct zram_ctx	*ctx;
	u_int		nctx;
	uint64_t	nslots;
	uint64_t	size;		/* device size in bytes */
	uint64_t	mem_limit;	/* cap for stored data in bytes */
	uint64_t	soft_limit;	/* above this, poorly compressing pages are refused */
	u_long		item_bytes;	/* sum of the class sizes of live items */
	u_long		charged_bytes;	/* what the live items cost, slab waste included; the cap applies to this */
	u_long		stored_pages;	/* pages held in items */
	u_long		zero_pages;
	u_long		raw_pages;
	u_long		lz4_pages;
	u_long		zstd_pages;
	u_long		payload_bytes;	/* bytes the stored pages occupy */
	u_long		rejected_writes;
	u_long		soft_rejected;	/* writes refused by the soft limit only */
	u_long		reserve_uses;	/* items that came out of the reserve */
	u_long		reserve_bytes;	/* what the reserve holds back */
	bool		swapped_on;
	struct mtx	stripe[ZRAM_NSTRIPES];
};

static struct zram_softc zr;

SYSCTL_U64(_kern_zram, OID_AUTO, device_size, CTLFLAG_RD, &zr.size, 0,
    "Device size in bytes");
SYSCTL_U64(_kern_zram, OID_AUTO, mem_limit, CTLFLAG_RD, &zr.mem_limit, 0,
    "Memory cap in bytes");
SYSCTL_ULONG(_kern_zram, OID_AUTO, stored_pages, CTLFLAG_RD,
    &zr.stored_pages, 0, "Pages stored in items (compressed or raw)");
SYSCTL_ULONG(_kern_zram, OID_AUTO, zero_pages, CTLFLAG_RD, &zr.zero_pages, 0,
    "Zero pages held as a marker");
SYSCTL_ULONG(_kern_zram, OID_AUTO, raw_pages, CTLFLAG_RD, &zr.raw_pages, 0,
    "Pages stored uncompressed because they did not compress well enough");
SYSCTL_ULONG(_kern_zram, OID_AUTO, lz4_pages, CTLFLAG_RD, &zr.lz4_pages, 0,
    "Pages held compressed with lz4");
SYSCTL_ULONG(_kern_zram, OID_AUTO, zstd_pages, CTLFLAG_RD, &zr.zstd_pages, 0,
    "Pages held compressed with zstd");
SYSCTL_ULONG(_kern_zram, OID_AUTO, compressed_bytes, CTLFLAG_RD,
    &zr.payload_bytes, 0,
    "Bytes the stored pages occupy without size-class rounding (raw pages count 4096)");
SYSCTL_ULONG(_kern_zram, OID_AUTO, item_bytes, CTLFLAG_RD, &zr.item_bytes, 0,
    "Sum of the size classes of the live items, in bytes");
SYSCTL_ULONG(_kern_zram, OID_AUTO, reserve_bytes, CTLFLAG_RD,
    &zr.reserve_bytes, 0, "Memory held back for pageout writes, in bytes");
SYSCTL_ULONG(_kern_zram, OID_AUTO, reserve_uses, CTLFLAG_RD,
    &zr.reserve_uses, 0,
    "Items the pageout daemon had to take out of the reserve (memory was short)");
SYSCTL_ULONG(_kern_zram, OID_AUTO, soft_rejected, CTLFLAG_RD,
    &zr.soft_rejected, 0,
    "Writes refused only because the memory use was above the soft limit and the page compressed badly");
SYSCTL_ULONG(_kern_zram, OID_AUTO, rejected_writes, CTLFLAG_RD,
    &zr.rejected_writes, 0, "Writes refused because the memory cap was hit");

static int
sysctl_orig_bytes(SYSCTL_HANDLER_ARGS)
{
	uint64_t n;

	n = (uint64_t)atomic_load_long(&zr.stored_pages) * PAGE_SIZE;
	return (sysctl_handle_64(oidp, &n, 0, req));
}
SYSCTL_PROC(_kern_zram, OID_AUTO, orig_data_bytes,
    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, sysctl_orig_bytes,
    "QU", "Uncompressed size of the pages held in items, in bytes");

static int
sysctl_mem_used(SYSCTL_HANDLER_ARGS)
{
	uint64_t used;

	used = (uint64_t)atomic_load_long(&zr.charged_bytes) +
	    zr.nslots * sizeof(zr.table[0]);
	return (sysctl_handle_64(oidp, &used, 0, req));
}

static int
sysctl_slab_overhead(SYSCTL_HANDLER_ARGS)
{
	uint64_t over;

	over = (uint64_t)atomic_load_long(&zr.charged_bytes) -
	    (uint64_t)atomic_load_long(&zr.item_bytes);
	return (sysctl_handle_64(oidp, &over, 0, req));
}

static int
sysctl_mem_used_total(SYSCTL_HANDLER_ARGS)
{
	uint64_t used;

	/*
	 * An upper bound: reserve items that were handed out are counted in
	 * the charged bytes as well.
	 */
	used = (uint64_t)atomic_load_long(&zr.charged_bytes) +
	    zr.nslots * sizeof(zr.table[0]) + zr.reserve_bytes;
	return (sysctl_handle_64(oidp, &used, 0, req));
}
SYSCTL_PROC(_kern_zram, OID_AUTO, mem_used_total,
    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, sysctl_mem_used_total,
    "QU", "Everything the device holds: mem_used plus the pageout reserve, in bytes");
SYSCTL_PROC(_kern_zram, OID_AUTO, slab_overhead,
    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, sysctl_slab_overhead,
    "QU", "Estimated memory the slabs hold beyond the items, in bytes");
SYSCTL_PROC(_kern_zram, OID_AUTO, mem_used,
    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, sysctl_mem_used, "QU",
    "Memory the cap is measured on (stored items with slab overhead) plus the page table, in bytes");

static struct mtx *
zram_stripe(uint64_t slot)
{
	return (&zr.stripe[slot % ZRAM_NSTRIPES]);
}

static bool
zram_page_is_zero(const void *page)
{
	const uint64_t *p;
	size_t i;

	p = page;
	for (i = 0; i < PAGE_SIZE / sizeof(*p); i++) {
		if (p[i] != 0) {
			return (false);
		}
	}
	return (true);
}

/* Index of the smallest class that holds an item of this many bytes. */
static u_int
zram_class_of(size_t itemsize)
{
	return ((itemsize + ZRAM_CLASS_STEP - 1) / ZRAM_CLASS_STEP - 1);
}

static size_t
zram_class_size(u_int class)
{
	if (class == ZRAM_NCLASS) {
		return (PAGE_SIZE);
	}
	return ((size_t)(class + 1) * ZRAM_CLASS_STEP);
}

/*
 * What an item of a class really costs. UMA picks the slab layout so that at
 * least 90% of a slab holds items (it uses several pages per slab for sizes
 * that would waste more; UMA_MAX_WASTE), and the kernel offers no way to ask
 * for the pages a zone holds. Counting only the class sizes would let the
 * cap, which is meant to bound real memory, be exceeded by up to a ninth;
 * charging size * 10 / 9 bounds it from above. The estimate is on the safe
 * side: it makes the cap trigger a little early, never late.
 */
static size_t
zram_class_charge(u_int class)
{
	return ((zram_class_size(class) * 10 + 8) / 9);
}

/*
 * Charge the memory for an item against the cap before taking it, so a burst
 * of parallel writes cannot overshoot.
 *
 * The pageout daemon calls this when free memory is low, which is just when
 * a new slab cannot be had from the page allocator without privilege. A write
 * that fails then makes pageout stall or the OOM killer fire although the cap
 * has room. Each zone therefore holds back a few items (uma_zone_reserve()),
 * which only an allocation that says M_USE_RESERVE may take; the reserve is
 * taken only after a normal allocation failed, so it is refilled by the next
 * normal one (UMA grows a new slab whenever the free items are at or below
 * the reserve) and is not eaten while memory is plentiful. "pageout" is a
 * write of the swap pager (BIO_SWAP) or a thread of the pageout process, the
 * same test the swap pager uses for its own M_USE_RESERVE allocations; any
 * other writer (there is none today) must not drain it.
 */
static void *
zram_item_alloc(u_int class, bool pageout)
{
	size_t sz, charge;
	void *item;

	sz = zram_class_size(class);
	charge = zram_class_charge(class);
	if (atomic_fetchadd_long(&zr.charged_bytes, charge) + charge >
	    zr.mem_limit) {
		atomic_subtract_long(&zr.charged_bytes, charge);
		return (NULL);
	}
	item = uma_zalloc(zr.zone[class], M_NOWAIT);
	if (item == NULL && pageout) {
		item = uma_zalloc(zr.zone[class], M_NOWAIT | M_USE_RESERVE);
		if (item != NULL) {
			atomic_add_long(&zr.reserve_uses, 1);
		}
	}
	if (item == NULL) {
		atomic_subtract_long(&zr.charged_bytes, charge);
		return (NULL);
	}
	atomic_add_long(&zr.item_bytes, sz);
	return (item);
}

static void
zram_item_free(u_int class, void *item)
{
	uma_zfree(zr.zone[class], item);
	atomic_subtract_long(&zr.item_bytes, zram_class_size(class));
	atomic_subtract_long(&zr.charged_bytes, zram_class_charge(class));
}

/* Called with the slot's previous contents, which nobody else can reach. */
static void
zram_release_entry(uintptr_t entry)
{
	struct zram_hdr *hdr;

	if (entry == 0) {
		return;
	}
	if (entry == ZRAM_ZERO) {
		atomic_subtract_long(&zr.zero_pages, 1);
		return;
	}
	atomic_subtract_long(&zr.stored_pages, 1);
	if ((entry & ZRAM_RAW) != 0) {
		atomic_subtract_long(&zr.raw_pages, 1);
		atomic_subtract_long(&zr.payload_bytes, PAGE_SIZE);
		zram_item_free(ZRAM_NCLASS, (void *)(entry & ~ZRAM_TAGS));
		return;
	}
	hdr = (struct zram_hdr *)(entry & ~ZRAM_TAGS);
	if (hdr->algo == ZRAM_LZ4) {
		atomic_subtract_long(&zr.lz4_pages, 1);
	} else {
		atomic_subtract_long(&zr.zstd_pages, 1);
	}
	atomic_subtract_long(&zr.payload_bytes, hdr->clen);
	zram_item_free(zram_class_of(hdr->clen + ZRAM_HDR), hdr);
}

static uintptr_t
zram_swap_slot(uint64_t slot, uintptr_t entry)
{
	uintptr_t old;

	mtx_lock(zram_stripe(slot));
	old = zr.table[slot];
	zr.table[slot] = entry;
	mtx_unlock(zram_stripe(slot));
	return (old);
}

static struct zram_ctx *
zram_ctx_get(void)
{
	struct zram_ctx *c;
	u_int i, start;

	start = curcpu % zr.nctx;
	for (i = 0; i < zr.nctx; i++) {
		c = &zr.ctx[(start + i) % zr.nctx];
		if (mtx_trylock(&c->mtx)) {
			return (c);
		}
	}
	c = &zr.ctx[start];
	mtx_lock(&c->mtx);
	return (c);
}

static void
zram_ctx_put(struct zram_ctx *c)
{
	mtx_unlock(&c->mtx);
}

/*
 * Compress into the context buffer, after the header. Returns the length,
 * or 0 when the page does not fit in a class (incompressible) or the
 * compressor failed; both end up stored raw.
 */
static size_t
zram_compress(struct zram_ctx *c, u_int algo, const char *src)
{
	char *dst;
	size_t n;

	dst = c->buf + ZRAM_HDR;
	if (algo == ZRAM_LZ4) {
		/* Returns 0 when the output would exceed the capacity. */
		return ((size_t)LZ4_compress_fast_extState(c->lz4, src, dst,
		    PAGE_SIZE, ZRAM_MAX_CLEN, 1));
	}
	n = ZSTD_compressCCtx(c->zcctx, dst, ZRAM_MAX_CLEN, src, PAGE_SIZE,
	    ZRAM_ZSTD_LEVEL);
	if (ZSTD_isError(n)) {
		/* Destination too small is the normal outcome for random data. */
		return (0);
	}
	return (n);
}

/*
 * Near the cap the device would fill up with whatever arrives first. Pages
 * that compress to half a page or better stretch the remaining room the
 * furthest and are what makes swapping to RAM worthwhile, so above the soft
 * limit only those are taken; raw pages and poor compressions are refused
 * (the pager keeps them in RAM and picks other candidates). Once the cap is
 * full nothing but the OOM killer is left, so this delays that point.
 */
static bool
zram_soft_refuse(size_t itemsize)
{
	return (itemsize > PAGE_SIZE / 2 &&
	    atomic_load_long(&zr.charged_bytes) > zr.soft_limit);
}

static int
zram_write_page(uint64_t slot, const char *src, bool pageout)
{
	struct zram_ctx *c;
	struct zram_hdr *hdr;
	uintptr_t entry;
	u_int algo;
	size_t clen;
	void *item;

	if (zram_page_is_zero(src)) {
		atomic_add_long(&zr.zero_pages, 1);
		zram_release_entry(zram_swap_slot(slot, ZRAM_ZERO));
		return (0);
	}

	algo = atomic_load_int(&zram_algo);
	c = zram_ctx_get();
	clen = zram_compress(c, algo, src);
	if (clen != 0 && clen <= ZRAM_MAX_CLEN) {
		if (zram_soft_refuse(clen + ZRAM_HDR)) {
			zram_ctx_put(c);
			atomic_add_long(&zr.soft_rejected, 1);
			atomic_add_long(&zr.rejected_writes, 1);
			return (EIO);
		}
		item = zram_item_alloc(zram_class_of(clen + ZRAM_HDR),
		    pageout);
		if (item != NULL) {
			hdr = (struct zram_hdr *)c->buf;
			hdr->clen = clen;
			hdr->algo = algo;
			hdr->pad = 0;
			bcopy(c->buf, item, clen + ZRAM_HDR);
		}
		zram_ctx_put(c);
		if (item == NULL) {
			atomic_add_long(&zr.rejected_writes, 1);
			return (EIO);
		}
		entry = (uintptr_t)item;
		atomic_add_long(&zr.payload_bytes, clen);
		if (algo == ZRAM_LZ4) {
			atomic_add_long(&zr.lz4_pages, 1);
		} else {
			atomic_add_long(&zr.zstd_pages, 1);
		}
	} else {
		zram_ctx_put(c);
		if (zram_soft_refuse(PAGE_SIZE)) {
			atomic_add_long(&zr.soft_rejected, 1);
			atomic_add_long(&zr.rejected_writes, 1);
			return (EIO);
		}
		item = zram_item_alloc(ZRAM_NCLASS, pageout);
		if (item == NULL) {
			atomic_add_long(&zr.rejected_writes, 1);
			return (EIO);
		}
		bcopy(src, item, PAGE_SIZE);
		entry = (uintptr_t)item | ZRAM_RAW;
		atomic_add_long(&zr.raw_pages, 1);
		atomic_add_long(&zr.payload_bytes, PAGE_SIZE);
	}
	atomic_add_long(&zr.stored_pages, 1);
	zram_release_entry(zram_swap_slot(slot, entry));
	return (0);
}

static int
zram_read_page(uint64_t slot, char *dst)
{
	struct zram_ctx *c;
	struct zram_hdr *hdr;
	uintptr_t entry;
	size_t n;

	/*
	 * The copy out of the item is made under the stripe lock: a concurrent
	 * free of the same slot would otherwise return the item under our
	 * feet. A compressed item is copied to the context buffer and
	 * decompressed after the stripe lock is dropped, so that the
	 * decompression (slow for zstd) does not block writers of the other
	 * slots of the stripe.
	 */
	for (;;) {
		mtx_lock(zram_stripe(slot));
		entry = zr.table[slot];
		if (entry == 0 || entry == ZRAM_ZERO) {
			mtx_unlock(zram_stripe(slot));
			bzero(dst, PAGE_SIZE);
			return (0);
		}
		if ((entry & ZRAM_RAW) != 0) {
			bcopy((void *)(entry & ~ZRAM_TAGS), dst, PAGE_SIZE);
			mtx_unlock(zram_stripe(slot));
			return (0);
		}
		mtx_unlock(zram_stripe(slot));

		/*
		 * The stripe lock must not be held while waiting for a
		 * context, so it is taken again once the context is ours; if
		 * the slot changed kind meanwhile, look again.
		 */
		c = zram_ctx_get();
		mtx_lock(zram_stripe(slot));
		entry = zr.table[slot];
		if (entry != 0 && entry != ZRAM_ZERO &&
		    (entry & ZRAM_RAW) == 0) {
			break;
		}
		mtx_unlock(zram_stripe(slot));
		zram_ctx_put(c);
	}
	hdr = (struct zram_hdr *)(entry & ~ZRAM_TAGS);
	bcopy(hdr, c->buf, hdr->clen + ZRAM_HDR);
	mtx_unlock(zram_stripe(slot));

	hdr = (struct zram_hdr *)c->buf;
	if (hdr->algo == ZRAM_LZ4) {
		n = (size_t)LZ4_decompress_safe(c->buf + ZRAM_HDR, dst,
		    hdr->clen, PAGE_SIZE);
	} else {
		n = ZSTD_decompressDCtx(c->zdctx, dst, PAGE_SIZE,
		    c->buf + ZRAM_HDR, hdr->clen);
		if (ZSTD_isError(n)) {
			n = 0;
		}
	}
	zram_ctx_put(c);
	if (n != PAGE_SIZE) {
		printf("zram: corrupt page in slot %ju\n", (uintmax_t)slot);
		return (EIO);
	}
	return (0);
}

#ifndef ZRAM_NO_SWAPON_EXPORT
/*
 * Called by the swap pager with its device mutex held, so no sleeping: the
 * stripe locks and uma_zfree() on a zone without buckets do not sleep.
 */
static void
zram_free_range(void *arg __unused, __daddr_t first, __daddr_t npages)
{
	__daddr_t i;

	for (i = first; i < first + npages; i++) {
		if ((uint64_t)i >= zr.nslots) {
			break;
		}
		zram_release_entry(zram_swap_slot(i, 0));
	}
}
#endif

static void
zram_start(struct bio *bp)
{
	uint64_t slot, n, i;
	bool pageout;
	int error;

	switch (bp->bio_cmd) {
	case BIO_READ:
	case BIO_WRITE:
	case BIO_DELETE:
		break;
	case BIO_FLUSH:
		g_io_deliver(bp, 0);
		return;
	case BIO_GETATTR:
		if (g_handleattr_int(bp, "GEOM::candelete", 1)) {
			return;
		}
		g_io_deliver(bp, EOPNOTSUPP);
		return;
	default:
		g_io_deliver(bp, EOPNOTSUPP);
		return;
	}

	if ((bp->bio_offset % PAGE_SIZE) != 0 ||
	    (bp->bio_length % PAGE_SIZE) != 0 ||
	    (uint64_t)bp->bio_offset + bp->bio_length > zr.size ||
	    (bp->bio_cmd != BIO_DELETE && (bp->bio_flags & BIO_UNMAPPED) != 0)) {
		g_io_deliver(bp, EINVAL);
		return;
	}

	/*
	 * The pager hands us clusters of up to 32 pages; the table works in
	 * single pages. Compression runs right here in the caller's thread
	 * (the provider takes direct sends): a worker thread would add a
	 * context switch per cluster and one more thing that must make
	 * progress while memory is short.
	 */
	slot = bp->bio_offset / PAGE_SIZE;
	n = bp->bio_length / PAGE_SIZE;
	error = 0;
	pageout = (bp->bio_flags & BIO_SWAP) != 0 || curproc == pageproc;
	for (i = 0; i < n && error == 0; i++) {
		switch (bp->bio_cmd) {
		case BIO_READ:
			error = zram_read_page(slot + i,
			    bp->bio_data + i * PAGE_SIZE);
			break;
		case BIO_WRITE:
			error = zram_write_page(slot + i,
			    bp->bio_data + i * PAGE_SIZE, pageout);
			break;
		case BIO_DELETE:
			zram_release_entry(zram_swap_slot(slot + i, 0));
			break;
		}
	}
	if (error != 0 && bp->bio_cmd == BIO_WRITE) {
		/*
		 * The swap pager treats a failed cluster as failed in whole
		 * (swp_pager_async_iodone() looks at the error only, never at
		 * bio_completed): every page of it is made dirty-active again
		 * and stays in RAM, so none of the copies stored here by this
		 * bio, nor any older copy in these slots, will ever be read.
		 * Dropping them returns the memory now, when it is short, and
		 * keeps them from counting against the cap until the pages
		 * are written again.
		 */
		for (i = 0; i < n; i++) {
			zram_release_entry(zram_swap_slot(slot + i, 0));
		}
	}
	if (error == 0) {
		bp->bio_completed = bp->bio_length;
		bp->bio_resid = 0;
	} else {
		/* Nothing of a failed request remains stored or read. */
		bp->bio_completed = 0;
		bp->bio_resid = bp->bio_length;
	}
	g_io_deliver(bp, error);
}

static struct g_class g_zram_class = {
	.name = "ZRAM",
	.version = G_VERSION,
};

static uint64_t
zram_ram_bytes(void)
{
	return ((uint64_t)physmem * PAGE_SIZE);
}

static void
zram_ctx_destroy(struct zram_ctx *c)
{
	free(c->lz4, M_ZRAM);
	free(c->zcmem, M_ZRAM);
	free(c->zdmem, M_ZRAM);
	free(c->buf, M_ZRAM);
	mtx_destroy(&c->mtx);
}

static int
zram_ctx_init(struct zram_ctx *c, size_t zcsize, size_t zdsize)
{
	mtx_init(&c->mtx, "zram ctx", NULL, MTX_DEF);
	/* M_WAITOK is fine here: this runs at load, not in the I/O path. */
	c->lz4 = malloc(sizeof(LZ4_stream_t), M_ZRAM, M_WAITOK | M_ZERO);
	c->zcmem = malloc(zcsize, M_ZRAM, M_WAITOK | M_ZERO);
	c->zdmem = malloc(zdsize, M_ZRAM, M_WAITOK | M_ZERO);
	c->buf = malloc(ZRAM_HDR + ZRAM_MAX_CLEN, M_ZRAM, M_WAITOK | M_ZERO);
	c->zcctx = ZSTD_initStaticCCtx(c->zcmem, zcsize);
	c->zdctx = ZSTD_initStaticDCtx(c->zdmem, zdsize);
	if (c->zcctx == NULL || c->zdctx == NULL) {
		zram_ctx_destroy(c);
		return (ENOMEM);
	}
	return (0);
}

static int
zram_create(void)
{
	uint64_t ram, limit, reserve;
	size_t zcsize, zdsize, classsum;
	u_int i, nres;

	ram = zram_ram_bytes();
	if (zram_size_mb != 0) {
		zr.size = (uint64_t)zram_size_mb << 20;
	} else {
		zr.size = MIN(ram / 100 * zram_size_pct,
		    (uint64_t)zram_size_max_mb << 20);
	}
	if (zram_mem_limit_mb != 0) {
		limit = (uint64_t)zram_mem_limit_mb << 20;
	} else {
		limit = ram / 100 * zram_mem_limit_pct;
	}
	zr.size = rounddown(zr.size, PAGE_SIZE);
	zr.mem_limit = rounddown(limit, PAGE_SIZE);
	if (zr.size < 16 * PAGE_SIZE || zr.mem_limit < PAGE_SIZE) {
		printf("zram: size or memory limit too small, not creating\n");
		return (EINVAL);
	}
	zr.nslots = zr.size / PAGE_SIZE;
	zr.soft_limit = zr.mem_limit / 100 * MIN(zram_soft_limit_pct, 100);

	/* The tunable may hold a name we do not know. */
	zram_algo = zram_parse_algo(zram_algorithm);
	if (zram_algo == 0) {
		printf("zram: unknown algorithm \"%s\", using lz4\n",
		    zram_algorithm);
		strlcpy(zram_algorithm, "lz4", sizeof(zram_algorithm));
		zram_algo = ZRAM_LZ4;
	}

	for (i = 0; i < ZRAM_NSTRIPES; i++) {
		mtx_init(&zr.stripe[i], "zram stripe", NULL, MTX_DEF);
	}
	zr.table = malloc(zr.nslots * sizeof(zr.table[0]), M_ZRAM,
	    M_WAITOK | M_ZERO);

	/*
	 * The zstd workspace is sized for 4 KB inputs (small windows and
	 * tables) instead of the megabytes the generic estimate assumes; the
	 * same cParams are what ZSTD_compressCCtx derives for a 4 KB source.
	 * Some slack covers the alignment of the workspace start.
	 */
	zcsize = ZSTD_estimateCCtxSize_usingCParams(
	    ZSTD_getCParams(ZRAM_ZSTD_LEVEL, PAGE_SIZE, 0)) + 256;
	zdsize = ZSTD_estimateDCtxSize() + 256;
	zr.nctx = mp_ncpus;
	zr.ctx = malloc(zr.nctx * sizeof(zr.ctx[0]), M_ZRAM,
	    M_WAITOK | M_ZERO);
	for (i = 0; i < zr.nctx; i++) {
		if (zram_ctx_init(&zr.ctx[i], zcsize, zdsize) != 0) {
			printf("zram: cannot set up zstd\n");
			while (i-- > 0) {
				zram_ctx_destroy(&zr.ctx[i]);
			}
			free(zr.ctx, M_ZRAM);
			zr.ctx = NULL;
			free(zr.table, M_ZRAM);
			zr.table = NULL;
			for (i = 0; i < ZRAM_NSTRIPES; i++) {
				mtx_destroy(&zr.stripe[i]);
			}
			return (ENOMEM);
		}
	}

	/*
	 * No per-CPU buckets: the cap is then exact, and items do not hide in
	 * caches of idle CPUs while the system is short of memory. The cap
	 * itself is enforced by zram_item_alloc() over all classes.
	 */
	if (zram_reserve_kb != 0) {
		reserve = (uint64_t)zram_reserve_kb << 10;
	} else {
		reserve = MIN(MAX(ram / 256, (uint64_t)1536 << 10),
		    (uint64_t)4096 << 10);
	}
	classsum = 0;
	for (i = 0; i <= ZRAM_NCLASS; i++) {
		classsum += zram_class_size(i);
	}
	/* The same number of items in every class, at least one. */
	nres = MAX(reserve / classsum, 1);
	zr.reserve_bytes = (u_long)nres * classsum;
	for (i = 0; i <= ZRAM_NCLASS; i++) {
		snprintf(zr.zname[i], sizeof(zr.zname[i]), "zram%zu",
		    zram_class_size(i));
		zr.zone[i] = uma_zcreate(zr.zname[i], zram_class_size(i), NULL,
		    NULL, NULL, NULL, sizeof(uint64_t) - 1, UMA_ZONE_NOBUCKET);
		/*
		 * Before the first allocation (UMA requires a cold zone), and
		 * the memory is taken now, at load, where waiting is allowed.
		 */
		uma_zone_reserve(zr.zone[i], nres);
		uma_prealloc(zr.zone[i], nres);
	}

	g_topology_lock();
	zr.gp = g_new_geomf(&g_zram_class, "%s", ZRAM_NAME);
	/* GEOM does not take the methods from the class. */
	zr.gp->start = zram_start;
	zr.gp->access = g_std_access;
	zr.pp = g_new_providerf(zr.gp, "%s", ZRAM_NAME);
	zr.pp->mediasize = zr.size;
	zr.pp->sectorsize = PAGE_SIZE;
	zr.pp->flags |= G_PF_DIRECT_SEND | G_PF_DIRECT_RECEIVE;
	g_error_provider(zr.pp, 0);
	g_topology_unlock();
	return (0);
}

static void
zram_destroy_storage(void)
{
	uint64_t i;
	u_int s;

	for (i = 0; i < zr.nslots; i++) {
		zram_release_entry(zr.table[i]);
	}
	for (s = 0; s <= ZRAM_NCLASS; s++) {
		uma_zdestroy(zr.zone[s]);
		zr.zone[s] = NULL;
	}
	for (s = 0; s < zr.nctx; s++) {
		zram_ctx_destroy(&zr.ctx[s]);
	}
	free(zr.ctx, M_ZRAM);
	free(zr.table, M_ZRAM);
	for (s = 0; s < ZRAM_NSTRIPES; s++) {
		mtx_destroy(&zr.stripe[s]);
	}
	zr.ctx = NULL;
	zr.nctx = 0;
	zr.table = NULL;
	zr.nslots = 0;
}

static int
zram_remove(void)
{
	int tries;

#ifndef ZRAM_NO_SWAPON_EXPORT
	if (zr.swapped_on) {
		int error;

		/*
		 * Not forced: if the swapped-out pages do not fit in the free
		 * memory, unloading would lose them, so the load stays.
		 */
		error = swapoff_path(ZRAM_PATH, false);
		if (error != 0) {
			return (error);
		}
		zr.swapped_on = false;
	}
#endif
	if (zr.gp != NULL) {
		g_topology_lock();
		if (zr.pp->acr + zr.pp->acw + zr.pp->ace != 0) {
			g_topology_unlock();
			return (EBUSY);
		}
		g_wither_geom(zr.gp, ENXIO);
		zr.gp = NULL;
		zr.pp = NULL;
		g_topology_unlock();
	}
	/* The geom goes away asynchronously, on the event thread. */
	for (tries = 0; tries < 100; tries++) {
		g_waitidle(curthread);
		if (LIST_EMPTY(&g_zram_class.geom)) {
			break;
		}
		pause("zramw", hz / 10);
	}
	if (!LIST_EMPTY(&g_zram_class.geom)) {
		return (EBUSY);
	}
	if (zr.table != NULL) {
		zram_destroy_storage();
	}
	return (0);
}

/*
 * kextd loads the kext after the root is mounted (on the live ISO after
 * vfs.pivot), so the root's type is known here.  unionfs is the live ISO's
 * writable union over its compressed UFS root.
 */
static bool
zram_wanted(void)
{
	const char *fstype;

	if (zram_enable == 0) {
		printf("zram: off (kern.zram.enable=0)\n");
		return (false);
	}
	if (zram_enable != ZRAM_ENABLE_AUTO) {
		printf("zram: on (kern.zram.enable=1)\n");
		return (true);
	}
	if (rootvnode == NULL || rootvnode->v_mount == NULL) {
		printf("zram: off (no root mounted yet; "
		    "kern.zram.enable=1 turns it on)\n");
		return (false);
	}
	fstype = rootvnode->v_mount->mnt_stat.f_fstypename;
	if (strcmp(fstype, "ufs") == 0 || strcmp(fstype, "unionfs") == 0) {
		printf("zram: on (root is %s)\n", fstype);
		return (true);
	}
	printf("zram: off (root is %s; kern.zram.enable=1 turns it on)\n",
	    fstype);
	return (false);
}

static int
zram_load(void)
{
	int error;

	if (!zram_wanted()) {
		return (0);
	}
	error = zram_create();
	if (error != 0) {
		return (error);
	}
	/* devfs creates the node from a GEOM event; swapon needs it. */
	g_waitidle(curthread);
#ifndef ZRAM_NO_SWAPON_EXPORT
	error = swapon_path(ZRAM_PATH, zram_free_range, NULL);
	if (error != 0) {
		printf("zram: swapon failed: %d\n", error);
		(void)zram_remove();
		return (error);
	}
	zr.swapped_on = true;
#endif
	printf("zram: %ju MB device, memory cap %ju MB, algorithm %s%s\n",
	    (uintmax_t)(zr.size >> 20), (uintmax_t)(zr.mem_limit >> 20),
	    zram_algorithm, zr.swapped_on ? ", swap on" : "");
	return (0);
}

static int
zram_modevent(module_t mod, int type, void *arg)
{
	int error;

	switch (type) {
	case MOD_LOAD:
		error = g_modevent(mod, type, &g_zram_class);
		if (error != 0) {
			return (error);
		}
		/* The class is registered on the event thread. */
		g_waitidle(curthread);
		error = zram_load();
		if (error != 0) {
			(void)g_modevent(mod, MOD_UNLOAD, &g_zram_class);
		}
		return (error);
	case MOD_UNLOAD:
		error = zram_remove();
		if (error != 0) {
			return (error);
		}
		return (g_modevent(mod, type, &g_zram_class));
	default:
		return (EOPNOTSUPP);
	}
}

static moduledata_t zram_mod = {
	"zram",
	zram_modevent,
	NULL
};
DECLARE_MODULE(zram, zram_mod, SI_SUB_DRIVERS, SI_ORDER_SECOND);
MODULE_VERSION(zram, 2);
