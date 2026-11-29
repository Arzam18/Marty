# Marty Android ARM64 NEON Port

## Port strategy

Marty already has an Apple Silicon build target (`aarch64-macos`) in `source/Makefile`, but the original `source/nnue.c` only had AVX2 intrinsics and a scalar fallback. The macOS ARM64 binary therefore compiled without an explicit NEON NNUE kernel.

This port adds one shared AArch64 Advanced SIMD path in `source/nnue.c`. It is selected by the AArch64 compiler target and is used on:

- Android ARM64 with the Android NDK
- macOS Apple Silicon with the existing `zig cc -target aarch64-macos` target
- Other AArch64 targets that define `__aarch64__`

The existing AVX2 implementation is retained unchanged, and the portable scalar fallback remains available for other CPUs. The incremental accumulator add/subtract operations and the final SCReLU output projection now have NEON implementations.

## Why this is NEON, not DotProd

The output layer in this model uses signed 16-bit weights and 16-bit activations, including a 16-bit wrapping multiply followed by signed widening multiply-and-pairwise-add behavior. ARM SDOT/UDOT operates on 8-bit lanes and is not a drop-in equivalent for this layer. The port therefore uses baseline ARMv8-A NEON intrinsics and does not label the result as DotProd or require ARMv8.2.

The NEON output path preserves the AVX2 lane behavior: clamp activations to `[0, NNUE_QA]`, perform the 16-bit multiply, widen the resulting signed 16-bit values, pairwise accumulate in 32-bit lanes, and horizontally reduce.

## Android build

Workflow: `.github/workflows/android.yml`

- Target: `arm64-v8a`, Android API 24
- NDK: r27c (`27.2.12479018`)
- Compiler: `aarch64-linux-android24-clang`
- ISA: `-march=armv8-a+simd` (NEON baseline)
- Tuning: `-mtune=cortex-a76`
- Output: `marty_uci_android_arm64_neon`
- Link: PIE executable, Android system linker, 16 KiB `PT_LOAD` alignment
- Dependencies: C11, Bionic, and pthreads; no `libc++_shared.so` or `libstdc++` dependency

The uploaded `Marty-main.zip` does not contain `source/marty.nnue`, although `source/nnue_embed.S` requires it through `.incbin`. The workflow downloads the matching network from the exact source commit `b552c69a9816405fb61a87ca500735f9b6746b61`, validates its `MTY2` header and dimensions, and embeds it in the executable. The network is not included as a separate artifact.

## Validation in this workspace

- Native host C11 compile completed with a temporary, correctly sized `MTY2` fixture to validate C compilation and linking.
- Host UCI initialization and `perft 4` completed; result was `197281`.
- AArch64 NEON intrinsic probe compiled to AArch64 assembly and emitted vector add, min/max, multiply, widening multiply, and horizontal-reduction instructions.
- A full Android NDK build and device runtime test have **not** been performed in this workspace. The GitHub Actions workflow performs the NDK build and ELF/NEON checks.

The temporary NNUE fixture used for host compile validation is not part of the source package. The matching upstream network is fetched by CI as described above.
