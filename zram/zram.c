/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * zram0: a swap device that lives in RAM.
 *
 * On a machine with 1 or 2 GB, swapping to an SD card makes the desktop
 * stall for seconds; swapping to a slice of RAM that holds the pages
 * compressed is far faster and effectively enlarges the memory. This file is
 * the plumbing without the compression yet: pages are stored as they are, so
 * the sizing, the memory cap and the swap integration can be tested before
 * the compressor is added.
 *
 * The write path runs in the pageout thread when memory is short, so it must
 * not sleep and must not wait for memory. Storage therefore comes from a UMA
 * zone with a hard item cap, taken with M_NOWAIT; when that fails the write
 * completes with ENOMEM and the swap pager keeps the page.
 *
 * The page table has one pointer per 4 KB sector of the device. A zero page
 * is recorded by a marker and costs no item.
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
#include <sys/types.h>
#include <machine/atomic.h>

#include <vm/vm.h>
#include <vm/uma.h>
#include <vm/swap_pager.h>

#include <geom/geom.h>

#define	ZRAM_NAME	"zram0"
#define	ZRAM_PATH	"/dev/" ZRAM_NAME
#define	ZRAM_NSTRIPES	64
/* A page that is all zeros; never a valid item pointer. */
#define	ZRAM_ZERO	((void *)1)
#define	ZRAM_ALGO_MAX	16

static MALLOC_DEFINE(M_ZRAM, "zram", "compressed RAM swap");

/*
 * Tunables. They are read when the module loads (kenv, so loader.conf or
 * cmdline.txt on the Pi) and changing them later only takes effect at the
 * next load.
 */
static SYSCTL_NODE(_kern, OID_AUTO, zram, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "Compressed RAM swap");

/* 0 = off, 1 = on, 2 = on only if RAM <= auto_max_mb. */
static int zram_enable = 2;
SYSCTL_INT(_kern_zram, OID_AUTO, enable, CTLFLAG_RWTUN, &zram_enable, 0,
    "0 = off, 1 = on, 2 = automatic (RAM <= auto_max_mb)");

static u_int zram_auto_max_mb = 2048;
SYSCTL_UINT(_kern_zram, OID_AUTO, auto_max_mb, CTLFLAG_RWTUN,
    &zram_auto_max_mb, 0, "Largest RAM in MB for which enable=2 turns it on");

static char zram_algorithm[ZRAM_ALGO_MAX] = "lz4";
SYSCTL_STRING(_kern_zram, OID_AUTO, algorithm, CTLFLAG_RWTUN, zram_algorithm,
    sizeof(zram_algorithm), "Compression algorithm (lz4 or zstd; unused yet)");

static u_int zram_size_pct = 50;
SYSCTL_UINT(_kern_zram, OID_AUTO, size_pct, CTLFLAG_RWTUN, &zram_size_pct, 0,
    "Device size in percent of RAM");

static u_int zram_mem_limit_pct = 25;
SYSCTL_UINT(_kern_zram, OID_AUTO, mem_limit_pct, CTLFLAG_RWTUN,
    &zram_mem_limit_pct, 0, "Most RAM the stored data may use, in percent");

static u_int zram_size_mb;
SYSCTL_UINT(_kern_zram, OID_AUTO, size_mb, CTLFLAG_RWTUN, &zram_size_mb, 0,
    "Device size in MB; overrides size_pct when not 0");

static u_int zram_mem_limit_mb;
SYSCTL_UINT(_kern_zram, OID_AUTO, mem_limit_mb, CTLFLAG_RWTUN,
    &zram_mem_limit_mb, 0, "Memory cap in MB; overrides mem_limit_pct when not 0");

struct zram_softc {
	struct g_geom	*gp;
	struct g_provider *pp;
	uma_zone_t	zone;
	void		**table;
	uint64_t	nslots;
	uint64_t	size;		/* device size in bytes */
	uint64_t	mem_limit;	/* cap for stored data in bytes */
	u_long		stored_pages;
	u_long		zero_pages;
	u_long		rejected_writes;
	bool		swapped_on;
	struct mtx	stripe[ZRAM_NSTRIPES];
};

static struct zram_softc zr;

SYSCTL_U64(_kern_zram, OID_AUTO, device_size, CTLFLAG_RD, &zr.size, 0,
    "Device size in bytes");
SYSCTL_U64(_kern_zram, OID_AUTO, mem_limit, CTLFLAG_RD, &zr.mem_limit, 0,
    "Memory cap in bytes");
SYSCTL_ULONG(_kern_zram, OID_AUTO, stored_pages, CTLFLAG_RD,
    &zr.stored_pages, 0, "Pages stored in items");
SYSCTL_ULONG(_kern_zram, OID_AUTO, zero_pages, CTLFLAG_RD, &zr.zero_pages, 0,
    "Zero pages held as a marker");
SYSCTL_ULONG(_kern_zram, OID_AUTO, rejected_writes, CTLFLAG_RD,
    &zr.rejected_writes, 0, "Writes refused because the memory cap was hit");

static int
sysctl_mem_used(SYSCTL_HANDLER_ARGS)
{
	uint64_t used;

	used = (uint64_t)atomic_load_long(&zr.stored_pages) * PAGE_SIZE +
	    zr.nslots * sizeof(void *);
	return (sysctl_handle_64(oidp, &used, 0, req));
}
SYSCTL_PROC(_kern_zram, OID_AUTO, mem_used,
    CTLTYPE_U64 | CTLFLAG_RD | CTLFLAG_MPSAFE, NULL, 0, sysctl_mem_used, "QU",
    "Memory used by stored data and the page table, in bytes");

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

static void
zram_release_item(void *item)
{
	if (item == NULL) {
		return;
	}
	if (item == ZRAM_ZERO) {
		atomic_subtract_long(&zr.zero_pages, 1);
	} else {
		uma_zfree(zr.zone, item);
		atomic_subtract_long(&zr.stored_pages, 1);
	}
}

static void *
zram_swap_slot(uint64_t slot, void *item)
{
	void *old;

	mtx_lock(zram_stripe(slot));
	old = zr.table[slot];
	zr.table[slot] = item;
	mtx_unlock(zram_stripe(slot));
	return (old);
}

static int
zram_write_page(uint64_t slot, const char *src)
{
	void *item, *old;

	if (zram_page_is_zero(src)) {
		item = ZRAM_ZERO;
		atomic_add_long(&zr.zero_pages, 1);
	} else {
		item = uma_zalloc(zr.zone, M_NOWAIT);
		if (item == NULL) {
			atomic_add_long(&zr.rejected_writes, 1);
			return (ENOMEM);
		}
		bcopy(src, item, PAGE_SIZE);
		atomic_add_long(&zr.stored_pages, 1);
	}
	old = zram_swap_slot(slot, item);
	zram_release_item(old);
	return (0);
}

static void
zram_read_page(uint64_t slot, char *dst)
{
	void *item;

	/*
	 * The copy is made under the stripe lock: a concurrent free of the
	 * same slot would otherwise return the item under our feet.
	 */
	mtx_lock(zram_stripe(slot));
	item = zr.table[slot];
	if (item == NULL || item == ZRAM_ZERO) {
		bzero(dst, PAGE_SIZE);
	} else {
		bcopy(item, dst, PAGE_SIZE);
	}
	mtx_unlock(zram_stripe(slot));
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
		zram_release_item(zram_swap_slot(i, NULL));
	}
}
#endif

static void
zram_start(struct bio *bp)
{
	uint64_t slot, n, i;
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
	 * single pages.
	 */
	slot = bp->bio_offset / PAGE_SIZE;
	n = bp->bio_length / PAGE_SIZE;
	error = 0;
	for (i = 0; i < n && error == 0; i++) {
		switch (bp->bio_cmd) {
		case BIO_READ:
			zram_read_page(slot + i, bp->bio_data + i * PAGE_SIZE);
			break;
		case BIO_WRITE:
			error = zram_write_page(slot + i,
			    bp->bio_data + i * PAGE_SIZE);
			break;
		case BIO_DELETE:
			zram_release_item(zram_swap_slot(slot + i, NULL));
			break;
		}
	}
	if (error == 0) {
		bp->bio_completed = bp->bio_length;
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

static bool
zram_wanted(void)
{
	if (zram_enable == 0) {
		return (false);
	}
	if (zram_enable == 1) {
		return (true);
	}
	return (zram_ram_bytes() <= (uint64_t)zram_auto_max_mb << 20);
}

static int
zram_create(void)
{
	uint64_t ram, limit;
	u_int i;

	ram = zram_ram_bytes();
	if (zram_size_mb != 0) {
		zr.size = (uint64_t)zram_size_mb << 20;
	} else {
		zr.size = ram / 100 * zram_size_pct;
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

	for (i = 0; i < ZRAM_NSTRIPES; i++) {
		mtx_init(&zr.stripe[i], "zram stripe", NULL, MTX_DEF);
	}
	zr.table = malloc(zr.nslots * sizeof(void *), M_ZRAM,
	    M_WAITOK | M_ZERO);
	/*
	 * No per-CPU buckets: the cap is then exact, and items do not hide in
	 * caches of idle CPUs while the system is short of memory.
	 */
	zr.zone = uma_zcreate("zram", PAGE_SIZE, NULL, NULL, NULL, NULL,
	    PAGE_SIZE - 1, UMA_ZONE_NOBUCKET);
	uma_zone_set_max(zr.zone, zr.mem_limit / PAGE_SIZE);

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
		zram_release_item(zr.table[i]);
	}
	uma_zdestroy(zr.zone);
	free(zr.table, M_ZRAM);
	for (s = 0; s < ZRAM_NSTRIPES; s++) {
		mtx_destroy(&zr.stripe[s]);
	}
	zr.zone = NULL;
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

static int
zram_load(void)
{
	int error;

	if (!zram_wanted()) {
		printf("zram: not enabled (kern.zram.enable=%d, %ju MB RAM)\n",
		    zram_enable, (uintmax_t)(zram_ram_bytes() >> 20));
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
MODULE_VERSION(zram, 1);
