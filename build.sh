#!/bin/sh
# Copyright (c) 2026 Peter Fors
# SPDX-License-Identifier: MIT
set -e
export PATH="$HOME/.cargo/bin:$PATH"

# Competitor/oracle: the genuine image-rs/image-png (ext/image-png, unmodified,
# .git pins the commit) built with portable_simd via the staticlib shim. cargo
# no-ops when nothing changed, so this stays cheap on rebuilds.
( cd ext/shim && cargo +nightly build --release )

# Our decoder: portable x86-64-v3 (AVX2 + BMI2), aggressive alignment, PIE/unwind
# /stack-protector overhead stripped. -O2 (O3 is worse); generic-tuned gcc beats
# clang and znver4 tuning on this scalar hot loop.
DECFLAGS="-std=c99 -O2 -march=x86-64-v3 -mbmi -mbmi2 -mpclmul \
	-falign-functions=32 -falign-loops=64:47 -funroll-all-loops -fno-plt \
	-fwrapv -fno-stack-protector -fno-pie -fcf-protection=none \
	-ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-U_FORTIFY_SOURCE -Wall -Wextra"

set --
if [ -n "${BLEND2D_DIR:-}" ]; then
	cmake -S "$BLEND2D_DIR" -B "$BLEND2D_DIR/build-ffpng" -DCMAKE_BUILD_TYPE=Release -DBLEND2D_STATIC=ON -DBLEND2D_NO_JIT=OFF -DBLEND2D_TEST=OFF -DBLEND2D_NO_INSTALL=ON
	cmake --build "$BLEND2D_DIR/build-ffpng" --parallel "${BUILD_JOBS:-4}"
	set -- -DFFPNG_BENCH_BLEND2D -DBL_STATIC -I"$BLEND2D_DIR"
fi

# Reference decoder: ffpng front-end + libdeflate inflate (includes ffpng.h, so
# same DECFLAGS). Built alongside ffpng to isolate the inflate engine.
cc $DECFLAGS -c ldpng.c -o ldpng.o
bench=bench
scalar=
if [ -n "${FFPNG_SCALAR:-}" ]; then
	case "$FFPNG_SCALAR" in
		auto) flags= ;;
		strict) flags="-fno-tree-vectorize -mgeneral-regs-only" ;;
		*) echo "FFPNG_SCALAR must be auto or strict" >&2; exit 1 ;;
	esac
	mkdir -p build
	bench=build/bench-scalar-$FFPNG_SCALAR
	scalar=build/ffpng-scalar-$FFPNG_SCALAR.o
	cc $DECFLAGS $flags -DFFPNG_IMPLEMENTATION -x c -c ffpng_scalar.h -o "$scalar"
	set -- "$@" -DFFPNG_BENCH_SCALAR
fi

cc $DECFLAGS "$@" -D_POSIX_C_SOURCE=200809L -c bench.c -o "$bench.o"
set --
if [ -n "${BLEND2D_DIR:-}" ]; then
	set -- "$BLEND2D_DIR/build-ffpng/libblend2d.a" -lstdc++
fi

cc -no-pie -Wl,--gc-sections -o "$bench" "$bench.o" $scalar ldpng.o \
	ext/shim/target/release/libimagepng_shim.a \
	"$@" -lpng -lz -lm -lpthread -ldl -ldeflate -lspng
