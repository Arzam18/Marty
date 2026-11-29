/*
 * sf_relabel.c — High-speed multithreaded C11 Stockfish relabeler for TrainingPos files.
 * Spawns N persistent Stockfish UCI workers over POSIX pipes (zero Python GIL),
 * relabels each position at fixed node budget, filters tactical capture moves,
 * and preserves the original game WDL outcome.
 */
#define _POSIX_C_SOURCE 200809L
#include "training_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>

static const char PC_CH[16] = {
    'P','N','B','R','Q','K','?','?',
    'p','n','b','r','q','k','?','?'
};

static void pos_to_fen(const TrainingPos *p, char *buf) {
    char sq[64];
    memset(sq, 0, sizeof(sq));
    uint64_t t = p->occ;
    int idx = 0;
    while (t && idx < 32) {
        int s = __builtin_ctzll(t);
        t &= t - 1;
        uint8_t nib = ((idx & 1) == 0) ? (p->pcs[idx >> 1] & 0x0f) : (p->pcs[idx >> 1] >> 4);
        sq[s] = PC_CH[nib];
        idx++;
    }
    char *o = buf;
    for (int r = 7; r >= 0; r--) {
        int empty = 0;
        for (int f = 0; f < 8; f++) {
            char c = sq[r * 8 + f];
            if (!c) empty++;
            else {
                if (empty) { *o++ = (char)('0' + empty); empty = 0; }
                *o++ = c;
            }
        }
        if (empty) *o++ = (char)('0' + empty);
        if (r > 0) *o++ = '/';
    }
    char cstr[8];
    int ci = 0;
    uint8_t castle = (p->flags >> 4) & 0x0f;
    /* Only emit castling rights if king & rook are actually on home squares */
    if ((castle & 1) && sq[4] == 'K' && sq[7] == 'R') cstr[ci++] = 'K';
    if ((castle & 2) && sq[4] == 'K' && sq[0] == 'R') cstr[ci++] = 'Q';
    if ((castle & 4) && sq[60] == 'k' && sq[63] == 'r') cstr[ci++] = 'k';
    if ((castle & 8) && sq[60] == 'k' && sq[56] == 'r') cstr[ci++] = 'q';
    if (ci == 0) cstr[ci++] = '-';
    cstr[ci] = '\0';
    sprintf(o, " %c %s - 0 1", p->stm == 0 ? 'w' : 'b', cstr);
}

/* Check if UCI move 'e2e4' lands on an occupied square (capture) or is a promotion */
static int is_tactical_uci(const TrainingPos *p, const char *uci) {
    if (!uci || strlen(uci) < 4) return 1;
    if (strlen(uci) >= 5 && uci[4] != ' ' && uci[4] != '\n' && uci[4] != '\r') return 1;
    int f2 = uci[2] - 'a';
    int r2 = uci[3] - '1';
    if (f2 < 0 || f2 > 7 || r2 < 0 || r2 > 7) return 1;
    int to = r2 * 8 + f2;
    return (p->occ & (1ULL << to)) != 0;
}

static TrainingPos *g_in_buf = NULL;
static size_t g_in_cnt = 0;
static _Atomic size_t g_next_chunk = 0;
static _Atomic size_t g_done = 0;
static _Atomic size_t g_kept = 0;
static FILE *g_out_fp = NULL;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_sf_nodes = 1200;
static const char *g_sf_path = "stockfish";

#define CHUNK_SZ 2048

static void *relabel_worker(void *arg) {
    (void)arg;
    int to_sf[2], from_sf[2];
    if (pipe(to_sf) != 0 || pipe(from_sf) != 0) return NULL;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(to_sf[0], STDIN_FILENO);
        dup2(from_sf[1], STDOUT_FILENO);
        close(to_sf[0]); close(to_sf[1]);
        close(from_sf[0]); close(from_sf[1]);
        execlp(g_sf_path, g_sf_path, (char *)NULL);
        _exit(127);
    }
    close(to_sf[0]);
    close(from_sf[1]);
    FILE *wfp = fdopen(to_sf[1], "w");
    FILE *rfp = fdopen(from_sf[0], "r");

    fprintf(wfp, "uci\nsetoption name Threads value 1\nsetoption name Hash value 16\nisready\n");
    fflush(wfp);
    char line[1024];
    while (fgets(line, sizeof(line), rfp)) {
        if (strncmp(line, "readyok", 7) == 0) break;
    }

    TrainingPos out_chunk[CHUNK_SZ];
    while (1) {
        size_t start = atomic_fetch_add(&g_next_chunk, CHUNK_SZ);
        if (start >= g_in_cnt) break;
        size_t end = start + CHUNK_SZ;
        if (end > g_in_cnt) end = g_in_cnt;

        size_t n_out = 0;
        for (size_t i = start; i < end; i++) {
            TrainingPos p = g_in_buf[i];
            char fen[128];
            pos_to_fen(&p, fen);
            fprintf(wfp, "position fen %s\ngo nodes %d\n", fen, g_sf_nodes);
            fflush(wfp);

            int have_score = 0;
            int stm_cp = 0;
            int is_mate = 0;
            char bestmove[16] = {0};

            while (fgets(line, sizeof(line), rfp)) {
                if (strncmp(line, "info ", 5) == 0) {
                    char *sc = strstr(line, " score cp ");
                    if (sc) {
                        stm_cp = atoi(sc + 10);
                        have_score = 1;
                        is_mate = 0;
                    } else {
                        char *sm = strstr(line, " score mate ");
                        if (sm) {
                            int mv = atoi(sm + 12);
                            stm_cp = (mv > 0) ? 10000 : -10000;
                            have_score = 1;
                            is_mate = 1;
                        }
                    }
                } else if (strncmp(line, "bestmove ", 9) == 0) {
                    sscanf(line + 9, "%15s", bestmove);
                    break;
                }
            }

            if (have_score && !is_mate && !is_tactical_uci(&p, bestmove)) {
                int white_cp = (p.stm == 0) ? stm_cp : -stm_cp;
                if (white_cp > -3000 && white_cp < 3000) {
                    p.score = (int16_t)white_cp;
                    p.flags |= 1;
                    out_chunk[n_out++] = p;
                }
            }
        }

        if (n_out > 0) {
            pthread_mutex_lock(&g_out_mtx);
            fwrite(out_chunk, sizeof(TrainingPos), n_out, g_out_fp);
            pthread_mutex_unlock(&g_out_mtx);
            atomic_fetch_add(&g_kept, n_out);
        }
        atomic_fetch_add(&g_done, end - start);
    }

    fprintf(wfp, "quit\n");
    fflush(wfp);
    fclose(wfp);
    fclose(rfp);
    waitpid(pid, NULL, 0);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <in.bin> <out.bin> <threads> <sf_nodes>\n", argv[0]);
        return 1;
    }
    const char *in_path = argv[1];
    const char *out_path = argv[2];
    int n_threads = atoi(argv[3]);
    g_sf_nodes = atoi(argv[4]);
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 32) n_threads = 32;

    FILE *inf = fopen(in_path, "rb");
    if (!inf) { perror("fopen in"); return 1; }
    fseek(inf, 0, SEEK_END);
    long sz = ftell(inf);
    fseek(inf, 0, SEEK_SET);
    g_in_cnt = (size_t)sz / sizeof(TrainingPos);
    g_in_buf = (TrainingPos *)malloc(g_in_cnt * sizeof(TrainingPos));
    if (!g_in_buf) { fprintf(stderr, "OOM\n"); return 1; }
    if (fread(g_in_buf, sizeof(TrainingPos), g_in_cnt, inf) != g_in_cnt) {
        fprintf(stderr, "short read\n"); return 1;
    }
    fclose(inf);

    g_out_fp = fopen(out_path, "wb");
    if (!g_out_fp) { perror("fopen out"); return 1; }

    printf("sf_relabel: input=%zu pos, threads=%d, sf_nodes=%d\n", g_in_cnt, n_threads, g_sf_nodes);
    fflush(stdout);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pthread_t th[32];
    for (int i = 0; i < n_threads; i++) pthread_create(&th[i], NULL, relabel_worker, NULL);

    while (atomic_load(&g_done) < g_in_cnt) {
        struct timespec ts = { 10, 0 };
        nanosleep(&ts, NULL);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
        size_t done = atomic_load(&g_done);
        size_t kept = atomic_load(&g_kept);
        printf("  [%.0fs] done=%zu/%zu (%.1f%%) kept=%zu (%.0f pos/s, %.1fM/hr)\n",
               sec, done, g_in_cnt, 100.0 * done / (double)g_in_cnt, kept,
               done / (sec > 0.1 ? sec : 0.1), (done / (sec > 0.1 ? sec : 0.1)) * 3600.0 / 1e6);
        fflush(stdout);
    }

    for (int i = 0; i < n_threads; i++) pthread_join(th[i], NULL);
    fclose(g_out_fp);
    free(g_in_buf);

    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) * 1e-9;
    printf("DONE: relabeled %zu -> kept %zu quiet positions in %.1fs (%.0f pos/s)\n",
           g_in_cnt, atomic_load(&g_kept), sec, g_in_cnt / sec);
    return 0;
}
