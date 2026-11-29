# Marty v2.1 — What's New & Changed vs. Original M-Chess Professional 8.0 (1998)

**Marty v2.1** *(Ted Summers — MChess 8 Gemini A.I. Mod)* is a native, modernized UCI engine derived from Marty Hirsch's 1998 DOS engine (**M-Chess Professional 8.0 / `MCP8.EXE`**). It preserves the chess character, opening book, and endgame tablebases of the original while upgrading the architecture, search, NNUE evaluation, fortress detection, and platform support.

---

### 9. Marty v2.1 — Topological Fortress Detection & Optional `FortressMode` UCI Switch
- **Fast `O(1)` Bitboard Topological Pawn-Barrier Fortress Scaler (`eval.c`):** Added an 8-step bitboard flood-fill (guarded by `popcnt64(ram) >= 3`, ~0 NPS overhead in open positions) checking whether the winning side's heavy pieces and king are topologically sealed behind an unbroken pawn + pawn-attack wall with no knights, no pawn breaks, no unblocked passed pawns, and single-color or zero winning bishops (`score /= 24`, clamped `±70` half-cp).
- **Generalized Endgame Scalers & Smooth 50-Move Damping (`eval.c`, `search.c`):** Generalized wrong-colored rook-pawn scaling to multi-pawn `a`/`h`-file formations, tightened locked opposite-colored bishops (`3/8`), replaced the abrupt `halfmove >= 40` cliff with smooth damping starting at `halfmove >= 32` down to ~8% at ply 99, lowered TT cutoff guard to `halfmove < 84`, and enabled NMP verification for `total_pieces <= 10` endgames (Elo-neutral in 400-game `8+0.08` PGO verification vs. v2.0).
- **Optional `FortressMode` UCI Option (`marty.h`, `uci.c`, `eval.c`, `search.c`):** Added `FortressMode` (`default false`) unlocking aggressive Crystal-style fortress, stalemate, zugzwang, and shuffling heuristics (low-king-mobility pruning guards, locked-pawn RFP/Futility/LMP/LMR relaxation, early `halfmove >= 12` damping, `TT < 60`, and `Q vs R+minor` locked fortress scaling) without impacting default tournament strength.
- **Fortress EPD Benchmark (`69 positions`, `500 ms/pos`, PGO):**
  - **v2.0 baseline:** `16/69` (`23.2%`) `bm` solved, `9/69` `|eval| ≤ 50 cp`, `4/69` (`5.8%`) both `bm` + draw eval (`≤ 75 cp`), mean `|eval| = 286.4 cp`.
  - **v2.1 default (`FortressMode=false`):** **`20/69` (`29.0%`)** `bm` solved, **`15/69`** `|eval| ≤ 50 cp`, **`9/69` (`13.0%`)** both `bm` + draw eval (`2.25×`), mean `|eval| = 226.7 cp`.
  - **v2.1 analysis (`FortressMode=true`):** **`25/69` (`36.2%`)** `bm` solved (**+56%**), **`16/69`** `|eval| ≤ 50 cp`, **`13/69` (`18.8%`)** both `bm` + draw eval (**`3.25×`**), mean `|eval| = 209.5 cp`.

---

### 8. Marty v2 — 10-King-Bucket H=512 NNUE, Expanded Search & Lazy Accumulators (**+346.1 ± 40.8 Elo** vs. Marty v1; **100.0% LOS**)
- **10-King-Bucket `H=512` Factorized SCReLU NNUE + King-Bucketed PSQT (`nnue.h`, `nnue.c`, `nnue_embed.S`, `marty.nnue`):**
  - Upgraded from Marty v1's `(768×4 → 256)×2 → 8` net with global PSQT to a **factorized `(768×10 → 512)×2 → 8` SCReLU NNUE** with **10 horizontally-mirrored king buckets** (fine rank-by-rank king-safety resolution across ranks 1–4) and a **factorized king-bucketed `10×768×8` PSQT skip-connection** (`MTY2` binary format).
  - Embedded cleanly via cross-platform `.incbin` (`nnue_embed.S`) with optional external net loading via the new **`EvalFile`** UCI option (`default <embedded>`).
  - Trained 100% locally on CPU (`tools/marty_datagen.c`, `tools/sf_relabel.c`, `tools/train_nnue.cpp`) on **33.98M Stockfish-labeled quiet positions** (combining Gen-1 self-play + 15.0M on-policy castling-aware middlegame-rich games relabeled at `nodes=1400`, rebalanced to 30.8M with 18.1M opening/middlegame positions), using material-initialized PSQT (`3×` LR, zero weight decay), `CP_SCALE=320`, and 10-epoch cosine AdamW (`37,600` steps, `val_MSE = 0.007287`, zero quantization clipping).
  - Calibrated `NNUE_SCALE = 350` against Marty's search pruning margins, cutting static/depth-10 evaluation MAE in half (`52.0 → 25.8 cp`), eliminating bias (`−10.6 → −0.6 cp`), raising correlation `6.2×` (`0.095 → 0.592`), and achieving `100.0%` sign accuracy on `|SF| ≥ 100 cp` real match positions.
- **Lazy NNUE Accumulator Updates (`nnue.c`, `board.c`):** Deferred accumulator updates until evaluation (`nnue_ensure_computed()`) while retaining per-thread Finny Tables for king-bucket refreshes—verified bit-exact (`max_diff = 0` across 15,312 deep search/null-move nodes), reaching **~2.5–3.0M nps** single-threaded and **~9.5M+ nps** on 4T Lazy SMP.
- **Expanded Correction History, King-Danger Guards & Search Precision (`marty.h`, `board.c`, `search.c`, `eval.c`):**
  - Added incremental `minor_hash` & `major_hash` (branchless `ZOB_PC_FLAGS`) backing 16,384-entry `minor_corr` and `major_corr` tables plus `cont_corr2` (`ply-2`), raising the correction history clamp to `±420` half-cp (`+13.3 Elo`, `94.1% LOS`).
  - Upgraded `king_in_danger()` with multi-attacker accumulation, broken pawn-shield penalties, and non-queen rook+minor attack detection, lazily cached per node and wired into Futility Pruning & LMP; added 1024-scale fractional LMR, Capture LMR + `cap_hist` in qsearch, 6-ply continuation history, and OCB+rooks (`3/4`) + wrong-colored rook-pawn (`1/16`) endgame scaling (`+18.0 Elo`, `98.7% LOS`).
- **Verified Strength:**
  - **vs. Marty v1 PGO (`400 games`, `8+0.08`, 1T, 64 MB, book-off):** **+346.12 ± 40.79 Elo** (`nElo +528.31`, **100.00% LOS**, `352.0/400 = 88.0%`, `+315 =74 -11`, `Ptnml: [0, 4, 13, 58, 125]` — zero 0–2 pair losses).
  - **vs. Maverick NNUE (`100 games`, `20+0.2`, 1T, 128 MB, exact v1 match openings):** Improved from Marty v1's `25.0/100 (+0 =50 -50, −190.8 Elo)` to **`40.5/100 (+4 =73 -23, −66.8 ± 33.1 Elo)`** — **+124.0 Elo** real-world gain, cutting losses by 54% and scoring Marty's first wins (including a win with Black and a 2–0 pair sweep).

---

## Summary of Differences

| Area | Original `MCP8.EXE` (1998 DOS) | MChess Pro 8.0 UCI |
| :--- | :--- | :--- |
| **Platform** | 32-bit DOS (`DOS/4GW`) | Native **Linux** (32/64-bit), **Windows** (32/64-bit), **macOS** (Intel & Apple Silicon) |
| **Interface** | Built-in DOS graphical UI | Standard **UCI** protocol (`Arena`, `CuteChess`, `BanksiaGUI`, `Scid`, `ChessBase`, etc.) |
| **Board Representation** | 10×12 mailbox (`board[120]`) | **64-bit Magic Bitboards** (`O(1)` slider attacks, `popcnt` eval, **1 MB lockless Pawn Hash Table**) |
| **CPU Threads** | Single-threaded (`1` core) | **Multi-threaded Lazy SMP** (`Threads` `1`–`64`) with persistent worker pool |
| **Transposition Table** | DOS memory-limited hash | Up to **4096 MB** (`Hash` `1`–`4096`, default `512` MB), **4-bucket lockless XOR** with generation aging |
| **Search & Pruning** | Classic 1998 alpha-beta + NMP | Added **Staged TT-First Execution**, **Aspiration Windows**, **LMR**, **X-ray Bitboard SEE**, **RFP**, **Futility**, **LMP**, **Razoring**, **Countermoves**, and **`improving`** pruning |
| **Endgame Tablebases** | External 3/4-piece `.TBW`/`.TBB` | Full **35-set (70-file)** 3- and 4-piece DTM `TB/` bundle included, with cached handles & lock-free POSIX `mmap()` |
| **Opening Book** | `PRBOOK.M80` (`Off`/`Tournament`/`Wide`/`Broad`) | Default modern `PRBOOK/` (`128,495` positions) + preserved 1998 `PRBOOK_1998/`, `DeterministicBook`, `build_book.c`, and **`Tournament` default** |
| **Playing Style** | `SETTINGS.M80` sliders (`5/4/1/4/5/2`) | Same sliders & MChess Pro 8 eval character with **smooth game-phase interpolation** |

---

## Key Improvements in Detail

### 1. Native Cross-Platform UCI Engine
- Runs directly on modern 64-bit and 32-bit operating systems with no DOSBox or emulation overhead.
- Supports standard UCI commands including `go ponder`, `ponderhit`, `stop`, `isready` (even during active search/ponder), `perft`, and `info depth ... currmove ... currmovenumber ...` reporting.

### 2. 64-Bit Magic Bitboards & Pawn Hash Table (Same Eval Character, ~2.3×+ Speedup)
- Replaced the 10×12 mailbox board scanning and ray loops with 64-bit bitboards and Magic Bitboard lookups (`bitboard.c`).
- Added a **1 MB lockless Pawn Hash Table** (`g_pawn_tt`, 65,536 entries indexed by `pawn_zob`) to cache pawn-structure and passed-pawn bitboards across threads.
- Preserves M-Chess Pro 8.0's exact Zobrist keys, material values, PSQT tables, pawn-structure/passed-pawn/mobility formulas, king pawn shield, and drawish endgame rules.
- Replaces the hard `total_non_pawn <= 2600` endgame cutoff with smooth `0..256` game-phase interpolation so king PSQT and pawn-shield terms transition cleanly across trades.
- Measured **+147 Elo** (`+26 =4 -10`, `70.0%` over 40 games at 50 ms/move) against the 10×12 mailbox port.

### 3. Multi-Threaded Lazy SMP (`Threads` Option)
- Added `Threads` (`1`–`64`, default `1`) backed by a persistent, cache-line-aligned (`_Alignas(64)`) worker pool.
- Uses a 16-byte lockless XOR transposition table (`tt.c`) and lock-free `mmap()` tablebase reads on Linux/macOS (`tb.c`) so threads scale cleanly (reaching **4.25M nps** at `depth 12` on 8 threads, **3.61M nps** on 4 threads, and **1.21M nps** at `depth 11` on 1 thread on Kiwipete, with `-O3 -flto -mpopcnt` builds).

### 4. Modern Search & Tournament-Tuned Defaults
- Added **staged TT-first move execution** (`is_pseudo_legal()` tries `tt_move` before generating or scoring moves, skipping `gen_pseudo_moves()`/`score_moves()` on TT beta cutoffs) and skips redundant `evaluate()` calls on PV nodes.
- Added **endgame & time-management upgrades**: connected/blockaded passed-pawn terms, rook-behind-passer, enemy king distance from passed pawns, semi-open isolated-pawn penalty, endgame null-move verification search, calibrated UCI time pacing (`52`–`60` moves-to-go baseline, `50%` soft bound, `125%` hard cap, and `ponderhit` pacing), and sudden-death low-clock scaling (`+18 =6 -6` / `70.0%` in 30 `5+0` games vs. BikJump v3.1, plus `+12 =17 -11` / `51.2%` in post-match endgame A/B testing).
- Combined Aspiration Windows, LMR, full bitboard X-ray SEE, Reverse Futility / Futility / Late Move Pruning, Razoring, killer/countermove/aged-history move ordering, and `improving`-aware pruning—raising average 300 ms/pos search depth from **`6.20`** to **`12.20`** plies on the 5-position benchmark (and reaching **2.00M nps** single-threaded in endgames).
- Added optional **`ClassicStyle`** UCI toggle (`false` default for full modern strength; `true` dials back modern pruning/eval additions to match 1990s MChess move choices, raising depth-6 agreement on historical tournament games from `53.4%` to `58.4%`).
- Startup defaults (`SETTINGS.M80` and built-in defaults) are tuned for tournament play based on self-play testing:
  - `Hash = 512` MB (max `4096` MB)
  - `BookMode = Tournament` (scored `56.2%` vs. `Wide`)
  - `Ponder = true`
  - `NullMove = true` (scored `60.4%` vs. `NullMove = false`)
  - `Extensions = true`
  - `RandomLimit = 0`
  - `Contempt = 0`
  - Original `SETTINGS.M80` style sliders (`Aggression=5`, `Mobility=4`, `Centrality=1`, `KingPlacement=4`, `PawnStructure=5`, `PassedPawns=2`), which outperformed altered profiles in 40-game confirmation matches.

### 5. Version 2.0 Strength Overhaul (**+274 Elo T=1 / +290 Elo T=4** vs. v1.5)
- **Bug Fixes & TT Fundamentals:** Replaced the 48-bit TT hash with true 64-bit Zobrist hashing, fixed the dead opposite-colored-bishop scaling check (`w_mat == 700`), fixed the inverted `improving` margin in Reverse Futility Pruning, preserved existing TT moves on fail-low overwrites, added TT-refined static eval, switched alpha-beta and qsearch to fail-soft returns, raised `MAX_PLY` to `128`, and added instant move on single legal moves.
- **Engine Speed & Plumbing:** Compacted castling rights to a 4-bit bitmask, added lazy SEE deferral, passed `in_chk` into `alphabeta()`, added TT prefetching (`__builtin_prefetch`), moved Pawn TT to thread-local storage, and rewrote `tb_probe()` using bitboard `pop_lsb` + integer handle signatures.
- **Modern Search & Time Management:** Tightened qsearch SEE (`< 0`), extended pruning horizons (RFP/Futility to depth 6, LMP to depth 5, verified Razoring to depth 2), added adaptive NMP (`eval >= beta`), Internal Iterative Reductions (IIR), ProbCut, precomputed logarithmic LMR with `cut_node` and bad-capture reductions, 1- and 2-ply Continuation History + Capture History with gravity, History Leaf & Quiet-SEE Pruning, Singular Extensions (with multi-cut & negative extensions), dynamic node-fraction/stability/score-drop time management, and Lazy SMP best-thread voting.
- **Texel-Tuned HCE & Embedded AVX2 Residual SIMD NNUE (`UseNNUE`):** Replaced the broken checkerboard pawn PSQT with a full tapered MG/EG HCE (`hce_weights.c`, 532 features Texel-tuned on 400k Stockfish-labeled quiet positions) and added an embedded `(768 -> 256)x2 -> 8` SCReLU Residual SIMD NNUE (`nnue.c`, `nnue_weights.c`, trained on 1.2M Stockfish-labeled positions with AVX2 + scalar fallback and incremental accumulator updates), preserving all 6 MChess personality sliders and `ClassicStyle=true`.
- **PGO Native Build:** Added a `make pgo` target (`-O3 -flto -mpopcnt -mavx2 -fprofile-generate/-fprofile-use`) and rebuilt all 6 platform binaries cleanly with zero warnings.

### 6. Version 2.1 Engine Overhaul (**+131 Elo vs. v2.0 / +184 Elo external jump vs. ECE 26.10**)
- **Increment Time Management (+36.7 Elo vs. v2.0):** Phase-scaled increment `mtg` (`25` opening / `20` middlegame / `22` endgame), `85%` increment utilization, `78%` soft-time ratio, 50ms move overhead, and 3-tier score-drop time extensions (`1.20x` / `1.45x` / `1.75x`) eliminating unused-clock lag in increment games while maintaining zero time forfeits.
- **Multi-Table Evaluation Correction History (+77.4 Elo):** Added incremental White/Black non-pawn Zobrist hashes and a 4-table Correction History (`pawn_corr`, `nonpawn_corr[W/B]`, `cont_corr`) applied in both `alphabeta` and `quiesce`, directly reducing static evaluation optimism and pruning errors.
- **Staged Move Generation & Modern Search Upgrades (+24.4 Elo):** Implemented `gen_pseudo_quiets()` with a true staged move picker (`TT -> Good Captures -> Killers -> Countermove -> Quiets -> Bad Captures`), `ttPv` flag propagation inside TT entries, 4-ply Continuation History (`ply-1/2/4`), check extensions up to `root_depth * 2`, double & negative singular extensions, sharper `ttPv`/capture/history-modulated LMR with deeper/shallower re-search, LMP to depth 7, RFP to depth 8, `lmr_depth`-scaled Futility pruning, and UCI `seldepth` reporting.
- **Standalone 4-King-Bucket NNUE + Linear PSQT Skip-Connection + Finny Tables (+46.0 Elo):** Replaced the HCE+residual hot path in default mode with a standalone factorized `(768×4 → 256)×2 → 8` SCReLU NNUE with horizontal king mirroring, global Linear PSQT skip-connection, and per-thread Finny Tables (`nnue.c`, trained on **3.6M** Stockfish-labeled positions, unseen-game `val_MSE = 0.01342` vs. v2.0's `0.01575`). Boosts single-threaded NPS to **~3.5–4.0M nps** (and **~7.3M nps** on 4T Lazy SMP) while fully preserving HCE for `UseNNUE=false`, `ClassicStyle=true`, and custom personality sliders.

### 7. Marty v1 — Tactical Stability, Extension Control & Search Precision (**+20.9 ± 15.5 Elo** combined over 600 games vs. v2.1; **99.6% LOS**)
- **Check-Safe Pruning & King-Danger Guards (`search.c`):** Added a fast bitboard `king_in_danger()` detector (active at `depth >= 3` when an enemy queen and attacking pieces/pawns threaten the king zone or an exposed king) that tightens Reverse Futility Pruning (`rfp_max_d = 5`, wider margin), clamps Null-Move Pruning `extra` reductions to `0`, enforces NMP verification at `depth >= 8` (and globally at `depth >= 12`), skips ProbCut under acute king danger, and reduces `cut_node` LMR penalties. Moved losing-capture SEE pruning after `make_move()` (`!gives_chk`) and added pre-computed direct-check guards (`chk_sq[]`) on quiet SEE and history leaf pruning so checking sacrifices are never blindly pruned.
- **Tactical Extension Control & Qsearch Evasion Pruning (`search.c`, `marty.h`):** Stopped unconditionally extending `depth == 0` checks into full `alphabeta()`, capped Double Singular Extensions at `6` per branch (`double_ext[]`), restricted 7th-rank pawn extensions to `total_pieces <= 14`, and added losing quiet check-evasion pruning in `quiesce()` once a non-mate evasion is found—boosting sharp-position search depth by `+0.75` plies (`+2.53` plies vs. Absurd-1.0 in gauntlet play) while doubling the tactical gauntlet diagnostic pass rate (`6/12` vs. v2.1's `3/12`).
- **Search, History & Repetition Correctness (`board.c`, `search.c`, `eval.c`):** Added a null-move repetition floor (`rep_start` in `Board`/`Undo`) so `count_repetitions()` never matches hashes across null moves; added draw-score randomization (`1 - (nodes & 2)`), 50-move TT cutoff guard (`halfmove < 90`), `quiesce()` TT stand-pat refinement, `improving` `ply - 4` fallback, Correction History gravity decay (`update_corr_entry`), Stockfish-style linear history bonus/malus (`140 * depth - 80`, clamped `±2000`, with `depth + 1` bonus when `static_eval <= alpha`), history-modulated futility pruning, smoother aspiration windows with fail-low `beta` shrinking, UCI fail-high `info` reporting (eliminating PV-mismatch warnings), and drawish endgame scaling (pure opposite-colored bishops `5/8` and pawnless `<= 700` half-cp advantages `1/4`).
- **Verified Strength & Builds:** Scored **+25.5 ± 21.3 Elo** (`99.09% LOS`, `161.0/300` at `5+0.05` non-PGO) and **+16.2 ± 22.6 Elo** (`92.06% LOS`, `157.0/300` at `8+0.08` PGO vs. PGO v2.1 baseline) on `fastchess` with zero `perft` or feature regressions. Rebranded as **Marty v1** (`marty.h`, `marty_uci*` binaries, `id author Ted Summers (MChess 8 Gemini A.I. Mod)`) and rebuilt all 6 platform binaries (PGO Linux x64 + Linux x86, Windows x64/x86, macOS Intel/ARM64) with zero warnings.

---

## What Remained Faithful to M-Chess Professional 8.0
- **Opening Book (`PRBOOK/`):** Uses the original `PRBOOK.M80` and `M80KEY.000`–`00F` files and move-weighting logic.
- **Endgame Tablebases (`TB/`):** Uses the original 3- and 4-piece `.TBW`/`.TBB` Distance-to-Mate format across all 35 endgame sets.
- **Personality & Evaluation:** All 6 personality sliders (`Aggression`, `Mobility`, `Centrality`, `KingPlacement`, `PawnStructure`, `PassedPawns`) and MChess Pro 8.0's distinctive evaluation weights remain intact.
