#ifndef HCE_EVAL_H
#define HCE_EVAL_H

#include "marty.h"
#include "bitboard.h"
#include "hce_weights.h"

#define HCE_DARK_SQ_BB 0xAA55AA55AA55AA55ULL

static inline uint64_t hce_pawn_atk(uint64_t pawns, int side) {
    if (side == WHITE) {
        return ((pawns & ~BB_FILE_MASK[0]) << 7) | ((pawns & ~BB_FILE_MASK[7]) << 9);
    }
    return ((pawns & ~BB_FILE_MASK[7]) >> 7) | ((pawns & ~BB_FILE_MASK[0]) >> 9);
}

static inline int hce_abs(int x) { return x < 0 ? -x : x; }

#ifdef HCE_TRACE_MODE
typedef struct {
    int16_t idx[256];
    int8_t  val[256];
    int     n;
    int     phase;      /* 0..24 */
    int     scale_num;  /* out of 256 */
    int     side;       /* 0=WHITE, 1=BLACK */
} HceTrace;

static inline void trace_add(HceTrace *tr, int idx, int v) {
    if (v == 0) return;
    for (int i = 0; i < tr->n; i++) {
        if (tr->idx[i] == idx) {
            tr->val[i] = (int8_t)(tr->val[i] + v);
            return;
        }
    }
    if (tr->n < 256) {
        tr->idx[tr->n] = (int16_t)idx;
        tr->val[tr->n] = (int8_t)v;
        tr->n++;
    }
}
#define ADD_F(cat, idx, cnt) trace_add(tr, (idx), (cnt))
#define ADD_F_SIGN(cat, idx, cnt) trace_add(tr, (idx), (cnt))
#else
#define ADD_F(cat, idx, cnt) do { int _c = (cnt); cat##_mg += HCE_MG[idx] * _c; cat##_eg += HCE_EG[idx] * _c; } while (0)
#define ADD_F_SIGN(cat, idx, cnt) ADD_F(cat, idx, cnt)
#endif

#ifndef HCE_TRACE_MODE
#define HCE_PAWN_TT_SIZE 16384
#define HCE_PAWN_TT_MASK (HCE_PAWN_TT_SIZE - 1)
typedef struct {
    uint64_t key_xor;
    uint64_t passed; /* bits 0..47: (passed_w | passed_b) >> 8; bits 48..63: unused */
    int16_t  pstr_mg;
    int16_t  pstr_eg;
    int16_t  psqt_mg;
    int16_t  psqt_eg;
} HcePawnTTEntry;
static _Thread_local HcePawnTTEntry g_hce_pawn_tt[HCE_PAWN_TT_SIZE];
#endif

static inline int hce_compute(const Board *b, const EngineSettings *cfg
#ifdef HCE_TRACE_MODE
    , HceTrace *tr
#endif
) {
#ifdef HCE_TRACE_MODE
    (void)cfg;
    tr->n = 0;
    tr->side = b->side;
#else
    int mat_mg = 0, mat_eg = 0;
    int psqt_mg = 0, psqt_eg = 0;
    int mob_mg = 0, mob_eg = 0;
    int pstr_mg = 0, pstr_eg = 0;
    int pass_mg = 0, pass_eg = 0;
    int king_mg = 0, king_eg = 0;
    int atk_mg = 0, atk_eg = 0;
    int thr_mg = 0, thr_eg = 0;
#endif

    int phase = b->piece_counts[WN] + b->piece_counts[BN] + b->piece_counts[WB] + b->piece_counts[BB]
              + 2 * (b->piece_counts[WR] + b->piece_counts[BR])
              + 4 * (b->piece_counts[WQ] + b->piece_counts[BQ]);
    if (phase > 24) phase = 24;

    /* Material */
    ADD_F(mat, F_MAT + 0, b->piece_counts[WP] - b->piece_counts[BP]);
    ADD_F(mat, F_MAT + 1, b->piece_counts[WN] - b->piece_counts[BN]);
    ADD_F(mat, F_MAT + 2, b->piece_counts[WB] - b->piece_counts[BB]);
    ADD_F(mat, F_MAT + 3, b->piece_counts[WR] - b->piece_counts[BR]);
    ADD_F(mat, F_MAT + 4, b->piece_counts[WQ] - b->piece_counts[BQ]);

    if (b->piece_counts[WB] >= 2) ADD_F(mat, F_BISHOP_PAIR, 1);
    if (b->piece_counts[BB] >= 2) ADD_F(mat, F_BISHOP_PAIR, -1);

    uint64_t wp = b->bb[WP];
    uint64_t bp = b->bb[BP];
    uint64_t all_occ = b->occ[2];
    uint64_t wpa = hce_pawn_atk(wp, WHITE);
    uint64_t bpa = hce_pawn_atk(bp, BLACK);
    int wk = b->wk_sq;
    int bk = b->bk_sq;

    /* Pawn structure + pawn PSQT + passed pawn bitboards (cached in Pawn TT when not tracing) */
    uint64_t passed_w = 0, passed_b = 0;
    uint64_t bb;
    if (b->total_pawns > 0) {
#ifndef HCE_TRACE_MODE
        uint64_t pkey = b->pawn_hash;
        HcePawnTTEntry *pe = &g_hce_pawn_tt[pkey & HCE_PAWN_TT_MASK];
        uint64_t pdata = pe->passed;
        if (pkey != 0 && (pe->key_xor ^ pdata) == pkey) {
            pstr_mg += pe->pstr_mg;
            pstr_eg += pe->pstr_eg;
            psqt_mg += pe->psqt_mg;
            psqt_eg += pe->psqt_eg;
            uint64_t pall = pdata << 8;
            passed_w = pall & wp;
            passed_b = pall & bp;
        } else {
            int loc_pstr_mg = 0, loc_pstr_eg = 0;
            int loc_psqt_mg = 0, loc_psqt_eg = 0;
#endif
            bb = wp;
            while (bb) {
                int sq = pop_lsb(&bb);
                int r = sq >> 3, f = sq & 7;
#ifdef HCE_TRACE_MODE
                ADD_F(psqt, F_PSQT + sq, 1);
#else
                loc_psqt_mg += HCE_MG[F_PSQT + sq];
                loc_psqt_eg += HCE_EG[F_PSQT + sq];
#endif
                uint64_t fmask = BB_FILE_MASK[f];
                uint64_t adj = BB_ADJ_FILES[f];
                /* Doubled (another friendly pawn ahead on same file) */
                if (wp & fmask & (~((1ULL << (sq + 1)) - 1))) {
#ifdef HCE_TRACE_MODE
                    ADD_F(pstr, F_DOUBLED, 1);
#else
                    loc_pstr_mg += HCE_MG[F_DOUBLED]; loc_pstr_eg += HCE_EG[F_DOUBLED];
#endif
                }
                bool iso = ((wp & adj) == 0);
                if (iso) {
#ifdef HCE_TRACE_MODE
                    ADD_F(pstr, F_ISOLATED, 1);
#else
                    loc_pstr_mg += HCE_MG[F_ISOLATED]; loc_pstr_eg += HCE_EG[F_ISOLATED];
#endif
                    if ((bp & fmask) == 0) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_ISOLATED_OPEN, 1);
#else
                        loc_pstr_mg += HCE_MG[F_ISOLATED_OPEN]; loc_pstr_eg += HCE_EG[F_ISOLATED_OPEN];
#endif
                    }
                } else {
                    if (wp & adj & BB_RANK_MASK[r]) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_PHALANX + r, 1);
#else
                        loc_pstr_mg += HCE_MG[F_PHALANX + r]; loc_pstr_eg += HCE_EG[F_PHALANX + r];
#endif
                    }
                    if (BB_PAWN_ATK[BLACK][sq] & wp) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_SUPPORTED + r, 1);
#else
                        loc_pstr_mg += HCE_MG[F_SUPPORTED + r]; loc_pstr_eg += HCE_EG[F_SUPPORTED + r];
#endif
                    } else {
                        /* Backward: no friendly pawn on adj files on rank <= r, and stop square attacked by enemy pawn */
                        uint64_t behind_adj = adj & ((1ULL << (r * 8 + 8)) - 1);
                        if ((wp & behind_adj) == 0 && (bpa & (1ULL << (sq + 8)))) {
#ifdef HCE_TRACE_MODE
                            ADD_F(pstr, F_BACKWARD, 1);
#else
                            loc_pstr_mg += HCE_MG[F_BACKWARD]; loc_pstr_eg += HCE_EG[F_BACKWARD];
#endif
                        }
                    }
                }
                if ((bp & BB_PASSED_MASK[0][sq]) == 0 && (wp & fmask & (~((1ULL << (sq + 1)) - 1))) == 0) {
                    passed_w |= (1ULL << sq);
                }
            }
            bb = bp;
            while (bb) {
                int sq = pop_lsb(&bb);
                int r = sq >> 3, f = sq & 7;
                int rr = 7 - r;
                int msq = rr * 8 + f;
#ifdef HCE_TRACE_MODE
                ADD_F(psqt, F_PSQT + msq, -1);
#else
                loc_psqt_mg -= HCE_MG[F_PSQT + msq];
                loc_psqt_eg -= HCE_EG[F_PSQT + msq];
#endif
                uint64_t fmask = BB_FILE_MASK[f];
                uint64_t adj = BB_ADJ_FILES[f];
                if (bp & fmask & ((1ULL << sq) - 1)) {
#ifdef HCE_TRACE_MODE
                    ADD_F(pstr, F_DOUBLED, -1);
#else
                    loc_pstr_mg -= HCE_MG[F_DOUBLED]; loc_pstr_eg -= HCE_EG[F_DOUBLED];
#endif
                }
                bool iso = ((bp & adj) == 0);
                if (iso) {
#ifdef HCE_TRACE_MODE
                    ADD_F(pstr, F_ISOLATED, -1);
#else
                    loc_pstr_mg -= HCE_MG[F_ISOLATED]; loc_pstr_eg -= HCE_EG[F_ISOLATED];
#endif
                    if ((wp & fmask) == 0) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_ISOLATED_OPEN, -1);
#else
                        loc_pstr_mg -= HCE_MG[F_ISOLATED_OPEN]; loc_pstr_eg -= HCE_EG[F_ISOLATED_OPEN];
#endif
                    }
                } else {
                    if (bp & adj & BB_RANK_MASK[r]) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_PHALANX + rr, -1);
#else
                        loc_pstr_mg -= HCE_MG[F_PHALANX + rr]; loc_pstr_eg -= HCE_EG[F_PHALANX + rr];
#endif
                    }
                    if (BB_PAWN_ATK[WHITE][sq] & bp) {
#ifdef HCE_TRACE_MODE
                        ADD_F(pstr, F_SUPPORTED + rr, -1);
#else
                        loc_pstr_mg -= HCE_MG[F_SUPPORTED + rr]; loc_pstr_eg -= HCE_EG[F_SUPPORTED + rr];
#endif
                    } else {
                        uint64_t behind_adj = adj & (~((1ULL << (r * 8)) - 1));
                        if ((bp & behind_adj) == 0 && (wpa & (1ULL << (sq - 8)))) {
#ifdef HCE_TRACE_MODE
                            ADD_F(pstr, F_BACKWARD, -1);
#else
                            loc_pstr_mg -= HCE_MG[F_BACKWARD]; loc_pstr_eg -= HCE_EG[F_BACKWARD];
#endif
                        }
                    }
                }
                if ((wp & BB_PASSED_MASK[1][sq]) == 0 && (bp & fmask & ((1ULL << sq) - 1)) == 0) {
                    passed_b |= (1ULL << sq);
                }
            }
#ifndef HCE_TRACE_MODE
            pstr_mg += loc_pstr_mg; pstr_eg += loc_pstr_eg;
            psqt_mg += loc_psqt_mg; psqt_eg += loc_psqt_eg;
            if (pkey != 0) {
                uint64_t new_p = ((passed_w | passed_b) >> 8) & 0xFFFFFFFFFFFFULL;
                pe->pstr_mg = (int16_t)loc_pstr_mg;
                pe->pstr_eg = (int16_t)loc_pstr_eg;
                pe->psqt_mg = (int16_t)loc_psqt_mg;
                pe->psqt_eg = (int16_t)loc_psqt_eg;
                pe->passed = new_p;
                pe->key_xor = pkey ^ new_p;
            }
        }
#endif
    }

    /* Mobility exclusion masks: exclude own pawns/king and squares attacked by enemy pawns */
    uint64_t w_mob_ok = ~(wp | (1ULL << wk) | bpa);
    uint64_t b_mob_ok = ~(bp | (1ULL << bk) | wpa);

    uint64_t w_ring = BB_KING_ATK[wk] | (1ULL << wk);
    uint64_t b_ring = BB_KING_ATK[bk] | (1ULL << bk);
    uint64_t w_kn_atk = 0, w_bi_atk = 0, w_rk_atk = 0, w_qn_atk = 0;
    uint64_t b_kn_atk = 0, b_bi_atk = 0, b_rk_atk = 0, b_qn_atk = 0;

    /* White Knights */
    bb = b->bb[WN];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        ADD_F(psqt, F_PSQT + 64 + sq, 1);
        uint64_t atk = BB_KNIGHT_ATK[sq];
        w_kn_atk |= atk;
        int m = popcnt64(atk & w_mob_ok);
        ADD_F(mob, F_MOB_N + m, 1);
        if (r >= 3 && r <= 5 && f >= 1 && f <= 6 && (BB_PAWN_ATK[BLACK][sq] & wp) &&
            (bp & BB_PASSED_MASK[0][sq] & BB_ADJ_FILES[f]) == 0) {
            ADD_F(psqt, F_OUTPOST_N, 1);
        }
        if (r < 4 && (wp & (1ULL << (sq + 8)))) ADD_F(psqt, F_MINOR_BEHIND_P, 1);
        int kh = popcnt64(atk & b_ring);
        if (kh) ADD_F(atk, F_KING_ATK_N, kh);
    }

    /* Black Knights */
    bb = b->bb[BN];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        int msq = (7 - r) * 8 + f;
        ADD_F(psqt, F_PSQT + 64 + msq, -1);
        uint64_t atk = BB_KNIGHT_ATK[sq];
        b_kn_atk |= atk;
        int m = popcnt64(atk & b_mob_ok);
        ADD_F(mob, F_MOB_N + m, -1);
        if (r >= 2 && r <= 4 && f >= 1 && f <= 6 && (BB_PAWN_ATK[WHITE][sq] & bp) &&
            (wp & BB_PASSED_MASK[1][sq] & BB_ADJ_FILES[f]) == 0) {
            ADD_F(psqt, F_OUTPOST_N, -1);
        }
        if (r > 3 && (bp & (1ULL << (sq - 8)))) ADD_F(psqt, F_MINOR_BEHIND_P, -1);
        int kh = popcnt64(atk & w_ring);
        if (kh) ADD_F(atk, F_KING_ATK_N, -kh);
    }

    /* White Bishops */
    uint64_t w_bi_occ = all_occ ^ b->bb[WQ];
    bb = b->bb[WB];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        ADD_F(psqt, F_PSQT + 128 + sq, 1);
        uint64_t atk = bb_bishop_attacks(sq, w_bi_occ);
        w_bi_atk |= atk;
        int m = popcnt64(atk & w_mob_ok);
        if (m > 13) m = 13;
        ADD_F(mob, F_MOB_B + m, 1);
        if (r >= 3 && r <= 5 && f >= 1 && f <= 6 && (BB_PAWN_ATK[BLACK][sq] & wp) &&
            (bp & BB_PASSED_MASK[0][sq] & BB_ADJ_FILES[f]) == 0) {
            ADD_F(psqt, F_OUTPOST_B, 1);
        }
        if (r < 4 && (wp & (1ULL << (sq + 8)))) ADD_F(psqt, F_MINOR_BEHIND_P, 1);
        uint64_t same_col = ((1ULL << sq) & HCE_DARK_SQ_BB) ? HCE_DARK_SQ_BB : ~HCE_DARK_SQ_BB;
        ADD_F(pstr, F_BAD_BISHOP, popcnt64(wp & same_col));
        int kh = popcnt64(atk & b_ring);
        if (kh) ADD_F(atk, F_KING_ATK_B, kh);
    }

    /* Black Bishops */
    uint64_t b_bi_occ = all_occ ^ b->bb[BQ];
    bb = b->bb[BB];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        int msq = (7 - r) * 8 + f;
        ADD_F(psqt, F_PSQT + 128 + msq, -1);
        uint64_t atk = bb_bishop_attacks(sq, b_bi_occ);
        b_bi_atk |= atk;
        int m = popcnt64(atk & b_mob_ok);
        if (m > 13) m = 13;
        ADD_F(mob, F_MOB_B + m, -1);
        if (r >= 2 && r <= 4 && f >= 1 && f <= 6 && (BB_PAWN_ATK[WHITE][sq] & bp) &&
            (wp & BB_PASSED_MASK[1][sq] & BB_ADJ_FILES[f]) == 0) {
            ADD_F(psqt, F_OUTPOST_B, -1);
        }
        if (r > 3 && (bp & (1ULL << (sq - 8)))) ADD_F(psqt, F_MINOR_BEHIND_P, -1);
        uint64_t same_col = ((1ULL << sq) & HCE_DARK_SQ_BB) ? HCE_DARK_SQ_BB : ~HCE_DARK_SQ_BB;
        ADD_F(pstr, F_BAD_BISHOP, -popcnt64(bp & same_col));
        int kh = popcnt64(atk & w_ring);
        if (kh) ADD_F(atk, F_KING_ATK_B, -kh);
    }

    /* White Rooks */
    uint64_t w_rk_occ = all_occ ^ (b->bb[WR] | b->bb[WQ]);
    bb = b->bb[WR];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        ADD_F(psqt, F_PSQT + 192 + sq, 1);
        uint64_t atk = bb_rook_attacks(sq, w_rk_occ);
        w_rk_atk |= atk;
        int m = popcnt64(atk & w_mob_ok);
        if (m > 14) m = 14;
        ADD_F(mob, F_MOB_R + m, 1);
        if ((wp & BB_FILE_MASK[f]) == 0) {
            if ((bp & BB_FILE_MASK[f]) == 0) ADD_F(psqt, F_ROOK_OPEN, 1);
            else ADD_F(psqt, F_ROOK_SEMI, 1);
        }
        if (r == 6 && ((bk >> 3) == 7 || (bp & BB_RANK_MASK[6]))) ADD_F(psqt, F_ROOK_7TH, 1);
        int kh = popcnt64(atk & b_ring);
        if (kh) ADD_F(atk, F_KING_ATK_R, kh);
    }

    /* Black Rooks */
    uint64_t b_rk_occ = all_occ ^ (b->bb[BR] | b->bb[BQ]);
    bb = b->bb[BR];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        int msq = (7 - r) * 8 + f;
        ADD_F(psqt, F_PSQT + 192 + msq, -1);
        uint64_t atk = bb_rook_attacks(sq, b_rk_occ);
        b_rk_atk |= atk;
        int m = popcnt64(atk & b_mob_ok);
        if (m > 14) m = 14;
        ADD_F(mob, F_MOB_R + m, -1);
        if ((bp & BB_FILE_MASK[f]) == 0) {
            if ((wp & BB_FILE_MASK[f]) == 0) ADD_F(psqt, F_ROOK_OPEN, -1);
            else ADD_F(psqt, F_ROOK_SEMI, -1);
        }
        if (r == 1 && ((wk >> 3) == 0 || (wp & BB_RANK_MASK[1]))) ADD_F(psqt, F_ROOK_7TH, -1);
        int kh = popcnt64(atk & w_ring);
        if (kh) ADD_F(atk, F_KING_ATK_R, -kh);
    }

    /* White Queens */
    bb = b->bb[WQ];
    while (bb) {
        int sq = pop_lsb(&bb);
        ADD_F(psqt, F_PSQT + 256 + sq, 1);
        uint64_t atk = bb_queen_attacks(sq, all_occ);
        w_qn_atk |= atk;
        int m = popcnt64(atk & w_mob_ok);
        if (m > 27) m = 27;
        ADD_F(mob, F_MOB_Q + m, 1);
        int kh = popcnt64(atk & b_ring);
        if (kh) ADD_F(atk, F_KING_ATK_Q, kh);
    }

    /* Black Queens */
    bb = b->bb[BQ];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        int msq = (7 - r) * 8 + f;
        ADD_F(psqt, F_PSQT + 256 + msq, -1);
        uint64_t atk = bb_queen_attacks(sq, all_occ);
        b_qn_atk |= atk;
        int m = popcnt64(atk & b_mob_ok);
        if (m > 27) m = 27;
        ADD_F(mob, F_MOB_Q + m, -1);
        int kh = popcnt64(atk & w_ring);
        if (kh) ADD_F(atk, F_KING_ATK_Q, -kh);
    }

    uint64_t w_all_atk = wpa | w_kn_atk | w_bi_atk | w_rk_atk | w_qn_atk | BB_KING_ATK[wk];
    uint64_t b_all_atk = bpa | b_kn_atk | b_bi_atk | b_rk_atk | b_qn_atk | BB_KING_ATK[bk];

    /* Passed Pawns */
    bb = passed_w;
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        ADD_F(pass, F_PASSED + r, 1);
        int stop = sq + 8;
        if (b->squares[stop] != EMPTY) {
            ADD_F(pass, F_PASSED_BLOCKED + r, 1);
        } else if ((b_all_atk & (1ULL << stop)) == 0) {
            ADD_F(pass, F_PASSED_FREE + r, 1);
        }
        ADD_F(pass, F_PASSED_OWN_K, 7 - BB_CHEBY_DIST[stop][wk]);
        ADD_F(pass, F_PASSED_ENEMY_K, BB_CHEBY_DIST[stop][bk]);
        uint64_t behind = BB_FILE_MASK[f] & ((1ULL << sq) - 1);
        if (behind & b->bb[WR]) ADD_F(pass, F_PASSED_ROOK_OWN, 1);
        if (behind & b->bb[BR]) ADD_F(pass, F_PASSED_ROOK_EN, 1);
    }
    bb = passed_b;
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        int rr = 7 - r;
        ADD_F(pass, F_PASSED + rr, -1);
        int stop = sq - 8;
        if (b->squares[stop] != EMPTY) {
            ADD_F(pass, F_PASSED_BLOCKED + rr, -1);
        } else if ((w_all_atk & (1ULL << stop)) == 0) {
            ADD_F(pass, F_PASSED_FREE + rr, -1);
        }
        ADD_F(pass, F_PASSED_OWN_K, -(7 - BB_CHEBY_DIST[stop][bk]));
        ADD_F(pass, F_PASSED_ENEMY_K, -BB_CHEBY_DIST[stop][wk]);
        uint64_t behind = BB_FILE_MASK[f] & (~((1ULL << (sq + 1)) - 1));
        if (behind & b->bb[BR]) ADD_F(pass, F_PASSED_ROOK_OWN, -1);
        if (behind & b->bb[WR]) ADD_F(pass, F_PASSED_ROOK_EN, -1);
    }

    /* Kings: PSQT + Pawn Shield + Open Files + Storm */
    ADD_F(king, F_PSQT + 320 + wk, 1);
    ADD_F(king, F_PSQT + 320 + ((7 - (bk >> 3)) * 8 + (bk & 7)), -1);
    {
        int wr = wk >> 3, wf = wk & 7;
        int cf = wf < 1 ? 1 : (wf > 6 ? 6 : wf);
        if (wr <= 1) {
            for (int ff = cf - 1; ff <= cf + 1; ff++) {
                uint64_t fm = BB_FILE_MASK[ff];
                if (wp & fm & BB_RANK_MASK[wr + 1]) ADD_F(king, F_KING_SHIELD1, 1);
                else if (wp & fm & BB_RANK_MASK[wr + 2]) ADD_F(king, F_KING_SHIELD2, 1);
                else ADD_F(king, F_KING_NO_SHIELD, 1);
                if ((bp & fm) == 0) ADD_F(king, F_KING_OPEN_FILE, 1);
                if (bp & fm & (BB_RANK_MASK[2] | BB_RANK_MASK[3])) ADD_F(king, F_KING_STORM, 1);
            }
        }
        int br = bk >> 3, bf = bk & 7;
        int bcf = bf < 1 ? 1 : (bf > 6 ? 6 : bf);
        if (br >= 6) {
            for (int ff = bcf - 1; ff <= bcf + 1; ff++) {
                uint64_t fm = BB_FILE_MASK[ff];
                if (bp & fm & BB_RANK_MASK[br - 1]) ADD_F(king, F_KING_SHIELD1, -1);
                else if (bp & fm & BB_RANK_MASK[br - 2]) ADD_F(king, F_KING_SHIELD2, -1);
                else ADD_F(king, F_KING_NO_SHIELD, -1);
                if ((wp & fm) == 0) ADD_F(king, F_KING_OPEN_FILE, -1);
                if (wp & fm & (BB_RANK_MASK[4] | BB_RANK_MASK[5])) ADD_F(king, F_KING_STORM, -1);
            }
        }
    }

    /* Safe Check Threats */
    {
        uint64_t w_safe = ~b->occ[WHITE] & ~b_all_atk;
        uint64_t b_safe = ~b->occ[BLACK] & ~w_all_atk;
        uint64_t bk_n = BB_KNIGHT_ATK[bk];
        uint64_t bk_b = bb_bishop_attacks(bk, all_occ);
        uint64_t bk_r = bb_rook_attacks(bk, all_occ);
        uint64_t wk_n = BB_KNIGHT_ATK[wk];
        uint64_t wk_b = bb_bishop_attacks(wk, all_occ);
        uint64_t wk_r = bb_rook_attacks(wk, all_occ);

        int sc_n = popcnt64(w_kn_atk & bk_n & w_safe) - popcnt64(b_kn_atk & wk_n & b_safe);
        int sc_b = popcnt64(w_bi_atk & bk_b & w_safe) - popcnt64(b_bi_atk & wk_b & b_safe);
        int sc_r = popcnt64(w_rk_atk & bk_r & w_safe) - popcnt64(b_rk_atk & wk_r & b_safe);
        int sc_q = popcnt64(w_qn_atk & (bk_b | bk_r) & w_safe) - popcnt64(b_qn_atk & (wk_b | wk_r) & b_safe);
        ADD_F(atk, F_SAFE_CHK_N, sc_n);
        ADD_F(atk, F_SAFE_CHK_B, sc_b);
        ADD_F(atk, F_SAFE_CHK_R, sc_r);
        ADD_F(atk, F_SAFE_CHK_Q, sc_q);
    }

    /* Threats */
    {
        uint64_t w_min = w_kn_atk | w_bi_atk;
        uint64_t b_min = b_kn_atk | b_bi_atk;
        ADD_F(thr, F_THREAT_PM, popcnt64(wpa & (b->bb[BN] | b->bb[BB])) - popcnt64(bpa & (b->bb[WN] | b->bb[WB])));
        ADD_F(thr, F_THREAT_PR, popcnt64(wpa & b->bb[BR]) - popcnt64(bpa & b->bb[WR]));
        ADD_F(thr, F_THREAT_PQ, popcnt64(wpa & b->bb[BQ]) - popcnt64(bpa & b->bb[WQ]));
        ADD_F(thr, F_THREAT_MR, popcnt64(w_min & b->bb[BR]) - popcnt64(b_min & b->bb[WR]));
        ADD_F(thr, F_THREAT_MQ, popcnt64(w_min & b->bb[BQ]) - popcnt64(b_min & b->bb[WQ]));
        ADD_F(thr, F_THREAT_RQ, popcnt64(w_rk_atk & b->bb[BQ]) - popcnt64(b_rk_atk & b->bb[WQ]));
        int hang = popcnt64(w_all_atk & (b->bb[BN] | b->bb[BB] | b->bb[BR] | b->bb[BQ]) & ~b_all_atk)
                 - popcnt64(b_all_atk & (b->bb[WN] | b->bb[WB] | b->bb[WR] | b->bb[WQ]) & ~w_all_atk);
        ADD_F(thr, F_THREAT_HANG, hang);
    }

    /* Tempo */
    ADD_F(thr, F_TEMPO, (b->side == WHITE) ? 1 : -1);

    /* Endgame scaling factor (out of 256) */
    int scale_num = 256;
    if (b->piece_counts[WB] == 1 && b->piece_counts[BB] == 1 && b->w_mat == 700 && b->b_mat == 700) {
        bool wd = (b->bb[WB] & HCE_DARK_SQ_BB) != 0;
        bool bd = (b->bb[BB] & HCE_DARK_SQ_BB) != 0;
        if (wd != bd) scale_num = 140;
    } else if (b->total_pawns == 0) {
        if (b->w_mat <= 700 && b->b_mat <= 700) {
            scale_num = 0;
        } else if (b->w_mat == 1300 && b->piece_counts[WN] == 2 && b->b_mat == 0) {
            scale_num = 0; /* KNN vs K */
        } else if (b->b_mat == 1300 && b->piece_counts[BN] == 2 && b->w_mat == 0) {
            scale_num = 0; /* K vs KNN */
        }
    } else if (b->total_pawns == 1) {
        /* Wrong-colored rook pawn KBP vs K */
        if (b->piece_counts[WB] == 1 && b->w_mat == 700 && b->b_mat == 0 && b->piece_counts[WP] == 1) {
            int psq = ctz64(wp);
            int pf = psq & 7;
            if (pf == 0 || pf == 7) {
                int promo_sq = (pf == 0) ? 56 : 63;
                bool b_dark = (b->bb[WB] & HCE_DARK_SQ_BB) != 0;
                bool p_dark = ((1ULL << promo_sq) & HCE_DARK_SQ_BB) != 0;
                if (b_dark != p_dark && BB_CHEBY_DIST[bk][promo_sq] <= 1) scale_num = 16;
            }
        } else if (b->piece_counts[BB] == 1 && b->b_mat == 700 && b->w_mat == 0 && b->piece_counts[BP] == 1) {
            int psq = ctz64(bp);
            int pf = psq & 7;
            if (pf == 0 || pf == 7) {
                int promo_sq = (pf == 0) ? 0 : 7;
                bool b_dark = (b->bb[BB] & HCE_DARK_SQ_BB) != 0;
                bool p_dark = ((1ULL << promo_sq) & HCE_DARK_SQ_BB) != 0;
                if (b_dark != p_dark && BB_CHEBY_DIST[wk][promo_sq] <= 1) scale_num = 16;
            }
        }
    }

#ifdef HCE_TRACE_MODE
    tr->phase = phase;
    tr->scale_num = scale_num;
    return 0;
#else
    /* Apply personality sliders smoothly when customized (zero cost at defaults: 5/4/1/4/5/2) */
    if (cfg->centrality != 1)      { int s = 20 + (cfg->centrality - 1) * 3;     psqt_mg = (psqt_mg * s) / 20; psqt_eg = (psqt_eg * s) / 20; }
    if (cfg->mobility != 4)        { int s = 20 + (cfg->mobility - 4) * 3;       mob_mg  = (mob_mg  * s) / 20; mob_eg  = (mob_eg  * s) / 20; }
    if (cfg->pawn_structure != 5)  { int s = 20 + (cfg->pawn_structure - 5) * 3; pstr_mg = (pstr_mg * s) / 20; pstr_eg = (pstr_eg * s) / 20; }
    if (cfg->passed_pawns != 2)    { int s = 20 + (cfg->passed_pawns - 2) * 3;   pass_mg = (pass_mg * s) / 20; pass_eg = (pass_eg * s) / 20; }
    if (cfg->king_placement != 4)  { int s = 20 + (cfg->king_placement - 4) * 3; king_mg = (king_mg * s) / 20; king_eg = (king_eg * s) / 20; }
    if (cfg->aggression != 5)      { int s = 20 + (cfg->aggression - 5) * 3;     atk_mg  = (atk_mg  * s) / 20; atk_eg  = (atk_eg  * s) / 20; }

    int total_mg = mat_mg + psqt_mg + mob_mg + pstr_mg + pass_mg + king_mg + atk_mg + thr_mg;
    int total_eg = mat_eg + psqt_eg + mob_eg + pstr_eg + pass_eg + king_eg + atk_eg + thr_eg;
    int score = (total_mg * phase + total_eg * (24 - phase)) / 24;
    if (scale_num != 256) score = (score * scale_num) / 256;

    /* Mop-up bonus for pawnless winning endgames */
    if (b->total_pawns == 0 && scale_num > 0) {
        if (score > 400 && b->b_mat == 0) {
            int br = bk >> 3, bf = bk & 7;
            int center_dist = hce_abs(br * 2 - 7) + hce_abs(bf * 2 - 7);
            score += center_dist * 12 + (14 - BB_MANHATTAN_DIST[wk][bk]) * 10;
        } else if (score < -400 && b->w_mat == 0) {
            int wr = wk >> 3, wf = wk & 7;
            int center_dist = hce_abs(wr * 2 - 7) + hce_abs(wf * 2 - 7);
            score -= center_dist * 12 + (14 - BB_MANHATTAN_DIST[wk][bk]) * 10;
        }
    }

    return (b->side == WHITE) ? score : -score;
#endif
}

#undef ADD_F
#undef ADD_F_SIGN

#endif
