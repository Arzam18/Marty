#define _POSIX_C_SOURCE 200809L
#include "marty.h"
#include "bitboard.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <conio.h>
static int64_t now_ms(void) {
    return (int64_t)GetTickCount64();
}
static int input_available(void) {
    static int init = 0, is_pipe = 0;
    static HANDLE inh;
    if (!init) {
        init = 1;
        inh = GetStdHandle(STD_INPUT_HANDLE);
        DWORD dw;
        is_pipe = !GetConsoleMode(inh, &dw);
    }
    if (is_pipe) {
        DWORD avail = 0;
        if (!PeekNamedPipe(inh, NULL, 0, NULL, &avail, NULL)) return 1;
        return avail > 0;
    }
    return _kbhit();
}
#else
#include <unistd.h>
#include <sys/select.h>
#include <pthread.h>
static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}
static int input_available(void) {
    fd_set readfds;
    struct timeval tv;
    FD_ZERO(&readfds);
    FD_SET(STDIN_FILENO, &readfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    return select(STDIN_FILENO + 1, &readfds, NULL, NULL, &tv) > 0;
}
#endif

#define HIST_MAX 16384

static int g_hist_clear_gen = 1;
static int g_lmr[MAX_PLY][64];
static bool g_lmr_inited = false;
_Alignas(64) static volatile int g_smp_stop = 0;

static double fast_ln(double x) {
    if (x <= 1.0) return 0.0;
    double res = 0.0;
    while (x >= 2.0) { x *= 0.5; res += 0.6931471805599453; }
    double y = (x - 1.0) / (x + 1.0);
    double y2 = y * y;
    double term = y;
    for (int k = 1; k <= 9; k += 2) {
        res += 2.0 * term / (double)k;
        term *= y2;
    }
    return res;
}

static void lmr_init(void) {
    if (g_lmr_inited) return;
    for (int d = 0; d < MAX_PLY; d++) {
        for (int m = 0; m < 64; m++) {
            if (d == 0 || m == 0) g_lmr[d][m] = 0;
            else {
                int r = (int)(1024.0 * (0.68 + fast_ln((double)d) * fast_ln((double)m) / 2.05));
                g_lmr[d][m] = r < 0 ? 0 : r;
            }
        }
    }
    g_lmr_inited = true;
}

static inline int abs_si(int x) { return x < 0 ? -x : x; }

static inline int piece_type_idx(uint8_t p) {
    if (p >= WP && p <= WK) return p;
    if (p >= BP && p <= BK) return p - 7;
    return 0;
}

static inline void update_hist_entry(int16_t *entry, int bonus) {
    if (bonus > 2000) bonus = 2000;
    if (bonus < -2000) bonus = -2000;
    int v = *entry;
    v += bonus - (v * abs_si(bonus)) / HIST_MAX;
    if (v > HIST_MAX) v = HIST_MAX;
    if (v < -HIST_MAX) v = -HIST_MAX;
    *entry = (int16_t)v;
}

static inline int get_quiet_hist(const SearchState *st, Move m, int ply) {
    uint8_t pc = MOVE_PIECE(m);
    int h = st->history[pc][m.to];
    if (ply >= 1 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move p1 = st->move_stack[ply - 1];
        h += st->cont_hist[MOVE_PIECE(p1)][p1.to][pc][m.to];
    }
    if (ply >= 2 && ply < MAX_PLY && st->move_stack[ply - 2].piece_spec != 0) {
        Move p2 = st->move_stack[ply - 2];
        h += st->cont_hist[MOVE_PIECE(p2)][p2.to][pc][m.to];
    }
    if (ply >= 4 && ply < MAX_PLY && st->move_stack[ply - 4].piece_spec != 0) {
        Move p4 = st->move_stack[ply - 4];
        h += st->cont_hist[MOVE_PIECE(p4)][p4.to][pc][m.to] / 2;
    }
    if (ply >= 6 && ply < MAX_PLY && st->move_stack[ply - 6].piece_spec != 0) {
        Move p6 = st->move_stack[ply - 6];
        h += st->cont_hist[MOVE_PIECE(p6)][p6.to][pc][m.to] / 3;
    }
    return h;
}

static inline void update_quiet_hist(SearchState *st, Move m, int ply, int bonus) {
    uint8_t pc = MOVE_PIECE(m);
    update_hist_entry(&st->history[pc][m.to], bonus);
    if (ply >= 1 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move p1 = st->move_stack[ply - 1];
        update_hist_entry(&st->cont_hist[MOVE_PIECE(p1)][p1.to][pc][m.to], bonus);
    }
    if (ply >= 2 && ply < MAX_PLY && st->move_stack[ply - 2].piece_spec != 0) {
        Move p2 = st->move_stack[ply - 2];
        update_hist_entry(&st->cont_hist[MOVE_PIECE(p2)][p2.to][pc][m.to], bonus);
    }
    if (ply >= 4 && ply < MAX_PLY && st->move_stack[ply - 4].piece_spec != 0) {
        Move p4 = st->move_stack[ply - 4];
        update_hist_entry(&st->cont_hist[MOVE_PIECE(p4)][p4.to][pc][m.to], bonus / 2);
    }
    if (ply >= 6 && ply < MAX_PLY && st->move_stack[ply - 6].piece_spec != 0) {
        Move p6 = st->move_stack[ply - 6];
        update_hist_entry(&st->cont_hist[MOVE_PIECE(p6)][p6.to][pc][m.to], bonus / 3);
    }
}

/* Multi-table Evaluation Correction History (Pawn + Non-Pawn W/B + Minor + Major + 1/2-ply Continuation) */
static inline int correct_eval(const Board *b, const SearchState *st, int raw_eval, int ply) {
    int side = b->side;
    int corr = st->pawn_corr[side][b->pawn_hash & CORR_MASK];
    corr += (st->nonpawn_corr[side][0][b->nonpawn_hash[0] & CORR_MASK] * 3) / 4;
    corr += (st->nonpawn_corr[side][1][b->nonpawn_hash[1] & CORR_MASK] * 3) / 4;
    corr += (st->minor_corr[side][b->minor_hash & CORR_MASK] * 2) / 3;
    corr += (st->major_corr[side][b->major_hash & CORR_MASK] * 2) / 3;
    if (ply >= 1 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move p1 = st->move_stack[ply - 1];
        corr += st->cont_corr[side][MOVE_PIECE(p1)][p1.to] / 2;
    }
    if (ply >= 2 && ply < MAX_PLY && st->move_stack[ply - 2].piece_spec != 0) {
        Move p2 = st->move_stack[ply - 2];
        corr += (st->cont_corr2[side][MOVE_PIECE(p2)][p2.to] * 2) / 5;
    }
    int delta = corr / 128;
    if (delta > 420) delta = 420;
    if (delta < -420) delta = -420;
    int e = raw_eval + delta;
    if (e > MATE_SCORE - 501) e = MATE_SCORE - 501;
    if (e < -MATE_SCORE + 501) e = -MATE_SCORE + 501;
    return e;
}

static inline void update_corr_entry(int16_t *entry, int scaled_diff, int weight) {
    int bonus = (scaled_diff * weight) / 512;
    if (bonus > 4096) bonus = 4096;
    if (bonus < -4096) bonus = -4096;
    int v = (int)*entry;
    v += bonus - (v * abs_si(bonus)) / 16384;
    if (v > 16384) v = 16384;
    if (v < -16384) v = -16384;
    *entry = (int16_t)v;
}

static inline void update_corr_hist(const Board *b, SearchState *st, int ply, int depth, int best_score, int static_eval) {
    if (best_score <= -MATE_SCORE + 500 || best_score >= MATE_SCORE - 500) return;
    if (static_eval <= -MATE_SCORE + 500 || static_eval >= MATE_SCORE - 500) return;
    int diff = best_score - static_eval;
    if (diff > 280) diff = 280;
    if (diff < -280) diff = -280;
    int scaled = diff * 128;
    int w = depth * depth + 2 * depth + 1;
    if (w > 128) w = 128;
    int side = b->side;
    update_corr_entry(&st->pawn_corr[side][b->pawn_hash & CORR_MASK], scaled, w);
    update_corr_entry(&st->nonpawn_corr[side][0][b->nonpawn_hash[0] & CORR_MASK], scaled, (w * 3) / 4);
    update_corr_entry(&st->nonpawn_corr[side][1][b->nonpawn_hash[1] & CORR_MASK], scaled, (w * 3) / 4);
    update_corr_entry(&st->minor_corr[side][b->minor_hash & CORR_MASK], scaled, (w * 2) / 3);
    update_corr_entry(&st->major_corr[side][b->major_hash & CORR_MASK], scaled, (w * 2) / 3);
    if (ply >= 1 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move p1 = st->move_stack[ply - 1];
        update_corr_entry(&st->cont_corr[side][MOVE_PIECE(p1)][p1.to], scaled, w / 2);
    }
    if (ply >= 2 && ply < MAX_PLY && st->move_stack[ply - 2].piece_spec != 0) {
        Move p2 = st->move_stack[ply - 2];
        update_corr_entry(&st->cont_corr2[side][MOVE_PIECE(p2)][p2.to], scaled, (w * 2) / 5);
    }
}

void search_clear_history(void) {
    g_hist_clear_gen++;
}

static void check_stop(SearchState *st) {
    if ((st->nodes & 2047ULL) == 0) {
        if (__atomic_load_n(&g_smp_stop, __ATOMIC_RELAXED)) {
            st->stop = 1;
            return;
        }
        if (st->thread_id != 0) return;
        if (st->max_nodes > 0 && st->nodes >= st->max_nodes) {
            st->stop = 1;
            __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
            return;
        }
        if (!st->infinite && st->stop_time_ms > 0 && now_ms() >= st->stop_time_ms) {
            st->stop = 1;
            __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
            return;
        }
        if (input_available()) {
            char buf[256];
            if (fgets(buf, sizeof(buf), stdin) == NULL) {
                st->stop = 1;
                __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
                return;
            }
            if (strncmp(buf, "stop", 4) == 0) {
                st->stop = 1;
                st->ponder = 0;
                __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
            } else if (strncmp(buf, "ponderhit", 9) == 0) {
                st->ponder = 0;
                st->infinite = 0;
                int64_t now = now_ms();
                int64_t alloc = st->alloc_ms > 0 ? st->alloc_ms : 500;
                int64_t soft = (alloc * 7) / 10;
                if (soft < 1) soft = 1;
                st->soft_time_ms = now + soft;
                st->stop_time_ms = now + (alloc * 3) / 2;
            } else if (strncmp(buf, "isready", 7) == 0) {
                printf("readyok\n");
                fflush(stdout);
            } else if (strncmp(buf, "quit", 4) == 0) {
                st->stop = 1;
                __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
                exit(0);
            }
        }
    }
}

static bool same_move(Move a, Move b) {
    return a.from == b.from && a.to == b.to && MOVE_SPEC(a) == MOVE_SPEC(b);
}

/* Bitboard swap-list Static Exchange Evaluation (SEE) with X-ray sliders */
static uint8_t find_least_attacker(const Board *b, uint64_t occ, int sq, int side, int *out_sq) {
    uint8_t base = (side == WHITE) ? WP : BP;
    uint64_t atk;

    atk = BB_PAWN_ATK[side ^ 1][sq] & b->bb[base] & occ;
    if (atk) { *out_sq = ctz64(atk); return base; }

    atk = BB_KNIGHT_ATK[sq] & b->bb[base + 1] & occ;
    if (atk) { *out_sq = ctz64(atk); return (uint8_t)(base + 1); }

    uint64_t diag = bb_bishop_attacks(sq, occ) & occ;
    atk = diag & b->bb[base + 2];
    if (atk) { *out_sq = ctz64(atk); return (uint8_t)(base + 2); }

    uint64_t ortho = bb_rook_attacks(sq, occ) & occ;
    atk = ortho & b->bb[base + 3];
    if (atk) { *out_sq = ctz64(atk); return (uint8_t)(base + 3); }

    atk = (diag | ortho) & b->bb[base + 4];
    if (atk) { *out_sq = ctz64(atk); return (uint8_t)(base + 4); }

    atk = BB_KING_ATK[sq] & b->bb[base + 5] & occ;
    if (atk) { *out_sq = ctz64(atk); return (uint8_t)(base + 5); }

    return EMPTY;
}

static int see_capture(const Board *b, Move m) {
    int gain[32];
    int d = 0;

    uint8_t vic = b->squares[m.to];
    if (MOVE_SPEC(m) == SPEC_EP) vic = WP;
    uint8_t att = MOVE_PIECE(m);
    int spec = MOVE_SPEC(m);

    gain[0] = piece_val[vic];
    if (spec >= SPEC_PROMO_N && spec <= SPEC_PROMO_Q) {
        gain[0] += promo_delta[spec];
        att = (b->side == WHITE) ? (uint8_t)spec : (uint8_t)(spec + 7);
    }

    uint64_t occ = b->occ[2] ^ (1ULL << m.from);
    if (spec == SPEC_EP) {
        int ep_cap_sq = (b->side == WHITE) ? (m.to - 8) : (m.to + 8);
        occ ^= (1ULL << ep_cap_sq);
    }

    int side = b->side ^ 1;
    int cur_val = piece_val[att];
    while (d < 31) {
        int att_sq = 0;
        uint8_t next_att = find_least_attacker(b, occ, m.to, side, &att_sq);
        if (next_att == EMPTY) break;
        d++;
        gain[d] = cur_val - gain[d - 1];
        occ ^= (1ULL << att_sq);
        cur_val = (next_att == WK || next_att == BK) ? 20000 : piece_val[next_att];
        side ^= 1;
    }
    while (d > 0) {
        int prev = gain[d - 1];
        int cur = -gain[d];
        gain[d - 1] = (cur < prev) ? cur : prev;
        d--;
    }
    return gain[0];
}

static void score_moves(const Board *b, const SearchState *st, Move *moves, int n, Move tt_move, int ply) {
    Move cm = {0};
    if (ply > 0 && ply < MAX_PLY) {
        Move prev = st->move_stack[ply - 1];
        if (prev.piece_spec != 0) {
            cm = st->countermoves[MOVE_PIECE(prev)][prev.to];
        }
    }
    for (int i = 0; i < n; i++) {
        Move *m = &moves[i];
        if (tt_move.piece_spec != 0 && same_move(*m, tt_move)) {
            m->sort_score = 2000000;
        } else if (MOVE_IS_CAP(*m)) {
            uint8_t vic = b->squares[m->to];
            if (MOVE_SPEC(*m) == SPEC_EP) vic = WP;
            uint8_t att = MOVE_PIECE(*m);
            int ch = st->cap_hist[att][m->to][piece_type_idx(vic)];
            m->sort_score = 1000000 + piece_val[vic] * 16 - piece_val[att] + ch;
        } else if (MOVE_SPEC(*m) >= SPEC_PROMO_N && MOVE_SPEC(*m) <= SPEC_PROMO_Q) {
            m->sort_score = 900000 + MOVE_SPEC(*m);
        } else if (ply < MAX_PLY && same_move(*m, st->killers[ply][0])) {
            m->sort_score = 500000;
        } else if (ply < MAX_PLY && same_move(*m, st->killers[ply][1])) {
            m->sort_score = 490000;
        } else if (cm.piece_spec != 0 && same_move(*m, cm)) {
            m->sort_score = 480000;
        } else {
            m->sort_score = get_quiet_hist(st, *m, ply);
        }
    }
}

static void score_caps(const Board *b, const SearchState *st, Move *moves, int n) {
    for (int i = 0; i < n; i++) {
        Move *m = &moves[i];
        if (MOVE_IS_CAP(*m)) {
            uint8_t vic = b->squares[m->to];
            if (MOVE_SPEC(*m) == SPEC_EP) vic = WP;
            uint8_t att = MOVE_PIECE(*m);
            int ch = st->cap_hist[att][m->to][piece_type_idx(vic)];
            m->sort_score = 1000000 + piece_val[vic] * 16 - piece_val[att] + ch;
        } else {
            m->sort_score = 950000 + MOVE_SPEC(*m);
        }
    }
}

static void score_quiets(const SearchState *st, Move *moves, int n, int ply) {
    for (int i = 0; i < n; i++) {
        Move *m = &moves[i];
        if (MOVE_SPEC(*m) >= SPEC_PROMO_N && MOVE_SPEC(*m) <= SPEC_PROMO_Q) {
            m->sort_score = 400000 + MOVE_SPEC(*m);
        } else {
            m->sort_score = get_quiet_hist(st, *m, ply);
        }
    }
}

static void score_qmoves(const Board *b, const SearchState *st, Move *moves, int n, Move tt_move) {
    for (int i = 0; i < n; i++) {
        Move *m = &moves[i];
        if (tt_move.piece_spec != 0 && same_move(*m, tt_move)) {
            m->sort_score = 1000000;
        } else if (MOVE_IS_CAP(*m)) {
            uint8_t vic = b->squares[m->to];
            if (MOVE_SPEC(*m) == SPEC_EP) vic = WP;
            uint8_t att = MOVE_PIECE(*m);
            int ch = st ? (st->cap_hist[att][m->to][piece_type_idx(vic)] / 4) : 0;
            m->sort_score = 200000 + piece_val[vic] * 16 - piece_val[att] + ch;
        } else if (MOVE_SPEC(*m) >= SPEC_PROMO_N && MOVE_SPEC(*m) <= SPEC_PROMO_Q) {
            m->sort_score = 190000 + MOVE_SPEC(*m);
        } else {
            m->sort_score = 0;
        }
    }
}

static void pick_move(Move *moves, int n, int idx) {
    int best = idx;
    for (int i = idx + 1; i < n; i++) {
        if (moves[i].sort_score > moves[best].sort_score) best = i;
    }
    if (best != idx) {
        Move tmp = moves[idx];
        moves[idx] = moves[best];
        moves[best] = tmp;
    }
}

static int quiesce(Board *b, const EngineSettings *cfg, SearchState *st, int alpha, int beta, int ply) {
    st->nodes++;
    if (ply > st->seldepth) st->seldepth = ply;
    check_stop(st);
    if (st->stop) return 0;

    if (ply >= MAX_PLY - 1) return evaluate(b, cfg);

    if (cfg->use_tb && b->total_pieces <= 4) {
        int tb_score = 0;
        if (tb_probe(b, ply, &tb_score)) {
            st->tb_hits++;
            return tb_score;
        }
    }

    bool in_chk = in_check(b, b->side);
    if (in_chk && ply > 0) {
        int reps = count_repetitions(b);
        if (b->halfmove >= 100 || reps >= 2 || (ply >= 2 && reps >= 1)) {
            if (!cfg->classic_style && cfg->contempt == 0) return 1 - (int)(st->nodes & 2);
            int c = (cfg->classic_style && cfg->contempt == 0) ? 15 : cfg->contempt;
            return (ply & 1) ? -c : c;
        }
    }

    Move tt_move = {0};
    int tt_score = 0, tt_depth = 0, tt_bound = TT_NONE;
    bool tt_was_pv = false;
    bool is_pv = (beta - alpha > 1);
    bool tt_hit = (!cfg->classic_style && tt_probe(b, ply, &tt_score, &tt_depth, &tt_bound, &tt_move, &tt_was_pv));
    bool tt_pv = is_pv || (tt_hit && tt_was_pv);
    if (tt_hit && !is_pv) {
        if (tt_bound == TT_EXACT || (tt_bound == TT_LOWER && tt_score >= beta) || (tt_bound == TT_UPPER && tt_score <= alpha)) {
            return tt_score;
        }
    }

    int orig_alpha = alpha;
    int stand_pat = -INF_SCORE;
    int best_score = -INF_SCORE;
    if (!in_chk) {
        int raw_sp = evaluate(b, cfg);
        stand_pat = cfg->classic_style ? raw_sp : correct_eval(b, st, raw_sp, ply);
        best_score = stand_pat;
        if (!cfg->classic_style && tt_hit && tt_score > -MATE_SCORE + 500 && tt_score < MATE_SCORE - 500) {
            if (tt_bound == TT_EXACT ||
                (tt_bound == TT_LOWER && tt_score > best_score) ||
                (tt_bound == TT_UPPER && tt_score < best_score)) {
                best_score = tt_score;
            }
        }
        if (best_score >= beta) return best_score;
        if (best_score > alpha) alpha = best_score;
    }

    Move moves[MAX_MOVES];
    int n = in_chk ? gen_pseudo_moves(b, moves) : gen_pseudo_captures(b, moves);
    if (in_chk) score_moves(b, st, moves, n, tt_move, ply);
    else score_qmoves(b, st, moves, n, tt_move);

    int legal_cnt = 0;
    Move best_move = {0};
    for (int i = 0; i < n; i++) {
        pick_move(moves, n, i);
        Move m = moves[i];

        if (!in_chk && MOVE_IS_CAP(m) && MOVE_SPEC(m) == SPEC_NONE) {
            uint8_t vic = b->squares[m.to];
            if (stand_pat + piece_val[vic] + 350 < alpha) continue;
            if (piece_val[vic] < piece_val[MOVE_PIECE(m)] && see_capture(b, m) < 0) continue;
        } else if (in_chk && !cfg->classic_style && best_score > -MATE_SCORE + 500 && legal_cnt >= 2 &&
                   !MOVE_IS_CAP(m) && MOVE_SPEC(m) < SPEC_PROMO_N) {
            if (see_capture(b, m) < 0) continue;
        }

        if (!make_move(b, m)) continue;
        tt_prefetch(b->hash);
        legal_cnt++;
        int score = -quiesce(b, cfg, st, -beta, -alpha, ply + 1);
        unmake_move(b, m);

        if (st->stop) return 0;
        if (score > best_score) {
            best_score = score;
            if (score > alpha) {
                alpha = score;
                best_move = m;
                if (alpha >= beta) {
                    if (!cfg->classic_style) tt_store(b, 0, TT_LOWER, score, ply, m, tt_pv);
                    return score;
                }
            }
        }
    }

    if (in_chk && legal_cnt == 0) return -MATE_SCORE + ply;
    if (!cfg->classic_style) {
        int bound = (best_score > orig_alpha) ? TT_EXACT : TT_UPPER;
        tt_store(b, 0, bound, best_score, ply, best_move, tt_pv);
    }
    return best_score;
}

static bool is_pseudo_legal(const Board *b, Move m) {
    if (m.from >= 64 || m.to >= 64 || m.from == m.to) return false;
    uint8_t pc = MOVE_PIECE(m);
    int spec = MOVE_SPEC(m);
    if (pc == EMPTY || b->squares[m.from] != pc) return false;
    int side = b->side;
    if (side == WHITE && pc > WK) return false;
    if (side == BLACK && pc < BP) return false;
    uint64_t to_bit = 1ULL << m.to;
    if (to_bit & b->occ[side]) return false;

    uint8_t cap = b->squares[m.to];
    if (spec == SPEC_EP) {
        if (pc != (side == WHITE ? WP : BP)) return false;
        if (m.to != b->ep_sq || b->ep_sq < 0 || cap != EMPTY) return false;
        return (BB_PAWN_ATK[side][m.from] & to_bit) != 0;
    }
    if (spec == SPEC_CASTLE) {
        if (side == WHITE && pc == WK && m.from == 4) {
            if (m.to == 6) return (b->castling & 1) && b->squares[5] == EMPTY && b->squares[6] == EMPTY && b->squares[7] == WR && !is_sq_attacked(b, 4, BLACK) && !is_sq_attacked(b, 5, BLACK) && !is_sq_attacked(b, 6, BLACK);
            if (m.to == 2) return (b->castling & 2) && b->squares[3] == EMPTY && b->squares[2] == EMPTY && b->squares[1] == EMPTY && b->squares[0] == WR && !is_sq_attacked(b, 4, BLACK) && !is_sq_attacked(b, 3, BLACK) && !is_sq_attacked(b, 2, BLACK);
        } else if (side == BLACK && pc == BK && m.from == 60) {
            if (m.to == 62) return (b->castling & 4) && b->squares[61] == EMPTY && b->squares[62] == EMPTY && b->squares[63] == BR && !is_sq_attacked(b, 60, WHITE) && !is_sq_attacked(b, 61, WHITE) && !is_sq_attacked(b, 62, WHITE);
            if (m.to == 58) return (b->castling & 8) && b->squares[59] == EMPTY && b->squares[58] == EMPTY && b->squares[57] == EMPTY && b->squares[56] == BR && !is_sq_attacked(b, 60, WHITE) && !is_sq_attacked(b, 59, WHITE) && !is_sq_attacked(b, 58, WHITE);
        }
        return false;
    }

    int ptype = (side == WHITE) ? pc : (pc - 7);
    if (ptype == 1) {
        int r_to = m.to >> 3;
        bool is_promo_rank = (side == WHITE) ? (r_to == 7) : (r_to == 0);
        if (spec >= SPEC_PROMO_N && spec <= SPEC_PROMO_Q) {
            if (!is_promo_rank) return false;
        } else if (spec == SPEC_NONE) {
            if (is_promo_rank) return false;
        } else {
            return false;
        }
        int diff = (int)m.to - (int)m.from;
        int dir = (side == WHITE) ? 8 : -8;
        if (diff == dir) return cap == EMPTY;
        if (diff == 2 * dir) {
            int r_from = m.from >> 3;
            return r_from == (side == WHITE ? 1 : 6) && cap == EMPTY && b->squares[m.from + dir] == EMPTY;
        }
        return cap != EMPTY && (BB_PAWN_ATK[side][m.from] & to_bit) != 0;
    }
    if (spec != SPEC_NONE) return false;
    if (ptype == 2) return (BB_KNIGHT_ATK[m.from] & to_bit) != 0;
    if (ptype == 3) return (bb_bishop_attacks(m.from, b->occ[2]) & to_bit) != 0;
    if (ptype == 4) return (bb_rook_attacks(m.from, b->occ[2]) & to_bit) != 0;
    if (ptype == 5) return (bb_queen_attacks(m.from, b->occ[2]) & to_bit) != 0;
    if (ptype == 6) return (BB_KING_ATK[m.from] & to_bit) != 0;
    return false;
}

static void record_beta_cutoff(const Board *b, SearchState *st, Move m, int depth, int ply, bool is_quiet) {
    int bonus = 140 * depth - 80;
    if (bonus < 20) bonus = 20;
    if (bonus > 2000) bonus = 2000;
    if (!is_quiet) {
        if (MOVE_IS_CAP(m)) {
            uint8_t vic = (MOVE_SPEC(m) == SPEC_EP) ? WP : b->squares[m.to];
            update_hist_entry(&st->cap_hist[MOVE_PIECE(m)][m.to][piece_type_idx(vic)], bonus);
        }
        return;
    }
    if (ply < MAX_PLY && !same_move(st->killers[ply][0], m)) {
        st->killers[ply][1] = st->killers[ply][0];
        st->killers[ply][0] = m;
    }
    if (ply > 0 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move prev = st->move_stack[ply - 1];
        st->countermoves[MOVE_PIECE(prev)][prev.to] = m;
    }
    update_quiet_hist(st, m, ply, bonus);
}

static inline bool king_in_danger(const Board *b, int side) {
    int enemy = side ^ 1;
    uint64_t eq = b->bb[(enemy == WHITE) ? WQ : BQ];
    uint64_t er = b->bb[(enemy == WHITE) ? WR : BR];
    if (!eq && !er) return false;
    int ksq = (side == WHITE) ? b->wk_sq : b->bk_sq;
    uint64_t kz = BB_KING_ATK[ksq] | (1ULL << ksq);
    if (side == WHITE) kz |= (kz << 8);
    else               kz |= (kz >> 8);
    int atk = 0;
    uint64_t occ = b->occ[2];
    uint64_t ep = b->bb[(enemy == WHITE) ? WP : BP];
    if (ep & kz) atk += 2;
    while (eq) {
        int qsq = pop_lsb(&eq);
        if ((bb_queen_attacks(qsq, occ) & kz) || BB_CHEBY_DIST[qsq][ksq] <= 3) atk += 2;
    }
    uint64_t en = b->bb[(enemy == WHITE) ? WN : BN];
    while (en) { int s = pop_lsb(&en); if (BB_KNIGHT_ATK[s] & kz) atk++; }
    uint64_t eb = b->bb[(enemy == WHITE) ? WB : BB];
    while (eb) { int s = pop_lsb(&eb); if (bb_bishop_attacks(s, occ) & kz) atk++; }
    uint64_t er2 = er;
    while (er2) { int s = pop_lsb(&er2); if (bb_rook_attacks(s, occ) & kz) atk += 2; }
    int kr = (side == WHITE) ? (ksq >> 3) : (7 - (ksq >> 3));
    if (kr >= 2) {
        atk += 2;
    } else {
        /* Broken pawn shield around back-rank king */
        uint64_t own_p = b->bb[(side == WHITE) ? WP : BP];
        int kf = ksq & 7;
        int cf = kf < 1 ? 1 : (kf > 6 ? 6 : kf);
        uint64_t sh_ranks = (side == WHITE) ? (BB_RANK_MASK[1] | BB_RANK_MASK[2]) : (BB_RANK_MASK[6] | BB_RANK_MASK[5]);
        int missing = 0;
        for (int ff = cf - 1; ff <= cf + 1; ff++) {
            if ((own_p & BB_FILE_MASK[ff] & sh_ranks) == 0) missing++;
        }
        if (missing >= 2) atk += 2;
    }
    bool has_eq = (b->bb[(enemy == WHITE) ? WQ : BQ] != 0);
    return has_eq ? (atk >= 4) : (atk >= 6);
}

static int alphabeta(Board *b, const EngineSettings *cfg, SearchState *st, int depth, int alpha, int beta, int ply, bool allow_null, bool in_chk, bool cut_node) {
    st->pv_len[ply] = 0;
    if (ply > st->seldepth) st->seldepth = ply;
    if (ply > 0) {
        int reps = count_repetitions(b);
        if (b->halfmove >= 100 || reps >= 2 || (ply >= 2 && reps >= 1)) {
            if (!cfg->classic_style && cfg->contempt == 0) return 1 - (int)(st->nodes & 2);
            int c = (cfg->classic_style && cfg->contempt == 0) ? 15 : cfg->contempt;
            return (ply & 1) ? -c : c;
        }
    }

    bool has_excl = (ply < MAX_PLY && st->excluded[ply].piece_spec != 0);

    int ext_ply_lim = cfg->classic_style ? 24 : (st->root_depth * 2);
    if (ext_ply_lim > MAX_PLY - 4) ext_ply_lim = MAX_PLY - 4;
    if (in_chk && cfg->extensions && ply < ext_ply_lim && (cfg->classic_style || depth > 0)) {
        depth++;
    }

    if (depth <= 0) {
        return quiesce(b, cfg, st, alpha, beta, ply);
    }

    st->nodes++;
    check_stop(st);
    if (st->stop) return 0;

    if (ply >= MAX_PLY - 1) return evaluate(b, cfg);

    if (!has_excl && ply > 0 && cfg->use_tb && b->total_pieces <= 4) {
        int tb_score = 0;
        if (tb_probe(b, ply, &tb_score)) {
            st->tb_hits++;
            Move no_move = {0};
            tt_store(b, depth, TT_EXACT, tb_score, ply, no_move, false);
            return tb_score;
        }
    }

    Move tt_move = {0};
    int tt_score = 0, tt_depth = 0, tt_bound = TT_NONE;
    bool tt_was_pv = false;
    bool is_pv = (beta - alpha > 1);
    bool tt_hit = (!has_excl) && tt_probe(b, ply, &tt_score, &tt_depth, &tt_bound, &tt_move, &tt_was_pv);
    bool tt_pv = is_pv || (tt_hit && tt_was_pv);
    int tt_hm_lim = cfg->fortress_mode ? 60 : 84;
    if (tt_hit && ply > 0 && !is_pv && tt_depth >= depth && b->halfmove < tt_hm_lim) {
        if (tt_bound == TT_EXACT || (tt_bound == TT_LOWER && tt_score >= beta) || (tt_bound == TT_UPPER && tt_score <= alpha)) {
            return tt_score;
        }
    }

    /* Static eval (with Correction History) & improving flag */
    int own_mat = (b->side == WHITE) ? b->w_mat : b->b_mat;
    int static_eval = INF_SCORE;
    if (!in_chk && !has_excl) {
        if (!is_pv || !cfg->classic_style) {
            int raw_eval = evaluate(b, cfg);
            static_eval = cfg->classic_style ? raw_eval : correct_eval(b, st, raw_eval, ply);
        }
    }
    if (ply < MAX_PLY && !has_excl) st->eval_stack[ply] = static_eval;
    int eval = static_eval;
    if (!cfg->classic_style && !in_chk && !is_pv && !has_excl && tt_hit && tt_score > -MATE_SCORE + 500 && tt_score < MATE_SCORE - 500) {
        if (tt_bound == TT_EXACT ||
            (tt_bound == TT_LOWER && tt_score > eval) ||
            (tt_bound == TT_UPPER && tt_score < eval)) {
            eval = tt_score;
        }
    }
    bool improving = false;
    if (!in_chk && !has_excl) {
        if (ply >= 2 && st->eval_stack[ply - 2] != INF_SCORE)
            improving = (static_eval > st->eval_stack[ply - 2]);
        else if (ply >= 4 && st->eval_stack[ply - 4] != INF_SCORE)
            improving = (static_eval > st->eval_stack[ply - 4]);
    }
    bool can_prune = (!cfg->classic_style && !in_chk && !is_pv && !has_excl && own_mat > 0 && beta < MATE_SCORE - 500 && beta > -MATE_SCORE + 500);
    bool fm_locked = false;
    bool fm_low_k = false;
    if (cfg->fortress_mode && !cfg->classic_style) {
        int own_k = (b->side == WHITE) ? b->wk_sq : b->bk_sq;
        int opp_k = (b->side == WHITE) ? b->bk_sq : b->wk_sq;
        fm_locked = (b->total_pawns >= 5 && popcnt64(b->bb[WP] & (b->bb[BP] >> 8)) >= 3);
        fm_low_k  = (b->total_pieces <= 18 &&
                    (popcnt64(BB_KING_ATK[own_k] & ~b->occ[b->side]) <= 1 ||
                     popcnt64(BB_KING_ATK[opp_k] & ~b->occ[b->side ^ 1]) <= 1));
        if (fm_low_k) can_prune = false;
    }

    /* Internal Iterative Reductions (IIR) */
    if (!cfg->classic_style && !has_excl && depth >= 4 && tt_move.piece_spec == 0) {
        depth--;
    }

    int kdanger_cached = -1;
    bool kdanger = false;
    if (can_prune) {
        /* Reverse futility pruning (guarded against sharp king danger at depth >= 3) */
        if (depth <= 8 && eval > beta) {
            if (depth >= 3) {
                kdanger = king_in_danger(b, b->side);
                kdanger_cached = kdanger ? 1 : 0;
            }
            int rfp_max_d = kdanger ? 5 : 8;
            if (depth <= rfp_max_d) {
                int rfp_margin = (improving ? 115 : 170) * depth + (tt_pv ? 50 : 0) + (kdanger ? 110 * depth : 0) + (fm_locked ? 90 * depth : 0);
                if (eval - rfp_margin >= beta) {
                    return eval - rfp_margin;
                }
            }
        }
        /* Razoring (up to depth 2, verified by qsearch) */
        if (depth <= 2 && eval + 300 + 250 * (depth - 1) <= alpha) {
            int q = quiesce(b, cfg, st, alpha, beta, ply);
            if (st->stop) return 0;
            if (q <= alpha) return q;
        }
    }

    /* Adaptive Null-move pruning */
    if (cfg->null_move && allow_null && !in_chk && !is_pv && !has_excl && depth >= 3 && own_mat > 700 && beta < MATE_SCORE - 500 &&
        (cfg->classic_style || eval >= beta)) {
        if (!cfg->classic_style && kdanger_cached < 0 && depth > 8) {
            kdanger = king_in_danger(b, b->side);
            kdanger_cached = kdanger ? 1 : 0;
        }
        int R;
        if (cfg->classic_style) {
            R = (depth >= 6) ? 3 : 2;
        } else {
            int extra = kdanger ? 0 : (eval - beta) / 400;
            if (extra > 3) extra = 3;
            if (extra < 0) extra = 0;
            R = 3 + (kdanger ? (depth / 4) : (depth / 3)) + extra;
        }
        if (ply < MAX_PLY) st->move_stack[ply] = (Move){0};
        if (ply + 1 < MAX_PLY) st->double_ext[ply + 1] = st->double_ext[ply];
        make_null_move(b);
        tt_prefetch(b->hash);
        int null_score = -alphabeta(b, cfg, st, depth - 1 - R, -beta, -beta + 1, ply + 1, false, false, !cut_node);
        unmake_null_move(b);
        if (st->stop) return 0;
        if (null_score >= beta) {
            if (null_score >= MATE_SCORE - 500) null_score = beta;
            int ver_mat = cfg->classic_style ? 3600 : 1400;
            int mat_chk = cfg->classic_style ? (b->w_mat + b->b_mat) : own_mat;
            bool need_ver = (depth >= 6 && (mat_chk <= ver_mat || (!cfg->classic_style && b->total_pieces <= 10))) ||
                            (cfg->fortress_mode && depth >= 5 && (fm_low_k || fm_locked || b->total_pieces <= 12 || b->halfmove >= 14)) ||
                            (!cfg->classic_style && (depth >= 12 || (kdanger && depth >= 8)));
            if (need_ver) {
                int ver = alphabeta(b, cfg, st, depth - 1 - R, beta - 1, beta, ply, false, false, false);
                if (st->stop) return 0;
                if (ver >= beta) return ver;
            } else {
                return null_score;
            }
        }
    }

    /* ProbCut at depth >= 5 (skip when own king is in acute danger) */
    if (can_prune && !kdanger && depth >= 5) {
        int pc_beta = beta + 360;
        if (!(tt_hit && tt_depth >= depth - 3 && tt_score < pc_beta)) {
            Move pc_moves[MAX_MOVES];
            int pc_n = gen_pseudo_captures(b, pc_moves);
            score_qmoves(b, st, pc_moves, pc_n, tt_move);
            for (int i = 0; i < pc_n; i++) {
                pick_move(pc_moves, pc_n, i);
                Move pm = pc_moves[i];
                if (MOVE_SPEC(pm) == SPEC_NONE) {
                    int vic_val = piece_val[b->squares[pm.to]];
                    if (static_eval + vic_val < pc_beta - 100) continue;
                    if (see_capture(b, pm) < pc_beta - static_eval) continue;
                }
                if (!make_move(b, pm)) continue;
                tt_prefetch(b->hash);
                int pc_score = -quiesce(b, cfg, st, -pc_beta, -pc_beta + 1, ply + 1);
                if (!st->stop && pc_score >= pc_beta) {
                    bool pc_chk = in_check(b, b->side);
                    pc_score = -alphabeta(b, cfg, st, depth - 4, -pc_beta, -pc_beta + 1, ply + 1, true, pc_chk, !cut_node);
                }
                unmake_move(b, pm);
                if (st->stop) return 0;
                if (pc_score >= pc_beta) {
                    tt_store(b, depth - 3, TT_LOWER, pc_score, ply, pm, tt_pv);
                    return pc_score;
                }
            }
        }
    }

    int orig_alpha = alpha;
    int legal_cnt = 0;
    Move best_move = {0};
    int best_score = -INF_SCORE;
    Move quiets_tried[MAX_MOVES];
    int n_quiets_tried = 0;
    Move caps_tried[MAX_MOVES];
    uint8_t caps_vic[MAX_MOVES];
    int n_caps_tried = 0;

    /* Stage 0: Try TT move before generating any moves */
    bool tt_tried = false;
    bool tt_is_cap = false;
    if (!has_excl && tt_move.piece_spec != 0 && is_pseudo_legal(b, tt_move)) {
        bool tt_is_quiet = (b->squares[tt_move.to] == EMPTY && MOVE_SPEC(tt_move) != SPEC_EP && MOVE_SPEC(tt_move) < SPEC_PROMO_N);
        tt_is_cap = !tt_is_quiet;
        uint8_t tt_vic = (MOVE_SPEC(tt_move) == SPEC_EP) ? WP : b->squares[tt_move.to];
        int tt_ext = 0;

        /* Singular & Double Singular Extensions at depth >= 7 */
        if (!cfg->classic_style && cfg->extensions && ply > 0 && ply < ext_ply_lim && depth >= 7 &&
            tt_hit && tt_depth >= depth - 3 && (tt_bound == TT_LOWER || tt_bound == TT_EXACT) &&
            tt_score > -MATE_SCORE + 500 && tt_score < MATE_SCORE - 500) {
            int s_beta = tt_score - depth * 4;
            int s_depth = (depth - 1) / 2;
            st->excluded[ply] = tt_move;
            int s_score = alphabeta(b, cfg, st, s_depth, s_beta - 1, s_beta, ply, false, in_chk, cut_node);
            st->excluded[ply] = (Move){0};
            if (st->stop) return 0;
            if (s_score < s_beta) {
                tt_ext = 1;
                if (!is_pv && s_score < s_beta - 50 && ply < st->root_depth + 4 && st->double_ext[ply] < 6) {
                    tt_ext = 2;
                }
            } else if (s_beta >= beta) {
                return s_beta;
            } else if (tt_score >= beta) {
                tt_ext = -2 + (is_pv ? 1 : 0);
            } else if (cut_node) {
                tt_ext = -1;
            }
        }

        if (make_move(b, tt_move)) {
            tt_prefetch(b->hash);
            tt_tried = true;
            legal_cnt++;
            if (ply == 0 && st->thread_id == 0 && now_ms() - st->start_time_ms >= 2000) {
                char mbuf[8];
                move_to_uci(tt_move, mbuf);
                printf("info depth %d currmove %s currmovenumber %d\n", depth, mbuf, legal_cnt);
                fflush(stdout);
            }
            if (ply < MAX_PLY) st->move_stack[ply] = tt_move;
            if (ply + 1 < MAX_PLY) st->double_ext[ply + 1] = st->double_ext[ply] + (uint8_t)(tt_ext == 2);
            uint64_t nodes_before = (ply == 0 && st->thread_id == 0) ? st->nodes : 0;
            bool tt_gives_chk = in_check(b, b->side);
            int score = -alphabeta(b, cfg, st, depth - 1 + tt_ext, -beta, -alpha, ply + 1, true, tt_gives_chk, is_pv ? false : !cut_node);
            if (ply == 0 && st->thread_id == 0) st->root_nodes[tt_move.from][tt_move.to] += st->nodes - nodes_before;
            unmake_move(b, tt_move);
            if (st->stop) return 0;
            best_score = score;
            best_move = tt_move;
            if (score > alpha) {
                alpha = score;
                st->pv[ply][0] = tt_move;
                int child_len = st->pv_len[ply + 1];
                if (child_len > MAX_PLY - ply - 2) child_len = MAX_PLY - ply - 2;
                for (int k = 0; k < child_len; k++) st->pv[ply][k + 1] = st->pv[ply + 1][k];
                st->pv_len[ply] = child_len + 1;
                if (alpha >= beta) {
                    record_beta_cutoff(b, st, tt_move, depth, ply, tt_is_quiet);
                    if (!cfg->classic_style && !in_chk && !has_excl && tt_is_quiet && score > static_eval) {
                        update_corr_hist(b, st, ply, depth, score, static_eval);
                    }
                    tt_store(b, depth, TT_LOWER, score, ply, tt_move, tt_pv);
                    return score;
                }
            }
            if (tt_is_quiet && n_quiets_tried < MAX_MOVES) {
                quiets_tried[n_quiets_tried++] = tt_move;
            } else if (!tt_is_quiet && MOVE_IS_CAP(tt_move) && n_caps_tried < MAX_MOVES) {
                caps_tried[n_caps_tried] = tt_move;
                caps_vic[n_caps_tried++] = tt_vic;
            }
        }
    }

    /* True Staged Move Picker: Good Captures -> Killers -> Countermove -> Quiets -> Bad Captures */
    enum {
        MP_GEN_CAPS = 0,
        MP_GOOD_CAPS,
        MP_KILLER_1,
        MP_KILLER_2,
        MP_COUNTERMOVE,
        MP_GEN_QUIETS,
        MP_QUIETS,
        MP_BAD_CAPS,
        MP_DONE
    };
    int mp_stage = MP_GEN_CAPS;
    Move cap_moves[MAX_MOVES];
    int n_caps = 0, cap_idx = 0;
    Move bad_caps[MAX_MOVES];
    int bad_cap_sees[MAX_MOVES];
    int n_bad_caps = 0, bad_idx = 0;
    Move quiet_moves[MAX_MOVES];
    int n_quiets = 0, quiet_idx = 0;
    Move k1 = (ply < MAX_PLY) ? st->killers[ply][0] : (Move){0};
    Move k2 = (ply < MAX_PLY) ? st->killers[ply][1] : (Move){0};
    Move cm_move = {0};
    if (ply > 0 && ply < MAX_PLY && st->move_stack[ply - 1].piece_spec != 0) {
        Move prev = st->move_stack[ply - 1];
        cm_move = st->countermoves[MOVE_PIECE(prev)][prev.to];
    }
    Move tried_special[3];
    int n_tried_special = 0;
    bool skip_quiets = false;
    uint64_t chk_sq[7] = {0};
    if (can_prune) {
        int ek = (b->side == WHITE) ? b->bk_sq : b->wk_sq;
        chk_sq[1] = BB_PAWN_ATK[b->side ^ 1][ek];
        chk_sq[2] = BB_KNIGHT_ATK[ek];
        chk_sq[3] = bb_bishop_attacks(ek, b->occ[2]);
        chk_sq[4] = bb_rook_attacks(ek, b->occ[2]);
        chk_sq[5] = chk_sq[3] | chk_sq[4];
    }

    while (mp_stage != MP_DONE) {
        Move m = {0};
        bool have_move = false;
        bool is_bad_cap = false;
        int bad_cap_see = 0;
        bool is_killer = false;
        bool from_quiet_list = false;

        switch (mp_stage) {
            case MP_GEN_CAPS:
                n_caps = gen_pseudo_captures(b, cap_moves);
                score_caps(b, st, cap_moves, n_caps);
                cap_idx = 0;
                mp_stage = MP_GOOD_CAPS;
                break;

            case MP_GOOD_CAPS:
                while (cap_idx < n_caps) {
                    pick_move(cap_moves, n_caps, cap_idx);
                    Move cand = cap_moves[cap_idx++];
                    if (tt_tried && same_move(cand, tt_move)) continue;
                    if (has_excl && same_move(cand, st->excluded[ply])) continue;
                    if (MOVE_IS_CAP(cand) && MOVE_SPEC(cand) == SPEC_NONE) {
                        uint8_t vic = b->squares[cand.to];
                        if (piece_val[vic] < piece_val[MOVE_PIECE(cand)]) {
                            int s = see_capture(b, cand);
                            if (s < 0) {
                                bad_caps[n_bad_caps] = cand;
                                bad_cap_sees[n_bad_caps++] = s;
                                continue;
                            }
                        }
                    }
                    m = cand;
                    have_move = true;
                    break;
                }
                if (!have_move) mp_stage = MP_KILLER_1;
                break;

            case MP_KILLER_1:
                mp_stage = MP_KILLER_2;
                if (!skip_quiets && k1.piece_spec != 0 &&
                    !(tt_tried && same_move(k1, tt_move)) &&
                    !(has_excl && same_move(k1, st->excluded[ply])) &&
                    b->squares[k1.to] == EMPTY && MOVE_SPEC(k1) < SPEC_PROMO_N &&
                    MOVE_SPEC(k1) != SPEC_EP && is_pseudo_legal(b, k1)) {
                    m = k1;
                    m.flags = 0;
                    is_killer = true;
                    tried_special[n_tried_special++] = k1;
                    have_move = true;
                }
                break;

            case MP_KILLER_2:
                mp_stage = MP_COUNTERMOVE;
                if (!skip_quiets && k2.piece_spec != 0 &&
                    !(tt_tried && same_move(k2, tt_move)) &&
                    !(has_excl && same_move(k2, st->excluded[ply])) &&
                    !same_move(k2, k1) &&
                    b->squares[k2.to] == EMPTY && MOVE_SPEC(k2) < SPEC_PROMO_N &&
                    MOVE_SPEC(k2) != SPEC_EP && is_pseudo_legal(b, k2)) {
                    m = k2;
                    m.flags = 0;
                    is_killer = true;
                    tried_special[n_tried_special++] = k2;
                    have_move = true;
                }
                break;

            case MP_COUNTERMOVE:
                mp_stage = MP_GEN_QUIETS;
                if (!skip_quiets && cm_move.piece_spec != 0 &&
                    !(tt_tried && same_move(cm_move, tt_move)) &&
                    !(has_excl && same_move(cm_move, st->excluded[ply])) &&
                    !same_move(cm_move, k1) && !same_move(cm_move, k2) &&
                    b->squares[cm_move.to] == EMPTY && MOVE_SPEC(cm_move) < SPEC_PROMO_N &&
                    MOVE_SPEC(cm_move) != SPEC_EP && is_pseudo_legal(b, cm_move)) {
                    m = cm_move;
                    m.flags = 0;
                    tried_special[n_tried_special++] = cm_move;
                    have_move = true;
                }
                break;

            case MP_GEN_QUIETS:
                if (skip_quiets) {
                    mp_stage = MP_BAD_CAPS;
                } else {
                    n_quiets = gen_pseudo_quiets(b, quiet_moves);
                    score_quiets(st, quiet_moves, n_quiets, ply);
                    quiet_idx = 0;
                    mp_stage = MP_QUIETS;
                }
                break;

            case MP_QUIETS:
                if (skip_quiets) {
                    mp_stage = MP_BAD_CAPS;
                    break;
                }
                while (quiet_idx < n_quiets) {
                    pick_move(quiet_moves, n_quiets, quiet_idx);
                    Move cand = quiet_moves[quiet_idx++];
                    if (tt_tried && same_move(cand, tt_move)) continue;
                    if (has_excl && same_move(cand, st->excluded[ply])) continue;
                    bool dup = false;
                    for (int s = 0; s < n_tried_special; s++) {
                        if (same_move(cand, tried_special[s])) { dup = true; break; }
                    }
                    if (dup) continue;
                    m = cand;
                    from_quiet_list = true;
                    have_move = true;
                    break;
                }
                if (!have_move) mp_stage = MP_BAD_CAPS;
                break;

            case MP_BAD_CAPS:
                if (bad_idx < n_bad_caps) {
                    m = bad_caps[bad_idx];
                    bad_cap_see = bad_cap_sees[bad_idx++];
                    is_bad_cap = true;
                    have_move = true;
                } else {
                    mp_stage = MP_DONE;
                }
                break;

            default:
                mp_stage = MP_DONE;
                break;
        }
        if (!have_move) continue;

        bool is_quiet = (!MOVE_IS_CAP(m) && MOVE_SPEC(m) < SPEC_PROMO_N);
        int qhist = 0;
        if (is_quiet) {
            qhist = from_quiet_list ? m.sort_score : get_quiet_hist(st, m, ply);
        }

        bool direct_chk = can_prune && ((chk_sq[piece_type_idx(MOVE_PIECE(m))] & (1ULL << m.to)) != 0);

        /* Pre-make quiet pruning (LMP skip, history leaf pruning, quiet SEE pruning) - never prune direct checks */
        if (can_prune && legal_cnt > 1 && is_quiet && !is_killer && !direct_chk) {
            if (depth <= 7) {
                int lmp_limit = (3 + depth * depth) / (improving ? 1 : 2);
                if (legal_cnt > lmp_limit) {
                    if (depth >= 3 && kdanger_cached < 0) {
                        kdanger = king_in_danger(b, b->side);
                        kdanger_cached = kdanger ? 1 : 0;
                    }
                    if ((!kdanger && !fm_locked) || legal_cnt > lmp_limit + lmp_limit / 2) {
                        skip_quiets = true;
                        continue;
                    }
                }
            }
            if (depth <= 4 && qhist < -3500 * depth) continue;
            if (depth <= 5) {
                int see_lim = 110 * depth * depth;
                if (piece_val[MOVE_PIECE(m)] > see_lim && see_capture(b, m) < -see_lim) continue;
            }
            if (depth >= 3 && kdanger_cached < 0) {
                int d_pre = depth < MAX_PLY ? depth : MAX_PLY - 1;
                int m_pre = (legal_cnt + 1) < 64 ? (legal_cnt + 1) : 63;
                int ld_pre = depth - (g_lmr[d_pre][m_pre] / 1024);
                if (ld_pre < 0) ld_pre = 0;
                if (ld_pre <= 7 && eval + 390 + 170 * ld_pre <= alpha) {
                    kdanger = king_in_danger(b, b->side);
                    kdanger_cached = kdanger ? 1 : 0;
                }
            }
        }

        uint8_t cap_vic = (MOVE_SPEC(m) == SPEC_EP) ? WP : b->squares[m.to];
        if (!make_move(b, m)) continue;
        tt_prefetch(b->hash);
        legal_cnt++;

        if (ply == 0 && st->thread_id == 0 && now_ms() - st->start_time_ms >= 2000) {
            char mbuf[8];
            move_to_uci(m, mbuf);
            printf("info depth %d currmove %s currmovenumber %d\n", depth, mbuf, legal_cnt);
            fflush(stdout);
        }

        bool gives_chk = in_check(b, b->side);

        /* Shallow SEE pruning for losing captures (after make_move so checks/discovered checks are never pruned) */
        if (can_prune && depth <= 5 && legal_cnt > 1 && is_bad_cap && !gives_chk && MOVE_SPEC(m) == SPEC_NONE) {
            if (bad_cap_see < -180 * depth) {
                unmake_move(b, m);
                continue;
            }
        }

        /* Pre-compute LMR depth for lmr-aware futility pruning */
        int d_idx = depth < MAX_PLY ? depth : MAX_PLY - 1;
        int m_idx = legal_cnt < 64 ? legal_cnt : 63;
        int pre_red = (is_quiet && depth >= 3) ? (g_lmr[d_idx][m_idx] / 1024) : 0;
        int lmr_depth = depth - pre_red;
        if (lmr_depth < 0) lmr_depth = 0;

        /* Futility pruning scaled by LMR depth, quiet history, and lazy king danger */
        if (can_prune && legal_cnt > 1 && is_quiet && !gives_chk && !is_killer) {
            int fp_hist = qhist / 64;
            if (fp_hist > 200) fp_hist = 200;
            if (fp_hist < -200) fp_hist = -200;
            int fp_max_d = kdanger ? 4 : 7;
            int fp_margin = 190 + (kdanger ? 260 : 170) * lmr_depth + fp_hist + (fm_locked ? 120 * lmr_depth : 0);
            if (lmr_depth <= fp_max_d && eval + fp_margin <= alpha) {
                unmake_move(b, m);
                continue;
            }
        }

        if (ply < MAX_PLY) st->move_stack[ply] = m;
        if (ply + 1 < MAX_PLY) st->double_ext[ply + 1] = st->double_ext[ply];

        int ext = 0;
        if (!cfg->classic_style && cfg->extensions && ply < ext_ply_lim && b->total_pieces <= 14) {
            uint8_t mp = MOVE_PIECE(m);
            if ((mp == WP && (m.to >> 3) == 6) || (mp == BP && (m.to >> 3) == 1)) ext = 1;
        }

        int score;
        uint64_t nodes_before = (ply == 0 && st->thread_id == 0) ? st->nodes : 0;
        if (legal_cnt == 1) {
            score = -alphabeta(b, cfg, st, depth - 1 + ext, -beta, -alpha, ply + 1, true, gives_chk, is_pv ? false : !cut_node);
        } else {
            int red = 0;
            if (!cfg->classic_style && depth >= 3 && legal_cnt >= 2 && !in_chk && ext == 0) {
                if (is_quiet) {
                    int r = g_lmr[d_idx][m_idx];
                    if (tt_pv) r -= 1024;
                    if (!improving) r += 850;
                    if (cut_node) r += (tt_pv || kdanger) ? 900 : 1850;
                    if (tt_is_cap) r += 900;
                    if (gives_chk) r -= 1024;
                    if (is_killer) r -= 1024;
                    if (fm_locked || fm_low_k) r -= 1024;
                    r -= (qhist * 1024) / 6144;
                    red = r / 1024;
                } else if (is_bad_cap && !gives_chk) {
                    int r = g_lmr[d_idx][m_idx] / 2;
                    if (tt_pv) r -= 1024;
                    red = r / 1024;
                } else if (!gives_chk && depth >= 4 && MOVE_IS_CAP(m)) {
                    int ch = st->cap_hist[MOVE_PIECE(m)][m.to][piece_type_idx(cap_vic)];
                    if (ch < -2500) red = 1;
                }
                if (red < 0) red = 0;
                if (depth - 1 - red < 1) red = depth - 2;
                if (red < 0) red = 0;
            }
            int new_d = depth - 1 + ext;
            score = -alphabeta(b, cfg, st, new_d - red, -alpha - 1, -alpha, ply + 1, true, gives_chk, true);
            if (!st->stop && red > 0 && score > alpha) {
                int re_d = new_d;
                if (!cfg->classic_style && score >= best_score + 80 + 4 * new_d) re_d++;
                else if (!cfg->classic_style && score < best_score + new_d) re_d--;
                if (re_d < 1) re_d = 1;
                score = -alphabeta(b, cfg, st, re_d, -alpha - 1, -alpha, ply + 1, true, gives_chk, !cut_node);
            }
            if (!st->stop && score > alpha && score < beta) {
                score = -alphabeta(b, cfg, st, new_d, -beta, -alpha, ply + 1, true, gives_chk, false);
            }
        }
        if (ply == 0 && st->thread_id == 0) st->root_nodes[m.from][m.to] += st->nodes - nodes_before;
        unmake_move(b, m);

        if (st->stop) return 0;

        if (score > best_score) {
            best_score = score;
            best_move = m;
            if (score > alpha) {
                alpha = score;
                st->pv[ply][0] = m;
                int child_len = st->pv_len[ply + 1];
                if (child_len > MAX_PLY - ply - 2) child_len = MAX_PLY - ply - 2;
                for (int k = 0; k < child_len; k++) {
                    st->pv[ply][k + 1] = st->pv[ply + 1][k];
                }
                st->pv_len[ply] = child_len + 1;

                if (alpha >= beta) {
                    int h_depth = (!cfg->classic_style && !in_chk && static_eval <= orig_alpha) ? (depth + 1) : depth;
                    record_beta_cutoff(b, st, m, h_depth, ply, is_quiet);
                    if (!cfg->classic_style) {
                        int malus = 140 * depth - 80;
                        if (malus < 20) malus = 20;
                        if (malus > 2000) malus = 2000;
                        if (is_quiet) {
                            for (int q = 0; q < n_quiets_tried; q++) {
                                update_quiet_hist(st, quiets_tried[q], ply, -malus);
                            }
                            if (!in_chk && !has_excl && score > static_eval) {
                                update_corr_hist(b, st, ply, depth, score, static_eval);
                            }
                        } else if (MOVE_IS_CAP(m)) {
                            for (int c = 0; c < n_caps_tried; c++) {
                                Move cm = caps_tried[c];
                                update_hist_entry(&st->cap_hist[MOVE_PIECE(cm)][cm.to][piece_type_idx(caps_vic[c])], -malus);
                            }
                        }
                    }
                    if (!has_excl) tt_store(b, depth, TT_LOWER, score, ply, m, tt_pv);
                    return score;
                }
            }
        }
        if (is_quiet && n_quiets_tried < MAX_MOVES) {
            quiets_tried[n_quiets_tried++] = m;
        } else if (!is_quiet && MOVE_IS_CAP(m) && n_caps_tried < MAX_MOVES) {
            caps_tried[n_caps_tried] = m;
            caps_vic[n_caps_tried++] = cap_vic;
        }
    }

    if (legal_cnt == 0) {
        if (has_excl) return alpha;
        if (in_chk) return -MATE_SCORE + ply;
        return 0;
    }

    if (!has_excl) {
        int bound = (best_score <= orig_alpha) ? TT_UPPER : TT_EXACT;
        if (!cfg->classic_style && !in_chk) {
            bool bm_quiet = (best_move.piece_spec == 0) || (!MOVE_IS_CAP(best_move) && MOVE_SPEC(best_move) < SPEC_PROMO_N);
            if (bm_quiet && (bound == TT_EXACT || (bound == TT_UPPER && best_score < static_eval))) {
                update_corr_hist(b, st, ply, depth, best_score, static_eval);
            }
        }
        tt_store(b, depth, bound, best_score, ply, best_move, tt_pv);
    }
    return best_score;
}

typedef struct {
    _Alignas(64) SearchState st;
    Board b;
    const EngineSettings *cfg;
    int max_d;
    int id;
} WorkerCtx;

static WorkerCtx *g_pool_workers = NULL;
static int g_pool_count = 0;
static int g_pool_quit = 0;
static int g_pool_job_id = 0;
static int g_pool_active = 0;

#ifdef _WIN32
static HANDLE g_pool_handles[63];
static CRITICAL_SECTION g_pool_mtx;
static CONDITION_VARIABLE g_pool_cv;
static CONDITION_VARIABLE g_pool_done_cv;
static int g_pool_sync_init = 0;
static void pool_sync_ensure(void) {
    if (!g_pool_sync_init) {
        InitializeCriticalSection(&g_pool_mtx);
        InitializeConditionVariable(&g_pool_cv);
        InitializeConditionVariable(&g_pool_done_cv);
        g_pool_sync_init = 1;
    }
}
static void pool_lock(void) { EnterCriticalSection(&g_pool_mtx); }
static void pool_unlock(void) { LeaveCriticalSection(&g_pool_mtx); }
static void pool_wait_job(void) { SleepConditionVariableCS(&g_pool_cv, &g_pool_mtx, INFINITE); }
static void pool_broadcast_job(void) { WakeAllConditionVariable(&g_pool_cv); }
static void pool_wait_done(void) { SleepConditionVariableCS(&g_pool_done_cv, &g_pool_mtx, INFINITE); }
static void pool_signal_done(void) { WakeConditionVariable(&g_pool_done_cv); }
#else
static pthread_t g_pool_handles[63];
static pthread_mutex_t g_pool_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_pool_done_cv = PTHREAD_COND_INITIALIZER;
static void pool_sync_ensure(void) {}
static void pool_lock(void) { pthread_mutex_lock(&g_pool_mtx); }
static void pool_unlock(void) { pthread_mutex_unlock(&g_pool_mtx); }
static void pool_wait_job(void) { pthread_cond_wait(&g_pool_cv, &g_pool_mtx); }
static void pool_broadcast_job(void) { pthread_cond_broadcast(&g_pool_cv); }
static void pool_wait_done(void) { pthread_cond_wait(&g_pool_done_cv, &g_pool_mtx); }
static void pool_signal_done(void) { pthread_cond_signal(&g_pool_done_cv); }
#endif

static void run_helper_search(WorkerCtx *w) {
    int id = w->st.thread_id;
    int start_d = 1 + (id & 1);
    if (start_d > w->max_d) start_d = 1;
    int prev_score = 0;
    w->st.completed_depth = 0;
    for (int d = start_d; d <= w->max_d; d++) {
        if (__atomic_load_n(&g_smp_stop, __ATOMIC_RELAXED)) break;
        if (d > start_d && d < w->max_d && ((d + id) % 4 == 0) && (id >= 2)) continue;
        int alpha = -INF_SCORE;
        int beta  =  INF_SCORE;
        int delta = 30 + (id & 3) * 10;
        if (d >= 4 && prev_score > -MATE_SCORE + 500 && prev_score < MATE_SCORE - 500) {
            alpha = prev_score - delta;
            beta  = prev_score + delta;
        }
        int score;
        bool root_chk = in_check(&w->b, w->b.side);
        w->st.root_depth = d;
        w->st.seldepth = d;
        while (1) {
            score = alphabeta(&w->b, w->cfg, &w->st, d, alpha, beta, 0, true, root_chk, false);
            if (w->st.stop || __atomic_load_n(&g_smp_stop, __ATOMIC_RELAXED)) break;
            if (score <= alpha) {
                beta = (alpha + beta) / 2;
                alpha = (delta >= 600) ? -INF_SCORE : (alpha - delta);
                delta += delta / 2 + 10;
            } else if (score >= beta) {
                beta = (delta >= 600) ? INF_SCORE : (beta + delta);
                delta += delta / 2 + 10;
            } else {
                break;
            }
        }
        if (w->st.stop || __atomic_load_n(&g_smp_stop, __ATOMIC_RELAXED)) break;
        if (w->st.pv_len[0] > 0) {
            w->st.best_move = w->st.pv[0][0];
            w->st.ponder_move = (w->st.pv_len[0] >= 2) ? w->st.pv[0][1] : (Move){0};
            w->st.best_score = score;
            w->st.completed_depth = d;
        }
        prev_score = score;
    }
}

static void worker_loop(WorkerCtx *w) {
    int last_job = 0;
    while (1) {
        pool_lock();
        while (!g_pool_quit && g_pool_job_id == last_job) {
            pool_wait_job();
        }
        if (g_pool_quit) {
            pool_unlock();
            break;
        }
        last_job = g_pool_job_id;
        pool_unlock();

        run_helper_search(w);

        pool_lock();
        g_pool_active--;
        if (g_pool_active == 0) pool_signal_done();
        pool_unlock();
    }
}

#ifdef _WIN32
static DWORD WINAPI smp_thread_proc(LPVOID arg) {
    worker_loop((WorkerCtx *)arg);
    return 0;
}
#else
static void *smp_thread_proc(void *arg) {
    worker_loop((WorkerCtx *)arg);
    return NULL;
}
#endif

static void pool_shutdown(void) {
    if (g_pool_count == 0) return;
    pool_lock();
    g_pool_quit = 1;
    pool_broadcast_job();
    pool_unlock();
    for (int i = 0; i < g_pool_count; i++) {
#ifdef _WIN32
        WaitForSingleObject(g_pool_handles[i], INFINITE);
        CloseHandle(g_pool_handles[i]);
#else
        pthread_join(g_pool_handles[i], NULL);
#endif
    }
    free(g_pool_workers);
    g_pool_workers = NULL;
    g_pool_count = 0;
    g_pool_quit = 0;
}

static void pool_ensure(int n_helpers) {
    pool_sync_ensure();
    if (n_helpers == g_pool_count) return;
    pool_shutdown();
    if (n_helpers <= 0) return;
    g_pool_workers = (WorkerCtx *)calloc((size_t)n_helpers, sizeof(WorkerCtx));
    if (!g_pool_workers) return;
    g_pool_job_id = 0;
    g_pool_quit = 0;
    int started = 0;
    for (int i = 0; i < n_helpers; i++) {
        g_pool_workers[i].id = i + 1;
#ifdef _WIN32
        g_pool_handles[started] = CreateThread(NULL, 0, smp_thread_proc, &g_pool_workers[i], 0, NULL);
        if (g_pool_handles[started]) started++;
#else
        if (pthread_create(&g_pool_handles[started], NULL, smp_thread_proc, &g_pool_workers[i]) == 0) started++;
#endif
    }
    g_pool_count = started;
}

void search_shutdown(void) {
    pool_shutdown();
}

static void print_uci_info(const SearchState *st, const WorkerCtx *workers, int n_helpers, int depth, int score, int64_t elapsed) {
    uint64_t total_nodes = st->nodes;
    uint64_t total_tbhits = st->tb_hits;
    for (int i = 0; i < n_helpers; i++) {
        total_nodes += __atomic_load_n(&workers[i].st.nodes, __ATOMIC_RELAXED);
        total_tbhits += __atomic_load_n(&workers[i].st.tb_hits, __ATOMIC_RELAXED);
    }
    uint64_t nps = elapsed > 0 ? (total_nodes * 1000ULL) / (uint64_t)elapsed : total_nodes * 1000ULL;
    int sd = st->seldepth > depth ? st->seldepth : depth;
    printf("info depth %d seldepth %d ", depth, sd);
    if (score > MATE_SCORE - 500) {
        int mate_in = (MATE_SCORE - score + 1) / 2;
        printf("score mate %d ", mate_in);
    } else if (score < -MATE_SCORE + 500) {
        int mate_in = -((MATE_SCORE + score + 1) / 2);
        printf("score mate %d ", mate_in);
    } else {
        printf("score cp %d ", score / 2);
    }
    printf("nodes %llu nps %llu hashfull %d time %lld ", (unsigned long long)total_nodes,
           (unsigned long long)nps, tt_hashfull(), (long long)elapsed);
    if (total_tbhits > 0) {
        printf("tbhits %llu ", (unsigned long long)total_tbhits);
    }
    printf("pv");
    char buf[8];
    for (int i = 0; i < st->pv_len[0]; i++) {
        move_to_uci(st->pv[0][i], buf);
        printf(" %s", buf);
    }
    printf("\n");
    fflush(stdout);
}

void search_go(Board *b, const EngineSettings *cfg, SearchState *st) {
    lmr_init();
    tt_new_search();
    __atomic_store_n(&g_smp_stop, 0, __ATOMIC_RELAXED);
    memset(st->pv, 0, sizeof(st->pv));
    memset(st->pv_len, 0, sizeof(st->pv_len));
    memset(st->killers, 0, sizeof(st->killers));
    memset(st->countermoves, 0, sizeof(st->countermoves));
    memset(st->move_stack, 0, sizeof(st->move_stack));
    memset(st->excluded, 0, sizeof(st->excluded));
    memset(st->double_ext, 0, sizeof(st->double_ext));
    if (st->hist_gen != g_hist_clear_gen) {
        memset(st->history, 0, sizeof(st->history));
        memset(st->cap_hist, 0, sizeof(st->cap_hist));
        memset(st->cont_hist, 0, sizeof(st->cont_hist));
        memset(st->pawn_corr, 0, sizeof(st->pawn_corr));
        memset(st->nonpawn_corr, 0, sizeof(st->nonpawn_corr));
        memset(st->minor_corr, 0, sizeof(st->minor_corr));
        memset(st->major_corr, 0, sizeof(st->major_corr));
        memset(st->cont_corr, 0, sizeof(st->cont_corr));
        memset(st->cont_corr2, 0, sizeof(st->cont_corr2));
        st->hist_gen = g_hist_clear_gen;
    } else {
        for (int p = 0; p < 14; p++)
            for (int s = 0; s < 64; s++) {
                st->history[p][s] >>= 1;
                for (int v = 0; v < 7; v++) st->cap_hist[p][s][v] >>= 1;
            }
    }
    st->nodes = 0;
    st->tb_hits = 0;
    st->stop = 0;
    st->completed_depth = 0;
    memset(st->root_nodes, 0, sizeof(st->root_nodes));
    st->thread_id = 0;
    st->start_time_ms = now_ms();

    /* Opening Book lookup */
    Move book_m = {0};
    if (book_probe(b, cfg, &book_m)) {
        char buf[8];
        move_to_uci(book_m, buf);
        printf("info depth 1 score cp 0 nodes 1 string book move %s\n", buf);
        printf("bestmove %s\n", buf);
        fflush(stdout);
        st->best_move = book_m;
        return;
    }

    Move legal[MAX_MOVES];
    b->nnue_dirty = true;
    int nlegal = gen_legal_moves(b, legal);
    if (nlegal == 0) {
        printf("bestmove 0000\n");
        fflush(stdout);
        return;
    }
    st->best_move = legal[0];
    if (!cfg->classic_style && cfg->use_nnue) {
        nnue_refresh(b);
    }

    int max_d = st->max_depth > 0 ? st->max_depth : (MAX_PLY - 1);
    if (max_d >= MAX_PLY) max_d = MAX_PLY - 1;
    if (nlegal == 1 && !st->infinite && !st->ponder && st->max_depth == 0 && st->max_nodes == 0) {
        if (max_d > 4) max_d = 4;
    }

    int n_helpers = (cfg->threads > 1) ? (cfg->threads - 1) : 0;
    if (n_helpers > 63) n_helpers = 63;
    pool_ensure(n_helpers);
    int started = g_pool_count;
    if (started > 0 && g_pool_workers) {
        size_t board_prefix = offsetof(Board, hash_history);
        size_t hist_bytes = (size_t)(b->game_ply > 0 ? b->game_ply : 1) * sizeof(uint64_t);
        if (hist_bytes > sizeof(b->hash_history)) hist_bytes = sizeof(b->hash_history);
        for (int i = 0; i < started; i++) {
            WorkerCtx *w = &g_pool_workers[i];
            memcpy(&w->b, b, board_prefix);
            memcpy(w->b.hash_history, b->hash_history, hist_bytes);
            if (!cfg->classic_style && cfg->use_nnue) {
                w->b.acc_ply = 0;
                w->b.nnue_dirty = false;
                memcpy(&w->b.nnue_acc[0], &b->nnue_acc[0], sizeof(NnueAcc));
            } else {
                w->b.acc_ply = 0;
                w->b.nnue_dirty = true;
            }
            w->cfg = cfg;
            w->st.nodes = 0;
            w->st.tb_hits = 0;
            w->st.stop = 0;
            w->st.max_depth = st->max_depth;
            w->st.start_time_ms = st->start_time_ms;
            w->st.stop_time_ms = st->stop_time_ms;
            w->st.soft_time_ms = st->soft_time_ms;
            w->st.alloc_ms = st->alloc_ms;
            w->st.infinite = st->infinite;
            w->st.ponder = st->ponder;
            w->st.max_nodes = st->max_nodes;
            w->st.best_move = st->best_move;
            w->st.ponder_move = (Move){0};
            w->st.best_score = 0;
            memset(w->st.pv_len, 0, sizeof(w->st.pv_len));
            memset(w->st.killers, 0, sizeof(w->st.killers));
            memset(w->st.countermoves, 0, sizeof(w->st.countermoves));
            memset(w->st.move_stack, 0, sizeof(w->st.move_stack));
            memset(w->st.excluded, 0, sizeof(w->st.excluded));
            memset(w->st.double_ext, 0, sizeof(w->st.double_ext));
            if (w->st.hist_gen != g_hist_clear_gen) {
                memset(w->st.history, 0, sizeof(w->st.history));
                memset(w->st.cap_hist, 0, sizeof(w->st.cap_hist));
                memset(w->st.cont_hist, 0, sizeof(w->st.cont_hist));
                memset(w->st.pawn_corr, 0, sizeof(w->st.pawn_corr));
                memset(w->st.nonpawn_corr, 0, sizeof(w->st.nonpawn_corr));
                memset(w->st.minor_corr, 0, sizeof(w->st.minor_corr));
                memset(w->st.major_corr, 0, sizeof(w->st.major_corr));
                memset(w->st.cont_corr, 0, sizeof(w->st.cont_corr));
                memset(w->st.cont_corr2, 0, sizeof(w->st.cont_corr2));
                w->st.hist_gen = g_hist_clear_gen;
            } else {
                for (int p = 0; p < 14; p++)
                    for (int s = 0; s < 64; s++) {
                        w->st.history[p][s] >>= 1;
                        for (int v = 0; v < 7; v++) w->st.cap_hist[p][s][v] >>= 1;
                    }
            }
            w->st.thread_id = i + 1;
            w->max_d = max_d;
        }
        pool_lock();
        g_pool_active = started;
        g_pool_job_id++;
        pool_broadcast_job();
        pool_unlock();
    }

    int prev_score = 0;
    Move prev_best_move = {0};
    int bm_stability = 0;
    for (int d = 1; d <= max_d; d++) {
        int alpha = -INF_SCORE;
        int beta  =  INF_SCORE;
        int delta = 30;
        if (d >= 4 && prev_score > -MATE_SCORE + 500 && prev_score < MATE_SCORE - 500) {
            alpha = prev_score - delta;
            beta  = prev_score + delta;
        }

        int score;
        bool root_chk = in_check(b, b->side);
        st->root_depth = d;
        st->seldepth = d;
        while (1) {
            score = alphabeta(b, cfg, st, d, alpha, beta, 0, true, root_chk, false);
            if (st->stop) break;
            if (score > alpha && st->pv_len[0] > 0) {
                bool changed = !same_move(st->best_move, st->pv[0][0]);
                st->best_move = st->pv[0][0];
                if (st->pv_len[0] >= 2) st->ponder_move = st->pv[0][1];
                if (changed && score >= beta) {
                    print_uci_info(st, g_pool_workers, started, d, score, now_ms() - st->start_time_ms);
                }
            }
            if (score <= alpha) {
                beta = (alpha + beta) / 2;
                alpha = (delta >= 600) ? -INF_SCORE : (alpha - delta);
                delta += delta / 2 + 10;
            } else if (score >= beta) {
                beta = (delta >= 600) ? INF_SCORE : (beta + delta);
                delta += delta / 2 + 10;
            } else {
                break;
            }
        }

        if (st->stop) break;
        if (st->pv_len[0] > 0) {
            st->best_move = st->pv[0][0];
            st->ponder_move = (st->pv_len[0] >= 2) ? st->pv[0][1] : (Move){0};
        }
        st->best_score = score;
        st->completed_depth = d;
        int64_t elapsed = now_ms() - st->start_time_ms;
        print_uci_info(st, g_pool_workers, started, d, score, elapsed);

        if (same_move(st->best_move, prev_best_move)) {
            if (bm_stability < 5) bm_stability++;
        } else {
            bm_stability = 0;
            prev_best_move = st->best_move;
        }

        int64_t base_soft_dur = (st->soft_time_ms > st->start_time_ms) ? (st->soft_time_ms - st->start_time_ms) : 0;
        if (!st->infinite && base_soft_dur > 0) {
            int64_t eff_soft = base_soft_dur;
            if (d >= 5 && st->stop_time_ms > st->soft_time_ms) {
                static const double stab_scale[6] = { 1.32, 1.14, 1.02, 0.92, 0.85, 0.80 };
                double bm_frac = (st->nodes > 0)
                    ? (double)st->root_nodes[st->best_move.from][st->best_move.to] / (double)st->nodes
                    : 0.5;
                if (bm_frac > 1.0) bm_frac = 1.0;
                double node_scale = (1.60 - bm_frac) * 1.08;
                if (node_scale < 0.72) node_scale = 0.72;
                if (node_scale > 1.55) node_scale = 1.55;
                double drop_scale = 1.0;
                int drop = prev_score - score;
                if (drop >= 160) drop_scale = 1.75;
                else if (drop >= 80) drop_scale = 1.45;
                else if (drop >= 30) drop_scale = 1.20;
                eff_soft = (int64_t)((double)base_soft_dur * stab_scale[bm_stability] * node_scale * drop_scale);
                int64_t max_dur = st->stop_time_ms - st->start_time_ms;
                if (eff_soft > max_dur) eff_soft = max_dur;
                if (eff_soft < 1) eff_soft = 1;
            }
            if (elapsed >= eff_soft) {
                break;
            }
        }
        prev_score = score;
        if (score > MATE_SCORE - 500 || score < -MATE_SCORE + 500) {
            if (!st->ponder && d >= 4) break;
        }
    }

    __atomic_store_n(&g_smp_stop, 1, __ATOMIC_RELAXED);
    if (started > 0) {
        pool_lock();
        while (g_pool_active > 0) {
            pool_wait_done();
        }
        pool_unlock();
        for (int i = 0; i < started; i++) {
            st->nodes += g_pool_workers[i].st.nodes;
            st->tb_hits += g_pool_workers[i].st.tb_hits;
        }

        /* Lazy SMP best-thread voting */
        const SearchState *cands[64];
        int ncands = 0;
        if (st->completed_depth > 0 && st->best_move.piece_spec != 0) cands[ncands++] = st;
        for (int i = 0; i < started && ncands < 64; i++) {
            if (g_pool_workers[i].st.completed_depth > 0 && g_pool_workers[i].st.best_move.piece_spec != 0) {
                cands[ncands++] = &g_pool_workers[i].st;
            }
        }
        if (ncands > 1) {
            int min_sc = cands[0]->best_score;
            for (int i = 1; i < ncands; i++) {
                if (cands[i]->best_score < min_sc) min_sc = cands[i]->best_score;
            }
            const SearchState *best_th = cands[0];
            int64_t best_votes = -1;
            for (int i = 0; i < ncands; i++) {
                int64_t votes = 0;
                for (int j = 0; j < ncands; j++) {
                    if (same_move(cands[i]->best_move, cands[j]->best_move)) {
                        votes += (int64_t)(cands[j]->best_score - min_sc + 20) * (int64_t)cands[j]->completed_depth;
                    }
                }
                if (votes > best_votes ||
                    (votes == best_votes && (cands[i]->completed_depth > best_th->completed_depth ||
                     (cands[i]->completed_depth == best_th->completed_depth && cands[i]->best_score > best_th->best_score)))) {
                    best_votes = votes;
                    best_th = cands[i];
                }
            }
            if (best_th != st) {
                st->best_move = best_th->best_move;
                st->ponder_move = best_th->ponder_move;
                st->best_score = best_th->best_score;
                st->completed_depth = best_th->completed_depth;
                memcpy(st->pv[0], best_th->pv[0], sizeof(st->pv[0]));
                st->pv_len[0] = best_th->pv_len[0];
                print_uci_info(st, g_pool_workers, 0, st->completed_depth, st->best_score, now_ms() - st->start_time_ms);
            }
        }
    }

    /* UCI spec: during go ponder, wait for stop or ponderhit before outputting bestmove */
    while (st->ponder && !st->stop) {
        char line[256];
        if (fgets(line, sizeof(line), stdin) == NULL) break;
        if (strncmp(line, "stop", 4) == 0 || strncmp(line, "ponderhit", 9) == 0) {
            st->ponder = 0;
            break;
        } else if (strncmp(line, "isready", 7) == 0) {
            printf("readyok\n");
            fflush(stdout);
        } else if (strncmp(line, "quit", 4) == 0) {
            exit(0);
        }
    }

    char buf[8], pbuf[8];
    move_to_uci(st->best_move, buf);
    if (cfg->ponder && st->ponder_move.piece_spec != 0) {
        move_to_uci(st->ponder_move, pbuf);
        printf("bestmove %s ponder %s\n", buf, pbuf);
    } else {
        printf("bestmove %s\n", buf);
    }
    fflush(stdout);
}
