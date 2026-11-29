#include "marty.h"
#include "bitboard.h"
#include "nnue.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define MARTY_NNUE_NEON 1
#endif

/* 10-bucket horizontal-mirrored king map (files e..h mirrored to d..a) */
static const uint8_t KING_BUCKET_MAP[64] = {
    0, 0, 1, 1,  1, 1, 0, 0,
    2, 2, 3, 3,  3, 3, 2, 2,
    4, 4, 5, 5,  5, 5, 4, 4,
    6, 6, 7, 7,  7, 7, 6, 6,
    8, 8, 8, 8,  8, 8, 8, 8,
    8, 8, 8, 8,  8, 8, 8, 8,
    9, 9, 9, 9,  9, 9, 9, 9,
    9, 9, 9, 9,  9, 9, 9, 9
};

typedef struct {
    char magic[4];
    uint32_t version;
    uint32_t kbuckets;
    uint32_t n_in;
    uint32_t n_h;
    uint32_t obuckets;
    uint32_t qa;
    uint32_t qb;
    uint32_t psqt_q;
    uint32_t scale;
} MartyNnueHeader;

extern const uint8_t MARTY_NNUE_DATA[];
extern const uint8_t MARTY_NNUE_END[];

static const int16_t (*g_l0_w)[NNUE_IN][NNUE_H] = NULL;
static const int16_t *g_l0_b = NULL;
static const int16_t (*g_l1_w)[2][NNUE_H] = NULL;
static const int32_t *g_l1_b = NULL;
static const int16_t (*g_psqt)[NNUE_IN][NNUE_OBUCKETS] = NULL;
static uint8_t *g_ext_buf = NULL;
static volatile int g_nnue_gen = 1;

static size_t expected_nnue_bytes(void) {
    return sizeof(MartyNnueHeader)
         + (size_t)NNUE_KBUCKETS * NNUE_IN * NNUE_H * sizeof(int16_t)
         + (size_t)NNUE_H * sizeof(int16_t)
         + (size_t)NNUE_OBUCKETS * 2 * NNUE_H * sizeof(int16_t)
         + (size_t)NNUE_OBUCKETS * sizeof(int32_t)
         + (size_t)NNUE_KBUCKETS * NNUE_IN * NNUE_OBUCKETS * sizeof(int16_t);
}

static bool nnue_bind_blob(const uint8_t *blob, size_t len) {
    if (len < expected_nnue_bytes()) return false;
    MartyNnueHeader hdr;
    memcpy(&hdr, blob, sizeof(hdr));
    if (memcmp(hdr.magic, "MTY2", 4) != 0) return false;
    if (hdr.version != 2 || hdr.kbuckets != NNUE_KBUCKETS || hdr.n_in != NNUE_IN ||
        hdr.n_h != NNUE_H || hdr.obuckets != NNUE_OBUCKETS || hdr.qa != NNUE_QA ||
        hdr.qb != NNUE_QB || hdr.psqt_q != NNUE_PSQT_Q) {
        return false;
    }
    const uint8_t *p = blob + sizeof(MartyNnueHeader);
    g_l0_w = (const int16_t (*)[NNUE_IN][NNUE_H])p;
    p += (size_t)NNUE_KBUCKETS * NNUE_IN * NNUE_H * sizeof(int16_t);
    g_l0_b = (const int16_t *)p;
    p += (size_t)NNUE_H * sizeof(int16_t);
    g_l1_w = (const int16_t (*)[2][NNUE_H])p;
    p += (size_t)NNUE_OBUCKETS * 2 * NNUE_H * sizeof(int16_t);
    g_l1_b = (const int32_t *)p;
    p += (size_t)NNUE_OBUCKETS * sizeof(int32_t);
    g_psqt = (const int16_t (*)[NNUE_IN][NNUE_OBUCKETS])p;
    __atomic_add_fetch(&g_nnue_gen, 1, __ATOMIC_RELEASE);
    return true;
}

void nnue_init_embedded(void) {
    size_t len = (size_t)(MARTY_NNUE_END - MARTY_NNUE_DATA);
    nnue_bind_blob(MARTY_NNUE_DATA, len);
}

bool nnue_load_file(const char *path) {
    if (!path || !path[0] || strcmp(path, "<embedded>") == 0) {
        nnue_init_embedded();
        return g_l0_w != NULL;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    size_t need = expected_nnue_bytes();
    if (sz < (long)need) { fclose(fp); return false; }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(fp); return false; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);
    if (!nnue_bind_blob(buf, (size_t)sz)) {
        free(buf);
        return false;
    }
    free(g_ext_buf);
    g_ext_buf = buf;
    return true;
}

static inline void nnue_ensure_loaded(void) {
    if (!g_l0_w) nnue_init_embedded();
}

/* Per-thread Finny Table for near-zero-cost king-bucket accumulator refreshes */
typedef struct {
    int16_t v[NNUE_H];
    int32_t psqt[NNUE_OBUCKETS];
    uint64_t bb[14];
} FinnyEntry;

static _Thread_local FinnyEntry g_finny[2][2][NNUE_KBUCKETS];
static _Thread_local int g_finny_gen = 0;

static void finny_ensure_init(void) {
    nnue_ensure_loaded();
    int cur_gen = __atomic_load_n(&g_nnue_gen, __ATOMIC_ACQUIRE);
    if (g_finny_gen == cur_gen) return;
    for (int p = 0; p < 2; p++) {
        for (int m = 0; m < 2; m++) {
            for (int kb = 0; kb < NNUE_KBUCKETS; kb++) {
                memcpy(g_finny[p][m][kb].v, g_l0_b, NNUE_H * sizeof(int16_t));
                memset(g_finny[p][m][kb].psqt, 0, sizeof(g_finny[p][m][kb].psqt));
                memset(g_finny[p][m][kb].bb, 0, sizeof(g_finny[p][m][kb].bb));
            }
        }
    }
    g_finny_gen = cur_gen;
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
#elif defined(MARTY_NNUE_NEON)
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t a = vld1q_s16(acc + i);
        int16x8_t b = vld1q_s16(w + i);
        vst1q_s16(acc + i, vaddq_s16(a, b));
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
#elif defined(MARTY_NNUE_NEON)
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t a = vld1q_s16(acc + i);
        int16x8_t b = vld1q_s16(w + i);
        vst1q_s16(acc + i, vsubq_s16(a, b));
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
#elif defined(MARTY_NNUE_NEON)
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t x = vld1q_s16(src + i);
        x = vsubq_s16(x, vld1q_s16(sw + i));
        x = vaddq_s16(x, vld1q_s16(aw + i));
        vst1q_s16(dst + i, x);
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
#elif defined(MARTY_NNUE_NEON)
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t x = vld1q_s16(src + i);
        x = vsubq_s16(x, vld1q_s16(s1 + i));
        x = vsubq_s16(x, vld1q_s16(s2 + i));
        x = vaddq_s16(x, vld1q_s16(a1 + i));
        vst1q_s16(dst + i, x);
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
#elif defined(MARTY_NNUE_NEON)
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t x = vld1q_s16(src + i);
        x = vsubq_s16(x, vld1q_s16(s1 + i));
        x = vsubq_s16(x, vld1q_s16(s2 + i));
        x = vaddq_s16(x, vld1q_s16(a1 + i));
        x = vaddq_s16(x, vld1q_s16(a2 + i));
        vst1q_s16(dst + i, x);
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
            adds[n_add++] = g_l0_w[kb][f];
            for (int ob = 0; ob < NNUE_OBUCKETS; ob++) fe->psqt[ob] += g_psqt[kb][f][ob];
        }
        while (to_sub) {
            int sq = pop_lsb(&to_sub);
            int f = nnue_feat_persp(persp, pc, sq, flip);
            subs[n_sub++] = g_l0_w[kb][f];
            for (int ob = 0; ob < NNUE_OBUCKETS; ob++) fe->psqt[ob] -= g_psqt[kb][f][ob];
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
    nnue_ensure_loaded();
    b->acc_ply = 0;
    b->nnue_dirty = false;
    NnueAcc *acc = &b->nnue_acc[0];
    nnue_refresh_persp(b, acc->v[WHITE], acc->psqt[WHITE], WHITE);
    nnue_refresh_persp(b, acc->v[BLACK], acc->psqt[BLACK], BLACK);
    acc->computed = true;
}

static inline void nnue_update_persp(int wk_sq, int bk_sq, int16_t *dst_v, const int16_t *src_v,
                                     int32_t *dst_p, const int32_t *src_p, int persp,
                                     uint8_t pc, int from, int to, uint8_t placed,
                                     uint8_t cap, int cap_sq, int spec,
                                     uint8_t castle_rook, int r_from, int r_to) {
    int k_rel = (persp == WHITE) ? wk_sq : (bk_sq ^ 56);
    int flip = ((k_rel & 7) >= 4) ? 7 : 0;
    int kb = KING_BUCKET_MAP[k_rel];

    int f_from = nnue_feat_persp(persp, pc, from, flip);
    int f_to   = nnue_feat_persp(persp, placed, to, flip);

    if (spec == SPEC_CASTLE) {
        int f_rf = nnue_feat_persp(persp, castle_rook, r_from, flip);
        int f_rt = nnue_feat_persp(persp, castle_rook, r_to, flip);
        vec_sub2_add2(dst_v, src_v, g_l0_w[kb][f_from], g_l0_w[kb][f_rf], g_l0_w[kb][f_to], g_l0_w[kb][f_rt]);
        psqt_sub2_add2(dst_p, src_p, g_psqt[kb][f_from], g_psqt[kb][f_rf], g_psqt[kb][f_to], g_psqt[kb][f_rt]);
    } else if (cap != EMPTY) {
        int f_cap = nnue_feat_persp(persp, cap, cap_sq, flip);
        vec_sub2_add1(dst_v, src_v, g_l0_w[kb][f_from], g_l0_w[kb][f_cap], g_l0_w[kb][f_to]);
        psqt_sub2_add1(dst_p, src_p, g_psqt[kb][f_from], g_psqt[kb][f_cap], g_psqt[kb][f_to]);
    } else {
        vec_sub1_add1(dst_v, src_v, g_l0_w[kb][f_from], g_l0_w[kb][f_to]);
        psqt_sub1_add1(dst_p, src_p, g_psqt[kb][f_from], g_psqt[kb][f_to]);
    }
}

static void nnue_ensure_computed(NnueAcc *stack, int target_ply) {
    if (stack[target_ply].computed) return;
    int base = target_ply - 1;
    while (base > 0 && !stack[base].computed) base--;
    for (int p = base + 1; p <= target_ply; p++) {
        NnueAcc *dst = &stack[p];
        const NnueAcc *src = &stack[p - 1];
        nnue_update_persp(dst->d_wk, dst->d_bk, dst->v[WHITE], src->v[WHITE], dst->psqt[WHITE], src->psqt[WHITE], WHITE,
                          dst->d_pc, dst->d_from, dst->d_to, dst->d_placed, dst->d_cap, dst->d_cap_sq, dst->d_spec,
                          dst->d_castle_rook, dst->d_r_from, dst->d_r_to);
        nnue_update_persp(dst->d_wk, dst->d_bk, dst->v[BLACK], src->v[BLACK], dst->psqt[BLACK], src->psqt[BLACK], BLACK,
                          dst->d_pc, dst->d_from, dst->d_to, dst->d_placed, dst->d_cap, dst->d_cap_sq, dst->d_spec,
                          dst->d_castle_rook, dst->d_r_from, dst->d_r_to);
        dst->computed = true;
    }
}

void nnue_update_move(Board *b, int next_ply,
                      uint8_t pc, int from, int to, uint8_t placed,
                      uint8_t cap, int cap_sq, int spec,
                      uint8_t castle_rook, int r_from, int r_to) {
    bool w_ref = (pc == WK) && king_bucket_changed(from, to);
    bool b_ref = (pc == BK) && king_bucket_changed(from ^ 56, to ^ 56);
    NnueAcc *dst = &b->nnue_acc[next_ply];

    if (!w_ref && !b_ref) {
        dst->computed = false;
        dst->d_pc = pc;
        dst->d_from = (uint8_t)from;
        dst->d_to = (uint8_t)to;
        dst->d_placed = placed;
        dst->d_cap = cap;
        dst->d_cap_sq = (uint8_t)cap_sq;
        dst->d_spec = (uint8_t)spec;
        dst->d_castle_rook = castle_rook;
        dst->d_r_from = (uint8_t)r_from;
        dst->d_r_to = (uint8_t)r_to;
        dst->d_wk = b->wk_sq;
        dst->d_bk = b->bk_sq;
        return;
    }

    nnue_ensure_loaded();
    nnue_ensure_computed(b->nnue_acc, next_ply - 1);
    const NnueAcc *src = &b->nnue_acc[next_ply - 1];
    if (w_ref) {
        nnue_refresh_persp(b, dst->v[WHITE], dst->psqt[WHITE], WHITE);
    } else {
        nnue_update_persp(b->wk_sq, b->bk_sq, dst->v[WHITE], src->v[WHITE], dst->psqt[WHITE], src->psqt[WHITE], WHITE,
                          pc, from, to, placed, cap, cap_sq, spec, castle_rook, r_from, r_to);
    }
    if (b_ref) {
        nnue_refresh_persp(b, dst->v[BLACK], dst->psqt[BLACK], BLACK);
    } else {
        nnue_update_persp(b->wk_sq, b->bk_sq, dst->v[BLACK], src->v[BLACK], dst->psqt[BLACK], src->psqt[BLACK], BLACK,
                          pc, from, to, placed, cap, cap_sq, spec, castle_rook, r_from, r_to);
    }
    dst->computed = true;
}

int nnue_evaluate(const Board *b) {
    nnue_ensure_loaded();
    NnueAcc tmp_acc;
    const NnueAcc *acc;
    if (b->nnue_dirty || b->acc_ply >= NNUE_STACK) {
        nnue_refresh_persp(b, tmp_acc.v[WHITE], tmp_acc.psqt[WHITE], WHITE);
        nnue_refresh_persp(b, tmp_acc.v[BLACK], tmp_acc.psqt[BLACK], BLACK);
        acc = &tmp_acc;
    } else {
        Board *mb = (Board *)b;
        if (!mb->nnue_acc[b->acc_ply].computed) {
            nnue_ensure_computed(mb->nnue_acc, b->acc_ply);
        }
        acc = &b->nnue_acc[b->acc_ply];
    }

    int bucket = (b->total_pieces - 2) / 4;
    if (bucket < 0) bucket = 0;
    if (bucket >= NNUE_OBUCKETS) bucket = NNUE_OBUCKETS - 1;

    const int16_t *stm  = acc->v[b->side];
    const int16_t *nstm = acc->v[b->side ^ 1];
    const int16_t *w0   = g_l1_w[bucket][0];
    const int16_t *w1   = g_l1_w[bucket][1];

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
#elif defined(MARTY_NNUE_NEON)
    /*
     * Match AVX2's mullo_epi16 + madd_epi16 exactly: the first multiply
     * wraps to signed 16-bit, then adjacent signed products are accumulated
     * into 32-bit lanes. NEON is shared by Android, Apple Silicon and other
     * AArch64 targets; no DotProd assumption is required for this int16 net.
     */
    const int16x8_t v_zero = vdupq_n_s16(0);
    const int16x8_t v_qa = vdupq_n_s16(NNUE_QA);
    int32x4_t v_sum = vdupq_n_s32(0);
    for (int i = 0; i < NNUE_H; i += 8) {
        int16x8_t a0 = vld1q_s16(stm + i);
        int16x8_t c0 = vmaxq_s16(v_zero, vminq_s16(a0, v_qa));
        int16x8_t p0 = vmulq_s16(c0, vld1q_s16(w0 + i));
        int32x4_t p0_lo = vmull_s16(vget_low_s16(p0), vget_low_s16(c0));
        int32x4_t p0_hi = vmull_s16(vget_high_s16(p0), vget_high_s16(c0));
        v_sum = vaddq_s32(v_sum, vpaddq_s32(p0_lo, p0_hi));

        int16x8_t a1 = vld1q_s16(nstm + i);
        int16x8_t c1 = vmaxq_s16(v_zero, vminq_s16(a1, v_qa));
        int16x8_t p1 = vmulq_s16(c1, vld1q_s16(w1 + i));
        int32x4_t p1_lo = vmull_s16(vget_low_s16(p1), vget_low_s16(c1));
        int32x4_t p1_hi = vmull_s16(vget_high_s16(p1), vget_high_s16(c1));
        v_sum = vaddq_s32(v_sum, vpaddq_s32(p1_lo, p1_hi));
    }
    sum = vaddvq_s32(v_sum);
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

    int64_t nn_out = (int64_t)(sum / NNUE_QA) + (int64_t)g_l1_b[bucket];
    int nn_score = (int)((nn_out * (int64_t)NNUE_SCALE) / (int64_t)(NNUE_QA * NNUE_QB));

    int64_t psqt_diff = (int64_t)acc->psqt[b->side][bucket] - (int64_t)acc->psqt[b->side ^ 1][bucket];
    int psqt_score = (int)((psqt_diff * (int64_t)(NNUE_SCALE / 2)) / (int64_t)NNUE_PSQT_Q);

    int score = nn_score + psqt_score;
    if (score > 15000) score = 15000;
    if (score < -15000) score = -15000;
    return score;
}
