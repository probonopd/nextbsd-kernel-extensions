/*
 * Copyright (c) 2026 Simon Peter
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

/*
 * The few zstd entry points zram uses, declared here instead of including
 * zstd.h: the kernel build has no standard include path for it, and the
 * "static" part of the API (ZSTD_initStaticCCtx, needed because the I/O path
 * must not allocate) sits behind ZSTD_STATIC_LINKING_ONLY. The layout of
 * ZSTD_compressionParameters is part of the zstd 1.5 ABI the kernel exports.
 */

#ifndef ZRAM_ZSTD_H
#define ZRAM_ZSTD_H

#include <sys/types.h>

typedef struct ZSTD_CCtx_s ZSTD_CCtx;
typedef struct ZSTD_DCtx_s ZSTD_DCtx;

typedef struct {
	unsigned windowLog;
	unsigned chainLog;
	unsigned hashLog;
	unsigned searchLog;
	unsigned minMatch;
	unsigned targetLength;
	unsigned strategy;	/* an enum in zstd.h, same size */
} ZSTD_compressionParameters;

ZSTD_compressionParameters ZSTD_getCParams(int level,
    unsigned long long estimatedSrcSize, size_t dictSize);
size_t ZSTD_estimateCCtxSize_usingCParams(ZSTD_compressionParameters cParams);
size_t ZSTD_estimateDCtxSize(void);
ZSTD_CCtx *ZSTD_initStaticCCtx(void *workspace, size_t workspaceSize);
ZSTD_DCtx *ZSTD_initStaticDCtx(void *workspace, size_t workspaceSize);
size_t ZSTD_compressCCtx(ZSTD_CCtx *cctx, void *dst, size_t dstCapacity,
    const void *src, size_t srcSize, int compressionLevel);
size_t ZSTD_decompressDCtx(ZSTD_DCtx *dctx, void *dst, size_t dstCapacity,
    const void *src, size_t srcSize);
unsigned ZSTD_isError(size_t code);

#endif
