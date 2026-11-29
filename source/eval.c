#include "marty.h"
#include "bitboard.h"
#include "tables.h"
#include "hce_eval.h"
#include <stdlib.h>

#define PAWN_TT_SIZE 16384
#define PAWN_TT_MASK (PAWN_TT_SIZE - 1)
#define DARK_SQ_BB 0xAA55AA55AA55AA55ULL
#define CRAMP_W_BB 0x00003C0000000000ULL
#define CRAMP_B_BB 0x00000000003C0000ULL

typedef struct {
    uint64_t key_xor;
    uint64_t data; /* bits 0..15: int16_t pstr_score; bits 16..63: (passed_w | passed_b) >> 8 */
} PawnTTEntry;

static _Thread_local PawnTTEntry g_pawn_tt[PAWN_TT_SIZE];

static inline int abs_i(int x) { return x < 0 ? -x : x; }
static inline uint64_t all_pawn_atk(uint64_t pawns, int side) {
    if (side == WHITE) {
        return ((pawns & ~BB_FILE_MASK[0]) << 7) | ((pawns & ~BB_FILE_MASK[7]) << 9);
    }
    return ((pawns & ~BB_FILE_MASK[7]) >> 7) | ((pawns & ~BB_FILE_MASK[0]) >> 9);
}

static const int knight_psqt[8][8] = {
    {-50,-40,-30,-30,-30,-30,-40,-50},
    {-40,-20,  0,  5,  5,  0,-20,-40},
    {-30,  5, 10, 15, 15, 10,  5,-30},
    {-30,  0, 15, 20, 20, 15,  0,-30},
    {-30,  5, 15, 20, 20, 15,  5,-30},
    {-30,  0, 10, 15, 15, 10,  0,-30},
    {-40,-20,  0,  0,  0,  0,-20,-40},
    {-50,-40,-30,-30,-30,-30,-40,-50}
};

static const int bishop_psqt[8][8] = {
    {-20,-10,-10,-10,-10,-10,-10,-20},
    {-10,  5,  0,  0,  0,  0,  5,-10},
    {-10, 10, 10, 10, 10, 10, 10,-10},
    {-10,  0, 10, 10, 10, 10,  0,-10},
    {-10,  5,  5, 10, 10,  5,  5,-10},
    {-10,  0,  5, 10, 10,  5,  0,-10},
    {-10,  0,  0,  0,  0,  0,  0,-10},
    {-20,-10,-10,-10,-10,-10,-10,-20}
};

static const int king_mg_psqt[8][8] = {
    { 20, 30, 10,  0,  0, 10, 30, 20},
    { 20, 20,  0,  0,  0,  0, 20, 20},
    {-10,-20,-20,-20,-20,-20,-20,-10},
    {-20,-30,-30,-40,-40,-30,-30,-20},
    {-30,-40,-40,-50,-50,-40,-40,-30},
    {-30,-40,-40,-50,-50,-40,-40,-30},
    {-30,-40,-40,-50,-50,-40,-40,-30},
    {-30,-40,-40,-50,-50,-40,-40,-30}
};

static const int king_eg_psqt[8][8] = {
    {-50,-30,-30,-30,-30,-30,-30,-50},
    {-30,-30,  0,  0,  0,  0,-30,-30},
    {-30,-10, 20, 30, 30, 20,-10,-30},
    {-30,-10, 30, 40, 40, 30,-10,-30},
    {-30,-10, 30, 40, 40, 30,-10,-30},
    {-30,-10, 20, 30, 30, 20,-10,-30},
    {-30,-20,-10,  0,  0,-10,-20,-30},
    {-50,-40,-30,-20,-20,-30,-40,-50}
};

static const int passed_bonus[8] = { 0, 15, 25, 45, 75, 120, 180, 0 };

static inline uint8_t occupied_files_mask(uint64_t bb) {
    bb |= bb >> 32;
    bb |= bb >> 16;
    bb |= bb >> 8;
    return (uint8_t)(bb & 0xFFU);
}

static int scale_nnue_endgame(const Board *b, int score, bool fortress_mode) {
    if (score == 0) return 0;

    int win_side = (score > 0) ? b->side : (b->side ^ 1);
    int def_side = win_side ^ 1;
    int win_mat  = (win_side == WHITE) ? b->w_mat : b->b_mat;
    int def_mat  = (win_side == WHITE) ? b->b_mat : b->w_mat;
    int win_p_cnt = (win_side == WHITE) ? b->piece_counts[WP] : b->piece_counts[BP];

    /* 1. Opposite-Colored Bishops (pure or with rooks) */
    if (b->piece_counts[WB] == 1 && b->piece_counts[BB] == 1 &&
        b->piece_counts[WQ] == 0 && b->piece_counts[BQ] == 0 &&
        b->piece_counts[WN] == 0 && b->piece_counts[BN] == 0) {
        bool w_dark = (b->bb[WB] & DARK_SQ_BB) != 0;
        bool b_dark = (b->bb[BB] & DARK_SQ_BB) != 0;
        if (w_dark != b_dark) {
            if (b->piece_counts[WR] == 0 && b->piece_counts[BR] == 0) {
                uint64_t ram = b->bb[WP] & (b->bb[BP] >> 8);
                score = (popcnt64(ram) >= 3) ? ((score * 3) / 8) : ((score * 5) / 8);
            } else if (b->piece_counts[WR] == 1 && b->piece_counts[BR] == 1) {
                score = (score * 3) / 4;
            }
        }
    }

    /* 2. Generalized wrong-colored rook pawn(s): all winning pawns on a-file or h-file */
    if (win_p_cnt >= 1 && def_mat == 0 && win_mat == 700 &&
        ((win_side == WHITE && b->piece_counts[WB] == 1) ||
         (win_side == BLACK && b->piece_counts[BB] == 1))) {
        uint64_t wp_bb = (win_side == WHITE) ? b->bb[WP] : b->bb[BP];
        uint64_t wb_bb = (win_side == WHITE) ? b->bb[WB] : b->bb[BB];
        int def_k = (def_side == WHITE) ? b->wk_sq : b->bk_sq;
        int promo_sq = -1;
        if ((wp_bb & ~BB_FILE_MASK[0]) == 0) promo_sq = (win_side == WHITE) ? 56 : 0;
        else if ((wp_bb & ~BB_FILE_MASK[7]) == 0) promo_sq = (win_side == WHITE) ? 63 : 7;
        if (promo_sq >= 0) {
            bool b_dark = (wb_bb & DARK_SQ_BB) != 0;
            bool p_dark = ((1ULL << promo_sq) & DARK_SQ_BB) != 0;
            if (b_dark != p_dark && BB_CHEBY_DIST[def_k][promo_sq] <= 1) {
                score /= 16;
            }
        }
    }

    /* 3. Pawnless small-advantage endings */
    if (win_p_cnt == 0) {
        if (win_mat - def_mat <= 700) {
            score /= 4;
        }
    }

    /* 4. Topological Pawn-Barrier & Locked-Wall Fortress Scaler
     * Fast exit (<2 ns) unless at least 3 rammed pawn pairs exist.
     * Checks whether the winning side's heavy pieces & king are topologically
     * disconnected from the defending king's region by an unbroken pawn+pawn-attack wall.
     */
    uint64_t wp = b->bb[WP];
    uint64_t bp = b->bb[BP];
    uint64_t ram = wp & (bp >> 8);
    int ram_cnt = popcnt64(ram);
    if (ram_cnt >= 3) {
        int win_n = (win_side == WHITE) ? b->piece_counts[WN] : b->piece_counts[BN];
        if (win_n == 0) {
            uint64_t occ_p = wp | bp;
            uint64_t occ_all = b->occ[2];
            uint64_t wpa = all_pawn_atk(wp, WHITE);
            uint64_t bpa = all_pawn_atk(bp, BLACK);
            uint64_t w_step = (wp << 8) & ~occ_all;
            uint64_t b_step = (bp >> 8) & ~occ_all;

            bool win_has_break = (win_side == WHITE)
                ? (((wpa & bp) != 0) || ((all_pawn_atk(w_step, WHITE) & bp) != 0))
                : (((bpa & wp) != 0) || ((all_pawn_atk(b_step, BLACK) & wp) != 0));

            /* Check if winning side has any unblocked passed pawn that can advance */
            bool win_has_passer = false;
            uint64_t win_p_bb = (win_side == WHITE) ? wp : bp;
            uint64_t def_p_bb = (win_side == WHITE) ? bp : wp;
            uint64_t tmp_p = win_p_bb;
            while (tmp_p) {
                int sq = pop_lsb(&tmp_p);
                if ((def_p_bb & BB_PASSED_MASK[win_side][sq]) == 0) {
                    int ahead = (win_side == WHITE) ? (sq + 8) : (sq - 8);
                    if (ahead >= 0 && ahead < 64 && b->squares[ahead] == EMPTY) {
                        win_has_passer = true;
                        break;
                    }
                }
            }

            if (!win_has_break && !win_has_passer) {
                uint64_t def_pa = (def_side == WHITE) ? wpa : bpa;
                /* Barrier = all pawns + squares controlled by defending pawns */
                uint64_t passable = ~(occ_p | def_pa);
                uint64_t win_heavy = (win_side == WHITE)
                    ? (b->bb[WQ] | b->bb[WR])
                    : (b->bb[BQ] | b->bb[BR]);
                int win_k = (win_side == WHITE) ? b->wk_sq : b->bk_sq;
                int def_k = (def_side == WHITE) ? b->wk_sq : b->bk_sq;

                uint64_t reach = win_heavy | (1ULL << win_k);
                for (int it = 0; it < 8; it++) {
                    uint64_t e = reach | ((reach & ~BB_FILE_MASK[7]) << 1) | ((reach & ~BB_FILE_MASK[0]) >> 1);
                    uint64_t next = reach | ((e | (e << 8) | (e >> 8)) & passable);
                    if (next == reach) break;
                    reach = next;
                }

                uint64_t def_zone = BB_KING_ATK[def_k] | (1ULL << def_k);
                uint64_t win_b_bb = (win_side == WHITE) ? b->bb[WB] : b->bb[BB];
                bool b_dark  = (win_b_bb & DARK_SQ_BB) != 0;
                bool b_light = (win_b_bb & ~DARK_SQ_BB) != 0;
                bool single_color_b = !(b_dark && b_light);

                if ((reach & def_zone) == 0 && single_color_b) {
                    /* Winning king & heavy pieces are topologically sealed behind the pawn wall! */
                    if (!b_dark && !b_light) {
                        score /= 24;
                        if (score > 70) score = 70;
                        if (score < -70) score = -70;
                    } else {
                        uint64_t b_col_mask = b_dark ? DARK_SQ_BB : ~DARK_SQ_BB;
                        uint64_t safe_k_sq = def_zone & ~b_col_mask & ~b->occ[def_side];
                        if (safe_k_sq != 0) {
                            score /= 24;
                            if (score > 70) score = 70;
                            if (score < -70) score = -70;
                        } else {
                            score /= 4;
                        }
                    }
                } else if (fortress_mode && ram_cnt >= 5) {
                    uint8_t any_files = occupied_files_mask(wp | bp);
                    if (any_files == 0xFFU) {
                        score = (b->halfmove >= 12) ? (score / 8) : (score / 4);
                    }
                }
            }
        } else if (fortress_mode && win_n == 1 && ram_cnt >= 4 && b->halfmove >= 10) {
            uint64_t occ_all = b->occ[2];
            uint64_t wpa = all_pawn_atk(wp, WHITE);
            uint64_t bpa = all_pawn_atk(bp, BLACK);
            uint64_t w_step = (wp << 8) & ~occ_all;
            uint64_t b_step = (bp >> 8) & ~occ_all;
            bool win_has_break = (win_side == WHITE)
                ? (((wpa & bp) != 0) || ((all_pawn_atk(w_step, WHITE) & bp) != 0))
                : (((bpa & wp) != 0) || ((all_pawn_atk(b_step, BLACK) & wp) != 0));
            if (!win_has_break) {
                score = (score * 5) / 8;
            }
        }
        if (fortress_mode && b->halfmove >= 8) {
            int win_q = (win_side == WHITE) ? b->piece_counts[WQ] : b->piece_counts[BQ];
            int win_r = (win_side == WHITE) ? b->piece_counts[WR] : b->piece_counts[BR];
            int def_r = (def_side == WHITE) ? b->piece_counts[WR] : b->piece_counts[BR];
            int def_m = (def_side == WHITE) ? (b->piece_counts[WB] + b->piece_counts[WN])
                                            : (b->piece_counts[BB] + b->piece_counts[BN]);
            if (win_q == 1 && win_r == 0 && def_r >= 1 && def_m >= 1) {
                score = (score * 3) / 8;
            }
        }
    }

    /* 5. Smooth 50-move rule damping (earlier & steeper in FortressMode) */
    if (fortress_mode) {
        if (b->halfmove >= 12) {
            int scale_hm = 104 - b->halfmove;
            if (scale_hm < 6) scale_hm = 6;
            score = (score * scale_hm) / 92;
        }
    } else if (b->halfmove >= 32) {
        int scale_hm = 106 - b->halfmove;
        if (scale_hm < 6) scale_hm = 6;
        score = (score * scale_hm) / 74;
    }

    return score;
}

int evaluate(const Board *b, const EngineSettings *cfg) {
    if (!cfg->classic_style) {
        if (cfg->use_nnue) {
            if (b->total_pawns == 0) {
                if (b->w_mat <= 700 && b->b_mat <= 700) return 0;
                if (b->w_mat == 1300 && b->piece_counts[WN] == 2 && b->b_mat == 0) return 0;
                if (b->b_mat == 1300 && b->piece_counts[BN] == 2 && b->w_mat == 0) return 0;
            }
            int score = nnue_evaluate(b);
            if (cfg->aggression != 5 || cfg->mobility != 4 || cfg->centrality != 1 ||
                cfg->king_placement != 4 || cfg->pawn_structure != 5 || cfg->passed_pawns != 2) {
                static const EngineSettings def_cfg = {
                    .aggression = 5, .mobility = 4, .centrality = 1,
                    .king_placement = 4, .pawn_structure = 5, .passed_pawns = 2
                };
                score += (hce_compute(b, cfg) - hce_compute(b, &def_cfg)) / 2;
            }
            score = scale_nnue_endgame(b, score, cfg->fortress_mode != 0);
            if (score > 16000) score = 16000;
            if (score < -16000) score = -16000;
            return score;
        }
        return hce_compute(b, cfg);
    }
    int score = b->mat_balance;

    int bp_val = cfg->classic_style ? 80 : 110;
    if (b->piece_counts[WB] >= 2) score += bp_val;
    if (b->piece_counts[BB] >= 2) score -= bp_val;

    int total_non_pawn = b->w_mat + b->b_mat;
    int phase = (total_non_pawn * 256) / 6200;
    if (phase > 256) phase = 256;
    int eg_phase = 256 - phase;

    int cent_w = 8 + (cfg->centrality + (cfg->classic_style ? 2 : 0)) * 2;
    int mob_w  = cfg->mobility - (cfg->classic_style && cfg->mobility > 0 ? 1 : 0);
    int pstr_w = cfg->pawn_structure + (cfg->classic_style ? 2 : 0);
    int pass_w = 6 + (cfg->passed_pawns + (cfg->classic_style ? 1 : 0)) * 2;
    int king_w = 6 + cfg->king_placement;
    int agg_w  = 5 + cfg->aggression + (cfg->classic_style ? 2 : 0);

    int pos_score = b->psqt_score;
    int mob_score = 0;
    int pstr_score = 0;
    int pass_score = 0;
    int ks_score = 0;

    uint64_t wp = b->bb[WP];
    uint64_t bp = b->bb[BP];
    uint64_t w_occ = b->occ[WHITE];
    uint64_t b_occ = b->occ[BLACK];
    uint64_t all_occ = b->occ[2];
    int wk = b->wk_sq;
    int bk = b->bk_sq;
    uint64_t w_ring = BB_KING_ATK[wk] | (1ULL << wk);
    uint64_t b_ring = BB_KING_ATK[bk] | (1ULL << bk);
    int w_atk_cnt = 0, w_atk_wt = 0, w_ring_hits = 0;
    int b_atk_cnt = 0, b_atk_wt = 0, b_ring_hits = 0;
    uint64_t w_min_atk = 0, b_min_atk = 0, w_rook_atk = 0, b_rook_atk = 0;

    /* Pawn structure & passed-pawn detection via lockless Pawn Hash Table */
    uint64_t passed_w = 0, passed_b = 0;
    uint64_t bb;
    if (b->total_pawns > 0) {
        uint64_t pkey = b->pawn_hash;
        PawnTTEntry *pe = &g_pawn_tt[pkey & PAWN_TT_MASK];
        uint64_t d = pe->data;
        if ((pe->key_xor ^ d) == pkey && pkey != 0) {
            pstr_score = (int16_t)(uint16_t)(d & 0xffffU);
            uint64_t passed_all = ((d >> 16) << 8);
            passed_w = passed_all & wp;
            passed_b = passed_all & bp;
        } else {
            bb = wp;
            while (bb) {
                int sq = pop_lsb(&bb);
                int f = sq & 7;
                if (popcnt64(wp & BB_FILE_MASK[f]) > 1) pstr_score -= 16;
                if ((wp & BB_ADJ_FILES[f]) == 0) {
                    pstr_score -= 24;
                    if ((bp & BB_FILE_MASK[f]) == 0) pstr_score -= 10;
                }
                if ((bp & BB_PASSED_MASK[0][sq]) == 0) passed_w |= (1ULL << sq);
            }
            bb = bp;
            while (bb) {
                int sq = pop_lsb(&bb);
                int f = sq & 7;
                if (popcnt64(bp & BB_FILE_MASK[f]) > 1) pstr_score += 16;
                if ((bp & BB_ADJ_FILES[f]) == 0) {
                    pstr_score += 24;
                    if ((wp & BB_FILE_MASK[f]) == 0) pstr_score += 10;
                }
                if ((wp & BB_PASSED_MASK[1][sq]) == 0) passed_b |= (1ULL << sq);
            }
            if (pkey != 0) {
                uint64_t new_d = ((uint64_t)(uint16_t)(int16_t)pstr_score) | ((((passed_w | passed_b) >> 8) & 0xFFFFFFFFFFFFULL) << 16);
                pe->key_xor = pkey ^ new_d;
                pe->data = new_d;
            }
        }
        static const int conn_bonus[8] = { 0, 0, 12, 22, 36, 56, 84, 0 };
        bb = passed_w;
        while (bb) {
            int sq = pop_lsb(&bb);
            int r = sq >> 3, f = sq & 7;
            int pb = passed_bonus[r];
            if (b->squares[sq + 8] != EMPTY) pb -= pb / 4;
            else if (eg_phase > 0) pb += (r * 4 * eg_phase) / 256;
            uint64_t supp = BB_ADJ_FILES[f] & (BB_RANK_MASK[r] | (r > 0 ? BB_RANK_MASK[r - 1] : 0));
            if (wp & supp) pb += conn_bonus[r];
            if (eg_phase > 0) {
                int kdiff = (7 - BB_CHEBY_DIST[sq + 8][wk]) * 6 + BB_CHEBY_DIST[sq + 8][bk] * 4;
                pb += (kdiff * eg_phase) / 256;
            }
            uint64_t behind = BB_FILE_MASK[f] & ((1ULL << sq) - 1);
            if (behind & b->bb[WR]) pb += 20;
            if (behind & b->bb[BR]) pb -= 20;
            pass_score += pb;
        }
        bb = passed_b;
        while (bb) {
            int sq = pop_lsb(&bb);
            int r = sq >> 3, f = sq & 7;
            int rr = 7 - r;
            int pb = passed_bonus[rr];
            if (b->squares[sq - 8] != EMPTY) pb -= pb / 4;
            else if (eg_phase > 0) pb += (rr * 4 * eg_phase) / 256;
            uint64_t supp = BB_ADJ_FILES[f] & (BB_RANK_MASK[r] | (r < 7 ? BB_RANK_MASK[r + 1] : 0));
            if (bp & supp) pb += conn_bonus[rr];
            if (eg_phase > 0) {
                int kdiff = (7 - BB_CHEBY_DIST[sq - 8][bk]) * 6 + BB_CHEBY_DIST[sq - 8][wk] * 4;
                pb += (kdiff * eg_phase) / 256;
            }
            uint64_t behind = BB_FILE_MASK[f] & (~((1ULL << (sq + 1)) - 1));
            if (behind & b->bb[BR]) pb += 20;
            if (behind & b->bb[WR]) pb -= 20;
            pass_score -= pb;
        }
    }

    /* White Knights */
    bb = b->bb[WN];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        pos_score += knight_psqt[r][f];
        if (!cfg->classic_style && (r == 4 || r == 5) && f >= 1 && f <= 6 &&
            (bp & BB_PASSED_MASK[0][sq] & BB_ADJ_FILES[f]) == 0) {
            int center = (f >= 2 && f <= 5);
            if (BB_PAWN_ATK[1][sq] & wp) pos_score += center ? 20 : 14;
            else pos_score += center ? 10 : 6;
        }
        uint64_t atk = BB_KNIGHT_ATK[sq];
        w_min_atk |= atk;
        int m = popcnt64(atk & ~w_occ);
        mob_score += (m - 4) * 5;
        if (BB_CHEBY_DIST[sq][bk] <= 2) ks_score += 12;
        if (atk & b_ring) { w_atk_cnt++; w_atk_wt += 2; w_ring_hits += popcnt64(atk & b_ring & ~b_occ); }
    }

    /* Black Knights */
    bb = b->bb[BN];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        pos_score -= knight_psqt[7 - r][f];
        if (!cfg->classic_style && (r == 2 || r == 3) && f >= 1 && f <= 6 &&
            (wp & BB_PASSED_MASK[1][sq] & BB_ADJ_FILES[f]) == 0) {
            int center = (f >= 2 && f <= 5);
            if (BB_PAWN_ATK[0][sq] & bp) pos_score -= center ? 20 : 14;
            else pos_score -= center ? 10 : 6;
        }
        uint64_t atk = BB_KNIGHT_ATK[sq];
        b_min_atk |= atk;
        int m = popcnt64(atk & ~b_occ);
        mob_score -= (m - 4) * 5;
        if (BB_CHEBY_DIST[sq][wk] <= 2) ks_score -= 12;
        if (atk & w_ring) { b_atk_cnt++; b_atk_wt += 2; b_ring_hits += popcnt64(atk & w_ring & ~w_occ); }
    }

    /* White Bishops */
    bb = b->bb[WB];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        pos_score += bishop_psqt[r][f];
        if (!cfg->classic_style && (r == 4 || r == 5) && f >= 1 && f <= 6 &&
            (bp & BB_PASSED_MASK[0][sq] & BB_ADJ_FILES[f]) == 0 &&
            (BB_PAWN_ATK[1][sq] & wp)) {
            pos_score += 16;
        }
        uint64_t atk = bb_bishop_attacks(sq, all_occ);
        w_min_atk |= atk;
        int m = popcnt64(atk & ~w_occ);
        mob_score += (m - 6) * 5;
        if (m <= 1) mob_score -= (cfg->classic_style ? 16 : 64);
        else if (m <= 2) mob_score -= (cfg->classic_style ? 16 : 32);
        uint64_t same_col = ((1ULL << sq) & DARK_SQ_BB) ? DARK_SQ_BB : ~DARK_SQ_BB;
        pstr_score -= popcnt64(wp & same_col) * 4;
        if (BB_CHEBY_DIST[sq][bk] <= 3) ks_score += 10;
        if (atk & b_ring) { w_atk_cnt++; w_atk_wt += 2; w_ring_hits += popcnt64(atk & b_ring & ~b_occ); }
    }

    /* Black Bishops */
    bb = b->bb[BB];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        pos_score -= bishop_psqt[7 - r][f];
        if (!cfg->classic_style && (r == 2 || r == 3) && f >= 1 && f <= 6 &&
            (wp & BB_PASSED_MASK[1][sq] & BB_ADJ_FILES[f]) == 0 &&
            (BB_PAWN_ATK[0][sq] & bp)) {
            pos_score -= 16;
        }
        uint64_t atk = bb_bishop_attacks(sq, all_occ);
        b_min_atk |= atk;
        int m = popcnt64(atk & ~b_occ);
        mob_score -= (m - 6) * 5;
        if (m <= 1) mob_score += (cfg->classic_style ? 16 : 64);
        else if (m <= 2) mob_score += (cfg->classic_style ? 16 : 32);
        uint64_t same_col = ((1ULL << sq) & DARK_SQ_BB) ? DARK_SQ_BB : ~DARK_SQ_BB;
        pstr_score += popcnt64(bp & same_col) * 4;
        if (BB_CHEBY_DIST[sq][wk] <= 3) ks_score -= 10;
        if (atk & w_ring) { b_atk_cnt++; b_atk_wt += 2; b_ring_hits += popcnt64(atk & w_ring & ~w_occ); }
    }

    /* White Rooks */
    bb = b->bb[WR];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        if ((wp & BB_FILE_MASK[f]) == 0) {
            pos_score += ((bp & BB_FILE_MASK[f]) == 0) ? 24 : 12;
            if (!cfg->classic_style && popcnt64(b->bb[WR] & BB_FILE_MASK[f]) >= 2) pos_score += 10;
        }
        if (r == 6) {
            pos_score += cfg->classic_style ? 36 : 42;
            if (!cfg->classic_style && ((bk >> 3) == 7 || (bp & BB_RANK_MASK[6]))) pos_score += 12;
        }
        uint64_t atk = bb_rook_attacks(sq, all_occ);
        w_rook_atk |= atk;
        int m = popcnt64(atk & ~w_occ);
        mob_score += (m - 7) * 3;
        if (m <= 2) mob_score -= 20;
        if (atk & b_ring) { w_atk_cnt++; w_atk_wt += 3; w_ring_hits += popcnt64(atk & b_ring & ~b_occ); }
    }

    /* Black Rooks */
    bb = b->bb[BR];
    while (bb) {
        int sq = pop_lsb(&bb);
        int r = sq >> 3, f = sq & 7;
        if ((bp & BB_FILE_MASK[f]) == 0) {
            pos_score -= ((wp & BB_FILE_MASK[f]) == 0) ? 24 : 12;
            if (!cfg->classic_style && popcnt64(b->bb[BR] & BB_FILE_MASK[f]) >= 2) pos_score -= 10;
        }
        if (r == 1) {
            pos_score -= cfg->classic_style ? 36 : 42;
            if (!cfg->classic_style && ((wk >> 3) == 0 || (wp & BB_RANK_MASK[1]))) pos_score -= 12;
        }
        uint64_t atk = bb_rook_attacks(sq, all_occ);
        b_rook_atk |= atk;
        int m = popcnt64(atk & ~b_occ);
        mob_score -= (m - 7) * 3;
        if (m <= 2) mob_score += 20;
        if (atk & w_ring) { b_atk_cnt++; b_atk_wt += 3; b_ring_hits += popcnt64(atk & w_ring & ~w_occ); }
    }

    /* White Queens */
    bb = b->bb[WQ];
    while (bb) {
        int sq = pop_lsb(&bb);
        uint64_t atk = bb_queen_attacks(sq, all_occ);
        int m = popcnt64(atk & ~w_occ);
        mob_score += (m - 12) * 2;
        if (BB_CHEBY_DIST[sq][bk] <= 3) ks_score += 20;
        if (atk & b_ring) { w_atk_cnt++; w_atk_wt += 5; w_ring_hits += popcnt64(atk & b_ring & ~b_occ); }
    }

    /* Black Queens */
    bb = b->bb[BQ];
    while (bb) {
        int sq = pop_lsb(&bb);
        uint64_t atk = bb_queen_attacks(sq, all_occ);
        int m = popcnt64(atk & ~b_occ);
        mob_score -= (m - 12) * 2;
        if (BB_CHEBY_DIST[sq][wk] <= 3) ks_score -= 20;
        if (atk & w_ring) { b_atk_cnt++; b_atk_wt += 5; b_ring_hits += popcnt64(atk & w_ring & ~w_occ); }
    }

    /* White King */
    {
        int r = wk >> 3, f = wk & 7;
        int kpsqt = (king_mg_psqt[r][f] * phase + king_eg_psqt[r][f] * eg_phase) / 256;
        ks_score += (kpsqt * king_w) / 10;
        if (phase > 0 && b->b_mat >= 1100 && r <= 1) {
            int shield = 0;
            for (int df = -1; df <= 1; df++) {
                int ff = f + df;
                if (ff >= 0 && ff < 8) {
                    if (b->squares[wk + 8 + df] == WP) shield += 14;
                    else if (b->squares[wk + 16 + df] == WP) shield += 6;
                    else shield -= 12;
                    if (!cfg->classic_style) {
                        if ((wp & BB_FILE_MASK[ff]) == 0) shield -= 12;
                        if ((bp & BB_FILE_MASK[ff]) == 0 && b->piece_counts[BR] > 0) {
                            shield -= 14;
                            if (b->bb[BR] & BB_FILE_MASK[ff]) shield -= 18;
                        }
                        if (bp & BB_FILE_MASK[ff] & (BB_RANK_MASK[2] | BB_RANK_MASK[3])) {
                            shield -= 14;
                        }
                    }
                }
            }
            ks_score += (((shield * phase) / 256) * king_w) / 10;
        }
    }

    /* Black King */
    {
        int r = bk >> 3, f = bk & 7;
        int kpsqt = (king_mg_psqt[7 - r][f] * phase + king_eg_psqt[7 - r][f] * eg_phase) / 256;
        ks_score -= (kpsqt * king_w) / 10;
        if (phase > 0 && b->w_mat >= 1100 && r >= 6) {
            int shield = 0;
            for (int df = -1; df <= 1; df++) {
                int ff = f + df;
                if (ff >= 0 && ff < 8) {
                    if (b->squares[bk - 8 + df] == BP) shield += 14;
                    else if (b->squares[bk - 16 + df] == BP) shield += 6;
                    else shield -= 12;
                    if (!cfg->classic_style) {
                        if ((bp & BB_FILE_MASK[ff]) == 0) shield -= 12;
                        if ((wp & BB_FILE_MASK[ff]) == 0 && b->piece_counts[WR] > 0) {
                            shield -= 14;
                            if (b->bb[WR] & BB_FILE_MASK[ff]) shield -= 18;
                        }
                        if (wp & BB_FILE_MASK[ff] & (BB_RANK_MASK[4] | BB_RANK_MASK[5])) {
                            shield -= 14;
                        }
                    }
                }
            }
            ks_score -= (((shield * phase) / 256) * king_w) / 10;
        }
    }

    if (phase > 0) {
        if ((b->piece_counts[WQ] > 0 || (!cfg->classic_style && b->w_mat >= 1100)) && (w_atk_cnt >= 2 || w_ring_hits >= 3)) {
            int danger = (w_atk_wt * w_atk_wt) + w_ring_hits * 8;
            if (danger > 280) danger = 280;
            int scale = (b->piece_counts[WQ] > 0) ? 256 : 128;
            ks_score += (((danger * phase) / 256) * scale) / 256;
        }
        if ((b->piece_counts[BQ] > 0 || (!cfg->classic_style && b->b_mat >= 1100)) && (b_atk_cnt >= 2 || b_ring_hits >= 3)) {
            int danger = (b_atk_wt * b_atk_wt) + b_ring_hits * 8;
            if (danger > 280) danger = 280;
            int scale = (b->piece_counts[BQ] > 0) ? 256 : 128;
            ks_score -= (((danger * phase) / 256) * scale) / 256;
        }
    }

    pos_score += popcnt64(wp & CRAMP_W_BB) * 20;
    pos_score -= popcnt64(bp & CRAMP_B_BB) * 20;

    if (cfg->classic_style) {
        score += (pos_score * cent_w) / 10;
        score += (mob_score * mob_w) / 4;
        score += (pstr_score * pstr_w) / 5;
        score += (pass_score * pass_w) / 10;
        score += (ks_score * agg_w) / 10;
    } else {
        /* Texel-tuned modern HCE scaling + threats + space */
        score += (pos_score * cent_w * 7) / 40;
        score += (mob_score * mob_w * 5) / 16;
        score += (pstr_score * pstr_w * 11) / 50;
        score += (pass_score * pass_w) / 8;
        score += (ks_score * agg_w * 3) / 20;

        uint64_t wpa = all_pawn_atk(wp, WHITE);
        uint64_t bpa = all_pawn_atk(bp, BLACK);
        int p_atk_m = popcnt64(wpa & (b->bb[BN] | b->bb[BB])) - popcnt64(bpa & (b->bb[WN] | b->bb[WB]));
        int mp_atk_r = popcnt64((wpa | w_min_atk) & b->bb[BR]) - popcnt64((bpa | b_min_atk) & b->bb[WR]);
        int any_atk_q = popcnt64((wpa | w_min_atk | w_rook_atk) & b->bb[BQ]) - popcnt64((bpa | b_min_atk | b_rook_atk) & b->bb[WQ]);
        int hang = popcnt64((wpa | w_min_atk | w_rook_atk) & (b->bb[BN] | b->bb[BB] | b->bb[BR]) & ~bpa)
                 - popcnt64((bpa | b_min_atk | b_rook_atk) & (b->bb[WN] | b->bb[WB] | b->bb[WR]) & ~wpa);
        score += p_atk_m * 48 + mp_atk_r * 56 + any_atk_q * 48 + hang * 28;

        if (phase > 0) {
            uint64_t sp_w_mask = (BB_RANK_MASK[1] | BB_RANK_MASK[2] | BB_RANK_MASK[3]) &
                                 (BB_FILE_MASK[2] | BB_FILE_MASK[3] | BB_FILE_MASK[4] | BB_FILE_MASK[5]);
            uint64_t sp_b_mask = (BB_RANK_MASK[4] | BB_RANK_MASK[5] | BB_RANK_MASK[6]) &
                                 (BB_FILE_MASK[2] | BB_FILE_MASK[3] | BB_FILE_MASK[4] | BB_FILE_MASK[5]);
            int sp_diff = popcnt64(sp_w_mask & ~wp & ~bpa) - popcnt64(sp_b_mask & ~bp & ~wpa);
            score += (sp_diff * 20 * phase) / 256;
        }

        if (b->piece_counts[WB] == 1 && b->piece_counts[BB] == 1 && b->w_mat == 700 && b->b_mat == 700) {
            bool w_dark = (b->bb[WB] & DARK_SQ_BB) != 0;
            bool b_dark = (b->bb[BB] & DARK_SQ_BB) != 0;
            if (w_dark != b_dark) score = (score * 140) / 256;
        }
    }

    if (b->total_pawns == 0) {
        if (b->w_mat <= 700 && b->b_mat <= 700 && abs_i(score) < 800) {
            if (!(b->piece_counts[WB] == 2 || b->piece_counts[BB] == 2)) {
                return 0;
            }
        }
        if (score > 400 && b->b_mat == 0) {
            int br = bk >> 3, bf = bk & 7;
            int center_dist = abs_i(br * 2 - 7) + abs_i(bf * 2 - 7);
            score += center_dist * 12 + (14 - BB_MANHATTAN_DIST[wk][bk]) * 10;
        } else if (score < -400 && b->w_mat == 0) {
            int wr = wk >> 3, wf = wk & 7;
            int center_dist = abs_i(wr * 2 - 7) + abs_i(wf * 2 - 7);
            score -= center_dist * 12 + (14 - BB_MANHATTAN_DIST[wk][bk]) * 10;
        }
    }

    int res = (b->side == WHITE) ? score : -score;
    if (!cfg->classic_style) res += 24; /* Modern tempo bonus (+12 cp) */
    return res;
}
