#ifndef MARTY_TRAINING_FORMAT_H
#define MARTY_TRAINING_FORMAT_H

#include <stdint.h>

/* Compact 32-byte training record (fits 20M positions in 640 MB RAM) */
typedef struct {
    uint64_t occ;      /* bitboard of all pieces (popcnt <= 32) */
    uint8_t  pcs[16];  /* 2 nibbles/byte in LSB order of occ: 0..5=WP..WK, 8..13=BP..BK */
    int16_t  score;    /* centipawns, WHITE POV, clamped [-15000, 15000] */
    uint8_t  wdl;      /* 0=Black win, 1=Draw, 2=White win */
    uint8_t  stm;      /* 0=White, 1=Black */
    uint8_t  wk_sq;    /* 0..63 */
    uint8_t  bk_sq;    /* 0..63 */
    uint8_t  npieces;  /* total pieces on board (2..32) */
    uint8_t  flags;    /* bit 0: Stockfish-relabeled, bit 1: from PGN match */
} TrainingPos;

#ifdef __cplusplus
static_assert(sizeof(TrainingPos) == 32, "TrainingPos must be 32 bytes");
#else
_Static_assert(sizeof(TrainingPos) == 32, "TrainingPos must be 32 bytes");
#endif

/* Piece encoding in 4-bit nibble:
 * Board enum: WP=1..WK=6, BP=8..BK=13
 * Nibble:     WP=0..WK=5, BP=8..BK=13  (so nibble = (p >= BP) ? p : (p - 1))
 * Decode:     p = (nib >= 8) ? nib : (nib + 1)
 */
static inline uint8_t board_pc_to_nib(uint8_t p) {
    return (p >= 8) ? p : (uint8_t)(p - 1);
}

static inline uint8_t nib_to_board_pc(uint8_t nib) {
    return (nib >= 8) ? nib : (uint8_t)(nib + 1);
}

#endif
