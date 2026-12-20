#!/bin/sh
# Build zram.ko on a running NextBSD arm64 box that has only the installed
# kernel headers in /usr/include (no SDK). For development; CI uses the SDK.
# Run it in the zram/ directory (zram.c lz4.c kshim/ zram_zstd.h).
set -eu
out=${1:-zram.ko}
extra=${EXTRA_CFLAGS:-}
# -ffixed-x18: x18 is the kernel's pcpu pointer (what kern.mk passes for arm64);
# without it lz4.c uses x18 as scratch and the next curthread/pcpu access
# after it faults on garbage.
common="--target=aarch64-unknown-freebsd15.1 -c -O2 -pipe -fno-strict-aliasing \
	-Werror -Wall -Wextra -Wno-unused-parameter -Wstrict-prototypes \
	-Wmissing-prototypes -Wpointer-arith -Wreturn-type -Wcast-qual -Wundef \
	-Wno-pointer-sign -D_KERNEL -DKLD_MODULE -DSMP -D__KPRINTF_ATTRIBUTE__ \
	-nostdinc -I./kshim -I/usr/include -ffreestanding -fwrapv -fPIC -mgeneral-regs-only \
	-mno-outline-atomics -ffixed-x18 -fno-common -fno-omit-frame-pointer \
	-ffunction-sections -fdata-sections -fno-builtin -fno-stack-protector"
clang $common zram.c -o zram.o $extra
# Same flags as CFLAGS.lz4.c in the Makefile.
clang $common lz4.c -o lz4.o -DLZ4_FREESTANDING=1 \
	-DLZ4_STATIC_LINKING_ONLY_DISABLE_MEMORY_ALLOCATION \
	-DLZ4_memcpy=__builtin_memcpy -DLZ4_memmove=__builtin_memmove \
	-DLZ4_memset=__builtin_memset -DLZ4_HEAPMODE=0 \
	-Wno-cast-qual -Wno-missing-prototypes -Wno-undef -Wno-unused-function \
	-Wno-sign-compare -Wno-implicit-fallthrough -Wno-cast-align $extra
ld.lld -m aarch64elf -Bshareable -d -warn-common -o $out zram.o lz4.o
