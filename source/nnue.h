#ifndef MARTY_NNUE_H
#define MARTY_NNUE_H

#include <stdint.h>
#include <stdbool.h>

#define NNUE_KBUCKETS 10
#define NNUE_IN       768
#define NNUE_H        512
#define NNUE_OBUCKETS 8
#define NNUE_QA       255
#define NNUE_QB       64
#define NNUE_PSQT_Q   1024
#define NNUE_SCALE    350 /* calibrated half-centipawns (matches search pruning margins) */
#define NNUE_STACK    140

typedef struct {
    int16_t v[2][NNUE_H];          /* [0]=WHITE, [1]=BLACK hidden acc */
    int32_t psqt[2][NNUE_OBUCKETS];/* [0]=WHITE, [1]=BLACK linear PSQT acc */
    bool computed;
    uint8_t d_pc, d_from, d_to, d_placed;
    uint8_t d_cap, d_cap_sq, d_spec, d_castle_rook;
    uint8_t d_r_from, d_r_to, d_wk, d_bk;
} NnueAcc;

struct Board;

void nnue_init_embedded(void);
bool nnue_load_file(const char *path);
void nnue_refresh(struct Board *b);
void nnue_update_move(struct Board *b, int next_ply,
                      uint8_t pc, int from, int to, uint8_t placed,
                      uint8_t cap, int cap_sq, int spec,
                      uint8_t castle_rook, int r_from, int r_to);
int  nnue_evaluate(const struct Board *b);

#endif
