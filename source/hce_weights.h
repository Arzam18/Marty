#ifndef HCE_WEIGHTS_H
#define HCE_WEIGHTS_H

#include <stdint.h>

/* Feature indices for tapered MG/EG Texel-tuned HCE */
enum {
    F_MAT = 0,               /* 5: P, N, B, R, Q */
    F_PSQT = 5,              /* 6*64 = 384: P, N, B, R, Q, K (rank 0..7, file 0..7) */
    F_BISHOP_PAIR = 389,     /* 1 */
    F_MOB_N = 390,           /* 9 */
    F_MOB_B = 399,           /* 14 */
    F_MOB_R = 413,           /* 15 */
    F_MOB_Q = 428,           /* 28 */
    F_DOUBLED = 456,         /* 1 */
    F_ISOLATED = 457,        /* 1 */
    F_ISOLATED_OPEN = 458,   /* 1 */
    F_BACKWARD = 459,        /* 1 */
    F_PHALANX = 460,         /* 8 */
    F_SUPPORTED = 468,       /* 8 */
    F_PASSED = 476,          /* 8 */
    F_PASSED_BLOCKED = 484,  /* 8 */
    F_PASSED_FREE = 492,     /* 8 */
    F_PASSED_OWN_K = 500,    /* 1 */
    F_PASSED_ENEMY_K = 501,  /* 1 */
    F_PASSED_ROOK_OWN = 502, /* 1 */
    F_PASSED_ROOK_EN = 503,  /* 1 */
    F_OUTPOST_N = 504,       /* 1 */
    F_OUTPOST_B = 505,       /* 1 */
    F_ROOK_OPEN = 506,       /* 1 */
    F_ROOK_SEMI = 507,       /* 1 */
    F_ROOK_7TH = 508,        /* 1 */
    F_BAD_BISHOP = 509,      /* 1 */
    F_MINOR_BEHIND_P = 510,  /* 1 */
    F_KING_SHIELD1 = 511,    /* 1 */
    F_KING_SHIELD2 = 512,    /* 1 */
    F_KING_NO_SHIELD = 513,  /* 1 */
    F_KING_OPEN_FILE = 514,  /* 1 */
    F_KING_STORM = 515,      /* 1 */
    F_KING_ATK_N = 516,      /* 1 */
    F_KING_ATK_B = 517,      /* 1 */
    F_KING_ATK_R = 518,      /* 1 */
    F_KING_ATK_Q = 519,      /* 1 */
    F_SAFE_CHK_N = 520,      /* 1 */
    F_SAFE_CHK_B = 521,      /* 1 */
    F_SAFE_CHK_R = 522,      /* 1 */
    F_SAFE_CHK_Q = 523,      /* 1 */
    F_THREAT_PM = 524,       /* 1 */
    F_THREAT_PR = 525,       /* 1 */
    F_THREAT_PQ = 526,       /* 1 */
    F_THREAT_MR = 527,       /* 1 */
    F_THREAT_MQ = 528,       /* 1 */
    F_THREAT_RQ = 529,       /* 1 */
    F_THREAT_HANG = 530,     /* 1 */
    F_TEMPO = 531,           /* 1 */
    HCE_NUM_FEATS = 532
};

/* Packed MG/EG weights in half-centipawns (1 pawn ~ 200) */
extern const int16_t HCE_MG[HCE_NUM_FEATS];
extern const int16_t HCE_EG[HCE_NUM_FEATS];

#endif
