<p align="center">
  <img src="assets/marty-logo.png" alt="Marty Chess Engine Tribute Logo" width="420">
</p>

<h1 align="center">Marty v1</h1>

<p align="center">
  <strong>Native Cross-Platform UCI Chess Engine &bull; A Modern Tribute to M-Chess Professional 8.0 (1998)</strong><br>
  <em>Author: Ted Summers (MChess 8 Gemini A.I. Mod)</em>
</p>

<p align="center">
  <a href="https://github.com/tedsummers/Marty/releases/tag/v1">Download Marty v1 Release Packages</a> &bull;
  <a href="MANUAL.md">User Manual</a> &bull;
  <a href="WHATS_NEW.md">Changelog</a>
</p>

---

## Overview

**Marty v1** is a standalone, native C11 UCI chess engine inspired by Marty Hirsch's legendary 1998 DOS engine, **M-Chess Professional 8.0**. Built on a 64-bit Magic Bitboard core with an embedded 4-king-bucket AVX2 SCReLU NNUE, multi-threaded Lazy SMP, and a modern alpha-beta search, Marty brings 3330–3350+ Elo strength to Linux, Windows, and macOS while preserving compatibility with M-Chess Pro 8.0's `.M80` opening books (`PRBOOK/`), personality sliders (`SETTINGS.M80`), and complete 3- and 4-piece Distance-to-Mate endgame tablebases (`TB/`).

---

## Key Features

### Evaluation & Playing Modes
- **Standalone 4-King-Bucket SCReLU NNUE (`UseNNUE=true`, default):** Factorized `(768×4 → 256)×2 → 8` SCReLU neural network with horizontal king mirroring, a global Linear PSQT skip-connection, per-thread Finny Tables, and AVX2 SIMD acceleration (with portable scalar fallback). Runs at **~3.1–4.0M nps** single-threaded and **~7.3M+ nps** on 4 threads.
- **Texel-Tuned Classical HCE (`UseNNUE=false`):** Full tapered middlegame/endgame handcrafted evaluation (532 features) with a lockless thread-local Pawn Hash Table, keeping all **6 original personality sliders** (`Aggression`, `Mobility`, `Centrality`, `KingPlacement`, `PawnStructure`, `PassedPawns`) active.
- **Classic 1998 Style (`ClassicStyle=true`):** Dials back modern search pruning and NNUE evaluation to recapture the classic 1990s M-Chess playing character.
- **Endgame Scaling:** Automatic drawish endgame scaling for pure opposite-colored bishop endings, pawnless small-advantage endings, and 50-move rule damping.

### Search Architecture
- **64-Bit Magic Bitboard Core:** `O(1)` sliding piece attacks, `popcnt` evaluation, 64-bit Zobrist hashing, and full X-ray bitboard Static Exchange Evaluation (SEE).
- **Multi-Threaded Lazy SMP (`Threads` 1–64):** Persistent cache-line-aligned worker pool, 16-byte lockless 4-bucket XOR transposition table (`Hash` up to 4096 MB) with `ttPv` flags and generation aging, plus best-thread voting.
- **Tactical Stability & Pruning:**
  - True staged move picker (`TT Move → Good Captures → Killers → Countermove → Quiets → Bad Captures`).
  - Fast bitboard `king_in_danger()` guards tightening Reverse Futility Pruning, clamping Null-Move Pruning `extra` reductions, triggering high-depth NMP verification, skipping ProbCut under acute king attack, and moderating `cut_node` LMR.
  - Check-safe bad-capture SEE, quiet SEE, and history leaf pruning so checking sacrifices are never blindly pruned.
  - Bounded check extensions, capped Double Singular Extensions (with multi-cut & negative extensions), Internal Iterative Reductions (IIR), ProbCut, LMP, history-modulated Futility Pruning, verified Razoring, and `quiesce()` TT stand-pat refinement with losing quiet-evasion pruning.
- **History & Time Management:**
  - 4-table Evaluation Correction History (`pawn`, White/Black `non-pawn`, `continuation`) with gravity decay, 4-ply Continuation History (`ply-1/2/4`), Capture History, and Stockfish-style linear history bonus/malus.
  - Null-move repetition isolation (`rep_start`), draw-score randomization, 50-move TT cutoff guards, fail-low aspiration `beta` shrinking, and phase/stability/node-fraction/score-drop UCI time management with full `ponder` support.

### Opening Books & Endgame Tablebases
- **Dual `.M80` Opening Books:**
  - `PRBOOK/` *(default)*: Modern GM/engine opening book (`128,495` positions, `176,236` move entries) with `Off`, `Tournament` *(default)*, `Wide`, and `Broad` modes plus `DeterministicBook`.
  - `PRBOOK_1998/`: Original 1998 opening book preserved (`389,947` positions) — set `BookPath` to `PRBOOK_1998` to use it.
- **Complete 3- & 4-Piece DTM Tablebases (`TB/`):** All **35 endgame sets (70 `.TBW`/`.TBB` files)** bundled and probed in both main search and quiescence search via lock-free `mmap()` reads on Linux/macOS.

---

## Verified Strength

### Estimated Strength by Mode

| Mode | Key UCI Options | Estimated Elo (CCRL Scale) | Notes |
| :--- | :--- | :---: | :--- |
| **NNUE — Multi-Thread (4T)** | `UseNNUE=true`, `ClassicStyle=false`, `Threads=4` | **~3400–3430** | Lazy SMP (~7.3M+ nps; estimated +70–90 Elo scaling over 1T) |
| **NNUE — Default (1T)** | `UseNNUE=true`, `ClassicStyle=false`, `Threads=1` | **~3330–3350** | Measured `3332–3347 ± 42` in 300-game `120+1` gauntlet (`~3.1–4.0M nps`) |
| **Texel HCE (1T)** | `UseNNUE=false`, `ClassicStyle=false`, `Threads=1` | **~3220–3280** | Full modern search + Texel-tuned HCE with all 6 personality sliders (~55–100 Elo below NNUE) |
| **Classic 1998 Style (1T)** | `ClassicStyle=true`, `Threads=1` | **~2450–2550** | Dials back modern search/NNUE to recapture authentic 1998 M-Chess Pro 8.0 character |

### Benchmark Results
- **Head-to-Head Verification (`fastchess`, 600 games, book-off, 1T, 64 MB):** **+20.9 ± 15.5 Elo** (`99.6% LOS`, `318.0/600`) over the MChess Pro 8 UCI v2.1 baseline (`+25.5 ± 21.3 Elo` at `5+0.05` non-PGO; `+16.2 ± 22.6 Elo` at `8+0.08` PGO vs. PGO).
- **300-Game 3-Engine Gauntlet (`120+1`, book-off, 1T):** **3332–3347 Elo** estimated on CCRL-anchored scales (`170.0/300` adjudicated, `176.0/300` raw, `0` Marty time forfeits):
  - **84.0 / 100** (`+77 =14 -9`) vs. Absurd-1.0
  - **56.5 / 100** (`+29 =55 -16`) vs. Strong Malt 1.0
  - **29.5 / 100** adj. (`35.5/100` raw) vs. Patricia 5.1

---

## Prebuilt Binaries & Quick Start

Download the ready-to-run package (`Marty_v1.zip` or `Marty_v1.tar.gz`) from the **[Releases](https://github.com/tedsummers/Marty/releases/tag/v1)** page, or clone this repository directly.

| Binary | Platform | Notes |
| :--- | :--- | :--- |
| `marty_uci_x64` | Linux x86-64 | **PGO** + LTO + AVX2 *(fastest Linux build)* |
| `marty_uci` | Linux x86 (32-bit) | Portable 32-bit ELF |
| `marty_uci_x64.exe` | Windows x86-64 | AVX2 PE32+ console binary |
| `marty_uci.exe` | Windows x86 (32-bit) | Portable 32-bit PE32 console binary |
| `marty_uci_mac_arm64` | macOS Apple Silicon | Native `arm64` Mach-O |
| `marty_uci_mac_intel` | macOS Intel (x86-64) | AVX2 `x86_64` Mach-O |

### Running in a Chess GUI
1. Keep the executable in the same folder as `PRBOOK/`, `TB/`, and `SETTINGS.M80` (or configure `BookPath` and `TablebasePath` in your GUI's UCI options).
2. On Linux/macOS, ensure execute permission:
   ```bash
   chmod +x marty_uci_x64
   ```
   *(On macOS, if Gatekeeper blocks an unsigned binary, run `xattr -d com.apple.quarantine marty_uci_mac_*`.)*
3. Add the binary as a **UCI engine** in CuteChess, Fastchess, Arena, BanksiaGUI, Scid, Lucas Chess, or ChessBase/Fritz.

---

## UCI Options

| Option | Type | Default | Range / Values | Purpose |
| :--- | :--- | :---: | :---: | :--- |
| `Hash` | `spin` | `512` | `1`–`4096` | Transposition table size in MB |
| `Threads` | `spin` | `1` | `1`–`64` | Number of Lazy SMP search threads |
| `Book` | `check` | `true` | `true`/`false` | Enable/disable opening book |
| `BookMode` | `combo` | `Tournament` | `Off`, `Tournament`, `Wide`, `Broad` | Book move weight filter |
| `BookPath` | `string` | `PRBOOK` | Path | Folder containing `PRBOOK.M80` & `M80KEY.*` |
| `DeterministicBook` | `check` | `false` | `true`/`false` | Always pick highest-weighted book move |
| `Tablebases` | `check` | `true` | `true`/`false` | Enable/disable 3- & 4-piece DTM tablebases |
| `TablebasePath` | `string` | `TB` | Path | Folder containing `.TBW`/`.TBB` files |
| `UseNNUE` | `check` | `true` | `true`/`false` | Use embedded NNUE (`false` = Texel HCE) |
| `ClassicStyle` | `check` | `false` | `true`/`false` | 1998 M-Chess style mode |
| `Ponder` | `check` | `true` | `true`/`false` | Think on opponent's time |
| `NullMove` | `check` | `true` | `true`/`false` | Enable/disable null-move pruning |
| `Extensions` | `check` | `true` | `true`/`false` | Enable/disable search extensions |
| `Contempt` | `spin` | `0` | `-200`–`200` | Draw-avoidance/seeking score (half-cp) |
| `RandomLimit` | `spin` | `0` | `0`–`100` | Randomization setting |
| `Aggression` / `Mobility` / `Centrality` / `KingPlacement` / `PawnStructure` / `PassedPawns` | `spin` | `5`/`4`/`1`/`4`/`5`/`2` | `0`–`8` | Personality evaluation sliders |

---

## Building from Source

All source code is self-contained C11 with zero external library dependencies (standard C library + pthreads on POSIX / Win32 threads on Windows).

### Prerequisites
- **Linux x86-64 builds:** `gcc` (with LTO & AVX2 support) and `make` (`python3` is also required for the automated `pgo` / `pgo-native` profiling step).
- **Cross-compilation targets (`win64`, `win32`, `linux32`, `macos`):** [`zig`](https://ziglang.org/) (`zig cc`).

### Linux Builds (Recommended: PGO)
```bash
git clone https://github.com/tedsummers/Marty.git
cd Marty/source

# 1. Profile-Guided Optimization build (portable x86-64 AVX2, recommended)
make pgo

# 2. Maximum speed for your exact local CPU (-march=native + PGO)
make pgo-native

# 3. Fast standard x86-64 build (no profiling pass)
make linux64

# Copy binary to the package root (alongside PRBOOK/ and TB/)
cp marty_uci_x64 ..
```

### Cross-Compiling All Platforms (via `zig cc`)
```bash
cd Marty/source

make win64      # -> marty_uci_x64.exe (Windows 64-bit AVX2)
make win32      # -> marty_uci.exe     (Windows 32-bit)
make linux32    # -> marty_uci         (Linux 32-bit)
make macos      # -> marty_uci_mac_intel + marty_uci_mac_arm64
```

### Building Natively Without `zig` (Windows MSYS2/MinGW or macOS Clang)
- **Windows (MSYS2 / MinGW-w64 `gcc`):**
  ```bash
  cd Marty/source
  gcc -m64 -O3 -flto=auto -mpopcnt -mavx2 -std=c11 -o ../marty_uci_x64.exe \
      uci.c board.c movegen.c eval.c hce_weights.c nnue.c nnue_weights.c tt.c book.c tb.c search.c tables.c bitboard.c
  ```
- **macOS (Apple Silicon `clang`):**
  ```bash
  cd Marty/source
  clang -O3 -flto -std=c11 -pthread -o ../marty_uci_mac_arm64 \
      uci.c board.c movegen.c eval.c hce_weights.c nnue.c nnue_weights.c tt.c book.c tb.c search.c tables.c bitboard.c
  ```
- **Non-AVX2 CPUs:** Simply omit `-mavx2` (and `-mpopcnt` on very old hardware); `nnue.c` automatically falls back to portable scalar C11 code.

### Verifying Your Build
Run from the `Marty/` root directory:
```bash
./marty_uci_x64 <<'EOF'
uci
isready
position startpos
perft 5
go depth 14
quit
EOF
```
Expected `perft(5)` result: **`4865609`**.

### Optional: Building Custom `.M80` Opening Books
The source folder includes `build_book.c` and `modern_book.txt` for compiling custom weighted opening books in the `.M80` format.

---

## Documentation
- **[MANUAL.md](MANUAL.md)** — Complete user manual covering book modes, tablebase sets, personality sliders, and UCI commands.
- **[WHATS_NEW.md](WHATS_NEW.md)** — Full version history and technical changelog.
- **[LICENSE](LICENSE)** — MIT License.
