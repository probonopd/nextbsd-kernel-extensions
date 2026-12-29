# Compressed RAM swap (zram0). Plain GEOM class, no hardware to match.
#
# ZRAM_NO_SWAPON_EXPORT: build for a kernel without the swapon_path() export
# (nextbsd-kernel patch 0136); the module then only provides /dev/zram0 and
# swap must be enabled with swapon(8). Never set it for a shipped kext.

.PATH:	${.CURDIR}/src
KMOD=	zram
# vnode_if.h is generated; zram.c needs it for the root vnode that decides
# kern.zram.enable=-1. Listing it lets the module build without KERNBUILDDIR.
SRCS=	zram.c lz4.c vnode_if.h

.if defined(ZRAM_NO_SWAPON_EXPORT)
CFLAGS+= -DZRAM_NO_SWAPON_EXPORT
.endif

# Vendored lz4 (v1.10.0, unmodified): freestanding, no allocation, kernel
# string functions, and the standard headers it asks for from kshim/. Its
# style trips a few of the kernel's warning flags, so those are off for this
# file only.
CFLAGS.lz4.c= -DLZ4_FREESTANDING=1 \
	-DLZ4_STATIC_LINKING_ONLY_DISABLE_MEMORY_ALLOCATION \
	-DLZ4_memcpy=__builtin_memcpy -DLZ4_memmove=__builtin_memmove \
	-DLZ4_memset=__builtin_memset -DLZ4_HEAPMODE=0 \
	-Wno-cast-qual -Wno-missing-prototypes -Wno-undef -Wno-unused-function \
	-Wno-sign-compare -Wno-implicit-fallthrough -Wno-cast-align

CFLAGS+= -I${.CURDIR}/src/kshim

.include <bsd.kmod.mk>
