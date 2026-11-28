#include "marty.h"
#include "bitboard.h"
#include "nnue.h"
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

static const uint8_t KING_BUCKET_MAP[64] = {
    0, 0, 1, 1,  1, 1, 0, 0,
    0, 0, 1, 1,  1, 1, 0, 0,
    2, 2, 2, 2,  2, 2, 2, 2,
    2, 2, 2, 2,  2, 2, 2, 2,
    3, 3, 3, 3,  3, 3, 3, 3,
    3, 3, 3, 3,  3, 3, 3, 3,
    3, 3, 3, 3,  3, 3, 3, 3,
    3, 3, 3, 3,  3, 3, 3, 3
};

/* Per-thread Finny Table for near-zero-cost king-bucket accumulator refreshes */
typedef struct {
    int16_t v[NNUE_H];
    int32_t psqt[NNUE_OBUCKETS];
    uint64_t bb[14];
} FinnyEntry;

static _Thread_local FinnyEntry g_finny[2][2][NNUE_KBUCKETS];
static _Thread_local bool g_finny_ready = false;

static void finny_ensure_init(void) {
    if (g_finny_ready) return;
    for (int p = 0; p < 2; p++) {
        for (int m = 0; m < 2; m++) {
            for (int kb = 0; kb < NNUE_KBUCKETS; kb++) {
                memcpy(g_finny[p][m][kb].v, NNUE_L0_B, sizeof(NNUE_L0_B));
                memset(g_finny[p][m][kb].psqt, 0, sizeof(g_finny[p][m][kb].psqt));
                memset(g_finny[p][m][kb].bb, 0, sizeof(g_finny[p][m][kb].bb));
            }
        }
    }
    g_finny_ready = true;
}

static inline int nnue_feat_persp(int persp, uint8_t piece, int sq, int flip) {
    int pt  = (piece >= BP) ? (piece - 8) : (piece - 1);
    int col = (piece >= BP) ? (1 ^ persp) : persp;
    int s   = (persp == WHITE) ? (sq ^ flip) : ((sq ^ 56) ^ flip);
    return col * 384 + pt * 64 + s;
}

static inline bool king_bucket_changed(int k_from_rel, int k_to_rel) {
    return (((k_from_rel & 7) >= 4) != ((k_to_rel & 7) >= 4)) ||
           (KING_BUCKET_MAP[k_from_rel] != KING_BUCKET_MAP[k_to_rel]);
}

static inline void vec_add(int16_t *acc, const int16_t *w) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i x = _mm256_loadu_si256((const __m256i *)(acc + i));
        __m256i d = _mm256_loadu_si256((const __m256i *)(w + i));
        _mm256_storeu_si256((__m256i *)(acc + i), _mm256_add_epi16(x, d));
    }
#else
    for (int i = 0; i < NNUE_H; i++) acc[i] = (int16_t)(acc[i] + w[i]);
#endif
}

static inline void vec_sub(int16_t *acc, const int16_t *w) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i x = _mm256_loadu_si256((const __m256i *)(acc + i));
        __m256i d = _mm256_loadu_si256((const __m256i *)(w + i));
        _mm256_storeu_si256((__m256i *)(acc + i), _mm256_sub_epi16(x, d));
    }
#else
    for (int i = 0; i < NNUE_H; i++) acc[i] = (int16_t)(acc[i] - w[i]);
#endif
}

static inline void vec_sub1_add1(int16_t *dst, const int16_t *src, const int16_t *sw, const int16_t *aw) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i x = _mm256_loadu_si256((const __m256i *)(src + i));
        x = _mm256_sub_epi16(x, _mm256_loadu_si256((const __m256i *)(sw + i)));
        x = _mm256_add_epi16(x, _mm256_loadu_si256((const __m256i *)(aw + i)));
        _mm256_storeu_si256((__m256i *)(dst + i), x);
    }
#else
    for (int i = 0; i < NNUE_H; i++) dst[i] = (int16_t)(src[i] - sw[i] + aw[i]);
#endif
}

static inline void vec_sub2_add1(int16_t *dst, const int16_t *src, const int16_t *s1, const int16_t *s2, const int16_t *a1) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i x = _mm256_loadu_si256((const __m256i *)(src + i));
        x = _mm256_sub_epi16(x, _mm256_loadu_si256((const __m256i *)(s1 + i)));
        x = _mm256_sub_epi16(x, _mm256_loadu_si256((const __m256i *)(s2 + i)));
        x = _mm256_add_epi16(x, _mm256_loadu_si256((const __m256i *)(a1 + i)));
        _mm256_storeu_si256((__m256i *)(dst + i), x);
    }
#else
    for (int i = 0; i < NNUE_H; i++) dst[i] = (int16_t)(src[i] - s1[i] - s2[i] + a1[i]);
#endif
}

static inline void vec_sub2_add2(int16_t *dst, const int16_t *src, const int16_t *s1, const int16_t *s2, const int16_t *a1, const int16_t *a2) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i x = _mm256_loadu_si256((const __m256i *)(src + i));
        x = _mm256_sub_epi16(x, _mm256_loadu_si256((const __m256i *)(s1 + i)));
        x = _mm256_sub_epi16(x, _mm256_loadu_si256((const __m256i *)(s2 + i)));
        x = _mm256_add_epi16(x, _mm256_loadu_si256((const __m256i *)(a1 + i)));
        x = _mm256_add_epi16(x, _mm256_loadu_si256((const __m256i *)(a2 + i)));
        _mm256_storeu_si256((__m256i *)(dst + i), x);
    }
#else
    for (int i = 0; i < NNUE_H; i++) dst[i] = (int16_t)(src[i] - s1[i] - s2[i] + a1[i] + a2[i]);
#endif
}

static inline void psqt_sub1_add1(int32_t *dst, const int32_t *src, const int16_t *sw, const int16_t *aw) {
    for (int i = 0; i < NNUE_OBUCKETS; i++) dst[i] = src[i] - sw[i] + aw[i];
}
static inline void psqt_sub2_add1(int32_t *dst, const int32_t *src, const int16_t *s1, const int16_t *s2, const int16_t *a1) {
    for (int i = 0; i < NNUE_OBUCKETS; i++) dst[i] = src[i] - s1[i] - s2[i] + a1[i];
}
static inline void psqt_sub2_add2(int32_t *dst, const int32_t *src, const int16_t *s1, const int16_t *s2, const int16_t *a1, const int16_t *a2) {
    for (int i = 0; i < NNUE_OBUCKETS; i++) dst[i] = src[i] - s1[i] - s2[i] + a1[i] + a2[i];
}

static void nnue_refresh_persp(const Board *b, int16_t *dst_v, int32_t *dst_psqt, int persp) {
    finny_ensure_init();
    int k_rel = (persp == WHITE) ? (int)b->wk_sq : ((int)b->bk_sq ^ 56);
    int mirror = ((k_rel & 7) >= 4) ? 1 : 0;
    int flip = mirror ? 7 : 0;
    int kb = KING_BUCKET_MAP[k_rel];
    FinnyEntry *fe = &g_finny[persp][mirror][kb];

    const int16_t *adds[32];
    const int16_t *subs[32];
    int n_add = 0, n_sub = 0;

    static const uint8_t pcs[12] = { WP, WN, WB, WR, WQ, WK, BP, BN, BB, BR, BQ, BK };
    for (int i = 0; i < 12; i++) {
        uint8_t pc = pcs[i];
        uint64_t cur = b->bb[pc];
        uint64_t old = fe->bb[pc];
        if (cur == old) continue;
        uint64_t to_add = cur & ~old;
        uint64_t to_sub = old & ~cur;
        fe->bb[pc] = cur;
        while (to_add) {
            int sq = pop_lsb(&to_add);
            int f = nnue_feat_persp(persp, pc, sq, flip);
            adds[n_add++] = NNUE_L0_W[kb][f];
            for (int ob = 0; ob < NNUE_OBUCKETS; ob++) fe->psqt[ob] += NNUE_PSQT[f][ob];
        }
        while (to_sub) {
            int sq = pop_lsb(&to_sub);
            int f = nnue_feat_persp(persp, pc, sq, flip);
            subs[n_sub++] = NNUE_L0_W[kb][f];
            for (int ob = 0; ob < NNUE_OBUCKETS; ob++) fe->psqt[ob] -= NNUE_PSQT[f][ob];
        }
    }

    int ia = 0, is = 0;
    while (ia + 1 < n_add && is + 1 < n_sub) {
        vec_sub2_add2(fe->v, fe->v, subs[is], subs[is + 1], adds[ia], adds[ia + 1]);
        ia += 2; is += 2;
    }
    while (ia < n_add && is < n_sub) {
        vec_sub1_add1(fe->v, fe->v, subs[is++], adds[ia++]);
    }
    while (ia < n_add) vec_add(fe->v, adds[ia++]);
    while (is < n_sub) vec_sub(fe->v, subs[is++]);

    memcpy(dst_v, fe->v, sizeof(fe->v));
    memcpy(dst_psqt, fe->psqt, sizeof(fe->psqt));
}

void nnue_refresh(Board *b) {
    b->acc_ply = 0;
    b->nnue_dirty = false;
    NnueAcc *acc = &b->nnue_acc[0];
    nnue_refresh_persp(b, acc->v[WHITE], acc->psqt[WHITE], WHITE);
    nnue_refresh_persp(b, acc->v[BLACK], acc->psqt[BLACK], BLACK);
}

static inline void nnue_update_persp(const Board *b, int16_t *dst_v, const int16_t *src_v,
                                     int32_t *dst_p, const int32_t *src_p, int persp,
                                     uint8_t pc, int from, int to, uint8_t placed,
                                     uint8_t cap, int cap_sq, int spec,
                                     uint8_t castle_rook, int r_from, int r_to) {
    int k_rel = (persp == WHITE) ? (int)b->wk_sq : ((int)b->bk_sq ^ 56);
    int flip = ((k_rel & 7) >= 4) ? 7 : 0;
    int kb = KING_BUCKET_MAP[k_rel];

    int f_from = nnue_feat_persp(persp, pc, from, flip);
    int f_to   = nnue_feat_persp(persp, placed, to, flip);

    if (spec == SPEC_CASTLE) {
        int f_rf = nnue_feat_persp(persp, castle_rook, r_from, flip);
        int f_rt = nnue_feat_persp(persp, castle_rook, r_to, flip);
        vec_sub2_add2(dst_v, src_v, NNUE_L0_W[kb][f_from], NNUE_L0_W[kb][f_rf], NNUE_L0_W[kb][f_to], NNUE_L0_W[kb][f_rt]);
        psqt_sub2_add2(dst_p, src_p, NNUE_PSQT[f_from], NNUE_PSQT[f_rf], NNUE_PSQT[f_to], NNUE_PSQT[f_rt]);
    } else if (cap != EMPTY) {
        int f_cap = nnue_feat_persp(persp, cap, cap_sq, flip);
        vec_sub2_add1(dst_v, src_v, NNUE_L0_W[kb][f_from], NNUE_L0_W[kb][f_cap], NNUE_L0_W[kb][f_to]);
        psqt_sub2_add1(dst_p, src_p, NNUE_PSQT[f_from], NNUE_PSQT[f_cap], NNUE_PSQT[f_to]);
    } else {
        vec_sub1_add1(dst_v, src_v, NNUE_L0_W[kb][f_from], NNUE_L0_W[kb][f_to]);
        psqt_sub1_add1(dst_p, src_p, NNUE_PSQT[f_from], NNUE_PSQT[f_to]);
    }
}

void nnue_update_move(const Board *b, NnueAcc *dst, const NnueAcc *src,
                      uint8_t pc, int from, int to, uint8_t placed,
                      uint8_t cap, int cap_sq, int spec,
                      uint8_t castle_rook, int r_from, int r_to) {
    bool w_ref = (pc == WK) && king_bucket_changed(from, to);
    bool b_ref = (pc == BK) && king_bucket_changed(from ^ 56, to ^ 56);

    if (w_ref) {
        nnue_refresh_persp(b, dst->v[WHITE], dst->psqt[WHITE], WHITE);
    } else {
        nnue_update_persp(b, dst->v[WHITE], src->v[WHITE], dst->psqt[WHITE], src->psqt[WHITE], WHITE,
                          pc, from, to, placed, cap, cap_sq, spec, castle_rook, r_from, r_to);
    }
    if (b_ref) {
        nnue_refresh_persp(b, dst->v[BLACK], dst->psqt[BLACK], BLACK);
    } else {
        nnue_update_persp(b, dst->v[BLACK], src->v[BLACK], dst->psqt[BLACK], src->psqt[BLACK], BLACK,
                          pc, from, to, placed, cap, cap_sq, spec, castle_rook, r_from, r_to);
    }
}

int nnue_evaluate(const Board *b) {
    NnueAcc tmp_acc;
    const NnueAcc *acc;
    if (b->nnue_dirty || b->acc_ply >= NNUE_STACK) {
        nnue_refresh_persp(b, tmp_acc.v[WHITE], tmp_acc.psqt[WHITE], WHITE);
        nnue_refresh_persp(b, tmp_acc.v[BLACK], tmp_acc.psqt[BLACK], BLACK);
        acc = &tmp_acc;
    } else {
        acc = &b->nnue_acc[b->acc_ply];
    }

    int bucket = (b->total_pieces - 2) / 4;
    if (bucket < 0) bucket = 0;
    if (bucket >= NNUE_OBUCKETS) bucket = NNUE_OBUCKETS - 1;

    const int16_t *stm  = acc->v[b->side];
    const int16_t *nstm = acc->v[b->side ^ 1];
    const int16_t *w0   = NNUE_L1_W[bucket][0];
    const int16_t *w1   = NNUE_L1_W[bucket][1];

    int32_t sum = 0;
#if defined(__AVX2__)
    __m256i v_zero = _mm256_setzero_si256();
    __m256i v_qa   = _mm256_set1_epi16(NNUE_QA);
    __m256i v_sum  = _mm256_setzero_si256();
    for (int i = 0; i < NNUE_H; i += 16) {
        __m256i a0 = _mm256_loadu_si256((const __m256i *)(stm + i));
        __m256i c0 = _mm256_min_epi16(_mm256_max_epi16(a0, v_zero), v_qa);
        __m256i p0 = _mm256_mullo_epi16(c0, _mm256_loadu_si256((const __m256i *)(w0 + i)));
        v_sum = _mm256_add_epi32(v_sum, _mm256_madd_epi16(p0, c0));

        __m256i a1 = _mm256_loadu_si256((const __m256i *)(nstm + i));
        __m256i c1 = _mm256_min_epi16(_mm256_max_epi16(a1, v_zero), v_qa);
        __m256i p1 = _mm256_mullo_epi16(c1, _mm256_loadu_si256((const __m256i *)(w1 + i)));
        v_sum = _mm256_add_epi32(v_sum, _mm256_madd_epi16(p1, c1));
    }
    __m128i lo = _mm256_castsi256_si128(v_sum);
    __m128i hi = _mm256_extracti128_si256(v_sum, 1);
    __m128i s4 = _mm_add_epi32(lo, hi);
    s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, _MM_SHUFFLE(1, 0, 3, 2)));
    s4 = _mm_add_epi32(s4, _mm_shuffle_epi32(s4, _MM_SHUFFLE(2, 3, 0, 1)));
    sum = _mm_cvtsi128_si32(s4);
#else
    for (int i = 0; i < NNUE_H; i++) {
        int32_t c0 = stm[i];
        if (c0 < 0) c0 = 0; else if (c0 > NNUE_QA) c0 = NNUE_QA;
        sum += (c0 * (int32_t)w0[i]) * c0;

        int32_t c1 = nstm[i];
        if (c1 < 0) c1 = 0; else if (c1 > NNUE_QA) c1 = NNUE_QA;
        sum += (c1 * (int32_t)w1[i]) * c1;
    }
#endif

    int64_t nn_out = (int64_t)(sum / NNUE_QA) + (int64_t)NNUE_L1_B[bucket];
    int nn_score = (int)((nn_out * (int64_t)NNUE_SCALE) / (int64_t)(NNUE_QA * NNUE_QB));

    int64_t psqt_diff = (int64_t)acc->psqt[b->side][bucket] - (int64_t)acc->psqt[b->side ^ 1][bucket];
    int psqt_score = (int)((psqt_diff * (int64_t)(NNUE_SCALE / 2)) / (int64_t)NNUE_PSQT_Q);

    int score = nn_score + psqt_score;
    if (score > 15000) score = 15000;
    if (score < -15000) score = -15000;
    return score;
}
