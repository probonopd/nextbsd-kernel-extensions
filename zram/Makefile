# Compressed RAM swap (zram0). Plain GEOM class, no hardware to match.
#
# ZRAM_NO_SWAPON_EXPORT: build for a kernel without the swapon_path() export
# (nextbsd-kernel patch 0136); the module then only provides /dev/zram0 and
# swap must be enabled with swapon(8). Never set it for a shipped kext.

KMOD=	zram
SRCS=	zram.c

.if defined(ZRAM_NO_SWAPON_EXPORT)
CFLAGS+= -DZRAM_NO_SWAPON_EXPORT
.endif

.include <bsd.kmod.mk>
