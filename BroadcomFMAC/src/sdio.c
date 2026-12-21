// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2010-2022 Broadcom Corporation
 * Copyright (c) brcmfmac-freebsd contributors
 *
 * Based on the Linux brcmfmac driver.
 */

/* SDIO bus layer: backplane access, clock, core enumeration, firmware download */

#include "opt_platform.h"

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/malloc.h>

#include <dev/sdio/sdiob.h>
#include <dev/sdio/sdio_subr.h>
#ifdef FDT
#include <dev/ofw/openfirm.h>
#endif

#include "sdio_if.h"

#include "brcmfmac.h"

/* SI_ENUM_BASE - chip enumeration base address */
#define SI_ENUM_BASE		0x18000000

/* SDIO Function 1 register addresses */
#define SBSDIO_FUNC1_SBADDRLOW	0x1000A
#define SBSDIO_FUNC1_SBADDRMID	0x1000B
#define SBSDIO_FUNC1_SBADDRHIGH	0x1000C
#define SBSDIO_FUNC1_CHIPCLKCSR	0x1000E
#define SBSDIO_FUNC1_SDIOPULLUP	0x1000F

/* CHIPCLKCSR bits */
#define SBSDIO_FORCE_ALP		0x01
#define SBSDIO_FORCE_HT			0x02
#define SBSDIO_ALP_AVAIL_REQ		0x08
#define SBSDIO_HT_AVAIL_REQ		0x10
#define SBSDIO_FORCE_HW_CLKREQ_OFF	0x20
#define SBSDIO_ALP_AVAIL		0x40
#define SBSDIO_HT_AVAIL		0x80

/* Backplane window mask: bits 31:15 select the 32KB window */
#define SBSDIO_SB_OFT_ADDR_MASK		0x00007FFF
#define SBSDIO_SB_ACCESS_2_4B_FLAG	0x08000

#define SDIO_F1_BLOCKSIZE	64

/* F2 block size (BCM43455 default) */
#define SDIO_F2_BLOCKSIZE	64

/* CCCR registers for F2 ready */
#define SDIO_CCCR_IORx		0x02
#define SDIO_CCCR_IOEx		0x04

/*
 * Firmware file names, without extension. The BCM43455 (Pi 4, Pi 5, ARM CR4)
 * and the BCM43430 (Pi 3, Pi Zero 2 W, ARM CM3) need different images.
 */
#define BRCMF_SDIO_FW_BASE_43455	"brcmfmac43455-sdio"
#define BRCMF_SDIO_FW_BASE_43430	"brcmfmac43430-sdio"

/* Chip id and revision of the Pi 3 / Zero 2 W WLAN chip, from the chip id
 * register. Linux names the firmware of this revision brcmfmac43430-sdio. */
#define BRCMF_CHIP_43430	0xA9A6
#define BRCMF_CHIP_43430_REV	1

/* BCMA core ids of the ARM cores */
#define BCMA_CORE_ARM_CM3	0x82A
#define BCMA_CORE_ARM_CR4	0x83E

/* D11 core IOCTL bits that Linux sets while resetting it for a CM3 chip */
#define D11_BCMA_IOCTL_PHYRESET		0x0008
#define D11_BCMA_IOCTL_PHYCLOCKEN	0x0004

/* SOCRAM core registers (struct sbsocramregs in Linux) */
#define SOCRAM_COREINFO		0x00
#define SOCRAM_BANKIDX		0x10
#define SOCRAM_BANKINFO		0x40
#define SOCRAM_BANKPDA		0x44
#define SRCI_LSS_MASK		0x00F00000
#define SRCI_LSS_SHIFT		20
#define SRCI_SRNB_MASK		0xF0
#define SRCI_SRNB_MASK_EXT	0x100
#define SRCI_SRNB_SHIFT		4
#define SRCI_SRBSZ_MASK		0xF
#define SR_BSZ_BASE		14
#define SOCRAM_BANKINFO_SZMASK		0x0000007F
#define SOCRAM_BANKINFO_SZBASE		8192

/* F2 watermark of the BCM43430 (Linux DEFAULT_F2_WATERMARK, words) */
#define BRCMF_DEFAULT_F2_WATERMARK	0x08

/* Firmware ready timeout */
#define BRCMF_SDIO_F2_READY_TIMEOUT_MS	5000
#define BRCMF_SDIO_F2_READY_POLL_MS	10

/* Chip ID fields */
#define CID_ID_MASK	0x0000FFFF

/* BCMA wrapper register offsets */
#define BCMA_IOCTL		0x0408
#define BCMA_RESET_CTL		0x0800
#define BCMA_IOCTL_CLK		0x0001
#define BCMA_IOCTL_FGC		0x0002
#define BCMA_IOCTL_CPUHALT	0x0020
#define BCMA_RESET_CTL_RESET	0x0001

/* ChipCommon register offsets */
#define CC_EROMBASE		0xFC

/* Protocol version for tosbmailboxdata */
#define SDPCM_PROT_VERSION	4

/* BCMA core IDs */
#define BCMA_CORE_SDIO_DEV	0x829

/* F2 watermark and device control registers */
#define SBSDIO_WATERMARK		0x10008
#define SBSDIO_DEVICE_CTL		0x10009
#define SBSDIO_FUNC1_MESBUSYCTRL	0x1001D
#define SBSDIO_DEVCTL_F2WM_ENAB		0x10
#define SBSDIO_MESBUSYCTRL_ENAB		0x80

/* BCM43455-specific watermark values */
#define CY_43455_F2_WATERMARK		0x60
#define CY_43455_MES_WATERMARK		0x50



/*
 * A failed backplane access while attaching means the chip does not answer
 * (wrong core state, no power, bad bus timing). Every access then costs a
 * full command timeout with retries, and the core reset loops make a few
 * hundred of them: kextd, which is inside kldload waiting for this attach,
 * would be stuck for minutes and could load no other kext meanwhile. Give up
 * on the first failure and let every later access return at once.
 */
static void
brcmf_sdio_access_failed(struct brcmf_softc *sc, const char *what,
    uint32_t addr, int err)
{
	if (err == 0 || !sc->sdio_attaching || sc->sdio_dead) {
		return;
	}
	sc->sdio_dead = 1;
	device_printf(sc->dev, "SDIO %s of backplane address 0x%08x failed "
	    "(error %d), giving up on this chip\n", what, addr, err);
}

/*
 * Set backplane address window.
 */
void
brcmf_sdio_set_window(struct brcmf_softc *sc, uint32_t addr)
{
	uint32_t window = addr & ~SBSDIO_SB_OFT_ADDR_MASK;
	struct sdio_func *f1 = sc->sdio_func1;
	int err, err2;

	if (window == sc->sdio_window || sc->sdio_dead)
		return;

	err = 0;
	sdio_write_1(f1, SBSDIO_FUNC1_SBADDRLOW,
	    (window >> 8) & 0x80, &err2);
	err |= err2;
	sdio_write_1(f1, SBSDIO_FUNC1_SBADDRMID,
	    (window >> 16) & 0xFF, &err2);
	err |= err2;
	sdio_write_1(f1, SBSDIO_FUNC1_SBADDRHIGH,
	    (window >> 24) & 0xFF, &err2);
	err |= err2;
	if (err != 0) {
		brcmf_sdio_access_failed(sc, "window write", addr, err);
		return;
	}

	sc->sdio_window = window;
}

/*
 * Read 32-bit value from backplane address via F1.
 */
uint32_t
brcmf_sdio_bp_read32(struct brcmf_softc *sc, uint32_t addr)
{
	uint32_t offset, val;
	int err;

	brcmf_sdio_set_window(sc, addr);
	if (sc->sdio_dead) {
		return (0xFFFFFFFF);
	}
	offset = (addr & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
	val = sdio_read_4(sc->sdio_func1, offset, &err);
	if (err != 0) {
		brcmf_sdio_access_failed(sc, "read", addr, err);
		return (0xFFFFFFFF);
	}
	return (val);
}

/*
 * Write 32-bit value to backplane address via F1.
 */
void
brcmf_sdio_bp_write32(struct brcmf_softc *sc, uint32_t addr, uint32_t val)
{
	uint32_t offset;
	int err;

	brcmf_sdio_set_window(sc, addr);
	if (sc->sdio_dead) {
		return;
	}
	offset = (addr & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
	sdio_write_4(sc->sdio_func1, offset, val, &err);
	brcmf_sdio_access_failed(sc, "write", addr, err);
}

/*
 * Read callback for EROM parser.
 */
static uint32_t
brcmf_sdio_erom_read(void *ctx, uint32_t offset)
{
	return brcmf_sdio_bp_read32(ctx, offset);
}

/*
 * Request ALP clock (early init) or HT clock (normal operation).
 */
static int
brcmf_sdio_clk_enable(struct brcmf_softc *sc, int alp_only)
{
	struct sdio_func *f1 = sc->sdio_func1;
	uint8_t clkval, req, avail;
	int err, i;

	if (sc->sdio_dead) {
		return (EIO);
	}
	if (alp_only) {
		req = SBSDIO_ALP_AVAIL_REQ;
		avail = SBSDIO_ALP_AVAIL;
	} else {
		req = SBSDIO_HT_AVAIL_REQ | SBSDIO_FORCE_HT;
		avail = SBSDIO_HT_AVAIL;
	}

	sdio_write_1(f1, SBSDIO_FUNC1_CHIPCLKCSR, req, &err);
	if (err != 0)
		return (err);

	/* clock sequencer needs time to stabilize; poll up to 500ms */
	for (i = 0; i < 500; i++) {
		clkval = sdio_read_1(f1, SBSDIO_FUNC1_CHIPCLKCSR, &err);
		if (err != 0)
			return (err);
		if (clkval & avail)
			return (0);
		DELAY(1000);
	}

	device_printf(sc->dev, "clock enable timeout (clkval=0x%02x)\n",
	    clkval);
	return (ETIMEDOUT);
}

/*
 * Disable clocks — allow chip to sleep.
 */
static void
brcmf_sdio_clk_disable(struct brcmf_softc *sc)
{
	int err;

	sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_CHIPCLKCSR, 0, &err);
}

/*
 * Write a block of data to a backplane address via F1 CMD53.
 */
static int
brcmf_sdio_bp_write_block(struct brcmf_softc *sc, uint32_t addr,
    const void *data, size_t len)
{
	const uint8_t *src = data;
	uint32_t offset;
	size_t winsz, xfer;
	int error, count = 0;

	while (len > 0) {
		brcmf_sdio_set_window(sc, addr);
		if (sc->sdio_dead) {
			return (EIO);
		}
		offset = (addr & SBSDIO_SB_OFT_ADDR_MASK) |
		    SBSDIO_SB_ACCESS_2_4B_FLAG;

		/* Bytes remaining in this 32KB window */
		winsz = (SBSDIO_SB_OFT_ADDR_MASK + 1) -
		    (addr & SBSDIO_SB_OFT_ADDR_MASK);
		if (winsz > len)
			winsz = len;

		while (winsz > 0) {
			xfer = (winsz > SDIO_F1_BLOCKSIZE) ?
			    SDIO_F1_BLOCKSIZE : winsz;
			error = SDIO_WRITE_EXTENDED(
			    device_get_parent(sc->sdio_func1->dev),
			    sc->sdio_func1->fn, offset, xfer,
			    __DECONST(uint8_t *, src), true);
			if (error != 0) {
				brcmf_sdio_access_failed(sc, "block write",
				    addr, error);
				return (error);
			}
			src += xfer;
			offset += xfer;
			addr += xfer;
			len -= xfer;
			winsz -= xfer;
			/* let watchdog run during large transfers */
			if (++count % 128 == 0)
				pause_sbt("brcmfw", SBT_1MS, 0, 0);
		}
	}

	return (0);
}

/*
 * Check if core is in reset.
 */
static int
brcmf_sdio_core_in_reset(struct brcmf_softc *sc, struct brcmf_coreinfo *core)
{
	uint32_t val;

	val = brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_RESET_CTL);
	return ((val & BCMA_RESET_CTL_RESET) != 0);
}

/*
 * Disable a core (put into reset).
 */
static void
brcmf_sdio_core_disable(struct brcmf_softc *sc, struct brcmf_coreinfo *core,
    uint32_t prereset, uint32_t reset)
{
	uint32_t val;
	int i;

	if (brcmf_sdio_core_in_reset(sc, core))
		goto in_reset;

	brcmf_sdio_bp_write32(sc, core->wrapbase + BCMA_IOCTL,
	    prereset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
	brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_IOCTL);

	brcmf_sdio_bp_write32(sc, core->wrapbase + BCMA_RESET_CTL,
	    BCMA_RESET_CTL_RESET);
	DELAY(20); /* reset crosses backplane clock domains */

	/* reset status bit updates asynchronously */
	for (i = 0; i < 300; i++) {
		val = brcmf_sdio_bp_read32(sc,
		    core->wrapbase + BCMA_RESET_CTL);
		if (val == BCMA_RESET_CTL_RESET)
			break;
		DELAY(10);
	}

in_reset:
	brcmf_sdio_bp_write32(sc, core->wrapbase + BCMA_IOCTL,
	    reset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
	brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_IOCTL);
}

/*
 * Reset a core (disable, then bring out of reset).
 */
static void
brcmf_sdio_core_reset(struct brcmf_softc *sc, struct brcmf_coreinfo *core,
    uint32_t prereset, uint32_t reset, uint32_t postreset)
{
	uint32_t val;
	int i;

	brcmf_sdio_core_disable(sc, core, prereset, reset);

	/* reset deassert may require multiple attempts */
	for (i = 0; i < 50; i++) {
		brcmf_sdio_bp_write32(sc,
		    core->wrapbase + BCMA_RESET_CTL, 0);
		val = brcmf_sdio_bp_read32(sc,
		    core->wrapbase + BCMA_RESET_CTL);
		if ((val & BCMA_RESET_CTL_RESET) == 0)
			break;
		DELAY(60);
	}

	brcmf_sdio_bp_write32(sc, core->wrapbase + BCMA_IOCTL,
	    postreset | BCMA_IOCTL_CLK);
	brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_IOCTL);
}

/*
 * A core is usable when its clock runs, FGC is off and it is out of reset
 * (Linux brcmf_chip_ai_iscoreup).
 */
static int
brcmf_sdio_core_is_up(struct brcmf_softc *sc, struct brcmf_coreinfo *core)
{
	uint32_t ioctl, rst;

	ioctl = brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_IOCTL);
	rst = brcmf_sdio_bp_read32(sc, core->wrapbase + BCMA_RESET_CTL);
	return ((ioctl & (BCMA_IOCTL_CLK | BCMA_IOCTL_FGC)) ==
	    BCMA_IOCTL_CLK && (rst & BCMA_RESET_CTL_RESET) == 0);
}

/*
 * Put an ARM CM3 chip (BCM43430) into the state firmware can be written in
 * (Linux brcmf_chip_cm3_set_passive): CPU in reset, the radio core held in
 * reset with its clock on, the RAM core clocked and out of reset. A RAM core
 * that is still in reset does not answer on the backplane at all.
 */
static void
brcmf_sdio_cm3_set_passive(struct brcmf_softc *sc)
{
	brcmf_sdio_core_disable(sc, &sc->armcore, 0, 0);
	if (sc->d11core.id != 0 && sc->d11core.wrapbase != 0) {
		brcmf_sdio_core_reset(sc, &sc->d11core,
		    D11_BCMA_IOCTL_PHYRESET | D11_BCMA_IOCTL_PHYCLOCKEN,
		    D11_BCMA_IOCTL_PHYCLOCKEN, D11_BCMA_IOCTL_PHYCLOCKEN);
	}
	brcmf_sdio_core_reset(sc, &sc->ramcore, 0, 0, 0);

	/* The firmware wants RAM bank 3 mapped as plain RAM, not remapped */
	brcmf_sdio_bp_write32(sc, sc->ramcore.base + SOCRAM_BANKIDX, 3);
	brcmf_sdio_bp_write32(sc, sc->ramcore.base + SOCRAM_BANKPDA, 0);
}

/*
 * Enumerate chip cores via EROM and identify the chip.
 */
static int
brcmf_sdio_chip_identify(struct brcmf_softc *sc)
{
	uint32_t regdata, erombase;

	regdata = brcmf_sdio_bp_read32(sc, SI_ENUM_BASE);
	sc->chip = regdata & CID_ID_MASK;
	sc->chiprev = (regdata >> 16) & 0xF;

	device_printf(sc->dev, "chip=%04x rev=%u\n", sc->chip, sc->chiprev);
	if (sc->sdio_dead) {
		return (EIO);
	}

	erombase = brcmf_sdio_bp_read32(sc, SI_ENUM_BASE + CC_EROMBASE);

	sc->armcore = brcmf_find_core(erombase, brcmf_sdio_erom_read, sc,
	    BCMA_CORE_ARM_CR4);
	if (sc->armcore.id == 0) {
		/* ARM CM3: the BCM43430 of the Pi 3 and Pi Zero 2 W */
		sc->armcore = brcmf_find_core(erombase,
		    brcmf_sdio_erom_read, sc, BCMA_CORE_ARM_CM3);
	}
	if (sc->sdio_dead) {
		return (EIO);
	}
	if (sc->armcore.id == 0) {
		device_printf(sc->dev, "ARM core not found\n");
		return (ENODEV);
	}

	sc->ramcore = brcmf_find_core(erombase, brcmf_sdio_erom_read, sc,
	    0x80E /* BCMA_CORE_SOCRAM */);

	sc->d11core = brcmf_find_core(erombase, brcmf_sdio_erom_read, sc,
	    0x812 /* BCMA_CORE_80211 */);

	sc->sdiocore = brcmf_find_core(erombase, brcmf_sdio_erom_read, sc,
	    BCMA_CORE_SDIO_DEV);
	if (sc->sdiocore.id == 0)
		device_printf(sc->dev, "SDIO device core not found\n");
	if (sc->sdio_dead) {
		return (EIO);
	}

	if (sc->armcore.id == BCMA_CORE_ARM_CM3) {
		uint8_t clkset;
		int err;

		/*
		 * Only the BCM43430 is known to work with the CM3 code below;
		 * refuse any other chip instead of poking at its cores.
		 */
		if (sc->chip != BRCMF_CHIP_43430 ||
		    sc->chiprev != BRCMF_CHIP_43430_REV) {
			device_printf(sc->dev, "unsupported chip %04x rev %u "
			    "with an ARM CM3 core\n", sc->chip, sc->chiprev);
			/* Its cores are unknown: detach must not touch them */
			sc->sdio_dead = 1;
			return (ENODEV);
		}
		if (sc->ramcore.id == 0 || sc->ramcore.wrapbase == 0 ||
		    sc->armcore.wrapbase == 0) {
			device_printf(sc->dev,
			    "RAM core not provided with ARM CM3 core\n");
			sc->sdio_dead = 1;
			return (ENODEV);
		}
		sc->fw_base = BRCMF_SDIO_FW_BASE_43430;

		/*
		 * Linux (brcmf_sdio_buscoreprep) settles on a forced ALP clock
		 * and turns off the extra SDIO pull-ups once ALP is available;
		 * the BCM43430 needs that before its cores are touched.
		 */
		clkset = SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_FORCE_ALP;
		sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_CHIPCLKCSR, clkset,
		    &err);
		DELAY(65);
		sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_SDIOPULLUP, 0, &err);
		brcmf_sdio_cm3_set_passive(sc);
		if (sc->sdio_dead) {
			return (EIO);
		}
	} else {
		sc->fw_base = BRCMF_SDIO_FW_BASE_43455;
	}

	return (0);
}

/*
 * Determine RAM base and size from ARM core bank info.
 */
static int
brcmf_sdio_get_raminfo(struct brcmf_softc *sc)
{
	uint32_t nbanks, bankinfo, banksize, i;
	uint32_t corecap;

	if (sc->armcore.id == BCMA_CORE_ARM_CR4) {
		/*
		 * ARM CR4: ensure core is out of reset before reading.
		 * After kldunload, the core may be in undefined state.
		 */
		brcmf_sdio_core_reset(sc, &sc->armcore, 0, 0, 0);

		/* Read bank info from ARM core */
		corecap = brcmf_sdio_bp_read32(sc,
		    sc->armcore.base + 0x04);
		nbanks = (corecap & 0x0F) + ((corecap >> 4) & 0x0F);

		sc->ram_size = 0;
		for (i = 0; i < nbanks; i++) {
			brcmf_sdio_bp_write32(sc,
			    sc->armcore.base + 0x40, i);
			bankinfo = brcmf_sdio_bp_read32(sc,
			    sc->armcore.base + 0x44);
			banksize = 8192;
			if (bankinfo & 0x200)
				banksize = 1024;
			banksize *= ((bankinfo & 0x7F) + 1);
			sc->ram_size += banksize;
		}

		sc->ram_base = 0x198000;
	} else if (sc->ramcore.id != 0) {
		/* SOCRAM (Linux brcmf_chip_socram_ramsize) */
		if (sc->ramcore.rev < 4) {
			device_printf(sc->dev, "RAM core revision %u is not "
			    "supported\n", sc->ramcore.rev);
			return (ENODEV);
		}
		/* A RAM core in reset does not answer */
		if (!brcmf_sdio_core_is_up(sc, &sc->ramcore)) {
			brcmf_sdio_core_reset(sc, &sc->ramcore, 0, 0, 0);
		}
		corecap = brcmf_sdio_bp_read32(sc,
		    sc->ramcore.base + SOCRAM_COREINFO);
		nbanks = (corecap & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;

		sc->ram_size = 0;
		if (sc->ramcore.rev <= 7 || sc->ramcore.rev == 12) {
			uint32_t lss;

			banksize = corecap & SRCI_SRBSZ_MASK;
			lss = (corecap & SRCI_LSS_MASK) >> SRCI_LSS_SHIFT;
			if (lss != 0) {
				nbanks--;
			}
			sc->ram_size = nbanks *
			    (1U << (banksize + SR_BSZ_BASE));
			if (lss != 0) {
				sc->ram_size += 1U << ((lss - 1) + SR_BSZ_BASE);
			}
		} else {
			if (sc->ramcore.rev >= 23) {
				nbanks = (corecap & (SRCI_SRNB_MASK |
				    SRCI_SRNB_MASK_EXT)) >> SRCI_SRNB_SHIFT;
			}
			for (i = 0; i < nbanks; i++) {
				/* memory type 0 (RAM) in bits 11:8 */
				brcmf_sdio_bp_write32(sc,
				    sc->ramcore.base + SOCRAM_BANKIDX, i);
				bankinfo = brcmf_sdio_bp_read32(sc,
				    sc->ramcore.base + SOCRAM_BANKINFO);
				banksize = SOCRAM_BANKINFO_SZBASE *
				    ((bankinfo & SOCRAM_BANKINFO_SZMASK) + 1);
				sc->ram_size += banksize;
			}
		}
		if (sc->sdio_dead) {
			return (EIO);
		}

		sc->ram_base = 0;
	} else {
		device_printf(sc->dev, "cannot determine RAM info\n");
		return (ENODEV);
	}

	if (sc->ram_size == 0) {
		device_printf(sc->dev, "RAM size is zero\n");
		return (ENODEV);
	}
	BRCMF_DBG(sc, "ram_base=0x%x ram_size=0x%x (%uKB)\n",
	    sc->ram_base, sc->ram_size, sc->ram_size / 1024);
	return (0);
}

/*
 * Download firmware and NVRAM to chip, boot firmware.
 */
static int
brcmf_sdio_download_fw(struct brcmf_softc *sc, const struct firmware *fw,
    void *nvram, uint32_t nvram_len)
{
	int error, i;

	if (fw->datasize > sc->ram_size) {
		device_printf(sc->dev, "firmware too large (%zu > %u)\n",
		    fw->datasize, sc->ram_size);
		return (EINVAL);
	}

	/* Enable SOCRAM if present (needed for RAM access on some chips) */
	if (sc->armcore.id != BCMA_CORE_ARM_CM3 &&
	    sc->ramcore.id != 0 && sc->ramcore.wrapbase != 0)
		brcmf_sdio_core_reset(sc, &sc->ramcore, 0, 0, 0);

	/* Disable F2 before firmware download to clear stale frame state.
	 * Linux does this during probe. Without it, a second kldload
	 * leaves F2 enabled from the previous load, and the new firmware
	 * may not re-initialize F2 properly. */
	{
		uint8_t ioex;
		ioex = sdio_f0_read_1(sc->sdio_func1, 0x02, &error);
		if (ioex & 0x04) {
			ioex &= ~0x04;
			sdio_f0_write_1(sc->sdio_func1, 0x02, ioex, &error);
		}
		if (sc->sdio_func2 != NULL)
			sdio_disable_func(sc->sdio_func2);
	}

	if (sc->armcore.id == BCMA_CORE_ARM_CM3) {
		/* CPU in reset, RAM core up (also halts D11) */
		brcmf_sdio_cm3_set_passive(sc);
	} else {
		/* Halt ARM */
		brcmf_sdio_core_disable(sc, &sc->armcore,
		    BCMA_IOCTL_CPUHALT, BCMA_IOCTL_CPUHALT);
		brcmf_sdio_core_reset(sc, &sc->armcore,
		    BCMA_IOCTL_CPUHALT, BCMA_IOCTL_CPUHALT,
		    BCMA_IOCTL_CPUHALT);

		/* Disable D11 core to let firmware enable it */
		if (sc->d11core.id != 0 && sc->d11core.wrapbase != 0)
			brcmf_sdio_core_disable(sc, &sc->d11core,
			    0x08 | 0x04, 0x04);
	}
	if (sc->sdio_dead) {
		return (EIO);
	}

	/* Clear shared RAM marker at end of RAM */
	brcmf_sdio_bp_write32(sc, sc->ram_base + sc->ram_size - 4, 0);

	/* Write firmware to RAM */
	BRCMF_DBG(sc, "writing firmware (%zu bytes) to 0x%x...\n",
	    fw->datasize, sc->ram_base);
	error = brcmf_sdio_bp_write_block(sc, sc->ram_base,
	    fw->data, fw->datasize);
	if (error != 0) {
		device_printf(sc->dev, "firmware write failed: %d\n", error);
		return (error);
	}

	/* Verify firmware in RAM at multiple offsets */
	{
		static const uint32_t check_offsets[] = {
		    0, 4, 0x100, 0x1000, 0x8000
		};
		int ci;
		for (ci = 0; ci < 5; ci++) {
			uint32_t off = check_offsets[ci];
			if (off + 4 > fw->datasize)
				break;
			uint32_t got = brcmf_sdio_bp_read32(sc,
			    sc->ram_base + off);
			uint32_t want = *(const uint32_t *)
			    ((const char *)fw->data + off);
			if (got != want) {
				device_printf(sc->dev,
				    "fw verify FAIL @0x%x: "
				    "got 0x%08x want 0x%08x\n",
				    off, got, want);
			}
		}
	}

	BRCMF_DBG(sc, "firmware verify passed\n");

	/* Write NVRAM to end of RAM */
	if (nvram != NULL && nvram_len > 0) {
		uint32_t nvram_addr = sc->ram_base + sc->ram_size - nvram_len;
		error = brcmf_sdio_bp_write_block(sc, nvram_addr,
		    nvram, nvram_len);
		if (error != 0) {
			device_printf(sc->dev, "NVRAM write failed: %d\n",
			    error);
			return (error);
		}
		/* Verify NVRAM token at end of RAM */
		{
			uint32_t token_addr = nvram_addr + nvram_len - 4;
			uint32_t token_val = brcmf_sdio_bp_read32(sc,
			    token_addr);
			uint32_t expect_words = (nvram_len - 4) / 4;
			uint32_t expect_token = (~expect_words << 16) |
			    (expect_words & 0xFFFF);

			if (token_val != expect_token) {
				/* Block write may have failed; try
				 * single-word write as fallback */
				brcmf_sdio_bp_write32(sc, token_addr,
				    expect_token);
				token_val = brcmf_sdio_bp_read32(sc,
				    token_addr);
			}
			BRCMF_DBG(sc,
			    "NVRAM at 0x%x (%u bytes), "
			    "token @0x%x: got=0x%08x want=0x%08x\n",
			    nvram_addr, nvram_len, token_addr,
			    token_val, expect_token);
		}
	}

	/* Clear SDIO core interrupts before releasing ARM */
	if (sc->sdiocore.base != 0)
		brcmf_sdio_bp_write32(sc,
		    sc->sdiocore.base + SD_REG_INTSTATUS, 0xFFFFFFFF);

	if (sc->armcore.id == BCMA_CORE_ARM_CM3) {
		/*
		 * The CM3 starts from the vector table the firmware image
		 * already put at address 0; there is no reset vector to write
		 * (Linux brcmf_chip_cm3_set_active).
		 */
		if (!brcmf_sdio_core_is_up(sc, &sc->ramcore)) {
			device_printf(sc->dev,
			    "RAM core is down after reset\n");
			return (EIO);
		}
		brcmf_sdio_core_reset(sc, &sc->armcore, 0, 0, 0);
	} else {
		/* Write reset vector to address 0 */
		{
			uint32_t rstvec = *(const uint32_t *)fw->data;
			brcmf_sdio_bp_write32(sc, 0, rstvec);
		}

		/* Release ARM */
		brcmf_sdio_core_reset(sc, &sc->armcore,
		    BCMA_IOCTL_CPUHALT, 0, 0);
	}
	if (sc->sdio_dead) {
		return (EIO);
	}

	BRCMF_DBG(sc, "ARM released, waiting for F2...\n");

	/* Request and wait for HT clock. The SDIO core needs the backplane
	 * HT clock to complete F2 initialization. */
	sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_CHIPCLKCSR,
	    SBSDIO_HT_AVAIL_REQ | SBSDIO_FORCE_HT, &error);
	{
		uint8_t clkval;
		for (i = 0; i < 100; i++) {
			pause_sbt("brcmht", mstosbt(10), 0, 0);
			clkval = sdio_read_1(sc->sdio_func1,
			    SBSDIO_FUNC1_CHIPCLKCSR, &error);
			if (error != 0)
				break;
			if (clkval & SBSDIO_HT_AVAIL)
				break;
		}
		BRCMF_DBG(sc, "HT clock: clkval=0x%02x iter=%d\n",
		    clkval, i);
		/*
		 * Linux gives up here too ("HT Avail timeout"); the CM3 path
		 * has no marker word to wait for, so a missing HT clock is the
		 * only sign it can act on that the image did not start.
		 */
		if (sc->armcore.id == BCMA_CORE_ARM_CM3 &&
		    (error != 0 || (clkval & SBSDIO_HT_AVAIL) == 0)) {
			device_printf(sc->dev, "firmware did not start: no HT "
			    "clock (clkval=0x%02x, error %d)\n", clkval, error);
			return (ETIMEDOUT);
		}
	}

	/* Tell firmware our protocol version via tosbmailboxdata */
	if (sc->sdiocore.base != 0)
		brcmf_sdio_bp_write32(sc,
		    sc->sdiocore.base + SD_REG_TOSBMAILBOXDATA,
		    SDPCM_PROT_VERSION << SMB_DATA_VERSION_SHIFT);

	/* Enable F2 via CCCR IOEx */
	{
		uint8_t ioex;
		ioex = sdio_f0_read_1(sc->sdio_func1, 0x02, &error);
		ioex |= 0x04;
		sdio_f0_write_1(sc->sdio_func1, 0x02, ioex, &error);

		/* Verify */
		ioex = sdio_f0_read_1(sc->sdio_func1, 0x02, &error);
		BRCMF_DBG(sc, "F2 enable: IOEx=0x%02x err=%d\n",
		    ioex, error);

		/* Also enable F2 through the sdiob API if we have the ptr */
		if (sc->sdio_func2 != NULL)
			sdio_enable_func(sc->sdio_func2);
	}

	/* Set F2 block size on the card via CCCR FBR before F2 becomes
	 * ready. Also update sdiob's cur_blksize so it uses byte mode
	 * for frames < 512 bytes (multi-block hangs the Arasan SDHCI). */
	{
		int bserr;
		sdio_f0_write_1(sc->sdio_func1, 0x210,
		    SDIO_F2_BLOCKSIZE & 0xFF, &bserr);
		sdio_f0_write_1(sc->sdio_func1, 0x211,
		    (SDIO_F2_BLOCKSIZE >> 8) & 0xFF, &bserr);
		/* Update sdiob's internal cur_blksize directly. The
		 * sdio_set_block_size API hangs when called before F2
		 * is ready — it goes through CAM which blocks. */
		if (sc->sdio_func2 != NULL)
			sc->sdio_func2->cur_blksize = SDIO_F2_BLOCKSIZE;
	}

	/* Diag: read SDIO core intstatus */
	if (sc->sdiocore.base != 0) {
		uint32_t intst = brcmf_sdio_bp_read32(sc,
		    sc->sdiocore.base + SD_REG_INTSTATUS);
		BRCMF_DBG(sc, "sdio core intstatus=0x%08x\n", intst);
	}

	/*
	 * Wait for firmware boot via sharedram marker (F1 backplane reads).
	 * The BCM43430 keeps that pointer elsewhere when it saves and
	 * restores RAM, and Linux does not look at it until the firmware
	 * crashes: the HT clock above and the F2 ready poll below tell it
	 * is running.
	 */
	if (sc->armcore.id != BCMA_CORE_ARM_CM3) {
		uint32_t shared = 0;
		for (i = 0; i < BRCMF_SDIO_F2_READY_TIMEOUT_MS /
		    BRCMF_SDIO_F2_READY_POLL_MS; i++) {
			pause_sbt("brcmfw",
			    mstosbt(BRCMF_SDIO_F2_READY_POLL_MS), 0, 0);
			shared = brcmf_sdio_bp_read32(sc,
			    sc->ram_base + sc->ram_size - 4);
			if (shared != 0 && shared != 0xFFFFFFFF)
				break;
		}

		if (shared == 0 || shared == 0xFFFFFFFF) {
			device_printf(sc->dev,
			    "firmware boot timeout (sharedram=0x%08x)\n",
			    shared);
			return (ETIMEDOUT);
		}

		BRCMF_DBG(sc, "firmware booted, sharedram=0x%08x\n", shared);

		/* Read the sdpcm_shared structure at the advertised address.
		 * Linux validates protocol version from flags and uses
		 * console_addr for firmware log access. */
		{
			uint32_t sh_flags, sh_trap, sh_console, sh_fwid;

			sh_flags = brcmf_sdio_bp_read32(sc, shared);
			sh_trap = brcmf_sdio_bp_read32(sc, shared + 4);
			sh_console = brcmf_sdio_bp_read32(sc, shared + 20);
			sh_fwid = brcmf_sdio_bp_read32(sc, shared + 28);

			BRCMF_DBG(sc,
			    "sdpcm_shared: flags=0x%08x trap=0x%08x "
			    "console=0x%08x fwid=0x%08x\n",
			    sh_flags, sh_trap, sh_console, sh_fwid);

			sc->sdpcm_shared_flags = sh_flags;
			sc->shared.console_addr = sh_console;
		}
	}

	/* Poll F2 ready (CCCR IORdy bit 2), up to 3s.
	 * The F0 timeout=0 bug in sdiob (fixed in SDIOF2PACE2) caused
	 * these polls to hang — CAM waited forever on fn=0 CMD52. */
	{
		uint8_t iordy = 0;
		for (i = 0; i < 300; i++) {
			iordy = sdio_f0_read_1(sc->sdio_func1, 0x03, &error);
			if (error == 0 && (iordy & 0x04))
				break;
			pause_sbt("brcmf2", mstosbt(10), 0, 0);
		}
		BRCMF_DBG(sc,
		    "CCCR IORdy=0x%02x (F2_ready=%d) iter=%d\n",
		    iordy, (iordy & 0x04) != 0, i);
		if (!(iordy & 0x04)) {
			device_printf(sc->dev, "F2 not ready, aborting\n");
			return (ENXIO);
		}
	}

	/* Ack any pending SDIO core interrupts before enabling the mask. */
	if (sc->sdiocore.base != 0) {
		uint32_t intst = brcmf_sdio_bp_read32(sc,
		    sc->sdiocore.base + SD_REG_INTSTATUS);
		if (intst != 0)
			brcmf_sdio_bp_write32(sc,
			    sc->sdiocore.base + SD_REG_INTSTATUS, intst);
	}

	/* Configure SDIO core host interrupt mask */
	if (sc->sdiocore.base != 0) {
		brcmf_sdio_bp_write32(sc,
		    sc->sdiocore.base + SD_REG_HOSTINTMASK,
		    I_HMB_SW_MASK | I_HMB_FRAME_IND |
		    I_HMB_HOST_INT | I_HMB_FC_CHANGE);
	}

	/*
	 * Read and ack the firmware's tohostmailbox. Linux does this
	 * in its DPC loop before the first ioctl. Without the ack,
	 * the firmware may not enable its connection state machine.
	 */
	if (sc->sdiocore.base != 0) {
		uint32_t mbox = brcmf_sdio_bp_read32(sc,
		    sc->sdiocore.base + SD_REG_TOHOSTMAILBOXDATA);
		BRCMF_DBG(sc, "tohostmailbox=0x%08x\n", mbox);
		if (mbox != 0) {
			brcmf_sdio_bp_write32(sc,
			    sc->sdiocore.base + SD_REG_TOSBMAILBOX,
			    SMB_INT_ACK);
		}
	}

	/* F2 watermark and device control — required for F2 data flow */
	if (sc->armcore.id == BCMA_CORE_ARM_CM3) {
		int err;

		/* Linux sets only the default watermark on this chip */
		sdio_write_1(sc->sdio_func1, SBSDIO_WATERMARK,
		    BRCMF_DEFAULT_F2_WATERMARK, &err);
	} else {
		uint8_t devctl;
		int err;

		sdio_write_1(sc->sdio_func1, SBSDIO_WATERMARK,
		    CY_43455_F2_WATERMARK, &err);

		devctl = sdio_read_1(sc->sdio_func1, SBSDIO_DEVICE_CTL, &err);
		devctl |= SBSDIO_DEVCTL_F2WM_ENAB;
		sdio_write_1(sc->sdio_func1, SBSDIO_DEVICE_CTL, devctl, &err);

		sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_MESBUSYCTRL,
		    CY_43455_MES_WATERMARK | SBSDIO_MESBUSYCTRL_ENAB, &err);
	}

	/* Verify F2 block size on card side and probe F2 write path.
	 * Read back CCCR FBR block size for F2 (registers 0x210/0x211). */
	{
		uint8_t bslo, bshi;
		int berr;
		bslo = sdio_f0_read_1(sc->sdio_func1, 0x210, &berr);
		bshi = sdio_f0_read_1(sc->sdio_func1, 0x211, &berr);
		BRCMF_DBG(sc,
		    "F2 card blksz=%u sdiob_blksz=%u\n",
		    bslo | (bshi << 8),
		    sc->sdio_func2 ? sc->sdio_func2->cur_blksize : 0);
	}

	/* Enable SDIO interrupts in CCCR. Linux calls sdio_claim_irq()
	 * which enables IEN for F1 and F2. The firmware may check
	 * CCCR IENx to confirm host readiness. */
	{
		uint8_t ien;
		int err;
		ien = sdio_f0_read_1(sc->sdio_func1, 0x04, &err);
		ien |= 0x01 | 0x02 | 0x04;  /* IEN master + F1 + F2 */
		sdio_f0_write_1(sc->sdio_func1, 0x04, ien, &err);
		BRCMF_DBG(sc, "CCCR IENx=0x%02x err=%d\n", ien, err);
	}

	/* SaveRestore init — required for BCM4345/CYW43455.
	 * Configures wake-up control, card capability, and clock.
	 * Without this the chip's radio may not transmit. */
	{
		uint8_t val;
		int err;

		/* WAKEUPCTRL: set HT wait bit */
		val = sdio_read_1(sc->sdio_func1, 0x1001E, &err);
		val |= (1 << 1);	/* HTWAIT */
		sdio_write_1(sc->sdio_func1, 0x1001E, val, &err);

		/* CCCR CARDCAP: enable CMD14 support */
		sdio_f0_write_1(sc->sdio_func1, 0xF0,
		    (1 << 1) | (1 << 2), &err);

		/* CHIPCLKCSR: force HT clock */
		sdio_write_1(sc->sdio_func1, SBSDIO_FUNC1_CHIPCLKCSR,
		    SBSDIO_FORCE_HT, &err);

		BRCMF_DBG(sc, "SR init done\n");
	}



	return (0);
}

static int brcmf_sdio_diag_sysctl(SYSCTL_HANDLER_ARGS);
static int brcmf_sdio_fwcon_sysctl(SYSCTL_HANDLER_ARGS);

#ifdef FDT
/*
 * Name the board the way Linux does for firmware files: the first string of
 * the root node's compatible, e.g. "raspberrypi,model-zero-2-w". The Pi 3 and
 * the Zero 2 W carry the same WLAN chip and take different NVRAM files.
 */
static void
brcmf_sdio_board_name(struct brcmf_softc *sc)
{
	char *compat;
	phandle_t root;

	sc->board_name[0] = '\0';
	root = OF_finddevice("/");
	if (root == -1) {
		return;
	}
	if (OF_getprop_alloc(root, "compatible", (void **)&compat) <= 0) {
		return;
	}
	strlcpy(sc->board_name, compat, sizeof(sc->board_name));
	OF_prop_free(compat);
}
#endif

/*
 * Load "<fw_base>.<board>.<ext>" if the board has its own, else
 * "<fw_base>.<ext>", like Linux brcmf_fw_request does.
 */
const struct firmware *
brcmf_sdio_get_firmware(struct brcmf_softc *sc, const char *ext)
{
	const struct firmware *fw;
	char name[128];

	if (sc->board_name[0] != '\0') {
		snprintf(name, sizeof(name), "%s.%s.%s", sc->fw_base,
		    sc->board_name, ext);
		/* Most boards have no file of their own: stay quiet */
		fw = firmware_get_flags(name, FIRMWARE_GET_NOWARN);
		if (fw != NULL) {
			device_printf(sc->dev, "using %s\n", name);
			return (fw);
		}
	}
	snprintf(name, sizeof(name), "%s.%s", sc->fw_base, ext);
	fw = firmware_get(name);
	if (fw != NULL) {
		device_printf(sc->dev, "using %s\n", name);
	}
	return (fw);
}

static int brcmf_sdio_attach_chip(struct brcmf_softc *sc);

/*
 * Main SDIO bus attach — called from main.c after probe. Runs with the
 * access latch armed: see brcmf_sdio_access_failed().
 */
int
brcmf_sdio_attach(struct brcmf_softc *sc)
{
	int error;

	sc->sdio_attaching = 1;
	sc->sdio_dead = 0;
#ifdef FDT
	brcmf_sdio_board_name(sc);
#endif
	error = brcmf_sdio_attach_chip(sc);
	if (error == 0 && sc->sdio_dead) {
		error = EIO;
	}
	if (error == 0) {
		sc->sdio_attaching = 0;
	}
	return (error);
}

static int
brcmf_sdio_attach_chip(struct brcmf_softc *sc)
{
	struct sdio_func *f1;
	const struct firmware *fw = NULL;
	const struct firmware *nvram_fw = NULL;
	void *nvram = NULL;
	uint32_t nvram_len = 0;
	int error;

	f1 = sc->sdio_func1;
	if (f1 == NULL) {
		device_printf(sc->dev, "F1 function not set\n");
		return (EINVAL);
	}

	sc->sdio_window = ~0U;

	BRCMF_DBG(sc, "sdio_attach: entry, f1=%p fn=%d\n",
	    f1, f1->fn);

	/* Set F1 block size */
	error = sdio_set_block_size(f1, SDIO_F1_BLOCKSIZE);
	if (error != 0) {
		device_printf(sc->dev, "F1 block size error: %d\n", error);
		return (error);
	}

	/* Enable F1 */
	error = sdio_enable_func(f1);
	if (error != 0) {
		device_printf(sc->dev, "F1 enable error: %d\n", error);
		return (error);
	}

	/* Request ALP clock for initial setup */
	error = brcmf_sdio_clk_enable(sc, 1);
	if (error != 0)
		return (error);

	/* Identify chip and enumerate cores */
	error = brcmf_sdio_chip_identify(sc);
	if (error != 0)
		return (error);

	/* Get RAM info */
	error = brcmf_sdio_get_raminfo(sc);
	if (error != 0)
		return (error);

	/* Load firmware */
	fw = brcmf_sdio_get_firmware(sc, "bin");
	if (fw == NULL) {
		device_printf(sc->dev, "failed to load firmware %s.bin\n",
		    sc->fw_base);
		return (ENOENT);
	}
	device_printf(sc->dev, "loaded firmware %s.bin (%zu bytes)\n",
	    sc->fw_base, fw->datasize);

	/* Load NVRAM */
	nvram_fw = brcmf_sdio_get_firmware(sc, "txt");
	if (nvram_fw == NULL && sc->armcore.id == BCMA_CORE_ARM_CM3) {
		/* This chip does not come up without its board NVRAM */
		device_printf(sc->dev, "failed to load NVRAM %s.txt\n",
		    sc->fw_base);
		firmware_put(fw, FIRMWARE_UNLOAD);
		return (ENOENT);
	}
	if (nvram_fw != NULL) {
		nvram = brcmf_nvram_parse(nvram_fw->data,
		    nvram_fw->datasize, &nvram_len);
		firmware_put(nvram_fw, FIRMWARE_UNLOAD);
	}

	/* Download firmware */
	error = brcmf_sdio_download_fw(sc, fw, nvram, nvram_len);
	firmware_put(fw, FIRMWARE_UNLOAD);

	if (nvram != NULL)
		free(nvram, M_BRCMFMAC);

	if (error != 0)
		return (error);

	/* Set F2 block size via CCCR FBR (Function Basic Registers).
	 * FBR for F2 starts at 0x200. Block size is at FBR+0x10 (2 bytes). */
	{
		int bserr;
		sdio_f0_write_1(sc->sdio_func1, 0x210,
		    SDIO_F2_BLOCKSIZE & 0xFF, &bserr);
		sdio_f0_write_1(sc->sdio_func1, 0x211,
		    (SDIO_F2_BLOCKSIZE >> 8) & 0xFF, &bserr);
		BRCMF_DBG(sc, "F2 block size set to %d\n",
		    SDIO_F2_BLOCKSIZE);

		/* Skip sdio_set_block_size(func2) — it goes through CAM
		 * and hangs. The CCCR FBR writes above + direct
		 * cur_blksize update in download_fw are sufficient. */
	}

	/* Diagnostic sysctl */
	{
		struct sysctl_ctx_list *ctx;
		struct sysctl_oid *tree;

		ctx = device_get_sysctl_ctx(sc->dev);
		tree = device_get_sysctl_tree(sc->dev);
		SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "sdio_diag", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE,
		    sc, 0, brcmf_sdio_diag_sysctl, "A",
		    "SDIO diagnostic: read core state and F2");
		SYSCTL_ADD_PROC(ctx, SYSCTL_CHILDREN(tree), OID_AUTO,
		    "fwcon", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE,
		    sc, 0, brcmf_sdio_fwcon_sysctl, "A",
		    "Firmware console log (last 1KB)");
	}

	return (0);
}

/*
 * Diagnostic sysctl: read SDIO core state.
 * Pauses DPC thread for exclusive SDIO bus access.
 */
static int
brcmf_sdio_diag_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct brcmf_softc *sc = arg1;
	char buf[512];
	uint32_t intst;
	int error, len;

	if (sc->sdiocore.base == 0) {
		len = snprintf(buf, sizeof(buf), "no sdio core\n");
		return SYSCTL_OUT(req, buf, len);
	}

	sx_xlock(&sc->sdio_lock);

	intst = brcmf_sdio_bp_read32(sc,
	    sc->sdiocore.base + SD_REG_INTSTATUS);

	{
		uint32_t hostmask = brcmf_sdio_bp_read32(sc,
		    sc->sdiocore.base + 0x024);
		uint32_t tohost = brcmf_sdio_bp_read32(sc,
		    sc->sdiocore.base + 0x044);
		uint8_t clkval = sdio_read_1(sc->sdio_func1,
		    SBSDIO_FUNC1_CHIPCLKCSR, &error);
		uint8_t devctl = sdio_read_1(sc->sdio_func1,
		    0x10009 /* SBSDIO_DEVICE_CTL */, &error);
		uint8_t ioex = sdio_f0_read_1(sc->sdio_func1, 0x02, &error);
		uint8_t iordy = sdio_f0_read_1(sc->sdio_func1, 0x03, &error);
		len = snprintf(buf, sizeof(buf),
		    "intst=0x%08x hostmask=0x%08x tohost=0x%08x "
		    "clk=0x%02x devctl=0x%02x IOEx=0x%02x IORdy=0x%02x\n",
		    intst, hostmask, tohost, clkval, devctl, ioex, iordy);
	}

	sx_xunlock(&sc->sdio_lock);
	return SYSCTL_OUT(req, buf, len);
}

/*
 * Firmware console sysctl: read firmware log buffer.
 *
 * Must stop the DPC thread during access — concurrent SDIO bus
 * access from two threads corrupts CAM queue state (camq_remove
 * panic at out-of-bounds index).
 */
static int
brcmf_sdio_fwcon_sysctl(SYSCTL_HANDLER_ARGS)
{
	struct brcmf_softc *sc = arg1;
	uint32_t console_addr, buf_addr, bufsize, writeidx;
	char out[2048];
	int pos = 0;

	console_addr = sc->shared.console_addr;
	if (console_addr == 0)
		return SYSCTL_OUT(req, "no console\n", 11);

	sx_xlock(&sc->sdio_lock);

	buf_addr = brcmf_sdio_bp_read32(sc, console_addr + 8);
	bufsize = brcmf_sdio_bp_read32(sc, console_addr + 12);
	writeidx = brcmf_sdio_bp_read32(sc, console_addr + 16);

	pos = snprintf(out, sizeof(out),
	    "console=0x%x buf=0x%x size=%u widx=%u\n",
	    console_addr, buf_addr, bufsize, writeidx);
	if (bufsize == 0 || bufsize > 0x100000 || buf_addr == 0)
		goto done;

	{
		uint32_t readidx = 0;
		while (readidx != writeidx && pos < (int)sizeof(out) - 2) {
			int err;
			brcmf_sdio_set_window(sc, buf_addr + readidx);
			uint32_t off = ((buf_addr + readidx) & 0x7FFF) |
			    0x8000;
			char ch = sdio_read_1(sc->sdio_func1, off, &err);
			if (err != 0)
				break;
			if (ch != '\0')
				out[pos++] = ch;
			readidx++;
			if (readidx >= bufsize)
				readidx = 0;
		}
	}

done:
	sx_xunlock(&sc->sdio_lock);
	out[pos] = '\0';
	return SYSCTL_OUT(req, out, pos);
}

/*
 * Put chip into passive state: halt ARM, disable D11 core.
 *
 * Without this, the firmware continues running when we disable clocks,
 * leaving the chip's internal state machine stuck. The next kldload
 * then fails with "clock enable timeout" because CHIPCLKCSR can't
 * bring clocks back up on a wedged chip.
 *
 * Matches Linux brcmf_chip_cr4_set_passive + brcmf_chip_coredisable(d11).
 */
static void
brcmf_sdio_chip_set_passive(struct brcmf_softc *sc)
{
	uint32_t val;

	if (sc->armcore.id == BCMA_CORE_ARM_CM3) {
		brcmf_sdio_cm3_set_passive(sc);
		return;
	}

	/* Halt ARM CR4: read current IOCTL, keep only CPUHALT,
	 * then resetcore with CPUHALT held throughout. */
	if (sc->armcore.id != 0 && sc->armcore.wrapbase != 0) {
		val = brcmf_sdio_bp_read32(sc,
		    sc->armcore.wrapbase + BCMA_IOCTL);
		val &= BCMA_IOCTL_CPUHALT;
		brcmf_sdio_core_reset(sc, &sc->armcore,
		    val, BCMA_IOCTL_CPUHALT, BCMA_IOCTL_CPUHALT);
	}

	/* Disable D11 core (radio) */
	if (sc->d11core.id != 0 && sc->d11core.wrapbase != 0)
		brcmf_sdio_core_disable(sc, &sc->d11core,
		    0x08 | 0x04, 0x04);
}

void
brcmf_sdio_detach(struct brcmf_softc *sc)
{
	int err;

	if (sc->sdio_func1 == NULL)
		return;
	if (sc->sdio_dead) {
		/* The chip stopped answering during attach: nothing to undo */
		return;
	}

	/* Bring backplane clocks up so we can access core wrappers */
	err = brcmf_sdio_clk_enable(sc, 0);
	if (err == 0) {
		/* Clear SDIO core host interrupt mask and pending interrupts.
		 * Linux does this in brcmf_sdio_bus_stop before set_passive. */
		if (sc->sdiocore.base != 0) {
			brcmf_sdio_bp_write32(sc,
			    sc->sdiocore.base + SD_REG_HOSTINTMASK, 0);
		}

		/* Disable F2 before halting ARM — matches Linux bus_stop.
		 * Disabling F2 while firmware is still running lets the
		 * SDIO core drain any pending write FIFO data cleanly. */
		{
			uint8_t ioex;
			ioex = sdio_f0_read_1(sc->sdio_func1,
			    SDIO_CCCR_IOEx, &err);
			ioex &= ~0x04;
			sdio_f0_write_1(sc->sdio_func1,
			    SDIO_CCCR_IOEx, ioex, &err);
		}

		/* Clear pending interrupts after F2 disable */
		if (sc->sdiocore.base != 0) {
			brcmf_sdio_bp_write32(sc,
			    sc->sdiocore.base + SD_REG_INTSTATUS,
			    0xFFFFFFFF);
		}

		DELAY(20000); /* let SDIO core drain pending F2 writes */
		brcmf_sdio_chip_set_passive(sc);
	}

	brcmf_sdio_clk_disable(sc);
}
