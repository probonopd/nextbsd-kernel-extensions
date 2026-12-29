// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2010-2022 Broadcom Corporation
 * Copyright (c) brcmfmac-freebsd contributors
 *
 * Based on the Linux brcmfmac driver.
 */

/* SDPCM framing + BCDC ioctl/data protocol over SDIO F2 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/epoch.h>
#include <sys/kernel.h>
#include <sys/kthread.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/taskqueue.h>

#include <net/if.h>
#include <net/if_var.h>
#include <net/if_media.h>
#include <net/ethernet.h>

#include <net80211/ieee80211_var.h>

#include <dev/sdio/sdiob.h>
#include <dev/sdio/sdio_subr.h>

#include "sdio_if.h"
#include "brcmfmac.h"
#include "cfg.h"

/* SDPCM header size */
#define SDPCM_HDRLEN		12

/* SDPCM channels */
#define SDPCM_CONTROL_CHANNEL	0
#define SDPCM_EVENT_CHANNEL	1
#define SDPCM_DATA_CHANNEL	2
#define SDPCM_GLOM_CHANNEL	3

/* BCDC header sizes */
#define BCDC_DCMD_HDRLEN	16
#define BCDC_HEADER_LEN		4

/* BCDC flags */
#define BCDC_DCMD_ERROR		0x01
#define BCDC_DCMD_SET		0x02
#define BCDC_DCMD_IF_MASK	0xF000
#define BCDC_DCMD_IF_SHIFT	12
#define BCDC_DCMD_ID_MASK	0xFFFF0000
#define BCDC_DCMD_ID_SHIFT	16

/* BCDC data header flags */
#define BCDC_PROTO_VER		2
#define BCDC_FLAG_VER_SHIFT	4

/* IOCTL timeout */
#define BRCMF_SDPCM_IOCTL_TIMEOUT_MS	3000


/* F2 transfer sizes */
#define SDPCM_MAX_FRAME_SIZE	2048
/* Round frames to F2 block size so sdiob uses block-mode CMD53.
 * Block mode keeps PIO bursts to 16 words (64 bytes) per block,
 * avoiding DATA_CRC on the Arasan SDHCI + BCM43455 F2 port. */
#define SDPCM_F2_BLKSZ		64

/* RX superframes: 16544 bytes seen; F2 frame lengths are 16 bit. */
#define SDPCM_GLOM_BUFSZ	65536
#define SDPCM_GLOMDESC		0x80	/* SW header channel byte flag */

/* CCCR I/O abort register; takes the number of the function to abort. */
#define SDIO_CCCR_ABORT		0x06
/* SDIO core registers on F1 used to drop the rest of an RX frame. */
#define SBSDIO_FUNC1_FRAMECTRL	0x1000D
#define SFC_RF_TERM		0x01	/* terminate the current RX frame */
#define SBSDIO_FUNC1_RFRAMEBCLO	0x1001B	/* bytes left in the RX frame */
#define SBSDIO_FUNC1_RFRAMEBCHI	0x1001C
/* Each poll is one CMD52; bounded so a wedged chip cannot hold sdio_lock. */
#define SDPCM_RXFAIL_TRIES	1000

/* Forward declarations */
static struct mbuf *brcmf_sdpcm_rx_mbuf(struct brcmf_softc *sc,
    uint8_t *data, uint16_t len);

/* Event structures (same as msgbuf.c) */
struct brcmf_event_msg_be {
	uint16_t version;
	uint16_t flags;
	uint32_t event_type;
	uint32_t status;
	uint32_t reason;
	uint32_t auth_type;
	uint32_t datalen;
	uint8_t addr[6];
	char ifname[16];
	uint8_t ifidx;
	uint8_t bsscfgidx;
} __packed;

struct brcmf_event {
	uint8_t dst[6];
	uint8_t src[6];
	uint16_t ether_type;
	uint16_t subtype;
	uint16_t length;
	uint8_t version;
	uint8_t oui[3];
	uint16_t usr_subtype;
	struct brcmf_event_msg_be msg;
} __packed;

#define BRCM_OUI "\x00\x10\x18"

/* Forward declarations */
static void brcmf_sdpcm_poll(void *arg);

/* RX frames drained per poll task run before the task requeues itself. */
#define SDPCM_RX_BUDGET		50

/*
 * Default RX poll periods. sdiob has no SDIO card interrupt, so F2 is
 * polled. A fixed 50 ms period caps TCP at a few frames per 50 ms and lets
 * the firmware's RX queue overflow (AMPDU reorder holes, 200 ms seq waits).
 * Poll fast only while frames flow; idle polling stays at 50 ms, which is
 * the rate the original port found stable on the RPi4 Arasan SDHCI.
 */
#define SDPCM_POLL_BUSY_MS	2
#define SDPCM_POLL_IDLE_MS	50
#define SDPCM_POLL_HOLD_MS	500

/*
 * With the SDIO card interrupt the chip says when frames wait, and the
 * idle poll only backs it up: a lost interrupt or an RX run skipped while
 * an ioctl held the bus costs at most this long.
 */
#define SDPCM_POLL_IRQ_MS	100

static int
brcmf_sdpcm_ms_to_ticks(int ms)
{
	int t;

	t = (int)(((int64_t)ms * hz + 999) / 1000);
	return (t < 1 ? 1 : t);
}

static void
brcmf_sdpcm_mark_activity(struct brcmf_softc *sc)
{
	atomic_store_int(&sc->sdpcm_last_activity, ticks);
}

/*
 * Next poll delay: busy period while recent traffic, idle period otherwise.
 * The busy period applies with the card interrupt too: under a steady
 * stream, interrupt-only RX pays an interrupt, a handler that touches the
 * SDIO core and a task switch for every few frames, and at 1000 UDP
 * packets/s it delivered 4063 of 5000 where the busy poll delivered 4956.
 * The interrupt still wakes RX from idle, so idle CPU stays low.
 */
static int
brcmf_sdpcm_poll_ticks(struct brcmf_softc *sc)
{
	int since;

	since = ticks - atomic_load_int(&sc->sdpcm_last_activity);
	if (since >= 0 &&
	    since < brcmf_sdpcm_ms_to_ticks(sc->sdpcm_poll_hold_ms))
		return (brcmf_sdpcm_ms_to_ticks(sc->sdpcm_poll_busy_ms));
	if (sc->sdpcm_irq)
		return (brcmf_sdpcm_ms_to_ticks(SDPCM_POLL_IRQ_MS));
	return (brcmf_sdpcm_ms_to_ticks(sc->sdpcm_poll_idle_ms));
}

/*
 * Pull the next poll forward to the busy period. Called after TX: the
 * peer's answer (TCP ACKs, data) arrives within milliseconds, and waiting
 * for an idle-period poll would add up to 50 ms to every round trip.
 */
static void
brcmf_sdpcm_arm_poll(struct brcmf_softc *sc, int t)
{
	atomic_store_int(&sc->sdpcm_poll_due, ticks + t);
	callout_reset(&sc->sdpcm_callout, t, brcmf_sdpcm_poll, sc);
}

static void
brcmf_sdpcm_kick_poll(struct brcmf_softc *sc)
{
	int t;

	if (!sc->sdpcm_poll_started || sc->detaching)
		return;
	t = brcmf_sdpcm_ms_to_ticks(sc->sdpcm_poll_busy_ms);
	/*
	 * Only ever move the poll earlier: re-arming a poll that is already
	 * due soon would keep pushing it out under steady TX and starve RX.
	 */
	if (atomic_load_int(&sc->sdpcm_poll_due) - ticks <= t)
		return;
	brcmf_sdpcm_arm_poll(sc, t);
}

/* BCDC command header */
struct bcdc_dcmd {
	uint32_t cmd;
	uint32_t len;
	uint32_t flags;
	uint32_t status;
};

/*
 * Check whether the SDPCM transmit window allows sending.
 * Returns true if transmission is permitted.
 */
static int
brcmf_sdpcm_tx_ok(struct brcmf_softc *sc, uint8_t channel)
{
	uint8_t delta;

	delta = (uint8_t)(sc->sdpcm_max_seq - sc->sdpcm_tx_seq);

	/* Need at least one credit available */
	if (delta == 0 || (delta & 0x80) != 0)
		return (0);

	/* For data channel, also check flow control */
	if (channel == SDPCM_DATA_CHANNEL && sc->sdpcm_flowctl)
		return (0);

	return (1);
}

/*
 * Build and send an SDPCM frame on F2.
 */
static int
brcmf_sdpcm_send(struct brcmf_softc *sc, uint8_t channel,
    const void *data, uint16_t len)
{
	uint8_t *frame;
	uint16_t flen;
	int error;

	if (!brcmf_sdpcm_tx_ok(sc, channel))
		return (ENOBUFS);

	flen = SDPCM_HDRLEN + len;
	if (flen > SDPCM_MAX_FRAME_SIZE)
		return (EMSGSIZE);

	/* Transfer size rounded to F2 block boundary for block-mode CMD53 */
	uint16_t txlen = (flen + SDPCM_F2_BLKSZ - 1) & ~(SDPCM_F2_BLKSZ - 1);

	frame = sc->sdpcm_txbuf;
	memset(frame, 0, txlen);

	/* HW header: actual frame length (not padded transfer size) */
	frame[0] = flen & 0xFF;
	frame[1] = (flen >> 8) & 0xFF;
	frame[2] = ~flen & 0xFF;
	frame[3] = (~flen >> 8) & 0xFF;

	/* SW header */
	frame[4] = sc->sdpcm_tx_seq++;
	frame[5] = channel;
	frame[6] = 0;
	frame[7] = SDPCM_HDRLEN;

	if (data != NULL && len > 0)
		memcpy(frame + SDPCM_HDRLEN, data, len);

	/* F2 is a FIFO — fixed address (incaddr=false) for writes. */
	error = SDIO_WRITE_EXTENDED(
	    device_get_parent(sc->sdio_func2->dev),
	    sc->sdio_func2->fn, 0x8000, txlen, frame, false);
	if (error != 0) {
		uint8_t iordy = 0, ioex = 0;
		int rerr;
		ioex = sdio_f0_read_1(sc->sdio_func1, 0x02, &rerr);
		iordy = sdio_f0_read_1(sc->sdio_func1, 0x03, &rerr);
		device_printf(sc->dev,
		    "F2 write failed: err=%d ch=%d flen=%u txlen=%u "
		    "blksz=%u IOEx=0x%02x IORdy=0x%02x\n",
		    error, channel, flen, txlen,
		    sc->sdio_func2->cur_blksize, ioex, iordy);
	}

	return (error);
}

/*
 * Drop the rest of the current RX frame, as Linux's brcmf_sdio_rxfail()
 * does without asking for a retransmit. Otherwise the next read starts
 * in the middle of this frame and every frame after it is misparsed.
 * abort also ends a CMD53 that failed, so the card leaves the transfer.
 */
static void
brcmf_sdpcm_rxfail(struct brcmf_softc *sc, bool abort)
{
	struct sdio_func *f1 = sc->sdio_func1;
	uint32_t left, last;
	uint8_t hi, lo;
	int err, i;

	sc->sdpcm_rx_flushes++;
	sc->sdpcm_glom_len = 0;
	if (abort) {
		sdio_f0_write_1(f1, SDIO_CCCR_ABORT, sc->sdio_func2->fn, &err);
	}
	sdio_write_1(f1, SBSDIO_FUNC1_FRAMECTRL, SFC_RF_TERM, &err);
	if (err != 0) {
		return;
	}
	last = 0xFFFF;
	for (i = 0; i < SDPCM_RXFAIL_TRIES; i++) {
		hi = sdio_read_1(f1, SBSDIO_FUNC1_RFRAMEBCHI, &err);
		if (err != 0) {
			return;
		}
		lo = sdio_read_1(f1, SBSDIO_FUNC1_RFRAMEBCLO, &err);
		if (err != 0) {
			return;
		}
		left = (hi << 8) | lo;
		if (left == 0) {
			return;
		}
		/* A count that grows means a new frame, not this one. */
		if (hi > (last >> 8) && lo > (last & 0xFF)) {
			return;
		}
		last = left;
	}
}

/*
 * Read the rest of the current F2 frame. One command per 64-byte block
 * kept the bus busy for 655 us per KB, more than half of every second
 * under load; one multi-block CMD53 for the whole blocks takes 111 us.
 * Multi-block reads timed out on BCM2711's Arasan controller, so they
 * are used only where sdpcm_rx_multiblock says the host handles them.
 * The tail is read in byte mode, so nothing past the frame is read.
 * On a failed read the caller must not use dst: part of it is stale.
 */
static int
brcmf_sdpcm_f2_read(struct brcmf_softc *sc, uint8_t *dst, uint32_t len)
{
	device_t bus = device_get_parent(sc->sdio_func2->dev);
	uint32_t off, xfer;
	int error;

	off = 0;
	if (sc->sdpcm_rx_multiblock != 0 && len >= 2 * SDPCM_F2_BLKSZ) {
		xfer = rounddown2(len, SDPCM_F2_BLKSZ);
		if (xfer > 511 * SDPCM_F2_BLKSZ) {
			xfer = 511 * SDPCM_F2_BLKSZ;
		}
		error = SDIO_READ_EXTENDED(bus, sc->sdio_func2->fn, 0x8000,
		    xfer, dst, false);
		if (error != 0) {
			goto fail;
		}
		off = xfer;
	}
	for (; off < len; off += xfer) {
		xfer = len - off > SDPCM_F2_BLKSZ ? SDPCM_F2_BLKSZ :
		    roundup2(len - off, 4);
		error = SDIO_READ_EXTENDED(bus, sc->sdio_func2->fn, 0x8000,
		    xfer, dst + off, false);
		if (error != 0) {
			goto fail;
		}
	}
	return (0);

fail:
	sc->sdpcm_rx_read_errors++;
	brcmf_sdpcm_rxfail(sc, true);
	return (error);
}

static int
brcmf_sdpcm_hdr_ok(const uint8_t *p, uint32_t room)
{
	uint16_t len, comp;

	if (room < SDPCM_HDRLEN)
		return (0);
	len = p[0] | (p[1] << 8);
	comp = p[2] | (p[3] << 8);
	return (len >= SDPCM_HDRLEN && len <= room && (len ^ comp) == 0xFFFF);
}

/*
 * Hand out the next subframe of the superframe in sdpcm_glombuf.
 * Each subframe is a complete SDPCM frame (HW + SW header). The firmware
 * pads them to an alignment it does not announce without a glom
 * descriptor, so the next one is the first checksum-valid header at the
 * smallest power-of-two alignment after the current one.
 */
static int
brcmf_sdpcm_glom_next(struct brcmf_softc *sc, uint16_t *channel_out,
    uint16_t *datalen_out, uint8_t **payload_out)
{
	uint8_t *sub;
	uint32_t off, next, a;
	uint16_t slen, doff;

	off = sc->sdpcm_glom_off;
	if (off >= sc->sdpcm_glom_len ||
	    !brcmf_sdpcm_hdr_ok(sc->sdpcm_glombuf + off,
	    sc->sdpcm_glom_len - off)) {
		sc->sdpcm_glom_len = 0;
		return (EAGAIN);
	}
	sub = sc->sdpcm_glombuf + off;
	slen = sub[0] | (sub[1] << 8);
	doff = sub[7];
	if (doff < SDPCM_HDRLEN || doff > slen) {
		sc->sdpcm_glom_bad++;
		sc->sdpcm_glom_len = 0;
		return (EAGAIN);
	}

	sc->sdpcm_glom_off = sc->sdpcm_glom_len;
	for (a = 4; a <= 64; a <<= 1) {
		next = roundup2(off + slen, a);
		if (next < sc->sdpcm_glom_len &&
		    brcmf_sdpcm_hdr_ok(sc->sdpcm_glombuf + next,
		    sc->sdpcm_glom_len - next)) {
			sc->sdpcm_glom_off = next;
			break;
		}
	}

	sc->sdpcm_glom_frames++;
	sc->sdpcm_fcmask = sub[8];
	sc->sdpcm_max_seq = sub[9];
	*channel_out = sub[5] & 0x0F;
	*payload_out = sub + doff;
	*datalen_out = slen - doff;
	return (0);
}

/*
 * Read the rest of a superframe whose first 64 bytes are in hdr.
 */
static int
brcmf_sdpcm_glom_read(struct brcmf_softc *sc, const uint8_t *hdr,
    uint16_t flen)
{
	uint8_t *gb = sc->sdpcm_glombuf;
	int error;

	if (flen <= 64)
		return (EIO);
	memcpy(gb, hdr, 64);
	error = brcmf_sdpcm_f2_read(sc, gb + 64, flen - 64);
	if (error != 0) {
		return (error);
	}
	sc->sdpcm_gloms++;
	sc->sdpcm_glom_off = gb[7] < SDPCM_HDRLEN ? SDPCM_HDRLEN : gb[7];
	sc->sdpcm_glom_len = flen;
	return (0);
}

/*
 * Read a single SDPCM frame from F2.
 * First reads the 4-byte HW header to learn the frame length,
 * then reads the full frame.
 */
static int
brcmf_sdpcm_recv(struct brcmf_softc *sc, uint8_t *buf, uint16_t bufsz,
    uint16_t *channel_out, uint16_t *datalen_out, uint8_t **payload_out)
{
	uint16_t flen, flen_comp, data_offset;
	uint32_t rdsz;
	int error;

	if (sc->sdpcm_glom_len != 0 &&
	    brcmf_sdpcm_glom_next(sc, channel_out, datalen_out,
	    payload_out) == 0)
		return (0);

	/* Read one 64-byte block from the F2 FIFO. Block-mode reads
	 * for more data than the FIFO holds fail, so read one block
	 * at a time. With cur_blksize=64, sdiob sends b_count=1.
	 * If the read returns an error but the buffer has a valid
	 * SDPCM header, use the data — the PIO transfer may have
	 * completed before the SDHCI reported the error. */
	{
		rdsz = 64;
		if (rdsz > bufsz)
			rdsz = bufsz;

		memset(buf, 0, rdsz);
		error = SDIO_READ_EXTENDED(
		    device_get_parent(sc->sdio_func2->dev),
		    sc->sdio_func2->fn, 0x8000, rdsz, buf, false);

		/* Accept data if header looks valid despite error */
		if (error != 0) {
			uint16_t peek = buf[0] | (buf[1] << 8);
			uint16_t comp = buf[2] | (buf[3] << 8);
			if (peek == 0 || peek == 0xFFFF ||
			    (peek ^ comp) != 0xFFFF) {
				brcmf_sdpcm_rxfail(sc, true);
				return (error);
			}
		}
	}

	/*
	 * Under load the firmware packs frames into superframes on the glom
	 * channel, even with "bus:rxglom" 0. Dropping them lost most of
	 * the traffic exactly when it was heavy.
	 */
	if ((buf[5] & 0x0F) == SDPCM_GLOM_CHANNEL &&
	    (buf[5] & SDPCM_GLOMDESC) != 0 && brcmf_sdpcm_hdr_ok(buf, 64)) {
		/*
		 * Glom descriptor: it lists the subframe lengths of the
		 * superframe that follows. That superframe carries its own
		 * headers, so the descriptor is only consumed. Callers
		 * ignore the glom channel.
		 */
		*channel_out = SDPCM_GLOM_CHANNEL;
		*payload_out = buf;
		*datalen_out = 0;
		return (0);
	}
	if ((buf[5] & 0x0F) == SDPCM_GLOM_CHANNEL &&
	    brcmf_sdpcm_hdr_ok(buf, SDPCM_GLOM_BUFSZ)) {
		error = brcmf_sdpcm_glom_read(sc, buf,
		    buf[0] | (buf[1] << 8));
		if (error != 0)
			return (error);
		if (brcmf_sdpcm_glom_next(sc, channel_out, datalen_out,
		    payload_out) == 0)
			return (0);
		sc->sdpcm_glom_bad++;
		return (EIO);
	}

	flen = buf[0] | (buf[1] << 8);
	flen_comp = buf[2] | (buf[3] << 8);

	if (flen == 0 || flen == 0xFFFF)
		return (EAGAIN);

	/*
	 * Any frame rejected here has bytes left in the FIFO; drop them so
	 * the next read starts on a frame header.
	 */
	if ((flen ^ flen_comp) != 0xFFFF ||
	    flen < SDPCM_HDRLEN || flen > bufsz) {
		brcmf_sdpcm_rxfail(sc, false);
		return (EIO);
	}

	/* If frame is larger than 64 bytes, fetch the exact remainder. */
	if (flen > 64) {
		error = brcmf_sdpcm_f2_read(sc, buf + 64, flen - 64);
		if (error != 0) {
			return (error);
		}
	}

	sc->sdpcm_rx_seq = buf[4];
	*channel_out = buf[5] & 0x0F;
	data_offset = buf[7];

	if (data_offset < SDPCM_HDRLEN)
		data_offset = SDPCM_HDRLEN;
	if (data_offset > flen)
		return (EIO);

	*payload_out = buf + data_offset;
	*datalen_out = flen - data_offset;
	sc->sdpcm_fcmask = buf[8];
	sc->sdpcm_max_seq = buf[9];

	return (0);
}

static uint32_t
brcmf_sdpcm_hostmail(struct brcmf_softc *sc)
{
	uint32_t hmb_data, intstatus;
	uint8_t fcbits;

	intstatus = 0;
	hmb_data = brcmf_sdio_bp_read32(sc,
	    sc->sdiocore.base + SD_REG_TOHOSTMAILBOXDATA);
	if (hmb_data != 0)
		brcmf_sdio_bp_write32(sc, sc->sdiocore.base + SD_REG_TOSBMAILBOX,
		    SMB_INT_ACK);

	if (hmb_data & HMB_DATA_FWHALT)
		sc->fw_dead = 1;

	if (hmb_data & HMB_DATA_NAKHANDLED)
		intstatus |= I_HMB_FRAME_IND;

	if (hmb_data & HMB_DATA_FC) {
		fcbits = (hmb_data & HMB_DATA_FCDATA_MASK) >>
		    HMB_DATA_FCDATA_SHIFT;
		sc->sdpcm_fcmask = fcbits;
		sc->sdpcm_flowctl = (fcbits != 0);
	}

	return (intstatus);
}

/*
 * BCDC IOCTL: synchronous send + poll.
 * Stops poll callout and drains rx_task for exclusive F2 access.
 */
int
brcmf_sdpcm_ioctl(struct brcmf_softc *sc, uint32_t cmd, int set,
    void *buf, uint32_t len, uint32_t *resp_len)
{
	uint8_t *txbuf = sc->sdpcm_ioctl_tx;
	uint8_t *rxbuf = sc->sdpcm_ioctl_rx;
	struct bcdc_dcmd *dcmd;
	struct mbuf *rx_list = NULL;
	struct mbuf **rx_tail = &rx_list;
	uint16_t reqid;
	uint32_t flags;
	int error, i;

	if (sc->fw_dead)
		return (ENXIO);

	/* Serialize all F2 access */
	sx_xlock(&sc->sdio_lock);

	reqid = sc->sdpcm_reqid++;

	/* Build BCDC command */
	dcmd = (struct bcdc_dcmd *)txbuf;
	dcmd->cmd = htole32(cmd);
	dcmd->len = htole32(len);
	flags = (reqid << BCDC_DCMD_ID_SHIFT);
	if (set)
		flags |= BCDC_DCMD_SET;
	dcmd->flags = htole32(flags);
	dcmd->status = 0;

	if (buf != NULL && len > 0) {
		if (len > BRCMF_SDPCM_CTL_BUFSZ - BCDC_DCMD_HDRLEN)
			len = BRCMF_SDPCM_CTL_BUFSZ - BCDC_DCMD_HDRLEN;
		memcpy(txbuf + BCDC_DCMD_HDRLEN, buf, len);
	}

	/* Send command — retry if no TX credits */
	for (i = 0; i < 100; i++) {
		error = brcmf_sdpcm_send(sc, SDPCM_CONTROL_CHANNEL,
		    txbuf, BCDC_DCMD_HDRLEN + len);
		if (error != ENOBUFS)
			break;
		/* Drain RX to get TX credits; process any frame received */
		{
			uint16_t chan, dlen;
			uint8_t *payload;
			int err = brcmf_sdpcm_recv(sc, rxbuf,
			    BRCMF_SDPCM_CTL_BUFSZ, &chan, &dlen, &payload);
			if (err == 0) {
				if (chan == SDPCM_EVENT_CHANNEL)
					brcmf_sdpcm_process_event(sc, payload, dlen);
				else if (chan == SDPCM_DATA_CHANNEL) {
					struct mbuf *m = brcmf_sdpcm_rx_mbuf(sc,
					    payload, dlen);
					if (m != NULL) {
						*rx_tail = m;
						rx_tail = &m->m_nextpkt;
					}
				}
			}
		}
		pause_sbt("ioctx", mstosbt(10), 0, 0);
	}
	if (error != 0)
		goto done;

	/* Poll for response — queue data mbufs for delivery after unlock */
	for (i = 0; i < 300; i++) {
		uint16_t chan, dlen;
		uint8_t *payload;

		error = brcmf_sdpcm_recv(sc, rxbuf, BRCMF_SDPCM_CTL_BUFSZ,
		    &chan, &dlen, &payload);
		if (error == EAGAIN) {
			pause_sbt("iocrx", mstosbt(10), 0, 0);
			continue;
		}
		if (error != 0)
			continue;

		/* Process any frame we receive */
		if (chan == SDPCM_EVENT_CHANNEL)
			brcmf_sdpcm_process_event(sc, payload, dlen);
		else if (chan == SDPCM_DATA_CHANNEL) {
			struct mbuf *m = brcmf_sdpcm_rx_mbuf(sc, payload, dlen);
			if (m != NULL) {
				*rx_tail = m;
				rx_tail = &m->m_nextpkt;
			}
		} else if (chan == SDPCM_CONTROL_CHANNEL) {
			/* Check if this is our response */
			struct bcdc_dcmd *resp = (struct bcdc_dcmd *)payload;
			uint32_t rflags, rlen;
			uint16_t rid;
			int32_t fwstatus;

			if (dlen < BCDC_DCMD_HDRLEN)
				continue;

			rflags = le32toh(resp->flags);
			rid = (rflags & BCDC_DCMD_ID_MASK) >> BCDC_DCMD_ID_SHIFT;

			if (rid != reqid)
				continue;

			/* Got our response */
			fwstatus = (int32_t)le32toh(resp->status);
			rlen = le32toh(resp->len);
			if (rlen > dlen - BCDC_DCMD_HDRLEN)
				rlen = dlen - BCDC_DCMD_HDRLEN;

			if (resp_len != NULL)
				*resp_len = rlen;

			if (rflags & BCDC_DCMD_ERROR) {
				BRCMF_DBG(sc, "ioctl cmd=0x%x fwerr=%d\n",
				    cmd, fwstatus);
				error = EIO;
				goto done;
			}

			if (buf != NULL && rlen > 0) {
				uint32_t copylen = rlen;
				if (copylen > len)
					copylen = len;
				memcpy(buf, payload + BCDC_DCMD_HDRLEN, copylen);
			}
			error = 0;
			goto done;
		}
	}

	device_printf(sc->dev, "IOCTL timeout cmd=0x%x\n", cmd);
	error = ETIMEDOUT;

done:
	sx_xunlock(&sc->sdio_lock);

	/*
	 * An interrupt-driven RX run that found the bus held by this ioctl
	 * gave up; frames that arrived meanwhile would wait for the backup
	 * poll.
	 */
	if (sc->sdpcm_irq && sc->sdpcm_poll_started && !sc->detaching)
		taskqueue_enqueue(sc->sdpcm_tq, &sc->sdpcm_rx_task);

	/* Deliver queued RX mbufs outside sdio_lock */
	while (rx_list != NULL) {
		struct mbuf *m = rx_list;
		rx_list = m->m_nextpkt;
		m->m_nextpkt = NULL;

		struct epoch_tracker et;
		NET_EPOCH_ENTER(et);
		if_input(m->m_pkthdr.rcvif, m);
		NET_EPOCH_EXIT(et);
	}

	return (error);
}

/*
 * Process a received event frame.
 */
void
brcmf_sdpcm_process_event(struct brcmf_softc *sc, uint8_t *data, uint16_t len)
{
	struct brcmf_event *event;
	uint32_t event_code, datalen;
	uint8_t data_offset;

	/* Strip BCDC header (4 bytes + data_offset padding) */
	if (len < BCDC_HEADER_LEN)
		return;
	data_offset = data[3];
	{
		uint16_t hdr_total = BCDC_HEADER_LEN +
		    (uint16_t)data_offset * 4;
		if (hdr_total > len)
			return;
		data += hdr_total;
		len -= hdr_total;
	}

	if (len < sizeof(*event))
		return;

	event = (struct brcmf_event *)data;

	if (memcmp(event->oui, BRCM_OUI, 3) != 0)
		return;

	event_code = be32toh(event->msg.event_type);
	datalen = be32toh(event->msg.datalen);

	BRCMF_DBG(sc, "event: code=%u status=%u datalen=%u len=%u\n",
	    event_code, be32toh(event->msg.status), datalen, len);

	switch (event_code) {
	case 0:  /* E_SET_SSID */
	case 5:  /* E_DEAUTH */
	case 6:  /* E_DEAUTH_IND */
	case 11: /* E_DISASSOC */
	case 12: /* E_DISASSOC_IND */
	case 16: /* E_LINK */
		brcmf_link_event(sc, event_code,
		    be32toh(event->msg.status),
		    be32toh(event->msg.reason),
		    be16toh(event->msg.flags));
		break;
	case 69: /* E_ESCAN_RESULT */
		if (datalen > 0 && datalen < len - sizeof(*event))
			brcmf_escan_result(sc,
			    data + sizeof(*event), datalen);
		break;
	default:
		break;
	}
}

/*
 * Build an mbuf from RX data. Returns mbuf or NULL.
 * Does NOT call if_input — caller must do that outside sdio_lock.
 */
static struct mbuf *
brcmf_sdpcm_rx_mbuf(struct brcmf_softc *sc, uint8_t *data, uint16_t len)
{
	struct ieee80211com *ic = &sc->ic;
	struct ieee80211vap *vap;
	if_t ifp;
	struct mbuf *m;
	uint8_t data_offset;



	if (len < BCDC_HEADER_LEN)
		return (NULL);

	data_offset = data[3];
	uint16_t hdr_total = BCDC_HEADER_LEN + (uint16_t)data_offset * 4;
	if (hdr_total > len)
		return (NULL);
	data += hdr_total;
	len -= hdr_total;

	if (len < ETHER_HDR_LEN)
		return (NULL);

	vap = TAILQ_FIRST(&ic->ic_vaps);
	if (vap == NULL)
		return (NULL);
	ifp = vap->iv_ifp;
	if (ifp == NULL)
		return (NULL);

	m = m_get2(len, M_NOWAIT, MT_DATA, M_PKTHDR);
	if (m == NULL)
		return (NULL);

	m_copyback(m, 0, len, data);
	m->m_pkthdr.len = m->m_len = len;
	m->m_pkthdr.rcvif = ifp;

	return (m);
}

/*
 * TX data frame via SDPCM. Implements bus_ops->tx.
 * Queue mbuf and schedule TX task — cannot sleep in network output path.
 */
int
brcmf_sdpcm_tx(struct brcmf_softc *sc, struct mbuf *m)
{
	if (sc->fw_dead || sc->sdio_func2 == NULL) {
		m_freem(m);
		return (ENXIO);
	}

	if (m->m_pkthdr.len > SDPCM_MAX_FRAME_SIZE - SDPCM_HDRLEN - BCDC_HEADER_LEN) {
		m_freem(m);
		return (EMSGSIZE);
	}

	/* Queue mbuf for TX task */
	mtx_lock(&sc->tx_queue_mtx);
	*sc->tx_queue_tail = m;
	sc->tx_queue_tail = &m->m_nextpkt;
	m->m_nextpkt = NULL;
	mtx_unlock(&sc->tx_queue_mtx);

	taskqueue_enqueue(sc->sdpcm_tq, &sc->sdpcm_tx_task);
	return (0);
}

/*
 * TX task — send queued mbufs. Runs in taskqueue context where sleeping is OK.
 */
static void
brcmf_sdpcm_tx_task(void *arg, int pending)
{
	struct brcmf_softc *sc = arg;
	struct mbuf *m, *tx_list;
	uint8_t *frame = sc->sdpcm_data_tx;
	int error, i;

	if (sc->fw_dead || sc->detaching)
		return;

	/* Grab queued mbufs */
	mtx_lock(&sc->tx_queue_mtx);
	tx_list = sc->tx_queue_head;
	sc->tx_queue_head = NULL;
	sc->tx_queue_tail = &sc->tx_queue_head;
	mtx_unlock(&sc->tx_queue_mtx);

	if (tx_list == NULL)
		return;

	sx_xlock(&sc->sdio_lock);

	while ((m = tx_list) != NULL) {
		uint16_t pktlen = m->m_pkthdr.len;
		tx_list = m->m_nextpkt;
		m->m_nextpkt = NULL;

		/* BCDC header */
		frame[0] = BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT;
		frame[1] = 0;
		frame[2] = 0;
		frame[3] = 0;

		m_copydata(m, 0, pktlen, frame + BCDC_HEADER_LEN);

		m_freem(m);

		/* Send — retry if no TX credits */
		for (i = 0; i < 50; i++) {
			error = brcmf_sdpcm_send(sc, SDPCM_DATA_CHANNEL,
			    frame, BCDC_HEADER_LEN + pktlen);
			if (error != ENOBUFS)
				break;
			if (i == 0)
				sc->sdpcm_tx_credit_waits++;
			/* Drain RX to get TX credits; process any frame received */
			{
				uint16_t chan, dlen;
				uint8_t *payload;
				int err = brcmf_sdpcm_recv(sc, sc->sdpcm_poll_rx,
				    BRCMF_SDPCM_CTL_BUFSZ, &chan, &dlen, &payload);
				if (err == 0) {
					if (chan == SDPCM_EVENT_CHANNEL)
						brcmf_sdpcm_process_event(sc, payload, dlen);
					else if (chan == SDPCM_DATA_CHANNEL) {
						struct mbuf *m = brcmf_sdpcm_rx_mbuf(sc,
						    payload, dlen);
						if (m != NULL) {
							struct epoch_tracker et;
							sx_xunlock(&sc->sdio_lock);
							NET_EPOCH_ENTER(et);
							if_input(m->m_pkthdr.rcvif, m);
							NET_EPOCH_EXIT(et);
							sx_xlock(&sc->sdio_lock);
						}
					}
				}
			}
			/*
			 * Sleep without sdio_lock: a busy-wait with the lock
			 * held kept the ioctl path off F2 for up to 50 ms per
			 * packet. sdpcm_data_tx is only used by this task,
			 * so the frame survives the unlock.
			 */
			sx_xunlock(&sc->sdio_lock);
			pause_sbt("brcmtx", SBT_1MS, 0, 0);
			sx_xlock(&sc->sdio_lock);
			if (sc->fw_dead || sc->detaching)
				break;
		}
		if (error != 0)
			sc->tx_drops++;
		else
			sc->tx_count++;
	}

	sx_xunlock(&sc->sdio_lock);

	brcmf_sdpcm_mark_activity(sc);
	brcmf_sdpcm_kick_poll(sc);
}

/*
 * RX poll task — runs on taskqueue so SDIO I/O can sleep.
 * Drains pending frames and processes events.
 */
static void
brcmf_sdpcm_rx_task(void *arg, int pending)
{
	struct brcmf_softc *sc = arg;
	uint8_t *rxbuf = sc->sdpcm_poll_rx;
	uint16_t chan, dlen;
	uint8_t *payload;
	struct mbuf *rx_list = NULL;
	struct mbuf **rx_tail = &rx_list;
	int i;

	if (sc->fw_dead || sc->detaching)
		return;

	/* Try to acquire F2 lock; skip if busy (ioctl in progress) */
	if (sx_try_xlock(&sc->sdio_lock) == 0)
		return;

	/* Check mailbox for firmware messages */
	brcmf_sdpcm_hostmail(sc);

	sc->sdpcm_rx_polls++;

	/* Drain RX FIFO — queue mbufs for later delivery */
	for (i = 0; i < SDPCM_RX_BUDGET; i++) {
		int error = brcmf_sdpcm_recv(sc, rxbuf,
		    BRCMF_SDPCM_CTL_BUFSZ, &chan, &dlen, &payload);
		if (error != 0) {
			if (error != EAGAIN)
				sc->sdpcm_rx_errors++;
			break;
		}

		sc->sdpcm_rx_frames++;
		if (chan == SDPCM_EVENT_CHANNEL)
			brcmf_sdpcm_process_event(sc, payload, dlen);
		else if (chan == SDPCM_DATA_CHANNEL) {
			struct mbuf *m = brcmf_sdpcm_rx_mbuf(sc, payload, dlen);
			if (m != NULL) {
				*rx_tail = m;
				rx_tail = &m->m_nextpkt;
			}
		}
		/* Control channel responses handled inline in ioctl */
	}

	sx_xunlock(&sc->sdio_lock);

	if (i > 0) {
		brcmf_sdpcm_mark_activity(sc);
		/*
		 * An interrupt-driven run starts traffic while the 100 ms
		 * backup poll is armed; switch to the busy poll now.
		 */
		if (sc->sdpcm_irq) {
			brcmf_sdpcm_kick_poll(sc);
		}
	}
	/* Budget used up: more frames are likely queued, do not wait a tick. */
	if (i == SDPCM_RX_BUDGET && sc->sdpcm_poll_started && !sc->detaching)
		taskqueue_enqueue(sc->sdpcm_tq, &sc->sdpcm_rx_task);

	/*
	 * Deliver RX mbufs outside sdio_lock. if_input may trigger
	 * TCP processing which calls back into our TX path, and TX
	 * needs sdio_lock.
	 */
	while (rx_list != NULL) {
		struct mbuf *m = rx_list;
		rx_list = m->m_nextpkt;
		m->m_nextpkt = NULL;

		struct epoch_tracker et;
		NET_EPOCH_ENTER(et);
		if_input(m->m_pkthdr.rcvif, m);
		NET_EPOCH_EXIT(et);
	}
}

/*
 * Callout handler — enqueues RX poll task.
 */
static void
brcmf_sdpcm_poll(void *arg)
{
	struct brcmf_softc *sc = arg;

	if (sc->fw_dead || sc->detaching || !sc->sdpcm_poll_started)
		return;

	taskqueue_enqueue(sc->sdpcm_tq, &sc->sdpcm_rx_task);
	brcmf_sdpcm_arm_poll(sc, brcmf_sdpcm_poll_ticks(sc));
}

/*
 * Multi-block F2 reads are allowed only on hosts seen to handle them.
 * They timed out on BCM2711's Arasan controller (Pi 4, Pi 400), and an
 * unknown host is better slow than losing frames. The function device
 * hangs off sdiob, which hangs off the host controller.
 */
static int
brcmf_sdpcm_host_multiblock(struct brcmf_softc *sc)
{
	device_t sdiob, host;

	sdiob = device_get_parent(sc->sdio_func2->dev);
	host = sdiob != NULL ? device_get_parent(sdiob) : NULL;
	if (host == NULL) {
		return (0);
	}
	if (strcmp(device_get_name(host), "sdhci_bcm2712") == 0) {
		return (1);
	}
	return (0);
}

void
brcmf_sdpcm_init(struct brcmf_softc *sc)
{
	sx_init(&sc->sdio_lock, "brcmfmac_sdio");
	mtx_init(&sc->tx_queue_mtx, "brcmfmac_txq", NULL, MTX_DEF);
	sc->tx_queue_head = NULL;
	sc->tx_queue_tail = &sc->tx_queue_head;

	sc->sdpcm_poll_busy_ms = SDPCM_POLL_BUSY_MS;
	sc->sdpcm_poll_idle_ms = SDPCM_POLL_IDLE_MS;
	sc->sdpcm_poll_hold_ms = SDPCM_POLL_HOLD_MS;
	sc->sdpcm_last_activity = ticks - brcmf_sdpcm_ms_to_ticks(
	    SDPCM_POLL_HOLD_MS) - 1;

	sc->sdpcm_glombuf = malloc(SDPCM_GLOM_BUFSZ, M_BRCMFMAC, M_WAITOK);
	sc->sdpcm_glom_len = 0;
	sc->sdpcm_rx_multiblock = brcmf_sdpcm_host_multiblock(sc);

	TASK_INIT(&sc->sdpcm_rx_task, 0, brcmf_sdpcm_rx_task, sc);
	TASK_INIT(&sc->sdpcm_tx_task, 0, brcmf_sdpcm_tx_task, sc);
	callout_init(&sc->sdpcm_callout, 1);

	sc->sdpcm_tq = taskqueue_create("brcmfmac_sdpcm", M_WAITOK,
	    taskqueue_thread_enqueue, &sc->sdpcm_tq);
	taskqueue_start_threads(&sc->sdpcm_tq, 1, PI_NET, "brcmfmac_sdpcm");
}

#ifdef SDIO_HAVE_CLAIM_IRQ
/*
 * SDIO card interrupt, F1. Runs in sdiob's interrupt thread, which keeps
 * the host's card interrupt masked until this returns and then unmasks
 * it. The chip holds DAT1 low while a SDIO core INTSTATUS bit that
 * HOSTINTMASK lets through is set, so the status is cleared here, before
 * returning; leaving that to the RX task would bring the interrupt
 * straight back until the task ran. Clearing before the RX task drains
 * is safe: a frame that arrives after the clear sets FRAME_IND again.
 */
static void
brcmf_sdpcm_isr(void *arg)
{
	struct brcmf_softc *sc = arg;
	uint32_t intst;

	sx_xlock(&sc->sdio_lock);
	intst = brcmf_sdio_bp_read32(sc, sc->sdiocore.base + SD_REG_INTSTATUS);
	if (intst != 0)
		brcmf_sdio_bp_write32(sc,
		    sc->sdiocore.base + SD_REG_INTSTATUS, intst);
	/*
	 * Dead firmware cannot be told to stop raising the interrupt; with
	 * the mask cleared the chip stops asserting it.
	 */
	if (sc->fw_dead)
		brcmf_sdio_bp_write32(sc,
		    sc->sdiocore.base + SD_REG_HOSTINTMASK, 0);
	sx_xunlock(&sc->sdio_lock);

	sc->sdpcm_irqs++;
	if (intst == 0)
		sc->sdpcm_irq_empty++;
	if (!sc->fw_dead && !sc->detaching && sc->sdpcm_poll_started)
		taskqueue_enqueue(sc->sdpcm_tq, &sc->sdpcm_rx_task);
}

/*
 * The chip's interrupt comes through F1. Linux claims F2 as well, with a
 * no-op handler, so IEN enables both as the firmware expects; claiming it
 * also keeps sdiob from reporting an unhandled function if F2 ever pends.
 */
static void
brcmf_sdpcm_isr_f2(void *arg __unused)
{
}
#endif /* SDIO_HAVE_CLAIM_IRQ */

void
brcmf_sdpcm_start_poll(struct brcmf_softc *sc)
{
	int error;

	if (sc->sdpcm_poll_started)
		return;
	sc->sdpcm_poll_started = 1;

#ifdef SDIO_HAVE_CLAIM_IRQ
	/* The handler reads the SDIO core's status, so it needs the core. */
	if (sc->sdiocore.base == 0)
		error = ENXIO;
	else
		error = sdio_claim_irq(sc->sdio_func1, brcmf_sdpcm_isr, sc);
	if (error == 0) {
		error = sdio_claim_irq(sc->sdio_func2, brcmf_sdpcm_isr_f2, sc);
		if (error != 0)
			(void)sdio_release_irq(sc->sdio_func1);
	}
#else
	/*
	 * Built against a kernel without sdio_claim_irq()
	 * (nextbsd/nextbsd-kernel#477): poll, as before the interrupt.
	 */
	error = EOPNOTSUPP;
#endif
	if (error == 0)
		sc->sdpcm_irq = 1;
	else
		device_printf(sc->dev, "no SDIO card interrupt (%d), "
		    "polling RX\n", error);

	brcmf_sdpcm_arm_poll(sc, brcmf_sdpcm_poll_ticks(sc));
}

static int
brcmf_sdpcm_sysctl_ms(SYSCTL_HANDLER_ARGS)
{
	int *field = arg1;
	int val, error;

	val = *field;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val < 1 || val > 1000)
		return (EINVAL);
	*field = val;
	return (0);
}

void
brcmf_sdpcm_sysctl_init(struct brcmf_softc *sc)
{
	struct sysctl_ctx_list *ctx;
	struct sysctl_oid_list *list;

	ctx = device_get_sysctl_ctx(sc->dev);
	list = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));

	SYSCTL_ADD_PROC(ctx, list, OID_AUTO, "rx_poll_busy_ms",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    &sc->sdpcm_poll_busy_ms, 0, brcmf_sdpcm_sysctl_ms, "I",
	    "SDIO RX poll period while frames flow (ms)");
	SYSCTL_ADD_PROC(ctx, list, OID_AUTO, "rx_poll_idle_ms",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    &sc->sdpcm_poll_idle_ms, 0, brcmf_sdpcm_sysctl_ms, "I",
	    "SDIO RX poll period when idle (ms)");
	SYSCTL_ADD_PROC(ctx, list, OID_AUTO, "rx_poll_hold_ms",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE,
	    &sc->sdpcm_poll_hold_ms, 0, brcmf_sdpcm_sysctl_ms, "I",
	    "Time after the last frame to keep the busy poll period (ms)");
	SYSCTL_ADD_INT(ctx, list, OID_AUTO, "irq", CTLFLAG_RD,
	    &sc->sdpcm_irq, 0, "RX driven by the SDIO card interrupt");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "irqs", CTLFLAG_RD,
	    &sc->sdpcm_irqs, 0, "SDIO card interrupts serviced");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "irq_empty", CTLFLAG_RD,
	    &sc->sdpcm_irq_empty, 0,
	    "SDIO card interrupts with no SDIO core status bit set");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_frames", CTLFLAG_RD,
	    &sc->sdpcm_rx_frames, 0, "SDPCM frames read by the RX poll");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_gloms", CTLFLAG_RD,
	    &sc->sdpcm_gloms, 0, "RX superframes read");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_glom_frames", CTLFLAG_RD,
	    &sc->sdpcm_glom_frames, 0, "Frames taken from RX superframes");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_glom_bad", CTLFLAG_RD,
	    &sc->sdpcm_glom_bad, 0, "RX superframes with a bad subframe");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_errors", CTLFLAG_RD,
	    &sc->sdpcm_rx_errors, 0, "F2 RX reads that failed (not empty)");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_read_errors", CTLFLAG_RD,
	    &sc->sdpcm_rx_read_errors, 0,
	    "F2 RX reads that failed after the frame header");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_flushes", CTLFLAG_RD,
	    &sc->sdpcm_rx_flushes, 0,
	    "RX frames terminated to resync after an error");
	SYSCTL_ADD_INT(ctx, list, OID_AUTO, "rx_multiblock", CTLFLAG_RW,
	    &sc->sdpcm_rx_multiblock, 0,
	    "Read RX frames with multi-block CMD53 (1 on hosts known to work)");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "rx_polls", CTLFLAG_RD,
	    &sc->sdpcm_rx_polls, 0, "SDIO RX poll task runs");
	SYSCTL_ADD_UINT(ctx, list, OID_AUTO, "tx_credit_waits", CTLFLAG_RD,
	    &sc->sdpcm_tx_credit_waits, 0,
	    "TX frames that waited for firmware credits");
}

void
brcmf_sdpcm_stop_poll(struct brcmf_softc *sc)
{
	if (!sc->sdpcm_poll_started)
		return;
	sc->sdpcm_poll_started = 0;
	/*
	 * Release before draining: sdiob waits for a running handler, and
	 * the handler may still enqueue the RX task. Called without
	 * sdio_lock, which the handler takes.
	 */
#ifdef SDIO_HAVE_CLAIM_IRQ
	if (sc->sdpcm_irq) {
		(void)sdio_release_irq(sc->sdio_func2);
		(void)sdio_release_irq(sc->sdio_func1);
		sc->sdpcm_irq = 0;
	}
#endif
	callout_drain(&sc->sdpcm_callout);

	if (sc->sdpcm_tq != NULL) {
		taskqueue_drain(sc->sdpcm_tq, &sc->sdpcm_rx_task);
		taskqueue_drain(sc->sdpcm_tq, &sc->sdpcm_tx_task);
	}
	/* A TX task that ran during the drain may have re-armed the poll. */
	callout_drain(&sc->sdpcm_callout);
}

/*
 * SDPCM cleanup. Implements bus_ops->cleanup.
 */
void
brcmf_sdpcm_cleanup(struct brcmf_softc *sc)
{
	struct mbuf *m;

	brcmf_sdpcm_stop_poll(sc);
	if (sc->sdpcm_tq != NULL) {
		taskqueue_free(sc->sdpcm_tq);
		sc->sdpcm_tq = NULL;
	}

	/* Free any queued TX mbufs */
	mtx_lock(&sc->tx_queue_mtx);
	while ((m = sc->tx_queue_head) != NULL) {
		sc->tx_queue_head = m->m_nextpkt;
		m_freem(m);
	}
	sc->tx_queue_tail = &sc->tx_queue_head;
	mtx_unlock(&sc->tx_queue_mtx);
	mtx_destroy(&sc->tx_queue_mtx);
	sx_destroy(&sc->sdio_lock);
	free(sc->sdpcm_glombuf, M_BRCMFMAC);
	sc->sdpcm_glombuf = NULL;
}

/*
 * Bus ops for SDIO.
 */
const struct brcmf_bus_ops brcmf_sdio_bus_ops = {
	.ioctl		= brcmf_sdpcm_ioctl,
	.tx		= brcmf_sdpcm_tx,
	.flowring_create = NULL,
	.flowring_delete = NULL,
	.cleanup	= brcmf_sdpcm_cleanup,
};
