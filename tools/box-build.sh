#!/bin/sh
# Build zram.ko on a running NextBSD arm64 box that has only the installed
# kernel headers in /usr/include (no SDK). For development; CI uses the SDK.
set -eu
src=${1:-zram.c}
out=${2:-zram.ko}
extra=${EXTRA_CFLAGS:-}
clang --target=aarch64-unknown-freebsd15.1 -c $src -o ${out%.ko}.o \
	-O2 -pipe -fno-strict-aliasing -Werror -Wall -Wextra -Wno-unused-parameter \
	-Wstrict-prototypes -Wmissing-prototypes -Wpointer-arith -Wreturn-type \
	-Wcast-qual -Wundef -Wno-pointer-sign -D_KERNEL -DKLD_MODULE -DSMP \
	-D__KPRINTF_ATTRIBUTE__ -nostdinc -I/usr/include -ffreestanding -fwrapv \
	-fPIC -mgeneral-regs-only -mno-outline-atomics -fno-common \
	-fno-omit-frame-pointer -ffunction-sections -fdata-sections \
	-fno-builtin -fno-stack-protector $extra
ld.lld -m aarch64elf -Bshareable -d -warn-common -o $out ${out%.ko}.o
