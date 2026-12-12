#include "client_app.h"
#include "common.h"
#include "logger.h"
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_SAMPLES_PER_THREAD 20000

typedef struct {
    int                thread_id;
    const char        *host;
    int                port;
    int                duration_sec;
    int                unthrottled;
    pthread_barrier_t *barrier;

    /* Per-thread metrics (Lock-free during execution!) */
    uint64_t           req_sent;
    uint64_t           req_ok;
    uint64_t           req_fail;
    uint64_t           tiles_painted;
    double             latency_sum_ms;
    double            *samples_ms;
    size_t             sample_count;
} BotThreadArg;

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

/* Individual AI Bot Thread: Connects, waits at barrier, then swarms center */
static void *bot_worker_thread(void *arg) {
    BotThreadArg *bot = (BotThreadArg *)arg;
    unsigned int rng = (unsigned int)(time(NULL) ^ (bot->thread_id * 2654435761U));

    int fd = connect_to_server(bot->host, bot->port);
    if (fd < 0) {
        bot->req_fail++;
        pthread_barrier_wait(bot->barrier);
        return NULL;
    }
    set_socket_timeout(fd, 5);

    /* 1. Assign bot evenly to RED, BLUE, YELLOW, GREEN */
    uint8_t team = (uint8_t)((bot->thread_id % 4) + 1);
    PayloadLoginReq lreq;
    memset(&lreq, 0, sizeof(lreq));
    snprintf(lreq.name, sizeof(lreq.name), "AI_%03d", bot->thread_id);
    lreq.pref_team = team;
    lreq.is_bot    = 1;

    uint32_t seq = 1;
    PacketHeader hdr;
    PayloadLoginResp lresp;
    uint32_t blen = 0;

    if (send_packet(fd, OP_LOGIN_REQ, seq++, &lreq, sizeof(lreq)) != PROTO_OK ||
        recv_packet(fd, &hdr, &lresp, sizeof(lresp), &blen) != PROTO_OK ||
        hdr.opcode != OP_LOGIN_RESP) {
        bot->req_fail++;
        close(fd);
        pthread_barrier_wait(bot->barrier);
        return NULL;
    }

    int cur_x = ntohs(lresp.spawn_x);
    int cur_y = ntohs(lresp.spawn_y);

    /* 2. Synchronize all 100+ threads to fire simultaneously */
    pthread_barrier_wait(bot->barrier);

    double start_ms = now_precise_ms();
    double end_ms   = start_ms + (double)bot->duration_sec * 1000.0;
    double half_ms  = start_ms + (double)bot->duration_sec * 500.0;

    while (1) {
        double t0 = now_precise_ms();
        if (t0 >= end_ms) break;

        /* AI Swarm Strategy:
         * First 50% duration (outside center): 70% march toward (250, 250), 30% flank.
         * Second 50% or inside center battleground: aggressive 360-degree turf battle.
         */
        int dx = 0, dy = 0;
        int dist_cx = (MAP_W / 2) - cur_x;
        int dist_cy = (MAP_H / 2) - cur_y;
        int in_center = (abs(dist_cx) < 70 && abs(dist_cy) < 70);

        if (!in_center && t0 < half_ms && (rand_r(&rng) % 100) < 70) {
            int step_x = (rand_r(&rng) % 2) + 2; /* 2..3 */
            int step_y = (rand_r(&rng) % 2) + 2;
            dx = (dist_cx > 0) ? step_x : (dist_cx < 0 ? -step_x : 0);
            dy = (dist_cy > 0) ? step_y : (dist_cy < 0 ? -step_y : 0);
        } else {
            dx = (int)(rand_r(&rng) % 7) - 3;    /* -3..+3 */
            dy = (int)(rand_r(&rng) % 7) - 3;
            if (dx == 0 && dy == 0) dx = 2;
        }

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
            bot->tiles_painted += ntohs(mack.painted_count);
            bot->latency_sum_ms += rtt_ms;
            if (bot->sample_count < MAX_SAMPLES_PER_THREAD) {
                bot->samples_ms[bot->sample_count++] = rtt_ms;
            }
        } else {
            bot->req_fail++;
            break;
        }

        if (!bot->unthrottled) {
            usleep(2000); /* 2ms pacing -> ~30,000+ TPS across 100 bots while keeping UI smooth */
        }
    }

    send_packet(fd, OP_LOGOUT, seq++, NULL, 0);
    close(fd);
    return NULL;
}

int run_stress_test(const char *host, int port, int num_threads, int duration_sec, int unthrottled) {
    if (num_threads < 1) num_threads = 100;
    if (duration_sec < 1) duration_sec = 15;

    printf("======================================================================\n");
    printf("  TurfGrid High-Concurrency Multi-Threaded Stress Test Engine\n");
    printf("======================================================================\n");
    printf("  Target Server : %s:%d\n", host, port);
    printf("  Concurrency   : %d Threads (4 Factions: RED / BLUE / YELLOW / GREEN)\n", num_threads);
    printf("  Duration      : %d seconds (%s)\n", duration_sec,
           unthrottled ? "Unthrottled Max-Load" : "2ms Paced Swarm");
    printf("----------------------------------------------------------------------\n");

    pthread_t    *tids = calloc((size_t)num_threads, sizeof(pthread_t));
    BotThreadArg *args = calloc((size_t)num_threads, sizeof(BotThreadArg));
    pthread_barrier_t barrier;
    pthread_barrier_init(&barrier, NULL, (unsigned int)num_threads);

    for (int i = 0; i < num_threads; i++) {
        args[i].thread_id    = i;
        args[i].host         = host;
        args[i].port         = port;
        args[i].duration_sec = duration_sec;
        args[i].unthrottled  = unthrottled;
        args[i].barrier      = &barrier;
        args[i].samples_ms   = malloc(sizeof(double) * MAX_SAMPLES_PER_THREAD);
        pthread_create(&tids[i], NULL, bot_worker_thread, &args[i]);
    }

    printf("[*] Spawned %d concurrent AI threads... Battle in progress!\n", num_threads);
    double wall_start = now_precise_ms();

    uint64_t total_sent = 0, total_ok = 0, total_fail = 0, total_painted = 0;
    double   total_lat_ms = 0.0;
    size_t   total_samples = 0;

    for (int i = 0; i < num_threads; i++) {
        pthread_join(tids[i], NULL);
        total_sent    += args[i].req_sent;
        total_ok      += args[i].req_ok;
        total_fail    += args[i].req_fail;
        total_painted += args[i].tiles_painted;
        total_lat_ms  += args[i].latency_sum_ms;
        total_samples += args[i].sample_count;
    }

    double elapsed_sec = (now_precise_ms() - wall_start) / 1000.0;
    if (elapsed_sec <= 0.0) elapsed_sec = 0.001;
    pthread_barrier_destroy(&barrier);

    /* Aggregate latency distribution (Min / Avg / P50 / P95 / P99 / Max) */
    double min_ms = 0, p50_ms = 0, p95_ms = 0, p99_ms = 0, max_ms = 0;
    double avg_ms = (total_ok > 0) ? (total_lat_ms / (double)total_ok) : 0.0;

    if (total_samples > 0) {
        double *all = malloc(sizeof(double) * total_samples);
        size_t pos = 0;
        for (int i = 0; i < num_threads; i++) {
            memcpy(all + pos, args[i].samples_ms, sizeof(double) * args[i].sample_count);
            pos += args[i].sample_count;
        }
        qsort(all, total_samples, sizeof(double), cmp_double);
        min_ms = all[0];
        p50_ms = all[(size_t)(total_samples * 0.50)];
        p95_ms = all[(size_t)(total_samples * 0.95)];
        p99_ms = all[(size_t)(total_samples * 0.99)];
        max_ms = all[total_samples - 1];
        free(all);
    }

    for (int i = 0; i < num_threads; i++) free(args[i].samples_ms);
    free(args);
    free(tids);

    double success_rate = (total_sent > 0) ? ((double)total_ok * 100.0 / (double)total_sent) : 0.0;
    double throughput   = (double)total_ok / elapsed_sec;

    printf("\n==================== STRESS TEST REPORT ====================\n");
    printf("  Elapsed Time      : %.2f sec\n", elapsed_sec);
    printf("  Concurrent Bots   : %d threads\n", num_threads);
    printf("  Total Requests    : %llu\n", (unsigned long long)total_sent);
    printf("  Successful        : %llu (%.2f%%)\n", (unsigned long long)total_ok, success_rate);
    printf("  Failed / Timeout  : %llu\n", (unsigned long long)total_fail);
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
