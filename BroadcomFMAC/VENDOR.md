# BroadcomFMAC: vendored driver

- **What:** brcmfmac, a native FreeBSD net80211 driver for Broadcom/Cypress
  FullMAC Wi-Fi. It handles SDIO (BCM43455: Raspberry Pi 4, Pi 5, Pi 500/500+)
  and PCIe (BCM4350). NextBSD ships it on arm64 for the Pi 5 family's
  BCM43455, attached through MMCCAM's sdiob(4).
- **From:** https://github.com/narqo/freebsd-brcmfmac at commit `9adbe77`
  (`9adbe774d3be91827d628fbd811daf63512acb6d`).
- **License:** ISC, in `src/LICENSE` and in each source file's header.
- **Files:** `src/*.c`, `src/*.h`, `src/LICENSE` and `src/Makefile.upstream`
  are upstream at `9adbe77`. `nextbsd.patch` records the NextBSD changes, all in
  `src/main.c`, `src/cfg.c` and `src/scan.c`:
  - A device-tree `MODULE_PNP_INFO` for `brcm,bcm4329-fmac`. sdiob(4) gives SDIO
    function 1 its device-tree node (nextbsd-kernel), so the kext gets an
    `IONameMatch` personality and autoloads when the card is found (E21 D12).
  - SDIO device id 0x4345. The Pi 5 / 500+ module reports vendor 0x02d0,
    device 0x4345; upstream lists only the 0xa9a6 seen on a Pi 4.
  - The MAC address comes from the device tree's `local-mac-address`, as in
    Linux. The Raspberry Pi nvram has one `macaddr` for every board.
  - Scan results take their information elements from the firmware's own
    `ie_offset`/`ie_length`, as Linux does, and fall back to upstream's search
    only when those are out of range. The search cut some access points' IE
    chains short, which left their RSN element unreadable: wpa_supplicant
    showed `[WPA2-?]` and never tried to join them.
  - A move to RUN that arrives after the BSS was reset is refused
    (nextbsd/nextbsd#850). The link task queues RUN; if a failed handshake or a
    disconnect resets the BSS before net80211 runs it, the BSS channel is the
    "any channel" marker again, and net80211 followed it as a pointer and
    panicked (`ieee80211_sync_curchan`). Seen on a Pi 500+ after a wrong
    passphrase.
- **BCM43430 (Pi 3, Pi Zero 2 W)** `src/sdio.c` and `src/main.c` also drive
  the ARM CM3 chip (chip id a9a6 rev 1) of the Pi 3 and Pi Zero 2 W, following
  Linux's `chip.c`: CPU, radio and RAM cores are put into the right state before
  the RAM is sized and written, the SOCRAM size comes from the bank registers
  at their real offsets, and no sharedram marker is awaited. Firmware is looked
  up as `brcmfmac43430-sdio.<board>.<ext>`, then `brcmfmac43430-sdio.<ext>`
  (`kext.env` lists the files). Any other CM3 chip is refused. While attaching,
  the first failed backplane access makes every later one return at once, so a
  chip that does not answer fails the load in one command timeout instead of
  holding up kextd for minutes.
- **Why this and not base brcmfmac:** base brcmfmac (`sys/contrib/dev/broadcom/brcm80211`)
  is the LinuxKPI port. Its SDIO half is switched off because LinuxKPI has no
  SDIO layer (`linux/mmc/sdio_func.h` and friends do not exist in releng/15.1).
  This driver talks to sdiob(4) directly and is known to work on the same chip
  (Pi 4).
- **Not upstream:** the SDIO 4-bit/25 MHz bus setup and the host-side fixes it
  needs are kernel patches in nextbsd-kernel, not part of this directory.

To update, copy the new upstream files over `src/`, re-apply
`nextbsd.patch`, and update the commit above.
