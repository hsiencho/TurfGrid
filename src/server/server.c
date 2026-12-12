#include "common.h"
#include "ipc.h"
#include "logger.h"
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_WORKER_CLIENTS 640

typedef struct {
    int      fd;
    int      logged_in;
    int      player_slot;
    uint32_t last_seq;
    time_t   last_active;
} ClientConn;

static TurfSharedState *g_shm = NULL;

/* Signal handler for Master & Child processes (SIGINT / SIGTERM) */
static void handle_shutdown_signal(int sig) {
    (void)sig;
    if (g_shm) {
        g_shm->running = 0;
    }
}

static void send_error(int fd, uint32_t seq, uint16_t code, const char *msg) {
    PayloadError err;
    memset(&err, 0, sizeof(err));
    err.err_code = htons(code);
    snprintf(err.msg, sizeof(err.msg), "%s", msg);
    send_packet(fd, OP_ERROR, seq, &err, sizeof(err));
}

static void disconnect_client(TurfSharedState *shm, ClientConn *c) {
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    if (c->logged_in && c->player_slot >= 0) {
        ipc_unregister_player(shm, c->player_slot);
    }
    c->logged_in   = 0;
    c->player_slot = -1;
}

/* Dispatch single validated packet inside a Worker Process */
static int handle_client_packet(TurfSharedState *shm, ClientConn *c,
                                const PacketHeader *hdr, const uint8_t *body,
                                uint32_t body_len) {
    c->last_active = time(NULL);

    /* Security Gate 1: Enforce Login Handshake before any game action */
    if (!c->logged_in && hdr->opcode != OP_LOGIN_REQ && hdr->opcode != OP_HEARTBEAT) {
        LOGS("AUTH", "Blocked unauthenticated opcode 0x%04X on fd=%d", hdr->opcode, c->fd);
        send_error(c->fd, hdr->seq_num, ERR_UNAUTHORIZED, "Login handshake required");
        return 0;
    }

    switch (hdr->opcode) {
        case OP_LOGIN_REQ: {
            if (body_len < sizeof(PayloadLoginReq)) return -1;
            const PayloadLoginReq *req = (const PayloadLoginReq *)body;

            char safe_name[16];
            memcpy(safe_name, req->name, 15);
            safe_name[15] = '\0';

            uint16_t sx = 0, sy = 0;
            uint8_t team = 0;
            int slot = ipc_register_player(shm, safe_name, req->pref_team,
                                           req->is_bot, &sx, &sy, &team);
            if (slot < 0) {
                send_error(c->fd, hdr->seq_num, ERR_SERVER_FULL, "Server player slots full");
                return -1;
            }

            c->logged_in   = 1;
            c->player_slot = slot;

            PayloadLoginResp resp;
            resp.player_id     = htons((uint16_t)slot);
            resp.assigned_team = team;
            resp.spawn_x       = htons(sx);
            resp.spawn_y       = htons(sy);
            send_packet(c->fd, OP_LOGIN_RESP, hdr->seq_num, &resp, sizeof(resp));

            if (!req->is_bot) {
                LOGI("WORKER", "Human player '%s' joined %s at (%u, %u) [slot=%d]",
                     safe_name, team_name(team), sx, sy, slot);
            }
            return 0;
        }

        case OP_MOVE_PAINT: {
            if (body_len < sizeof(PayloadMovePaint)) return -1;
            const PayloadMovePaint *req = (const PayloadMovePaint *)body;

            /* Security Gate 2: Anti-Cheat step & brush validation */
            if (abs((int)req->dx) > MAX_STEP_DELTA ||
                abs((int)req->dy) > MAX_STEP_DELTA ||
                req->brush_radius > MAX_BRUSH_RADIUS) {
                LOGS("ANTICHEAT", "Illegal move rejected (dx=%d, dy=%d, r=%u) slot=%d",
                     req->dx, req->dy, req->brush_radius, c->player_slot);
                send_error(c->fd, hdr->seq_num, ERR_ANTI_CHEAT, "Anti-cheat: illegal move delta");
                return 0;
            }

            uint16_t nx = 0, ny = 0, painted = 0;
            PayloadMoveAck ack;
            memset(&ack, 0, sizeof(ack));
            ipc_move_and_paint(shm, c->player_slot, req->dx, req->dy,
                               req->brush_radius, &nx, &ny, &painted,
                               ack.dir_empty, ack.dir_enemy);

            ack.status        = 0;
            ack.new_x         = htons(nx);
            ack.new_y         = htons(ny);
            ack.painted_count = htons(painted);
            return send_packet(c->fd, OP_MOVE_ACK, hdr->seq_num, &ack, sizeof(ack));
        }

        case OP_MAP_SYNC_REQ: {
            if (body_len < sizeof(PayloadMapSyncReq)) return -1;
            const PayloadMapSyncReq *req = (const PayloadMapSyncReq *)body;

            PayloadMapSyncResp resp;
            ipc_build_map_sync(shm, req->mode, ntohs(req->view_x), ntohs(req->view_y), &resp);
            return send_packet(c->fd, OP_MAP_SYNC_RESP, hdr->seq_num, &resp, sizeof(resp));
        }

        case OP_HEARTBEAT: {
            if (c->logged_in) ipc_touch_player(shm, c->player_slot);
            PayloadHeartbeat hb;
            memset(&hb, 0, sizeof(hb));
            if (body_len >= sizeof(PayloadHeartbeat)) {
                memcpy(&hb, body, sizeof(PayloadHeartbeat));
            }
            return send_packet(c->fd, OP_HEARTBEAT_ACK, hdr->seq_num, &hb, sizeof(hb));
        }

        case OP_LOGOUT: {
            return -1; /* Triggers clean disconnect */
        }

        default:
            send_error(c->fd, hdr->seq_num, ERR_UNKNOWN_OP, "Unknown opcode");
            return 0;
    }
}

/* Preforked Worker Process Loop: multiplexes listen_fd + up to 640 clients via poll() */
static void worker_loop(int worker_idx, int listen_fd, TurfSharedState *shm) {
    ClientConn clients[MAX_WORKER_CLIENTS];
    struct pollfd pfds[MAX_WORKER_CLIENTS + 1];

    for (int i = 0; i < MAX_WORKER_CLIENTS; i++) {
        clients[i].fd          = -1;
        clients[i].logged_in   = 0;
        clients[i].player_slot = -1;
    }

    LOGI("WORKER", "Worker #%d started (capacity=%d sockets)", worker_idx, MAX_WORKER_CLIENTS);
    uint8_t body_buf[MAX_PACKET_SIZE];

    while (shm->running) {
        int map_idx[MAX_WORKER_CLIENTS + 1];
        int nfds = 1;
        int active_clients = 0;

        for (int i = 0; i < MAX_WORKER_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                pfds[nfds].fd      = clients[i].fd;
                pfds[nfds].events  = POLLIN;
                pfds[nfds].revents = 0;
                map_idx[nfds]      = i;
                nfds++;
                active_clients++;
            }
        }

        /* Only poll listen_fd when this worker has free client slots */
        pfds[0].fd      = (active_clients < MAX_WORKER_CLIENTS) ? listen_fd : -1;
        pfds[0].events  = POLLIN;
        pfds[0].revents = 0;

        int ready = poll(pfds, (nfds_t)nfds, 1000);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* 1. Accept incoming connections while this worker still has free slots */
        if (pfds[0].revents & POLLIN) {
            while (shm->running && active_clients < MAX_WORKER_CLIENTS) {
                struct sockaddr_in caddr;
                socklen_t clen = sizeof(caddr);
                int cfd = accept(listen_fd, (struct sockaddr *)&caddr, &clen);
                if (cfd < 0) break; /* EAGAIN: another preforked worker grabbed it */

                for (int i = 0; i < MAX_WORKER_CLIENTS; i++) {
                    if (clients[i].fd < 0) {
                        set_tcp_nodelay(cfd);
                        set_socket_timeout(cfd, CLIENT_TIMEOUT_SEC);
                        clients[i].fd          = cfd;
                        clients[i].logged_in   = 0;
                        clients[i].player_slot = -1;
                        clients[i].last_active = time(NULL);
                        active_clients++;
                        break;
                    }
                }
            }
        }

        /* 2. Process client packets & enforce idle timeouts */
        time_t now = time(NULL);
        for (int p = 1; p < nfds; p++) {
            ClientConn *c = &clients[map_idx[p]];
            if (c->fd < 0) continue;

            if (pfds[p].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                disconnect_client(shm, c);
                continue;
            }

            if (pfds[p].revents & POLLIN) {
                PacketHeader hdr;
                uint32_t body_len = 0;
                int rc = recv_packet(c->fd, &hdr, body_buf, sizeof(body_buf), &body_len);

                if (rc == PROTO_OK) {
                    if (handle_client_packet(shm, c, &hdr, body_buf, body_len) < 0) {
                        disconnect_client(shm, c);
                    }
                } else if (rc == PROTO_ERR_CHECKSUM) {
                    /* Security Gate 3: Integrity check detected corrupted/tampered payload */
                    LOGS("INTEGRITY", "CRC16 mismatch on fd=%d (opcode=0x%04X)! Dropping packet.",
                         c->fd, hdr.opcode);
                    send_error(c->fd, hdr.seq_num, ERR_BAD_CHECKSUM, "CRC16 integrity check failed");
                } else {
                    disconnect_client(shm, c);
                }
            } else if ((now - c->last_active) > CLIENT_TIMEOUT_SEC) {
                LOGW("TIMEOUT", "Client fd=%d timed out (>%ds idle), closing session",
                     c->fd, CLIENT_TIMEOUT_SEC);
                disconnect_client(shm, c);
            }
        }
    }

    /* Worker cleanup on shutdown */
    for (int i = 0; i < MAX_WORKER_CLIENTS; i++) {
        if (clients[i].fd >= 0) disconnect_client(shm, &clients[i]);
    }
    close(listen_fd);
}

/* Dedicated Monitor Child Process: sweeps ghost players & prints live ACID health */
static void monitor_loop(TurfSharedState *shm) {
    LOGI("MONITOR", "Monitor process started (Heartbeat sweep + ACID auditor)");
    int tick = 0;

    while (shm->running) {
        sleep(1);
        if (!shm->running) break;

        int swept = ipc_cleanup_stale_players(shm, CLIENT_TIMEOUT_SEC + 2);
        if (swept > 0) {
            LOGW("MONITOR", "Swept %d stale ghost session(s)", swept);
        }

        if (++tick % 5 == 0) {
            uint32_t counts[TEAM_COUNT];
            uint32_t sum = ipc_verify_acid_total(shm, counts);
            LOGI("MONITOR", "Online=%u | Ops=%llu | R:%u B:%u Y:%u G:%u Empty:%u | Total=%u %s",
                 shm->online_count,
                 (unsigned long long)shm->total_paint_ops,
                 counts[TEAM_RED], counts[TEAM_BLUE],
                 counts[TEAM_YELLOW], counts[TEAM_GREEN], counts[TEAM_NONE],
                 sum, (sum == TOTAL_TILES) ? "[ACID OK]" : "[MISMATCH!]");
        }
    }
}

int main(int argc, char *argv[]) {
    int port = (argc >= 2) ? atoi(argv[1]) : DEFAULT_PORT;

    signal(SIGPIPE, SIG_IGN);
    int fd_lim = raise_fd_limit(8192);
    if (fd_lim > 0) {
        LOGI("MASTER", "File descriptor soft limit set to %d", fd_lim);
    }

    /* 1. Initialize POSIX Shared Memory & Process-Shared Locks */
    g_shm = ipc_create_and_init();
    if (!g_shm) return 1;

    LOGI("MASTER", "POSIX Shared Memory '%s' initialized (%zu KB, %d tiles)",
         SHM_NAME, sizeof(TurfSharedState) / 1024, TOTAL_TILES);

    /* 2. Create Non-blocking TCP Listen Socket */
    int listen_fd = create_listen_socket(port, 1);
    if (listen_fd < 0) {
        LOGE("MASTER", "Failed to bind TCP port %d: %s", port, strerror(errno));
        ipc_destroy(g_shm);
        return 1;
    }
    LOGI("MASTER", "Listening on TCP 0.0.0.0:%d (Custom Binary Protocol)", port);

    /* 3. Register Graceful Shutdown Signal Handlers (SIGINT / SIGTERM) */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_shutdown_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* 4. Prefork Worker Process Pool + Dedicated Monitor Process */
    pid_t worker_pids[NUM_WORKERS];
    for (int i = 0; i < NUM_WORKERS; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            worker_loop(i, listen_fd, g_shm);
            _exit(0);
        }
        worker_pids[i] = pid;
    }

    pid_t monitor_pid = fork();
    if (monitor_pid == 0) {
        close(listen_fd);
        monitor_loop(g_shm);
        _exit(0);
    }

    LOGI("MASTER", "Preforked %d Worker Processes + 1 Monitor Process (PID:%d). Press Ctrl+C to stop.",
         NUM_WORKERS, (int)monitor_pid);

    /* 5. Master Lifecycle Wait Loop */
    while (g_shm->running) {
        sleep(1);
    }

    /* 6. Graceful Shutdown Sequence */
    printf("\n");
    LOGI("MASTER", "Graceful shutdown triggered! Terminating child processes...");
    close(listen_fd);

    for (int i = 0; i < NUM_WORKERS; i++) {
        if (worker_pids[i] > 0) kill(worker_pids[i], SIGTERM);
    }
    if (monitor_pid > 0) kill(monitor_pid, SIGTERM);

    while (waitpid(-1, NULL, 0) > 0) {
        /* Reap all child processes to prevent zombies */
    }

    /* 7. Final ACID Consistency Audit & 500x500 HD PPM Export */
    uint32_t counts[TEAM_COUNT];
    uint32_t total = ipc_verify_acid_total(g_shm, counts);
    LOGI("MASTER", "Final Territory Audit: RED=%u, BLUE=%u, YELLOW=%u, GREEN=%u, EMPTY=%u | Sum=%u/%d (%s)",
         counts[TEAM_RED], counts[TEAM_BLUE], counts[TEAM_YELLOW],
         counts[TEAM_GREEN], counts[TEAM_NONE], total, TOTAL_TILES,
         (total == TOTAL_TILES) ? "ACID PASS" : "FAIL");

    if (ipc_export_ppm(g_shm, PPM_OUTPUT_FILE) == 0) {
        LOGI("MASTER", "Exported 500x500 territory snapshot to '%s'", PPM_OUTPUT_FILE);
    }

    ipc_destroy(g_shm);
    LOGI("MASTER", "POSIX Shared Memory '%s' unlinked cleanly. Goodbye!", SHM_NAME);
    return 0;
}
