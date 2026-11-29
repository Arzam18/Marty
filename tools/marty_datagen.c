/*
 * marty_datagen.c — High-speed multithreaded self-play data generator for Marty NNUE
 * Generates diverse quiet positions with search scores + final game WDL outcomes
 * directly into compact 32-byte TrainingPos binary records.
 */
#define _POSIX_C_SOURCE 200809L
#include "../source/marty.h"
#include "../source/bitboard.h"
#include "../source/tables.h"
#include "training_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>

#define LOCAL_TT_SIZE (1 << 16) /* 65536 entries (~1 MB per thread, zero lock contention) */
#define LOCAL_TT_MASK (LOCAL_TT_SIZE - 1)
#define MAX_BOOK_FENS 65536
#define MAX_GAME_SAMPLES 512

typedef struct {
    uint64_t key;
    int16_t  score;
    uint8_t  from;
    uint8_t  to;
    uint8_t  piece_spec;
    int8_t   depth;
    uint8_t  bound;
    uint8_t  pad;
} LocalTT;

typedef struct {
    uint64_t rng;
    uint64_t nodes;
    uint64_t max_nodes;
    int      stop;
    LocalTT *tt;
    Move     killers[64][2];
    int16_t  hist[14][64];
    Move     best_move;
    int      best_score;
} DgSearch;

static inline uint64_t xorshift64(uint64_t *s) {
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (*s = x);
}

static inline bool same_mv(Move a, Move b) {
    return a.from == b.from && a.to == b.to && MOVE_SPEC(a) == MOVE_SPEC(b);
}

static int dg_qsearch(Board *b, const EngineSettings *cfg, DgSearch *st, int alpha, int beta, int ply) {
    st->nodes++;
    if (st->nodes >= st->max_nodes) { st->stop = 1; return 0; }
    if (ply >= 62) return evaluate(b, cfg);

    bool in_chk = in_check(b, b->side);
    int stand_pat = -INF_SCORE;
    if (!in_chk) {
        stand_pat = evaluate(b, cfg);
        if (stand_pat >= beta) return stand_pat;
        if (stand_pat > alpha) alpha = stand_pat;
    }

    Move moves[MAX_MOVES];
    int n = in_chk ? gen_pseudo_moves(b, moves) : gen_pseudo_captures(b, moves);
    for (int i = 0; i < n; i++) {
        if (MOVE_IS_CAP(moves[i])) {
            uint8_t vic = (MOVE_SPEC(moves[i]) == SPEC_EP) ? WP : b->squares[moves[i].to];
            moves[i].sort_score = 100000 + piece_val[vic] * 16 - piece_val[MOVE_PIECE(moves[i])];
        } else {
            moves[i].sort_score = 0;
        }
    }

    int legal = 0;
    for (int i = 0; i < n; i++) {
        int best = i;
        for (int j = i + 1; j < n; j++) {
            if (moves[j].sort_score > moves[best].sort_score) best = j;
        }
        if (best != i) { Move t = moves[i]; moves[i] = moves[best]; moves[best] = t; }
        Move m = moves[i];
        if (!in_chk && MOVE_IS_CAP(m) && MOVE_SPEC(m) == SPEC_NONE) {
            if (stand_pat + piece_val[b->squares[m.to]] + 360 < alpha) continue;
        }
        if (!make_move(b, m)) continue;
        legal++;
        int sc = -dg_qsearch(b, cfg, st, -beta, -alpha, ply + 1);
        unmake_move(b, m);
        if (st->stop) return 0;
        if (sc >= beta) return sc;
        if (sc > alpha) alpha = sc;
    }
    if (in_chk && legal == 0) return -MATE_SCORE + ply;
    return alpha;
}

static int dg_ab(Board *b, const EngineSettings *cfg, DgSearch *st, int depth, int alpha, int beta, int ply, bool allow_null) {
    if (ply > 0) {
        int reps = count_repetitions(b);
        if (b->halfmove >= 100 || reps >= 2 || (ply >= 2 && reps >= 1)) return 0;
    }
    bool in_chk = in_check(b, b->side);
    if (in_chk && ply < 48) depth++;
    if (depth <= 0) return dg_qsearch(b, cfg, st, alpha, beta, ply);

    st->nodes++;
    if (st->nodes >= st->max_nodes) { st->stop = 1; return 0; }
    if (ply >= 62) return evaluate(b, cfg);

    if (ply > 0 && cfg->use_tb && b->total_pieces <= 4) {
        int tb_sc = 0;
        if (tb_probe(b, ply, &tb_sc)) return tb_sc;
    }

    bool is_pv = (beta - alpha > 1);
    LocalTT *tte = &st->tt[b->hash & LOCAL_TT_MASK];
    Move tt_mv = {0};
    if (tte->key == b->hash && tte->bound != TT_NONE) {
        tt_mv.from = tte->from;
        tt_mv.to = tte->to;
        tt_mv.piece_spec = tte->piece_spec;
        if (ply > 0 && !is_pv && tte->depth >= depth && b->halfmove < 90) {
            int sc = tte->score;
            if (sc > MATE_SCORE - 500) sc -= ply;
            else if (sc < -MATE_SCORE + 500) sc += ply;
            if (tte->bound == TT_EXACT || (tte->bound == TT_LOWER && sc >= beta) || (tte->bound == TT_UPPER && sc <= alpha)) {
                return sc;
            }
        }
    }

    int own_mat = (b->side == WHITE) ? b->w_mat : b->b_mat;
    int static_eval = INF_SCORE;
    if (!in_chk && !is_pv) {
        static_eval = evaluate(b, cfg);
        /* RFP */
        if (depth <= 6 && own_mat > 0 && beta < MATE_SCORE - 500 && beta > -MATE_SCORE + 500) {
            if (static_eval - 150 * depth >= beta) return static_eval - 150 * depth;
        }
        /* NMP */
        if (allow_null && depth >= 3 && own_mat > 700 && static_eval >= beta && beta < MATE_SCORE - 500) {
            int R = 3 + depth / 3;
            make_null_move(b);
            int nsc = -dg_ab(b, cfg, st, depth - 1 - R, -beta, -beta + 1, ply + 1, false);
            unmake_null_move(b);
            if (st->stop) return 0;
            if (nsc >= beta) return (nsc >= MATE_SCORE - 500) ? beta : nsc;
        }
    }

    Move moves[MAX_MOVES];
    int n = gen_pseudo_moves(b, moves);
    for (int i = 0; i < n; i++) {
        Move *m = &moves[i];
        if (tt_mv.piece_spec && same_mv(*m, tt_mv)) m->sort_score = 2000000;
        else if (MOVE_IS_CAP(*m)) {
            uint8_t vic = (MOVE_SPEC(*m) == SPEC_EP) ? WP : b->squares[m->to];
            m->sort_score = 1000000 + piece_val[vic] * 16 - piece_val[MOVE_PIECE(*m)];
        } else if (MOVE_SPEC(*m) >= SPEC_PROMO_N && MOVE_SPEC(*m) <= SPEC_PROMO_Q) {
            m->sort_score = 900000 + MOVE_SPEC(*m);
        } else if (same_mv(*m, st->killers[ply][0])) m->sort_score = 500000;
        else if (same_mv(*m, st->killers[ply][1])) m->sort_score = 490000;
        else m->sort_score = st->hist[MOVE_PIECE(*m)][m->to];
    }

    int orig_alpha = alpha;
    int best_sc = -INF_SCORE;
    Move best_mv = {0};
    int legal = 0;

    for (int i = 0; i < n; i++) {
        int bi = i;
        for (int j = i + 1; j < n; j++) {
            if (moves[j].sort_score > moves[bi].sort_score) bi = j;
        }
        if (bi != i) { Move t = moves[i]; moves[i] = moves[bi]; moves[bi] = t; }
        Move m = moves[i];
        bool is_quiet = !MOVE_IS_CAP(m) && MOVE_SPEC(m) < SPEC_PROMO_N;

        if (!is_pv && !in_chk && legal > 1 && is_quiet && depth <= 5 && own_mat > 0) {
            if (legal > 3 + depth * depth) continue;
            if (static_eval + 180 + 160 * depth <= alpha) continue;
        }

        if (!make_move(b, m)) continue;
        legal++;

        int sc;
        if (legal == 1) {
            sc = -dg_ab(b, cfg, st, depth - 1, -beta, -alpha, ply + 1, true);
        } else {
            int red = 0;
            if (depth >= 3 && legal >= 3 && is_quiet && !in_chk) {
                red = 1 + (depth >= 6 ? 1 : 0) + (legal >= 8 ? 1 : 0);
                if (red > depth - 2) red = depth - 2;
                if (red < 0) red = 0;
            }
            sc = -dg_ab(b, cfg, st, depth - 1 - red, -alpha - 1, -alpha, ply + 1, true);
            if (!st->stop && red > 0 && sc > alpha) {
                sc = -dg_ab(b, cfg, st, depth - 1, -alpha - 1, -alpha, ply + 1, true);
            }
            if (!st->stop && sc > alpha && sc < beta) {
                sc = -dg_ab(b, cfg, st, depth - 1, -beta, -alpha, ply + 1, true);
            }
        }
        unmake_move(b, m);
        if (st->stop) return 0;

        if (sc > best_sc) {
            best_sc = sc;
            best_mv = m;
            if (sc > alpha) {
                alpha = sc;
                if (ply == 0) {
                    st->best_move = m;
                    st->best_score = sc;
                }
                if (alpha >= beta) {
                    if (is_quiet) {
                        st->killers[ply][1] = st->killers[ply][0];
                        st->killers[ply][0] = m;
                        int bonus = depth * depth * 16;
                        int v = st->hist[MOVE_PIECE(m)][m.to] + bonus;
                        if (v > 16000) v = 16000;
                        st->hist[MOVE_PIECE(m)][m.to] = (int16_t)v;
                    }
                    break;
                }
            }
        }
    }

    if (legal == 0) return in_chk ? (-MATE_SCORE + ply) : 0;

    int tt_sc = best_sc;
    if (tt_sc > MATE_SCORE - 500) tt_sc += ply;
    else if (tt_sc < -MATE_SCORE + 500) tt_sc -= ply;
    tte->key = b->hash;
    tte->score = (int16_t)tt_sc;
    tte->from = best_mv.from;
    tte->to = best_mv.to;
    tte->piece_spec = best_mv.piece_spec;
    tte->depth = (int8_t)depth;
    tte->bound = (best_sc >= beta) ? TT_LOWER : ((best_sc <= orig_alpha) ? TT_UPPER : TT_EXACT);
    return best_sc;
}

static bool dg_search_move(Board *b, const EngineSettings *cfg, DgSearch *st, uint64_t node_limit) {
    Move legal[MAX_MOVES];
    b->nnue_dirty = true;
    int nlegal = gen_legal_moves(b, legal);
    if (nlegal == 0) return false;
    nnue_refresh(b);

    st->nodes = 0;
    st->max_nodes = node_limit;
    st->stop = 0;
    st->best_move = legal[0];
    st->best_score = 0;
    memset(st->killers, 0, sizeof(st->killers));
    for (int p = 0; p < 14; p++)
        for (int s = 0; s < 64; s++) st->hist[p][s] >>= 1;

    Move last_bm = legal[0];
    int last_sc = 0;
    for (int d = 1; d <= 16; d++) {
        int sc = dg_ab(b, cfg, st, d, -INF_SCORE, INF_SCORE, 0, true);
        if (st->stop) break;
        last_bm = st->best_move;
        last_sc = sc;
        if (sc > MATE_SCORE - 500 || sc < -MATE_SCORE + 500) break;
        if (st->nodes * 2 >= node_limit && d >= 4) break;
    }
    st->best_move = last_bm;
    st->best_score = last_sc;
    return true;
}

static void pack_position(const Board *b, int white_cp, TrainingPos *out) {
    memset(out, 0, sizeof(*out));
    uint64_t occ = b->occ[2];
    out->occ = occ;
    int idx = 0;
    uint64_t t = occ;
    while (t && idx < 32) {
        int sq = pop_lsb(&t);
        uint8_t nib = board_pc_to_nib(b->squares[sq]);
        if ((idx & 1) == 0) out->pcs[idx >> 1] = nib;
        else                out->pcs[idx >> 1] |= (uint8_t)(nib << 4);
        idx++;
    }
    if (white_cp > 15000) white_cp = 15000;
    if (white_cp < -15000) white_cp = -15000;
    out->score = (int16_t)white_cp;
    out->stm = (uint8_t)b->side;
    out->wk_sq = b->wk_sq;
    out->bk_sq = b->bk_sq;
    out->npieces = (uint8_t)idx;
    out->flags = (uint8_t)((b->castling & 0x0f) << 4);
}

/* Global opening FEN pool & output writer */
static char *g_openings[MAX_BOOK_FENS];
static int g_n_openings = 0;
static FILE *g_out_fp = NULL;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_total_pos = 0;
static _Atomic uint64_t g_total_games = 0;
static uint64_t g_target_pos = 1000000;
static uint64_t g_nodes_per_move = 4000;
static EngineSettings g_cfg;

static void *datagen_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    DgSearch st;
    memset(&st, 0, sizeof(st));
    st.rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)(tid + 1) * 0xbf58476d1ce4e5b9ULL) ^ (uint64_t)time(NULL);
    st.tt = (LocalTT *)calloc(LOCAL_TT_SIZE, sizeof(LocalTT));

    TrainingPos game_buf[MAX_GAME_SAMPLES];
    Board b;

    while (atomic_load(&g_total_pos) < g_target_pos) {
        memset(st.tt, 0, LOCAL_TT_SIZE * sizeof(LocalTT));
        memset(st.hist, 0, sizeof(st.hist));

        /* Pick starting opening FEN (or startpos) and play 2-4 random legal plies */
        if (g_n_openings > 0 && (xorshift64(&st.rng) % 100) < 92) {
            int oi = (int)(xorshift64(&st.rng) % (uint64_t)g_n_openings);
            if (!board_set_fen(&b, g_openings[oi])) board_init_startpos(&b);
        } else {
            board_init_startpos(&b);
        }
        int rand_plies = (g_n_openings > 0) ? (int)(2 + (xorshift64(&st.rng) % 3)) : (int)(6 + (xorshift64(&st.rng) % 5));
        bool valid_start = true;
        for (int rp = 0; rp < rand_plies; rp++) {
            Move lm[MAX_MOVES];
            b.nnue_dirty = true;
            int nl = gen_legal_moves(&b, lm);
            if (nl == 0) { valid_start = false; break; }
            Move rm = lm[xorshift64(&st.rng) % (uint64_t)nl];
            make_move(&b, rm);
        }
        if (!valid_start) continue;

        /* Skip hopelessly broken random starts (|eval| > 600 cp) */
        b.nnue_dirty = true;
        nnue_refresh(&b);
        int start_ev = evaluate(&b, &g_cfg) / 2;
        if (start_ev > 600 || start_ev < -600) continue;

        int n_samp = 0;
        int win_adj = 0, lose_adj = 0, draw_adj = 0;
        int wdl = 1; /* 0=Black win, 1=Draw, 2=White win */

        for (int ply = 0; ply < 320; ply++) {
            if (b.halfmove >= 100 || count_repetitions(&b) >= 2) { wdl = 1; break; }
            if (b.total_pawns == 0 && b.w_mat <= 700 && b.b_mat <= 700) { wdl = 1; break; }

            if (!dg_search_move(&b, &g_cfg, &st, g_nodes_per_move)) {
                if (in_check(&b, b.side)) wdl = (b.side == WHITE) ? 0 : 2;
                else wdl = 1;
                break;
            }

            Move bm = st.best_move;
            int stm_cp = st.best_score / 2; /* Marty internal half-cp -> cp */
            int white_cp = (b.side == WHITE) ? stm_cp : -stm_cp;

            /* Adjudication (prevent 150-ply drawn endgame bloat!) */
            if (white_cp >= 1000) { win_adj++; lose_adj = 0; draw_adj = 0; }
            else if (white_cp <= -1000) { lose_adj++; win_adj = 0; draw_adj = 0; }
            else if (ply >= 50 && white_cp >= -15 && white_cp <= 15) { draw_adj++; win_adj = 0; lose_adj = 0; }
            else if (ply >= 76 && b.total_pieces <= 8 && white_cp >= -30 && white_cp <= 30) { draw_adj++; win_adj = 0; lose_adj = 0; }
            else { win_adj = lose_adj = draw_adj = 0; }

            if (win_adj >= 4) { wdl = 2; break; }
            if (lose_adj >= 4) { wdl = 0; break; }
            if (draw_adj >= 6) { wdl = 1; break; }

            /* Piece-count-balanced sampling: favor opening/middlegame (where 90% of games are decided) */
            int samp_pct = (b.total_pieces >= 20) ? 80 : ((b.total_pieces >= 14) ? 35 : 15);
            bool is_quiet_bm = (!MOVE_IS_CAP(bm) && MOVE_SPEC(bm) < SPEC_PROMO_N);
            if (ply >= 2 && is_quiet_bm && !in_check(&b, b.side) &&
                white_cp > -2500 && white_cp < 2500 && b.total_pieces >= 4 &&
                n_samp < MAX_GAME_SAMPLES && (int)(xorshift64(&st.rng) % 100) < samp_pct) {
                pack_position(&b, white_cp, &game_buf[n_samp++]);
            }

            if (!make_move(&b, bm)) { wdl = 1; break; }
        }

        if (n_samp > 0) {
            for (int i = 0; i < n_samp; i++) game_buf[i].wdl = (uint8_t)wdl;
            pthread_mutex_lock(&g_out_mtx);
            fwrite(game_buf, sizeof(TrainingPos), (size_t)n_samp, g_out_fp);
            pthread_mutex_unlock(&g_out_mtx);
            atomic_fetch_add(&g_total_pos, (uint64_t)n_samp);
        }
        atomic_fetch_add(&g_total_games, 1);
    }

    free(st.tt);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <out.bin> <target_positions> <threads> <nodes_per_move> [openings.epd]\n", argv[0]);
        return 1;
    }
    const char *out_path = argv[1];
    g_target_pos = (uint64_t)atoll(argv[2]);
    int n_threads = atoi(argv[3]);
    g_nodes_per_move = (uint64_t)atoll(argv[4]);
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 64) n_threads = 64;

    bb_init();
    zobrist_init();
    nnue_init_embedded();
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.book_mode = 0;
    g_cfg.use_nnue = 1;
    g_cfg.use_tb = 1;
    snprintf(g_cfg.tb_path, sizeof(g_cfg.tb_path), "/home/killer/Chess/Marty/TB");
    g_cfg.aggression = 5;
    g_cfg.mobility = 4;
    g_cfg.centrality = 1;
    g_cfg.king_placement = 4;
    g_cfg.pawn_structure = 5;
    g_cfg.passed_pawns = 2;
    g_cfg.null_move = 1;
    g_cfg.extensions = 1;
    tb_init(g_cfg.tb_path);

    if (argc >= 6 && argv[5][0]) {
        FILE *ef = fopen(argv[5], "r");
        if (ef) {
            char line[512];
            while (fgets(line, sizeof(line), ef) && g_n_openings < MAX_BOOK_FENS) {
                size_t l = strlen(line);
                while (l > 0 && (line[l-1] == '\n' || line[l-1] == '\r' || line[l-1] == ' ')) line[--l] = '\0';
                if (l > 15) {
                    g_openings[g_n_openings++] = strdup(line);
                }
            }
            fclose(ef);
        }
    }
    printf("marty_datagen: target=%llu pos, threads=%d, nodes=%llu, openings=%d\n",
           (unsigned long long)g_target_pos, n_threads, (unsigned long long)g_nodes_per_move, g_n_openings);
    fflush(stdout);

    g_out_fp = fopen(out_path, "wb");
    if (!g_out_fp) { perror("fopen out"); return 1; }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_t th[64];
    for (int i = 0; i < n_threads; i++) {
        pthread_create(&th[i], NULL, datagen_worker, (void *)(intptr_t)i);
    }

    while (atomic_load(&g_total_pos) < g_target_pos) {
        struct timespec ts = { 5, 0 };
        nanosleep(&ts, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
        uint64_t pos = atomic_load(&g_total_pos);
        uint64_t gms = atomic_load(&g_total_games);
        printf("  [%.0fs] games=%llu pos=%llu / %llu (%.0f pos/s, %.1fM/hr)\n",
               sec, (unsigned long long)gms, (unsigned long long)pos, (unsigned long long)g_target_pos,
               pos / (sec > 0.1 ? sec : 0.1), (pos / (sec > 0.1 ? sec : 0.1)) * 3600.0 / 1e6);
        fflush(stdout);
    }

    for (int i = 0; i < n_threads; i++) pthread_join(th[i], NULL);
    fclose(g_out_fp);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    uint64_t pos = atomic_load(&g_total_pos);
    printf("DONE: %llu positions from %llu games in %.1fs (%.0f pos/s)\n",
           (unsigned long long)pos, (unsigned long long)atomic_load(&g_total_games), sec, pos / sec);
    return 0;
}
