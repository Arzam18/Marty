/*
 * train_nnue.cpp — Fast AVX2+FMA+OpenMP sparse CPU trainer for Marty v2 NNUE
 * Architecture: Factorized (768 x 10 -> 512) x 2 -> 8 SCReLU + Factorized King-Bucketed PSQT
 * Key features:
 *   - Material-initialized PSQT with 3x LR and zero weight decay (prevents hidden-layer bloat)
 *   - Piece-count balanced oversampling of opening/middlegame positions (np >= 18)
 *   - Warmup + cosine annealing AdamW (batch_size=8192 for high step count)
 *   - Stockfish-calibrated sigmoid scale (CP_SCALE=320) blended with WDL outcome
 *   - Exports compact binary .nnue ("MTY2") directly embeddable/loadable in Marty
 */
#include <immintrin.h>
#include <omp.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <vector>
#include <random>
#include <chrono>

extern "C" {
#include "training_format.h"
}

static constexpr int KB         = 10;
static constexpr int N_IN       = 768;
static constexpr int H          = 512;
static constexpr int OB         = 8;
static constexpr int QA         = 255;
static constexpr int QB         = 64;
static constexpr int PSQT_Q     = 1024;
static constexpr int SCALE      = 350;   /* calibrated half-cp export header */
static constexpr float CP_SCALE = 320.0f;

static constexpr uint8_t KING_BUCKET_MAP[64] = {
    0, 0, 1, 1,  1, 1, 0, 0,
    2, 2, 3, 3,  3, 3, 2, 2,
    4, 4, 5, 5,  5, 5, 4, 4,
    6, 6, 7, 7,  7, 7, 6, 6,
    8, 8, 8, 8,  8, 8, 8, 8,
    8, 8, 8, 8,  8, 8, 8, 8,
    9, 9, 9, 9,  9, 9, 9, 9,
    9, 9, 9, 9,  9, 9, 9, 9
};

struct MartyNnueHeader {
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
};

static inline int nnue_feat_from_nib(int persp, uint8_t nib, int sq, int flip) {
    int pt  = nib & 7;
    int col = (nib >= 8) ? (1 ^ persp) : persp;
    int s   = (persp == 0) ? (sq ^ flip) : ((sq ^ 56) ^ flip);
    return col * 384 + pt * 64 + s;
}

static inline float fast_sigmoid(float x) {
    if (x > 20.0f) return 1.0f;
    if (x < -20.0f) return 0.0f;
    return 1.0f / (1.0f + std::exp(-x));
}

static inline void avx_add_vec(float *dst, const float *a, const float *b) {
    for (int i = 0; i < H; i += 8) {
        __m256 x = _mm256_loadu_ps(dst + i);
        __m256 u = _mm256_loadu_ps(a + i);
        __m256 v = _mm256_loadu_ps(b + i);
        _mm256_storeu_ps(dst + i, _mm256_add_ps(x, _mm256_add_ps(u, v)));
    }
}

static inline void avx_add_inplace(float *dst, const float *src) {
    for (int i = 0; i < H; i += 8) {
        __m256 d = _mm256_loadu_ps(dst + i);
        __m256 a = _mm256_loadu_ps(src + i);
        _mm256_storeu_ps(dst + i, _mm256_add_ps(d, a));
    }
}

/* Factorized representation:
 * rows [0..KB-1]*N_IN = king-bucket residual weights
 * row  [KB]*N_IN      = shared king-independent weights
 */
static constexpr int FROWS = (KB + 1) * N_IN;

struct Model {
    std::vector<float> l0_w;   /* [FROWS * H] */
    std::vector<float> l0_b;   /* [H] */
    std::vector<float> l1_w;   /* [OB * 2 * H] */
    std::vector<float> l1_b;   /* [OB] */
    std::vector<float> psqt_w; /* [FROWS * OB] */

    /* AdamW state */
    std::vector<float> m_l0_w, v_l0_w;
    std::vector<float> m_l0_b, v_l0_b;
    std::vector<float> m_l1_w, v_l1_w;
    std::vector<float> m_l1_b, v_l1_b;
    std::vector<float> m_psqt, v_psqt;

    void init(uint64_t seed) {
        l0_w.assign((size_t)FROWS * H, 0.0f);
        l0_b.assign(H, 0.0f);
        l1_w.assign((size_t)OB * 2 * H, 0.0f);
        l1_b.assign(OB, 0.0f);
        psqt_w.assign((size_t)FROWS * OB, 0.0f);

        m_l0_w.assign(l0_w.size(), 0.0f); v_l0_w.assign(l0_w.size(), 0.0f);
        m_l0_b.assign(l0_b.size(), 0.0f); v_l0_b.assign(l0_b.size(), 0.0f);
        m_l1_w.assign(l1_w.size(), 0.0f); v_l1_w.assign(l1_w.size(), 0.0f);
        m_l1_b.assign(l1_b.size(), 0.0f); v_l1_b.assign(l1_b.size(), 0.0f);
        m_psqt.assign(psqt_w.size(), 0.0f); v_psqt.assign(psqt_w.size(), 0.0f);

        std::mt19937_64 rng(seed);
        std::normal_distribution<float> d_l0(0.0f, 1.0f / std::sqrt((float)N_IN));
        std::normal_distribution<float> d_l1(0.0f, 1.0f / std::sqrt((float)(2 * H)));

        /* Initialize shared L0 weights; bucket residuals start at 0 for clean factorization */
        for (int f = 0; f < N_IN; f++) {
            float *row = &l0_w[(size_t)(KB * N_IN + f) * H];
            for (int h = 0; h < H; h++) row[h] = d_l0(rng) * 0.5f;
        }
        for (size_t i = 0; i < l1_w.size(); i++) l1_w[i] = d_l1(rng) * 0.5f;

        /* Initialize shared PSQT to standard material values in logit units (cp / CP_SCALE)!
         * Because out += 0.5 * (psqt_stm - psqt_nstm) and each piece contributes +v to owner
         * and -v to opponent, setting own = +val/CP_SCALE and opp = -val/CP_SCALE yields
         * exact material difference in cp right from step 0!
         */
        static const float mat_cp[6] = { 95.0f, 315.0f, 335.0f, 520.0f, 980.0f, 0.0f };
        for (int col = 0; col < 2; col++) {
            float sign = (col == 0) ? 1.0f : -1.0f;
            for (int pt = 0; pt < 6; pt++) {
                float val = sign * (mat_cp[pt] / CP_SCALE);
                for (int sq = 0; sq < 64; sq++) {
                    int f = col * 384 + pt * 64 + sq;
                    float *prow = &psqt_w[(size_t)(KB * N_IN + f) * OB];
                    for (int ob = 0; ob < OB; ob++) prow[ob] = val;
                }
            }
        }
    }
};

struct ThreadGrad {
    std::vector<float> g_l0_w;
    std::vector<float> g_l0_b;
    std::vector<float> g_l1_w;
    std::vector<float> g_l1_b;
    std::vector<float> g_psqt;
    std::vector<uint8_t> touched;

    void init() {
        g_l0_w.assign((size_t)FROWS * H, 0.0f);
        g_l0_b.assign(H, 0.0f);
        g_l1_w.assign((size_t)OB * 2 * H, 0.0f);
        g_l1_b.assign(OB, 0.0f);
        g_psqt.assign((size_t)FROWS * OB, 0.0f);
        touched.assign(FROWS, 0);
    }
    void zero_touched() {
        for (int r = 0; r < FROWS; r++) {
            if (touched[r]) {
                std::memset(&g_l0_w[(size_t)r * H], 0, H * sizeof(float));
                std::memset(&g_psqt[(size_t)r * OB], 0, OB * sizeof(float));
                touched[r] = 0;
            }
        }
        std::memset(g_l0_b.data(), 0, g_l0_b.size() * sizeof(float));
        std::memset(g_l1_w.data(), 0, g_l1_w.size() * sizeof(float));
        std::memset(g_l1_b.data(), 0, g_l1_b.size() * sizeof(float));
    }
};

static inline void unpack_feats(const TrainingPos &p, int &kb_w, int &kb_b, int &ob,
                                int fw[32], int fb[32], int &nf) {
    int kw_rel = p.wk_sq;
    int kb_rel = p.bk_sq ^ 56;
    int flip_w = ((kw_rel & 7) >= 4) ? 7 : 0;
    int flip_b = ((kb_rel & 7) >= 4) ? 7 : 0;
    kb_w = KING_BUCKET_MAP[kw_rel];
    kb_b = KING_BUCKET_MAP[kb_rel];

    ob = ((int)p.npieces - 2) / 4;
    if (ob < 0) ob = 0;
    if (ob >= OB) ob = OB - 1;

    uint64_t t = p.occ;
    nf = 0;
    while (t && nf < 32) {
        int sq = __builtin_ctzll(t);
        t &= t - 1;
        uint8_t nib = ((nf & 1) == 0) ? (p.pcs[nf >> 1] & 0x0f) : (p.pcs[nf >> 1] >> 4);
        fw[nf] = nnue_feat_from_nib(0, nib, sq, flip_w);
        fb[nf] = nnue_feat_from_nib(1, nib, sq, flip_b);
        nf++;
    }
}

static void eval_val_metrics(const Model &mdl, const TrainingPos *data, size_t n, float lambda, int n_threads,
                             double &out_all, double &out_mg, double &out_eg) {
    double sum_all = 0.0, sum_mg = 0.0, sum_eg = 0.0;
    size_t cnt_mg = 0, cnt_eg = 0;
    #pragma omp parallel for num_threads(n_threads) reduction(+:sum_all,sum_mg,sum_eg,cnt_mg,cnt_eg) schedule(static)
    for (size_t i = 0; i < n; i++) {
        const TrainingPos &p = data[i];
        int kb_w, kb_b, ob, nf;
        int fw[32], fb[32];
        unpack_feats(p, kb_w, kb_b, ob, fw, fb, nf);

        alignas(32) float acc_w[H], acc_b[H];
        std::memcpy(acc_w, mdl.l0_b.data(), H * sizeof(float));
        std::memcpy(acc_b, mdl.l0_b.data(), H * sizeof(float));
        float psqt_w = 0.0f, psqt_b = 0.0f;

        const float *w_sh = &mdl.l0_w[(size_t)(KB * N_IN) * H];
        const float *w_kw = &mdl.l0_w[(size_t)(kb_w * N_IN) * H];
        const float *w_kb = &mdl.l0_w[(size_t)(kb_b * N_IN) * H];
        const float *p_sh = &mdl.psqt_w[(size_t)(KB * N_IN) * OB];
        const float *p_kw = &mdl.psqt_w[(size_t)(kb_w * N_IN) * OB];
        const float *p_kb = &mdl.psqt_w[(size_t)(kb_b * N_IN) * OB];

        for (int k = 0; k < nf; k++) {
            int fi = fw[k];
            avx_add_vec(acc_w, w_sh + (size_t)fi * H, w_kw + (size_t)fi * H);
            psqt_w += p_sh[(size_t)fi * OB + ob] + p_kw[(size_t)fi * OB + ob];
            int bi = fb[k];
            avx_add_vec(acc_b, w_sh + (size_t)bi * H, w_kb + (size_t)bi * H);
            psqt_b += p_sh[(size_t)bi * OB + ob] + p_kb[(size_t)bi * OB + ob];
        }

        const float *stm_acc  = (p.stm == 0) ? acc_w : acc_b;
        const float *nstm_acc = (p.stm == 0) ? acc_b : acc_w;
        const float *w0 = &mdl.l1_w[(size_t)(ob * 2 + 0) * H];
        const float *w1 = &mdl.l1_w[(size_t)(ob * 2 + 1) * H];

        __m256 v_zero = _mm256_setzero_ps();
        __m256 v_one  = _mm256_set1_ps(1.0f);
        __m256 v_sum  = _mm256_setzero_ps();
        for (int h = 0; h < H; h += 8) {
            __m256 a0 = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(stm_acc + h), v_zero), v_one);
            v_sum = _mm256_fmadd_ps(_mm256_mul_ps(a0, a0), _mm256_loadu_ps(w0 + h), v_sum);

            __m256 a1 = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(nstm_acc + h), v_zero), v_one);
            v_sum = _mm256_fmadd_ps(_mm256_mul_ps(a1, a1), _mm256_loadu_ps(w1 + h), v_sum);
        }
        alignas(32) float tmp[8];
        _mm256_store_ps(tmp, v_sum);
        float nn_out = tmp[0]+tmp[1]+tmp[2]+tmp[3]+tmp[4]+tmp[5]+tmp[6]+tmp[7] + mdl.l1_b[ob];
        float psqt_diff = (p.stm == 0) ? (psqt_w - psqt_b) : (psqt_b - psqt_w);
        float out = nn_out + 0.5f * psqt_diff;

        float pred = fast_sigmoid(out);
        float stm_cp = (p.stm == 0) ? (float)p.score : -(float)p.score;
        float t_sc = fast_sigmoid(stm_cp / CP_SCALE);
        float t_wdl = (p.stm == 0) ? (p.wdl * 0.5f) : ((2 - p.wdl) * 0.5f);
        float target = lambda * t_sc + (1.0f - lambda) * t_wdl;
        float diff = pred - target;
        double l2 = (double)(diff * diff);
        sum_all += l2;
        if (p.npieces >= 20) { sum_mg += l2; cnt_mg++; }
        else { sum_eg += l2; cnt_eg++; }
    }
    out_all = sum_all / (double)n;
    out_mg  = cnt_mg ? (sum_mg / (double)cnt_mg) : 0.0;
    out_eg  = cnt_eg ? (sum_eg / (double)cnt_eg) : 0.0;
}

static void export_nnue(const Model &mdl, const char *out_path) {
    MartyNnueHeader hdr;
    std::memcpy(hdr.magic, "MTY2", 4);
    hdr.version  = 2;
    hdr.kbuckets = KB;
    hdr.n_in     = N_IN;
    hdr.n_h      = H;
    hdr.obuckets = OB;
    hdr.qa       = QA;
    hdr.qb       = QB;
    hdr.psqt_q   = PSQT_Q;
    hdr.scale    = SCALE;

    std::vector<int16_t> q_l0_w((size_t)KB * N_IN * H);
    std::vector<int16_t> q_l0_b(H);
    std::vector<int16_t> q_l1_w((size_t)OB * 2 * H);
    std::vector<int32_t> q_l1_b(OB);
    std::vector<int16_t> q_psqt((size_t)KB * N_IN * OB);

    int clip_l0 = 0, clip_l1 = 0, clip_psqt = 0;
    for (int kb = 0; kb < KB; kb++) {
        for (int f = 0; f < N_IN; f++) {
            const float *ws = &mdl.l0_w[(size_t)(KB * N_IN + f) * H];
            const float *wb = &mdl.l0_w[(size_t)(kb * N_IN + f) * H];
            int16_t *dst = &q_l0_w[(size_t)(kb * N_IN + f) * H];
            for (int h = 0; h < H; h++) {
                float v = ws[h] + wb[h];
                int q = (int)std::lround(v * (float)QA);
                if (q > 32767) { q = 32767; clip_l0++; }
                if (q < -32768) { q = -32768; clip_l0++; }
                dst[h] = (int16_t)q;
            }
            const float *ps = &mdl.psqt_w[(size_t)(KB * N_IN + f) * OB];
            const float *pb = &mdl.psqt_w[(size_t)(kb * N_IN + f) * OB];
            int16_t *pdst = &q_psqt[(size_t)(kb * N_IN + f) * OB];
            for (int ob = 0; ob < OB; ob++) {
                float v = ps[ob] + pb[ob];
                int q = (int)std::lround(v * (float)PSQT_Q);
                if (q > 32767) { q = 32767; clip_psqt++; }
                if (q < -32768) { q = -32768; clip_psqt++; }
                pdst[ob] = (int16_t)q;
            }
        }
    }
    for (int h = 0; h < H; h++) {
        int q = (int)std::lround(mdl.l0_b[h] * (float)QA);
        if (q > 32767) q = 32767;
        if (q < -32768) q = -32768;
        q_l0_b[h] = (int16_t)q;
    }
    for (size_t i = 0; i < mdl.l1_w.size(); i++) {
        int q = (int)std::lround(mdl.l1_w[i] * (float)QB);
        if (q > 127) { q = 127; clip_l1++; }
        if (q < -127) { q = -127; clip_l1++; }
        q_l1_w[i] = (int16_t)q;
    }
    for (int ob = 0; ob < OB; ob++) {
        q_l1_b[ob] = (int32_t)std::lround(mdl.l1_b[ob] * (float)(QA * QB));
    }

    FILE *fp = std::fopen(out_path, "wb");
    if (!fp) { std::perror("fopen export"); return; }
    std::fwrite(&hdr, sizeof(hdr), 1, fp);
    std::fwrite(q_l0_w.data(), sizeof(int16_t), q_l0_w.size(), fp);
    std::fwrite(q_l0_b.data(), sizeof(int16_t), q_l0_b.size(), fp);
    std::fwrite(q_l1_w.data(), sizeof(int16_t), q_l1_w.size(), fp);
    std::fwrite(q_l1_b.data(), sizeof(int32_t), q_l1_b.size(), fp);
    std::fwrite(q_psqt.data(), sizeof(int16_t), q_psqt.size(), fp);
    std::fclose(fp);
    std::printf("  Exported %s (clip_l0=%d, clip_l1=%d, clip_psqt=%d)\n", out_path, clip_l0, clip_l1, clip_psqt);
}

int main(int argc, char **argv) {
    if (argc < 5) {
        std::fprintf(stderr, "Usage: %s <out.nnue> <epochs> <threads> <lambda> <lr> <data1.bin> [data2.bin ...]\n", argv[0]);
        return 1;
    }
    const char *out_path = argv[1];
    int epochs    = std::atoi(argv[2]);
    int n_threads = std::atoi(argv[3]);
    float lambda  = (float)std::atof(argv[4]);
    float lr_max  = (argc >= 6) ? (float)std::atof(argv[5]) : 0.0012f;
    float lr_min  = lr_max * 0.02f;
    int first_file = (argc >= 7) ? 6 : 5;
    if (argc == 6) {
        /* Fallback: allow <out.nnue> <epochs> <threads> <lambda> <data1.bin> */
        lr_max = 0.0012f; lr_min = lr_max * 0.02f; first_file = 5;
    }
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 20) n_threads = 20;

    std::vector<TrainingPos> dataset;
    for (int ai = first_file; ai < argc; ai++) {
        FILE *fp = std::fopen(argv[ai], "rb");
        if (!fp) { std::perror(argv[ai]); return 1; }
        std::fseek(fp, 0, SEEK_END);
        size_t fbytes = (size_t)std::ftell(fp);
        std::fseek(fp, 0, SEEK_SET);
        size_t cnt = fbytes / sizeof(TrainingPos);
        size_t old_sz = dataset.size();
        dataset.resize(old_sz + cnt);
        if (std::fread(dataset.data() + old_sz, sizeof(TrainingPos), cnt, fp) != cnt) {
            std::fprintf(stderr, "short read on %s\n", argv[ai]); return 1;
        }
        std::fclose(fp);
        std::printf("Loaded %zu records from %s\n", cnt, argv[ai]);
    }
    size_t total_n = dataset.size();
    size_t val_n = std::min<size_t>(200000, total_n / 50);
    if (val_n < 1000 && total_n > 2000) val_n = total_n / 10;
    size_t train_n = total_n - val_n;

    /* Build piece-count-rebalanced training index vector:
     * Keep 100% of opening/middlegame (np >= 18), and cap endgame (np < 18) to <= 45% of train set
     * so OB=5,6,7 are never starved by long drawn endgames!
     */
    std::vector<uint32_t> perm;
    perm.reserve(train_n);
    size_t n_mg = 0, n_eg = 0;
    for (size_t i = 0; i < train_n; i++) {
        if (dataset[i].npieces >= 18) n_mg++;
        else n_eg++;
    }
    double eg_keep_prob = 1.0;
    if (n_mg > 0 && n_eg > (size_t)(n_mg * 0.70)) {
        eg_keep_prob = ((double)n_mg * 0.70) / (double)n_eg;
    }
    std::mt19937_64 filt_rng(1337);
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    size_t kept_mg = 0, kept_eg = 0;
    for (size_t i = 0; i < train_n; i++) {
        if (dataset[i].npieces >= 18) {
            perm.push_back((uint32_t)i);
            kept_mg++;
        } else if (u01(filt_rng) < eg_keep_prob) {
            perm.push_back((uint32_t)i);
            kept_eg++;
        }
    }
    size_t eff_train_n = perm.size();

    std::printf("train_nnue: total=%zu | train_raw=%zu (mg=%zu, eg=%zu) -> balanced=%zu (mg=%zu, eg=%zu, eg_keep=%.2f) | val=%zu\n",
                total_n, train_n, n_mg, n_eg, eff_train_n, kept_mg, kept_eg, eg_keep_prob, val_n);
    std::printf("arch=(768x%d->%d)x2->%d SCReLU+PSQT(mat-init) | CP_SCALE=%.0f | epochs=%d threads=%d lambda=%.2f lr=%.4f\n",
                KB, H, OB, CP_SCALE, epochs, n_threads, lambda, lr_max);
    std::fflush(stdout);

    Model mdl;
    mdl.init(20261128ULL);

    std::vector<ThreadGrad> tgrads(n_threads);
    for (int t = 0; t < n_threads; t++) tgrads[t].init();

    const size_t batch_size = 8192;
    const size_t n_batches = (eff_train_n + batch_size - 1) / batch_size;
    const size_t total_steps = (size_t)epochs * n_batches;
    const size_t warmup_steps = std::min<size_t>(500, total_steps / 10);
    const float beta1 = 0.9f, beta2 = 0.999f, eps = 1e-8f, wd = 2e-4f;
    size_t step = 0;
    double best_val = 1e9;

    std::mt19937_64 shuf_rng(42);
    auto t_start = std::chrono::steady_clock::now();

    for (int ep = 1; ep <= epochs; ep++) {
        auto ep_t0 = std::chrono::steady_clock::now();
        std::shuffle(perm.begin(), perm.end(), shuf_rng);

        double ep_loss = 0.0;
        for (size_t b_idx = 0; b_idx < n_batches; b_idx++) {
            size_t b_start = b_idx * batch_size;
            size_t b_end   = std::min(b_start + batch_size, eff_train_n);
            size_t b_len   = b_end - b_start;
            float inv_b    = 1.0f / (float)b_len;

            #pragma omp parallel num_threads(n_threads) reduction(+:ep_loss)
            {
                int tid = omp_get_thread_num();
                ThreadGrad &tg = tgrads[tid];
                tg.zero_touched();

                #pragma omp for schedule(static)
                for (size_t ii = b_start; ii < b_end; ii++) {
                    const TrainingPos &p = dataset[perm[ii]];
                    int kb_w, kb_b, ob, nf;
                    int fw[32], fb[32];
                    unpack_feats(p, kb_w, kb_b, ob, fw, fb, nf);

                    alignas(32) float acc_w[H], acc_b[H];
                    std::memcpy(acc_w, mdl.l0_b.data(), H * sizeof(float));
                    std::memcpy(acc_b, mdl.l0_b.data(), H * sizeof(float));
                    float psqt_w = 0.0f, psqt_b = 0.0f;

                    const float *w_sh = &mdl.l0_w[(size_t)(KB * N_IN) * H];
                    const float *w_kw = &mdl.l0_w[(size_t)(kb_w * N_IN) * H];
                    const float *w_kb = &mdl.l0_w[(size_t)(kb_b * N_IN) * H];
                    const float *p_sh = &mdl.psqt_w[(size_t)(KB * N_IN) * OB];
                    const float *p_kw = &mdl.psqt_w[(size_t)(kb_w * N_IN) * OB];
                    const float *p_kb = &mdl.psqt_w[(size_t)(kb_b * N_IN) * OB];

                    for (int k = 0; k < nf; k++) {
                        int fi = fw[k];
                        avx_add_vec(acc_w, w_sh + (size_t)fi * H, w_kw + (size_t)fi * H);
                        psqt_w += p_sh[(size_t)fi * OB + ob] + p_kw[(size_t)fi * OB + ob];
                        int bi = fb[k];
                        avx_add_vec(acc_b, w_sh + (size_t)bi * H, w_kb + (size_t)bi * H);
                        psqt_b += p_sh[(size_t)bi * OB + ob] + p_kb[(size_t)bi * OB + ob];
                    }

                    const float *stm_acc  = (p.stm == 0) ? acc_w : acc_b;
                    const float *nstm_acc = (p.stm == 0) ? acc_b : acc_w;
                    const float *w0 = &mdl.l1_w[(size_t)(ob * 2 + 0) * H];
                    const float *w1 = &mdl.l1_w[(size_t)(ob * 2 + 1) * H];

                    alignas(32) float c0[H], c1[H];
                    __m256 v_zero = _mm256_setzero_ps();
                    __m256 v_one  = _mm256_set1_ps(1.0f);
                    __m256 v_sum  = _mm256_setzero_ps();
                    for (int h = 0; h < H; h += 8) {
                        __m256 a0 = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(stm_acc + h), v_zero), v_one);
                        _mm256_store_ps(c0 + h, a0);
                        v_sum = _mm256_fmadd_ps(_mm256_mul_ps(a0, a0), _mm256_loadu_ps(w0 + h), v_sum);

                        __m256 a1 = _mm256_min_ps(_mm256_max_ps(_mm256_loadu_ps(nstm_acc + h), v_zero), v_one);
                        _mm256_store_ps(c1 + h, a1);
                        v_sum = _mm256_fmadd_ps(_mm256_mul_ps(a1, a1), _mm256_loadu_ps(w1 + h), v_sum);
                    }
                    alignas(32) float tmp[8];
                    _mm256_store_ps(tmp, v_sum);
                    float nn_out = tmp[0]+tmp[1]+tmp[2]+tmp[3]+tmp[4]+tmp[5]+tmp[6]+tmp[7] + mdl.l1_b[ob];
                    float psqt_diff = (p.stm == 0) ? (psqt_w - psqt_b) : (psqt_b - psqt_w);
                    float out = nn_out + 0.5f * psqt_diff;

                    float pred = fast_sigmoid(out);
                    float stm_cp = (p.stm == 0) ? (float)p.score : -(float)p.score;
                    float t_sc = fast_sigmoid(stm_cp / CP_SCALE);
                    float t_wdl = (p.stm == 0) ? (p.wdl * 0.5f) : ((2 - p.wdl) * 0.5f);
                    float target = lambda * t_sc + (1.0f - lambda) * t_wdl;
                    float err = pred - target;
                    ep_loss += (double)(err * err);

                    float g_out = 2.0f * err * pred * (1.0f - pred) * inv_b;
                    tg.g_l1_b[ob] += g_out;

                    float *gw0 = &tg.g_l1_w[(size_t)(ob * 2 + 0) * H];
                    float *gw1 = &tg.g_l1_w[(size_t)(ob * 2 + 1) * H];
                    alignas(32) float d_stm[H], d_nstm[H];

                    __m256 vg = _mm256_set1_ps(g_out);
                    __m256 v2g = _mm256_set1_ps(2.0f * g_out);
                    for (int h = 0; h < H; h += 8) {
                        __m256 vc0 = _mm256_load_ps(c0 + h);
                        __m256 vc1 = _mm256_load_ps(c1 + h);
                        __m256 vw0 = _mm256_loadu_ps(w0 + h);
                        __m256 vw1 = _mm256_loadu_ps(w1 + h);
                        _mm256_storeu_ps(gw0 + h, _mm256_fmadd_ps(_mm256_mul_ps(vc0, vc0), vg, _mm256_loadu_ps(gw0 + h)));
                        _mm256_storeu_ps(gw1 + h, _mm256_fmadd_ps(_mm256_mul_ps(vc1, vc1), vg, _mm256_loadu_ps(gw1 + h)));

                        __m256 raw0 = _mm256_loadu_ps(stm_acc + h);
                        __m256 m0 = _mm256_and_ps(_mm256_cmp_ps(raw0, v_zero, _CMP_GT_OQ), _mm256_cmp_ps(raw0, v_one, _CMP_LT_OQ));
                        __m256 ds0 = _mm256_and_ps(_mm256_mul_ps(_mm256_mul_ps(vc0, vw0), v2g), m0);
                        _mm256_store_ps(d_stm + h, ds0);

                        __m256 raw1 = _mm256_loadu_ps(nstm_acc + h);
                        __m256 m1 = _mm256_and_ps(_mm256_cmp_ps(raw1, v_zero, _CMP_GT_OQ), _mm256_cmp_ps(raw1, v_one, _CMP_LT_OQ));
                        __m256 ds1 = _mm256_and_ps(_mm256_mul_ps(_mm256_mul_ps(vc1, vw1), v2g), m1);
                        _mm256_store_ps(d_nstm + h, ds1);
                    }

                    const float *dw = (p.stm == 0) ? d_stm : d_nstm;
                    const float *db = (p.stm == 0) ? d_nstm : d_stm;
                    float gp_w = (p.stm == 0) ? (0.5f * g_out) : (-0.5f * g_out);
                    float gp_b = -gp_w;

                    avx_add_inplace(tg.g_l0_b.data(), dw);
                    avx_add_inplace(tg.g_l0_b.data(), db);

                    float *gl0_sh = &tg.g_l0_w[(size_t)(KB * N_IN) * H];
                    float *gl0_kw = &tg.g_l0_w[(size_t)(kb_w * N_IN) * H];
                    float *gl0_kb = &tg.g_l0_w[(size_t)(kb_b * N_IN) * H];
                    float *gp_sh  = &tg.g_psqt[(size_t)(KB * N_IN) * OB];
                    float *gp_kw  = &tg.g_psqt[(size_t)(kb_w * N_IN) * OB];
                    float *gp_kb  = &tg.g_psqt[(size_t)(kb_b * N_IN) * OB];

                    for (int k = 0; k < nf; k++) {
                        int fi = fw[k];
                        avx_add_inplace(gl0_sh + (size_t)fi * H, dw);
                        avx_add_inplace(gl0_kw + (size_t)fi * H, dw);
                        gp_sh[(size_t)fi * OB + ob] += gp_w;
                        gp_kw[(size_t)fi * OB + ob] += gp_w;
                        tg.touched[KB * N_IN + fi] = 1;
                        tg.touched[kb_w * N_IN + fi] = 1;

                        int bi = fb[k];
                        avx_add_inplace(gl0_sh + (size_t)bi * H, db);
                        avx_add_inplace(gl0_kb + (size_t)bi * H, db);
                        gp_sh[(size_t)bi * OB + ob] += gp_b;
                        gp_kb[(size_t)bi * OB + ob] += gp_b;
                        tg.touched[KB * N_IN + bi] = 1;
                        tg.touched[kb_b * N_IN + bi] = 1;
                    }
                }
            }

            /* Warmup + Cosine LR schedule + AVX2 AdamW */
            step++;
            float lr;
            if (step <= warmup_steps) {
                lr = lr_max * ((float)step / (float)warmup_steps);
            } else {
                float progress = (float)(step - warmup_steps) / (float)std::max<size_t>(1, total_steps - warmup_steps);
                lr = lr_min + 0.5f * (lr_max - lr_min) * (1.0f + std::cos(3.14159265f * progress));
            }
            float bc1 = 1.0f - std::pow(beta1, (float)step);
            float bc2 = 1.0f - std::pow(beta2, (float)step);
            float step_lr = lr / bc1;
            float psqt_lr = (3.0f * lr) / bc1;
            float inv_bc2 = 1.0f / bc2;
            float decay   = 1.0f - lr * wd;

            __m256 v_b1     = _mm256_set1_ps(beta1);
            __m256 v_1mb1   = _mm256_set1_ps(1.0f - beta1);
            __m256 v_b2     = _mm256_set1_ps(beta2);
            __m256 v_1mb2   = _mm256_set1_ps(1.0f - beta2);
            __m256 v_slr    = _mm256_set1_ps(step_lr);
            __m256 v_ibc2   = _mm256_set1_ps(inv_bc2);
            __m256 v_eps    = _mm256_set1_ps(eps);
            __m256 v_dec    = _mm256_set1_ps(decay);
            __m256 v_cmax   = _mm256_set1_ps(2.5f);
            __m256 v_cmin   = _mm256_set1_ps(-2.5f);

            #pragma omp parallel for num_threads(n_threads) schedule(dynamic, 32)
            for (int r = 0; r < FROWS; r++) {
                int active_t[20];
                int nt = 0;
                for (int t = 0; t < n_threads; t++) {
                    if (tgrads[t].touched[r]) active_t[nt++] = t;
                }
                if (nt == 0) continue;

                size_t base = (size_t)r * H;
                float *w_ptr = &mdl.l0_w[base];
                float *m_ptr = &mdl.m_l0_w[base];
                float *v_ptr = &mdl.v_l0_w[base];
                for (int h = 0; h < H; h += 8) {
                    __m256 vg = _mm256_loadu_ps(&tgrads[active_t[0]].g_l0_w[base + h]);
                    for (int k = 1; k < nt; k++) {
                        vg = _mm256_add_ps(vg, _mm256_loadu_ps(&tgrads[active_t[k]].g_l0_w[base + h]));
                    }
                    __m256 vm = _mm256_fmadd_ps(v_b1, _mm256_loadu_ps(m_ptr + h), _mm256_mul_ps(v_1mb1, vg));
                    __m256 vv = _mm256_fmadd_ps(v_b2, _mm256_loadu_ps(v_ptr + h), _mm256_mul_ps(v_1mb2, _mm256_mul_ps(vg, vg)));
                    _mm256_storeu_ps(m_ptr + h, vm);
                    _mm256_storeu_ps(v_ptr + h, vv);
                    __m256 denom = _mm256_add_ps(_mm256_sqrt_ps(_mm256_mul_ps(vv, v_ibc2)), v_eps);
                    __m256 vw = _mm256_sub_ps(_mm256_mul_ps(_mm256_loadu_ps(w_ptr + h), v_dec), _mm256_div_ps(_mm256_mul_ps(v_slr, vm), denom));
                    vw = _mm256_min_ps(_mm256_max_ps(vw, v_cmin), v_cmax);
                    _mm256_storeu_ps(w_ptr + h, vw);
                }
                size_t pbase = (size_t)r * OB;
                for (int ob = 0; ob < OB; ob++) {
                    float g = 0.0f;
                    for (int k = 0; k < nt; k++) g += tgrads[active_t[k]].g_psqt[pbase + ob];
                    if (g == 0.0f && mdl.m_psqt[pbase + ob] == 0.0f) continue;
                    float m = beta1 * mdl.m_psqt[pbase + ob] + (1.0f - beta1) * g;
                    float v = beta2 * mdl.v_psqt[pbase + ob] + (1.0f - beta2) * g * g;
                    mdl.m_psqt[pbase + ob] = m;
                    mdl.v_psqt[pbase + ob] = v;
                    /* Zero weight decay on PSQT so material weights stay clean! */
                    float w = mdl.psqt_w[pbase + ob] - psqt_lr * m / (std::sqrt(v * inv_bc2) + eps);
                    if (w > 12.0f) w = 12.0f;
                    if (w < -12.0f) w = -12.0f;
                    mdl.psqt_w[pbase + ob] = w;
                }
            }

            /* L0_B */
            for (int h = 0; h < H; h++) {
                float g = 0.0f;
                for (int t = 0; t < n_threads; t++) g += tgrads[t].g_l0_b[h];
                float m = beta1 * mdl.m_l0_b[h] + (1.0f - beta1) * g;
                float v = beta2 * mdl.v_l0_b[h] + (1.0f - beta2) * g * g;
                mdl.m_l0_b[h] = m; mdl.v_l0_b[h] = v;
                mdl.l0_b[h] -= step_lr * m / (std::sqrt(v * inv_bc2) + eps);
            }
            /* L1_W */
            for (size_t i = 0; i < mdl.l1_w.size(); i++) {
                float g = 0.0f;
                for (int t = 0; t < n_threads; t++) g += tgrads[t].g_l1_w[i];
                float m = beta1 * mdl.m_l1_w[i] + (1.0f - beta1) * g;
                float v = beta2 * mdl.v_l1_w[i] + (1.0f - beta2) * g * g;
                mdl.m_l1_w[i] = m; mdl.v_l1_w[i] = v;
                float w = mdl.l1_w[i] * (1.0f - lr * wd) - step_lr * m / (std::sqrt(v * inv_bc2) + eps);
                if (w > 1.98f) w = 1.98f;
                if (w < -1.98f) w = -1.98f;
                mdl.l1_w[i] = w;
            }
            /* L1_B */
            for (int ob = 0; ob < OB; ob++) {
                float g = 0.0f;
                for (int t = 0; t < n_threads; t++) g += tgrads[t].g_l1_b[ob];
                float m = beta1 * mdl.m_l1_b[ob] + (1.0f - beta1) * g;
                float v = beta2 * mdl.v_l1_b[ob] + (1.0f - beta2) * g * g;
                mdl.m_l1_b[ob] = m; mdl.v_l1_b[ob] = v;
                mdl.l1_b[ob] -= step_lr * m / (std::sqrt(v * inv_bc2) + eps);
            }
        }

        double train_mse = ep_loss / (double)eff_train_n;
        double val_all = 0.0, val_mg = 0.0, val_eg = 0.0;
        eval_val_metrics(mdl, dataset.data() + train_n, val_n, lambda, n_threads, val_all, val_mg, val_eg);
        auto ep_t1 = std::chrono::steady_clock::now();
        double ep_s = std::chrono::duration<double>(ep_t1 - ep_t0).count();
        double tot_s = std::chrono::duration<double>(ep_t1 - t_start).count();
        double val_score = 0.65 * val_mg + 0.35 * val_eg; /* prioritize middlegame generalization */
        std::printf("Epoch %2d/%2d | train=%.6f val=%.6f (MG=%.6f EG=%.6f) | steps=%zu | %.1fs (%.0f pos/s, tot %.0fs)\n",
                    ep, epochs, train_mse, val_all, val_mg, val_eg, step, ep_s, (double)eff_train_n / ep_s, tot_s);
        std::fflush(stdout);

        if (val_score < best_val) {
            best_val = val_score;
            export_nnue(mdl, out_path);
        }
    }

    std::printf("Training complete. Best weighted val_MSE=%.6f -> %s\n", best_val, out_path);
    return 0;
}
