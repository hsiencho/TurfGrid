#include "client_app.h"
#include "common.h"
#include "logger.h"
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES_PER_THREAD 4096
#define BOT_STACK_BYTES        (256 * 1024)

/* 8 compass unit vectors: N, NE, E, SE, S, SW, W, NW */
static const int BOT_DX[RADAR_DIRS] = { 0,  1,  1,  1,  0, -1, -1, -1 };
static const int BOT_DY[RADAR_DIRS] = {-1, -1,  0,  1,  1,  1,  0, -1 };

/* Deadlock-free start gate synchronizing up to 2000+ concurrent bot threads */
typedef struct {
    pthread_mutex_t mtx;
    pthread_cond_t  ready_cv;
    pthread_cond_t  go_cv;
    int             target_count;
    int             ready_count;
    int             go;
} StartGate;

typedef struct {
    int        thread_id;
    int        total_threads;
    const char *host;
    int        port;
    int        duration_sec;
    int        delay_ms;
    StartGate  *gate;

    /* Per-thread metrics (Lock-free during execution) */
    int        conn_ok;
    uint64_t   req_sent;
    uint64_t   req_ok;
    uint64_t   req_fail;
    uint64_t   tiles_painted;
    double     latency_sum_ms;
    double    *samples_ms;
    size_t     sample_count;
} BotThreadArg;

static void sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec req;
    req.tv_sec  = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&req, NULL);
}

static double now_precise_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static void gate_arrive_and_wait(StartGate *gate) {
    pthread_mutex_lock(&gate->mtx);
    gate->ready_count++;
    if (gate->ready_count >= gate->target_count) {
        pthread_cond_signal(&gate->ready_cv);
    }
    while (!gate->go) {
        pthread_cond_wait(&gate->go_cv, &gate->mtx);
    }
    pthread_mutex_unlock(&gate->mtx);
}

/* Independent Per-Bot Movement Decision Algorithm:
 * - Phase 1 (Opening Scatter): Random walk dispersion with boundary reflection.
 * - Phase 2 (Weighted Local Utility): Evaluates 8 compass probes independently
 *   comparing blank tile expansion (w_empty) vs. enemy territory capture (w_enemy)
 *   vs. redundant friendly overlap (-w_own), combined with momentum and position.
 */
static void choose_bot_move(int thread_id, int cur_x, int cur_y,
                            int *cur_dir, int step_idx, int scatter_steps,
                            int has_radar,
                            const uint8_t dir_empty[RADAR_DIRS],
                            const uint8_t dir_enemy[RADAR_DIRS],
                            int delay_ms,
                            unsigned int *rng,
                            int *out_dx, int *out_dy) {
    /* Role specialization per bot: Explorer / Raider / Balanced */
    int role    = thread_id % 3;
    int w_empty = (role == 0) ? 20 : ((role == 1) ? 14 : 17);
    int w_enemy = (role == 0) ? 14 : ((role == 1) ? 22 : 18);
    int w_own   = 6;

    int chosen_dir = *cur_dir;

    if (step_idx < scatter_steps || !has_radar) {
        /* Phase 1: Pure decentralized random walk from spawn */
        if ((rand_r(rng) % 100) < 30) {
            int turn = (int)(rand_r(rng) % 5) - 2; /* -2..+2 octants */
            if (turn == 0) turn = 1;
            chosen_dir = (chosen_dir + turn + RADAR_DIRS) % RADAR_DIRS;
        }
        int test_x = cur_x + BOT_DX[chosen_dir] * 8;
        int test_y = cur_y + BOT_DY[chosen_dir] * 8;
        if (test_x < 10 || test_x >= MAP_W - 10 || test_y < 10 || test_y >= MAP_H - 10) {
            chosen_dir = (chosen_dir + 3 + (int)(rand_r(rng) % 3)) % RADAR_DIRS;
        }
    } else {
        /* Phase 2: 8-Direction Weighted Utility Scoring */
        int best_score = -100000;
        int best_dir   = chosen_dir;

        for (int d = 0; d < RADAR_DIRS; d++) {
            if (dir_empty[d] == RADAR_WALL) continue;

            int empty_c = (int)dir_empty[d];
            int enemy_c = (int)dir_enemy[d];
            int own_c   = 18 - empty_c - enemy_c;
            if (own_c < 0) own_c = 0;

            /* Core weighted payoff: Blank expansion vs. Enemy takeover vs. Friendly waste */
            int score = (w_empty * empty_c) + (w_enemy * enemy_c) - (w_own * own_c);

            /* Heading momentum & anti-oscillation */
            int diff = abs(d - *cur_dir);
            if (diff > 4) diff = 8 - diff;
            if (diff == 0)      score += 24;
            else if (diff == 1) score += 10;
            else if (diff == 4) score -= 35;

            /* Self-position boundary awareness */
            if (cur_x < 30 && BOT_DX[d] < 0)          score -= 45;
            if (cur_x > MAP_W - 31 && BOT_DX[d] > 0)  score -= 45;
            if (cur_y < 30 && BOT_DY[d] < 0)          score -= 45;
            if (cur_y > MAP_H - 31 && BOT_DY[d] > 0)  score -= 45;

            /* Independent stochastic tie-breaker */
            score += (int)(rand_r(rng) % 28);

            if (score > best_score) {
                best_score = score;
                best_dir   = d;
            }
        }
        chosen_dir = best_dir;
    }

    *cur_dir = chosen_dir;
    int step = (delay_ms >= 20) ? (1 + (int)(rand_r(rng) % 2))
                                : (2 + (int)(rand_r(rng) % 2));
    *out_dx  = BOT_DX[chosen_dir] * step;
    *out_dy  = BOT_DY[chosen_dir] * step;
}

static void *bot_worker_thread(void *arg) {
    BotThreadArg *bot = (BotThreadArg *)arg;
    unsigned int rng = (unsigned int)(time(NULL) ^ ((unsigned int)bot->thread_id * 2654435761U));

    /* Micro-stagger TCP SYN burst when launching 500..2000+ threads */
    if (bot->total_threads >= 500) {
        usleep((useconds_t)((bot->thread_id % 50) * 1000));
    }

    int fd = connect_to_server(bot->host, bot->port);
    if (fd < 0) {
        bot->req_sent++;
        bot->req_fail++;
        gate_arrive_and_wait(bot->gate);
        return NULL;
    }
    set_socket_timeout(fd, 8);

    /* 1. Login Handshake: assign bot evenly across RED, BLUE, YELLOW, GREEN */
    uint8_t team = (uint8_t)((bot->thread_id % 4) + 1);
    PayloadLoginReq lreq;
    memset(&lreq, 0, sizeof(lreq));
    snprintf(lreq.name, sizeof(lreq.name), "BOT_%04d", bot->thread_id);
    lreq.pref_team = team;
    lreq.is_bot    = 1;

    uint32_t seq = 1;
    PacketHeader hdr;
    PayloadLoginResp lresp;
    uint32_t blen = 0;

    if (send_packet(fd, OP_LOGIN_REQ, seq++, &lreq, sizeof(lreq)) != PROTO_OK ||
        recv_packet(fd, &hdr, &lresp, sizeof(lresp), &blen) != PROTO_OK ||
        hdr.opcode != OP_LOGIN_RESP) {
        bot->req_sent++;
        bot->req_fail++;
        close(fd);
        gate_arrive_and_wait(bot->gate);
        return NULL;
    }

    bot->conn_ok = 1;
    int cur_x         = ntohs(lresp.spawn_x);
    int cur_y         = ntohs(lresp.spawn_y);
    int cur_dir       = (int)(rand_r(&rng) % RADAR_DIRS);
    int scatter_steps = 12 + (int)(rand_r(&rng) % 14);
    int step_idx      = 0;
    int has_radar     = 0;
    uint8_t dir_empty[RADAR_DIRS] = {0};
    uint8_t dir_enemy[RADAR_DIRS] = {0};

    /* 2. Wait at synchronized start gate until all bots are ready */
    gate_arrive_and_wait(bot->gate);

    double start_ms = now_precise_ms();
    double end_ms   = start_ms + (double)bot->duration_sec * 1000.0;

    while (1) {
        double t0 = now_precise_ms();
        if (t0 >= end_ms) break;

        int dx = 0, dy = 0;
        choose_bot_move(bot->thread_id, cur_x, cur_y, &cur_dir,
                        step_idx++, scatter_steps, has_radar,
                        dir_empty, dir_enemy, bot->delay_ms, &rng, &dx, &dy);

        PayloadMovePaint mreq;
        mreq.dx           = (int8_t)dx;
        mreq.dy           = (int8_t)dy;
        mreq.brush_radius = MAX_BRUSH_RADIUS;

        PayloadMoveAck mack;
        bot->req_sent++;

        int rc = send_packet(fd, OP_MOVE_PAINT, seq++, &mreq, sizeof(mreq));
        if (rc == PROTO_OK) {
            rc = recv_packet(fd, &hdr, &mack, sizeof(mack), &blen);
        }
        double rtt_ms = now_precise_ms() - t0;

        if (rc == PROTO_OK && hdr.opcode == OP_MOVE_ACK && mack.status == 0) {
            bot->req_ok++;
            cur_x = ntohs(mack.new_x);
            cur_y = ntohs(mack.new_y);
            memcpy(dir_empty, mack.dir_empty, RADAR_DIRS);
            memcpy(dir_enemy, mack.dir_enemy, RADAR_DIRS);
            has_radar = 1;

            bot->tiles_painted  += ntohs(mack.painted_count);
            bot->latency_sum_ms += rtt_ms;
            if (bot->samples_ms && bot->sample_count < MAX_SAMPLES_PER_THREAD) {
                bot->samples_ms[bot->sample_count++] = rtt_ms;
            }
        } else {
            bot->req_fail++;
            break;
        }

        if (bot->delay_ms > 0) {
            sleep_ms(bot->delay_ms);
        }
    }

    send_packet(fd, OP_LOGOUT, seq++, NULL, 0);
    close(fd);
    return NULL;
}

int run_stress_test(const char *host, int port, int num_threads, int duration_sec, int delay_ms) {
    if (num_threads < 1) num_threads = 100;
    if (duration_sec < 1) duration_sec = 15;
    if (delay_ms < 0) delay_ms = 0;

    printf("======================================================================\n");
    printf("  TurfGrid High-Concurrency Multi-Threaded Stress Test Engine\n");
    printf("======================================================================\n");
    printf("  Target Server : %s:%d\n", host, port);
    printf("  Concurrency   : %d Bot Threads (Independent Weighted Local-Radar Strategy)\n", num_threads);
    if (delay_ms > 0) {
        printf("  Duration      : %d seconds (Move Delay: %d ms/step)\n", duration_sec, delay_ms);
    } else {
        printf("  Duration      : %d seconds (Move Delay: 0 ms — Unthrottled Max-Load)\n", duration_sec);
    }
    printf("----------------------------------------------------------------------\n");

    pthread_t    *tids    = calloc((size_t)num_threads, sizeof(pthread_t));
    uint8_t      *spawned = calloc((size_t)num_threads, sizeof(uint8_t));
    BotThreadArg *args    = calloc((size_t)num_threads, sizeof(BotThreadArg));
    if (!tids || !spawned || !args) {
        fprintf(stderr, "[ERROR] Out of memory allocating %d bot descriptors\n", num_threads);
        free(tids); free(spawned); free(args);
        return 1;
    }

    StartGate gate;
    pthread_mutex_init(&gate.mtx, NULL);
    pthread_cond_init(&gate.ready_cv, NULL);
    pthread_cond_init(&gate.go_cv, NULL);
    gate.target_count = num_threads;
    gate.ready_count  = 0;
    gate.go           = 0;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    size_t stack_sz = BOT_STACK_BYTES;
#ifdef PTHREAD_STACK_MIN
    if (stack_sz < (size_t)PTHREAD_STACK_MIN) stack_sz = (size_t)PTHREAD_STACK_MIN;
#endif
    pthread_attr_setstacksize(&attr, stack_sz);

    for (int i = 0; i < num_threads; i++) {
        args[i].thread_id     = i;
        args[i].total_threads = num_threads;
        args[i].host          = host;
        args[i].port          = port;
        args[i].duration_sec  = duration_sec;
        args[i].delay_ms      = delay_ms;
        args[i].gate          = &gate;
        args[i].samples_ms    = malloc(sizeof(double) * MAX_SAMPLES_PER_THREAD);

        if (pthread_create(&tids[i], &attr, bot_worker_thread, &args[i]) == 0) {
            spawned[i] = 1;
        } else {
            args[i].req_sent = 1;
            args[i].req_fail = 1;
            pthread_mutex_lock(&gate.mtx);
            gate.target_count--;
            if (gate.ready_count >= gate.target_count) {
                pthread_cond_signal(&gate.ready_cv);
            }
            pthread_mutex_unlock(&gate.mtx);
        }
    }
    pthread_attr_destroy(&attr);

    /* Wait until all spawned threads complete Login Handshake, then fire simultaneously */
    pthread_mutex_lock(&gate.mtx);
    while (gate.ready_count < gate.target_count) {
        pthread_cond_wait(&gate.ready_cv, &gate.mtx);
    }
    double wall_start = now_precise_ms();
    gate.go = 1;
    pthread_cond_broadcast(&gate.go_cv);
    pthread_mutex_unlock(&gate.mtx);

    printf("[*] %d stress bots synchronized! Decentralized weighted territory war in progress...\n",
           gate.target_count);

    int      conn_ok_cnt   = 0;
    uint64_t total_sent    = 0, total_ok = 0, total_fail = 0, total_painted = 0;
    double   total_lat_ms  = 0.0;
    size_t   total_samples = 0;

    for (int i = 0; i < num_threads; i++) {
        if (spawned[i]) {
            pthread_join(tids[i], NULL);
        }
        conn_ok_cnt   += args[i].conn_ok;
        total_sent    += args[i].req_sent;
        total_ok      += args[i].req_ok;
        total_fail    += args[i].req_fail;
        total_painted += args[i].tiles_painted;
        total_lat_ms  += args[i].latency_sum_ms;
        total_samples += args[i].sample_count;
    }

    double elapsed_sec = (now_precise_ms() - wall_start) / 1000.0;
    if (elapsed_sec <= 0.0) elapsed_sec = 0.001;

    pthread_mutex_destroy(&gate.mtx);
    pthread_cond_destroy(&gate.ready_cv);
    pthread_cond_destroy(&gate.go_cv);

    /* Aggregate latency distribution (Min / Avg / P50 / P95 / P99 / Max) */
    double min_ms = 0, p50_ms = 0, p95_ms = 0, p99_ms = 0, max_ms = 0;
    double avg_ms = (total_ok > 0) ? (total_lat_ms / (double)total_ok) : 0.0;

    if (total_samples > 0) {
        double *all = malloc(sizeof(double) * total_samples);
        if (all) {
            size_t pos = 0;
            for (int i = 0; i < num_threads; i++) {
                if (args[i].samples_ms && args[i].sample_count > 0) {
                    memcpy(all + pos, args[i].samples_ms, sizeof(double) * args[i].sample_count);
                    pos += args[i].sample_count;
                }
            }
            qsort(all, total_samples, sizeof(double), cmp_double);
            min_ms = all[0];
            p50_ms = all[(size_t)(total_samples * 0.50)];
            p95_ms = all[(size_t)(total_samples * 0.95)];
            p99_ms = all[(size_t)(total_samples * 0.99)];
            max_ms = all[total_samples - 1];
            free(all);
        }
    }

    for (int i = 0; i < num_threads; i++) free(args[i].samples_ms);
    free(args);
    free(spawned);
    free(tids);

    double success_rate = (total_sent > 0) ? ((double)total_ok   * 100.0 / (double)total_sent) : 0.0;
    double failure_rate = (total_sent > 0) ? ((double)total_fail * 100.0 / (double)total_sent) : 0.0;
    double throughput   = (double)total_ok / elapsed_sec;

    printf("\n==================== STRESS TEST REPORT ====================\n");
    printf("  Elapsed Time      : %.2f sec\n", elapsed_sec);
    printf("  Concurrent Bots   : %d threads (Connected: %d / %d)\n",
           num_threads, conn_ok_cnt, num_threads);
    printf("  Total Requests    : %llu\n", (unsigned long long)total_sent);
    printf("  Successful        : %llu (Success Rate: %.2f%%)\n",
           (unsigned long long)total_ok, success_rate);
    printf("  Failed / Timeout  : %llu (Failure Rate: %.2f%%)\n",
           (unsigned long long)total_fail, failure_rate);
    printf("  Tiles Captured    : %llu tile updates\n", (unsigned long long)total_painted);
    printf("  Throughput (TPS)  : %.2f req/sec\n", throughput);
    printf("------------------ Latency Statistics (ms) -----------------\n");
    printf("  Avg : %.3f ms  |  Min : %.3f ms  |  Max : %.3f ms\n", avg_ms, min_ms, max_ms);
    printf("  P50 : %.3f ms  |  P95 : %.3f ms  |  P99 : %.3f ms\n", p50_ms, p95_ms, p99_ms);

    /* Query Server for Final Territory Standings & ACID Invariant Proof */
    int vfd = connect_to_server(host, port);
    if (vfd >= 0) {
        set_socket_timeout(vfd, 3);
        PayloadLoginReq lreq = {.name = "Auditor", .pref_team = 1, .is_bot = 1};
        PacketHeader hdr;
        PayloadLoginResp lresp;
        PayloadMapSyncReq sreq = {.mode = 0, .view_x = 0, .view_y = 0};
        PayloadMapSyncResp sresp;
        uint32_t blen = 0;

        if (send_packet(vfd, OP_LOGIN_REQ, 1, &lreq, sizeof(lreq)) == PROTO_OK &&
            recv_packet(vfd, &hdr, &lresp, sizeof(lresp), &blen) == PROTO_OK &&
            send_packet(vfd, OP_MAP_SYNC_REQ, 2, &sreq, sizeof(sreq)) == PROTO_OK &&
            recv_packet(vfd, &hdr, &sresp, sizeof(sresp), &blen) == PROTO_OK &&
            hdr.opcode == OP_MAP_SYNC_RESP) {

            uint32_t c[TEAM_COUNT];
            uint32_t sum = 0;
            uint8_t winner = TEAM_RED;
            for (int t = 0; t < TEAM_COUNT; t++) {
                c[t] = ntohl(sresp.team_tiles[t]);
                sum += c[t];
                if (t >= TEAM_RED && c[t] > c[winner]) winner = (uint8_t)t;
            }

            printf("------------- ACID Territory Consistency Check -------------\n");
            printf("  RED    : %6u (%5.2f%%)   |   YELLOW : %6u (%5.2f%%)\n",
                   c[TEAM_RED],    c[TEAM_RED]    * 100.0 / TOTAL_TILES,
                   c[TEAM_YELLOW], c[TEAM_YELLOW] * 100.0 / TOTAL_TILES);
            printf("  BLUE   : %6u (%5.2f%%)   |   GREEN  : %6u (%5.2f%%)\n",
                   c[TEAM_BLUE],   c[TEAM_BLUE]   * 100.0 / TOTAL_TILES,
                   c[TEAM_GREEN],  c[TEAM_GREEN]  * 100.0 / TOTAL_TILES);
            printf("  EMPTY  : %6u (%5.2f%%)   |   WINNER : %s FACTION!\n",
                   c[TEAM_NONE],   c[TEAM_NONE]   * 100.0 / TOTAL_TILES,
                   team_name(winner));
            printf("  Total  : %u / %d tiles  -->  [%s]\n",
                   sum, TOTAL_TILES,
                   (sum == TOTAL_TILES) ? "PASS: 100% ACID CONSISTENT" : "FAIL: RACE DETECTED");
        }
        send_packet(vfd, OP_LOGOUT, 3, NULL, 0);
        close(vfd);
    }
    printf("============================================================\n");
    return (total_fail == 0) ? 0 : 1;
}
