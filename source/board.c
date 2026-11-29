#include "marty.h"
#include "bitboard.h"
#include "tables.h"
#include <string.h>
#include <ctype.h>
#include <stdio.h>

static int piece_from_char(char c) {
    switch (c) {
        case 'P': return WP; case 'N': return WN; case 'B': return WB;
        case 'R': return WR; case 'Q': return WQ; case 'K': return WK;
        case 'p': return BP; case 'n': return BN; case 'b': return BB;
        case 'r': return BR; case 'q': return BQ; case 'k': return BK;
        default: return EMPTY;
    }
}

static inline int piece_side(int p) {
    return (p >= BP) ? BLACK : WHITE;
}

static inline void bb_put(Board *b, int sq, uint8_t p) {
    uint64_t bit = 1ULL << sq;
    b->squares[sq] = p;
    b->bb[p] |= bit;
    b->occ[piece_side(p)] |= bit;
    b->occ[2] |= bit;
}

static inline void bb_del(Board *b, int sq, uint8_t p) {
    uint64_t bit = ~(1ULL << sq);
    b->squares[sq] = EMPTY;
    b->bb[p] &= bit;
    b->occ[piece_side(p)] &= bit;
    b->occ[2] &= bit;
}

static uint64_t ZOB_PC[14][64];
static uint64_t ZOB_CASTLE[16];
static uint64_t ZOB_EP[8];
static uint64_t ZOB_SIDE = 0;
static uint8_t CASTLE_MASK[64];
static bool g_zob_inited = false;

static uint64_t splitmix64(uint64_t *state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

void zobrist_init(void) {
    if (g_zob_inited) return;
    uint64_t s = 0x4d41525459383030ULL; /* "MARTY800" */
    for (int p = 0; p < 14; p++) {
        for (int sq = 0; sq < 64; sq++) {
            ZOB_PC[p][sq] = (p == EMPTY || p == BORDER) ? 0ULL : splitmix64(&s);
        }
    }
    uint64_t cb[4];
    for (int i = 0; i < 4; i++) cb[i] = splitmix64(&s);
    for (int m = 0; m < 16; m++) {
        uint64_t v = 0;
        for (int i = 0; i < 4; i++) if (m & (1 << i)) v ^= cb[i];
        ZOB_CASTLE[m] = v;
    }
    for (int i = 0; i < 8; i++) ZOB_EP[i] = splitmix64(&s);
    ZOB_SIDE = splitmix64(&s);
    for (int sq = 0; sq < 64; sq++) CASTLE_MASK[sq] = 0x0f;
    CASTLE_MASK[0]  &= (uint8_t)~2;  /* a1: WQ */
    CASTLE_MASK[4]  &= (uint8_t)~3;  /* e1: WK|WQ */
    CASTLE_MASK[7]  &= (uint8_t)~1;  /* h1: WK */
    CASTLE_MASK[56] &= (uint8_t)~8;  /* a8: BQ */
    CASTLE_MASK[60] &= (uint8_t)~12; /* e8: BK|BQ */
    CASTLE_MASK[63] &= (uint8_t)~4;  /* h8: BK */
    g_zob_inited = true;
}

static const uint8_t ZOB_PC_FLAGS[14] = {
    /* EMPTY */ 0,
    /* WP */ 1, /* WN */ 2|8, /* WB */ 2|8, /* WR */ 2|16, /* WQ */ 2|16, /* WK */ 2|8|16,
    /* BORDER */ 0,
    /* BP */ 1, /* BN */ 4|8, /* BB */ 4|8, /* BR */ 4|16, /* BQ */ 4|16, /* BK */ 4|8|16
};

static inline void zob_xor_piece(Board *b, int sq, int p) {
    uint64_t k = ZOB_PC[p][sq];
    uint8_t fl = ZOB_PC_FLAGS[p];
    b->hash ^= k;
    if (fl & 1) b->pawn_hash ^= k;
    else {
        b->nonpawn_hash[(fl >> 2) & 1] ^= k;
        if (fl & 8)  b->minor_hash ^= k;
        if (fl & 16) b->major_hash ^= k;
    }
}

static bool ep_hash_active(const Board *b) {
    if (b->ep_sq < 0) return false;
    uint8_t ep_taker = (b->side == WHITE) ? WP : BP;
    return (BB_PAWN_ATK[b->side ^ 1][b->ep_sq] & b->bb[ep_taker]) != 0;
}

static inline void zob_xor_ep(Board *b) {
    if (ep_hash_active(b)) {
        b->hash ^= ZOB_EP[b->ep_sq & 7];
    }
}

void zobrist_compute_full(Board *b) {
    if (!g_zob_inited) zobrist_init();
    b->hash = 0;
    b->pawn_hash = 0;
    b->nonpawn_hash[0] = 0;
    b->nonpawn_hash[1] = 0;
    b->minor_hash = 0;
    b->major_hash = 0;
    uint64_t occ = b->occ[2];
    while (occ) {
        int sq = pop_lsb(&occ);
        zob_xor_piece(b, sq, b->squares[sq]);
    }
    b->hash ^= ZOB_CASTLE[b->castling];
    if (b->side == BLACK) b->hash ^= ZOB_SIDE;
    zob_xor_ep(b);
}

uint64_t board_tt_key(const Board *b) {
    return b->hash;
}

uint64_t board_book_hash(const Board *b) {
    return b->hash;
}

static void recompute_material_and_counts(Board *b) {
    memset(b->piece_counts, 0, sizeof(b->piece_counts));
    memset(b->bb, 0, sizeof(b->bb));
    b->occ[0] = b->occ[1] = b->occ[2] = 0;
    b->total_pieces = 0;
    b->total_pawns = 0;
    b->w_mat = 0;
    b->b_mat = 0;
    b->mat_balance = 0;
    b->psqt_score = 0;
    b->wk_sq = 0;
    b->bk_sq = 0;

    for (int sq = 0; sq < 64; sq++) {
        uint8_t p = b->squares[sq];
        if (p == EMPTY) continue;
        uint64_t bit = 1ULL << sq;
        b->bb[p] |= bit;
        b->occ[piece_side(p)] |= bit;
        b->occ[2] |= bit;
        b->piece_counts[p]++;
        b->total_pieces++;
        if (p == WP || p == BP) b->total_pawns++;
        if (p == WK) b->wk_sq = (uint8_t)sq;
        if (p == BK) b->bk_sq = (uint8_t)sq;
        int sq120 = sq64_to_120(sq);
        if (p >= WP && p <= WK) {
            b->mat_balance += piece_val[p];
            if (p != WP && p != WK) b->w_mat += piece_val[p];
            if (p == WP) b->psqt_score += wp_psqt[sq120];
        } else if (p >= BP && p <= BK) {
            b->mat_balance -= piece_val[p];
            if (p != BP && p != BK) b->b_mat += piece_val[p];
            if (p == BP) b->psqt_score -= bp_psqt[sq120];
        }
    }
}

void board_init_startpos(Board *b) {
    board_set_fen(b, "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1");
}

bool board_set_fen(Board *b, const char *fen) {
    memset(b, 0, sizeof(*b));
    b->ep_sq = -1;
    const char *p = fen;
    int rank = 7, file = 0;
    while (*p && *p != ' ') {
        if (*p == '/') {
            rank--;
            file = 0;
        } else if (*p >= '1' && *p <= '8') {
            file += (*p - '0');
        } else {
            int pc = piece_from_char(*p);
            if (pc == EMPTY || rank < 0 || file >= 8) return false;
            b->squares[rank * 8 + file] = (uint8_t)pc;
            file++;
        }
        p++;
    }
    while (*p == ' ') p++;
    b->side = (*p == 'b') ? BLACK : WHITE;
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    b->castling = 0;
    if (*p == '-') {
        p++;
    } else {
        while (*p && *p != ' ') {
            if (*p == 'K') b->castling |= 1;
            else if (*p == 'Q') b->castling |= 2;
            else if (*p == 'k') b->castling |= 4;
            else if (*p == 'q') b->castling |= 8;
            p++;
        }
    }
    while (*p == ' ') p++;
    if (*p && *p != '-') {
        int ef = p[0] - 'a';
        int er = p[1] - '1';
        if (ef >= 0 && ef < 8 && er >= 0 && er < 8) {
            b->ep_sq = er * 8 + ef;
        }
    }
    while (*p && *p != ' ') p++;
    while (*p == ' ') p++;
    b->halfmove = 0;
    if (*p && isdigit((unsigned char)*p)) {
        sscanf(p, "%d", &b->halfmove);
    }
    b->rep_start = 0;
    b->game_ply = 1;
    b->acc_ply = 0;
    b->nnue_dirty = true;
    recompute_material_and_counts(b);
    zobrist_compute_full(b);
    b->hash_history[0] = board_tt_key(b);
    return true;
}

bool is_sq_attacked(const Board *b, int sq, int by_side) {
    if (by_side == WHITE) {
        if (BB_PAWN_ATK[BLACK][sq] & b->bb[WP]) return true;
        if (BB_KNIGHT_ATK[sq] & b->bb[WN]) return true;
        if (BB_KING_ATK[sq] & b->bb[WK]) return true;
        if (bb_bishop_attacks(sq, b->occ[2]) & (b->bb[WB] | b->bb[WQ])) return true;
        if (bb_rook_attacks(sq, b->occ[2]) & (b->bb[WR] | b->bb[WQ])) return true;
    } else {
        if (BB_PAWN_ATK[WHITE][sq] & b->bb[BP]) return true;
        if (BB_KNIGHT_ATK[sq] & b->bb[BN]) return true;
        if (BB_KING_ATK[sq] & b->bb[BK]) return true;
        if (bb_bishop_attacks(sq, b->occ[2]) & (b->bb[BB] | b->bb[BQ])) return true;
        if (bb_rook_attacks(sq, b->occ[2]) & (b->bb[BR] | b->bb[BQ])) return true;
    }
    return false;
}

bool in_check(const Board *b, int side) {
    int ksq = (side == WHITE) ? b->wk_sq : b->bk_sq;
    return is_sq_attacked(b, ksq, side ^ 1);
}

bool make_move(Board *b, Move m) {
    if (b->game_ply >= MAX_GAME_PLY - 1) return false;
    Undo *u = &b->undo_stack[b->game_ply];
    u->ep_sq = (int8_t)b->ep_sq;
    u->castling = b->castling;
    u->halfmove = b->halfmove;
    u->rep_start = b->rep_start;
    u->hash = b->hash;
    u->pawn_hash = b->pawn_hash;
    u->nonpawn_hash[0] = b->nonpawn_hash[0];
    u->nonpawn_hash[1] = b->nonpawn_hash[1];
    u->minor_hash = b->minor_hash;
    u->major_hash = b->major_hash;
    u->mat_balance = b->mat_balance;
    u->w_mat = b->w_mat;
    u->b_mat = b->b_mat;
    u->psqt_score = b->psqt_score;

    int from = m.from;
    int to = m.to;
    int spec = MOVE_SPEC(m);
    uint8_t pc = MOVE_PIECE(m);
    uint8_t cap = b->squares[to];
    u->captured = cap;

    if (b->ep_sq >= 0) {
        zob_xor_ep(b);
        b->ep_sq = -1;
    }

    zob_xor_piece(b, from, pc);
    bb_del(b, from, pc);

    if (cap != EMPTY) {
        zob_xor_piece(b, to, cap);
        bb_del(b, to, cap);
        b->piece_counts[cap]--;
        b->total_pieces--;
        if (cap == WP || cap == BP) b->total_pawns--;
        if (cap >= WP && cap <= WK) {
            b->mat_balance -= piece_val[cap];
            if (cap != WP && cap != WK) b->w_mat -= piece_val[cap];
            if (cap == WP) b->psqt_score -= wp_psqt[sq64_to_120(to)];
        } else {
            b->mat_balance += piece_val[cap];
            if (cap != BP && cap != BK) b->b_mat -= piece_val[cap];
            if (cap == BP) b->psqt_score += bp_psqt[sq64_to_120(to)];
        }
    }

    uint8_t ep_pc = EMPTY;
    int ep_cap_sq = 0;
    if (spec == SPEC_EP) {
        ep_cap_sq = (b->side == WHITE) ? (to - 8) : (to + 8);
        ep_pc = b->squares[ep_cap_sq];
        u->captured = ep_pc;
        zob_xor_piece(b, ep_cap_sq, ep_pc);
        bb_del(b, ep_cap_sq, ep_pc);
        b->piece_counts[ep_pc]--;
        b->total_pieces--;
        b->total_pawns--;
        if (ep_pc == WP) {
            b->mat_balance -= piece_val[WP];
            b->psqt_score -= wp_psqt[sq64_to_120(ep_cap_sq)];
        } else {
            b->mat_balance += piece_val[BP];
            b->psqt_score += bp_psqt[sq64_to_120(ep_cap_sq)];
        }
    }

    uint8_t placed = pc;
    if (spec >= SPEC_PROMO_N && spec <= SPEC_PROMO_Q) {
        int promo_offset = spec;
        placed = (b->side == WHITE) ? (uint8_t)promo_offset : (uint8_t)(promo_offset + 7);
        b->piece_counts[pc]--;
        b->piece_counts[placed]++;
        b->total_pawns--;
        if (b->side == WHITE) {
            b->mat_balance += promo_delta[promo_offset];
            b->w_mat += piece_val[placed];
            b->psqt_score -= wp_psqt[sq64_to_120(from)];
        } else {
            b->mat_balance -= promo_delta[promo_offset];
            b->b_mat += piece_val[placed];
            b->psqt_score += bp_psqt[sq64_to_120(from)];
        }
    } else {
        if (pc == WP) b->psqt_score += wp_psqt[sq64_to_120(to)] - wp_psqt[sq64_to_120(from)];
        else if (pc == BP) b->psqt_score -= bp_psqt[sq64_to_120(to)] - bp_psqt[sq64_to_120(from)];
    }

    bb_put(b, to, placed);
    zob_xor_piece(b, to, placed);

    if (pc == WK) b->wk_sq = (uint8_t)to;
    else if (pc == BK) b->bk_sq = (uint8_t)to;

    int r_from = 0, r_to = 0;
    uint8_t castle_rook = EMPTY;
    if (spec == SPEC_CASTLE) {
        castle_rook = (b->side == WHITE) ? WR : BR;
        if (to > from) { r_from = to + 1; r_to = to - 1; }
        else { r_from = to - 2; r_to = to + 1; }
        zob_xor_piece(b, r_from, castle_rook);
        bb_del(b, r_from, castle_rook);
        bb_put(b, r_to, castle_rook);
        zob_xor_piece(b, r_to, castle_rook);
    }

    if (pc == WP && to - from == 16) {
        b->ep_sq = from + 8;
    } else if (pc == BP && from - to == 16) {
        b->ep_sq = from - 8;
    }

    uint8_t new_c = b->castling & CASTLE_MASK[from] & CASTLE_MASK[to];
    if (new_c != b->castling) {
        b->hash ^= ZOB_CASTLE[b->castling] ^ ZOB_CASTLE[new_c];
        b->castling = new_c;
    }

    if (pc == WP || pc == BP || cap != EMPTY || spec == SPEC_EP) b->halfmove = 0;
    else b->halfmove++;

    int moved_side = b->side;
    b->side ^= 1;
    b->hash ^= ZOB_SIDE;
    zob_xor_ep(b);
    b->game_ply++;
    b->hash_history[b->game_ply - 1] = b->hash;

    if (in_check(b, moved_side)) {
        if (!b->nnue_dirty) b->acc_ply++;
        unmake_move(b, m);
        return false;
    }

    if (!b->nnue_dirty) {
        if (b->acc_ply + 1 < NNUE_STACK) {
            uint8_t c_pc = (spec == SPEC_EP) ? ep_pc : cap;
            int c_sq = (spec == SPEC_EP) ? ep_cap_sq : to;
            nnue_update_move(b, b->acc_ply + 1,
                             pc, from, to, placed, c_pc, c_sq, spec, castle_rook, r_from, r_to);
        }
        b->acc_ply++;
    }
    return true;
}

void unmake_move(Board *b, Move m) {
    if (b->game_ply <= 0) return;
    if (!b->nnue_dirty && b->acc_ply > 0) b->acc_ply--;
    b->game_ply--;
    b->side ^= 1;
    Undo *u = &b->undo_stack[b->game_ply];

    int from = m.from;
    int to = m.to;
    int spec = MOVE_SPEC(m);
    uint8_t pc = MOVE_PIECE(m);

    if (spec == SPEC_CASTLE) {
        int r_from, r_to;
        uint8_t rook = (b->side == WHITE) ? WR : BR;
        if (to > from) { r_from = to + 1; r_to = to - 1; }
        else { r_from = to - 2; r_to = to + 1; }
        bb_del(b, r_to, rook);
        bb_put(b, r_from, rook);
    }

    uint8_t moved_on_to = b->squares[to];
    bb_del(b, to, moved_on_to);

    if (spec >= SPEC_PROMO_N && spec <= SPEC_PROMO_Q) {
        b->piece_counts[moved_on_to]--;
        b->piece_counts[pc]++;
        b->total_pawns++;
    }

    bb_put(b, from, pc);
    if (pc == WK) b->wk_sq = (uint8_t)from;
    else if (pc == BK) b->bk_sq = (uint8_t)from;

    if (spec == SPEC_EP) {
        int cap_sq = (b->side == WHITE) ? (to - 8) : (to + 8);
        bb_put(b, cap_sq, u->captured);
        b->piece_counts[u->captured]++;
        b->total_pieces++;
        b->total_pawns++;
    } else if (u->captured != EMPTY) {
        bb_put(b, to, u->captured);
        b->piece_counts[u->captured]++;
        b->total_pieces++;
        if (u->captured == WP || u->captured == BP) b->total_pawns++;
    }

    b->ep_sq = u->ep_sq;
    b->castling = u->castling;
    b->halfmove = u->halfmove;
    b->rep_start = u->rep_start;
    b->hash = u->hash;
    b->pawn_hash = u->pawn_hash;
    b->nonpawn_hash[0] = u->nonpawn_hash[0];
    b->nonpawn_hash[1] = u->nonpawn_hash[1];
    b->minor_hash = u->minor_hash;
    b->major_hash = u->major_hash;
    b->mat_balance = u->mat_balance;
    b->w_mat = u->w_mat;
    b->b_mat = u->b_mat;
    b->psqt_score = u->psqt_score;
}

void make_null_move(Board *b) {
    if (b->game_ply >= MAX_GAME_PLY - 1) return;
    Undo *u = &b->undo_stack[b->game_ply];
    u->ep_sq = (int8_t)b->ep_sq;
    u->halfmove = b->halfmove;
    u->rep_start = b->rep_start;
    u->hash = b->hash;
    if (b->ep_sq >= 0) {
        zob_xor_ep(b);
        b->ep_sq = -1;
    }
    b->halfmove++;
    b->side ^= 1;
    b->hash ^= ZOB_SIDE;
    b->game_ply++;
    b->rep_start = b->game_ply - 1;
    b->hash_history[b->game_ply - 1] = b->hash;
}

void unmake_null_move(Board *b) {
    if (b->game_ply <= 0) return;
    b->game_ply--;
    b->side ^= 1;
    Undo *u = &b->undo_stack[b->game_ply];
    b->ep_sq = u->ep_sq;
    b->halfmove = u->halfmove;
    b->rep_start = u->rep_start;
    b->hash = u->hash;
}

int count_repetitions(const Board *b) {
    uint64_t cur = b->hash_history[b->game_ply - 1];
    int count = 0;
    int limit = b->game_ply - 1 - b->halfmove;
    if (limit < b->rep_start) limit = b->rep_start;
    if (limit < 0) limit = 0;
    for (int i = b->game_ply - 3; i >= limit; i -= 2) {
        if (b->hash_history[i] == cur) count++;
    }
    return count;
}
