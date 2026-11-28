#ifndef MARTY_NNUE_H
#define MARTY_NNUE_H

#include <stdint.h>
#include <stdbool.h>

#define NNUE_KBUCKETS 4
#define NNUE_IN       768
#define NNUE_H        256
#define NNUE_OBUCKETS 8
#define NNUE_QA       255
#define NNUE_QB       64
#define NNUE_PSQT_Q   1024
#define NNUE_SCALE    800 /* half-centipawns (400 cp) */
#define NNUE_STACK    140

typedef struct {
    int16_t v[2][NNUE_H];          /* [0]=WHITE, [1]=BLACK hidden acc */
    int32_t psqt[2][NNUE_OBUCKETS];/* [0]=WHITE, [1]=BLACK linear PSQT acc */
} NnueAcc;

extern const int16_t NNUE_L0_W[NNUE_KBUCKETS][NNUE_IN][NNUE_H];
extern const int16_t NNUE_L0_B[NNUE_H];
extern const int16_t NNUE_L1_W[NNUE_OBUCKETS][2][NNUE_H];
extern const int32_t NNUE_L1_B[NNUE_OBUCKETS];
extern const int16_t NNUE_PSQT[NNUE_IN][NNUE_OBUCKETS];

struct Board;

void nnue_refresh(struct Board *b);
void nnue_update_move(const struct Board *b, NnueAcc *dst, const NnueAcc *src,
                      uint8_t pc, int from, int to, uint8_t placed,
                      uint8_t cap, int cap_sq, int spec,
                      uint8_t castle_rook, int r_from, int r_to);
int  nnue_evaluate(const struct Board *b);

#endif
