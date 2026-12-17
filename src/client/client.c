#include "client_app.h"
#include "common.h"
#include "logger.h"
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static uint8_t parse_team(const char *s) {
    if (!s) return 0;
    if (strcasecmp(s, "red") == 0)    return TEAM_RED;
    if (strcasecmp(s, "blue") == 0)   return TEAM_BLUE;
    if (strcasecmp(s, "yellow") == 0) return TEAM_YELLOW;
    if (strcasecmp(s, "green") == 0)  return TEAM_GREEN;
    return 0; /* Auto-assign */
}

/* Automated 3-Stage Security & Reliability Verification Suite */
int run_security_test(const char *host, int port) {
    printf("======================================================================\n");
    printf("  TurfGrid Security & Anti-Cheat Verification Suite\n");
    printf("======================================================================\n");

    int fd = connect_to_server(host, port);
    if (fd < 0) {
        fprintf(stderr, "[ERROR] Failed to connect to %s:%d\n", host, port);
        return 1;
    }
    set_socket_timeout(fd, 3);

    PacketHeader hdr;
    PayloadError err;
    uint32_t blen = 0;

    /* Test 1: Authentication Gate (Send OP_MOVE_PAINT before Login Handshake) */
    printf("[Test 1] Sending unauthenticated OP_MOVE_PAINT before login...\n");
    PayloadMovePaint mreq = {.dx = 1, .dy = 1, .brush_radius = 2};
    send_packet(fd, OP_MOVE_PAINT, 1, &mreq, sizeof(mreq));
    if (recv_packet(fd, &hdr, &err, sizeof(err), &blen) == PROTO_OK &&
        hdr.opcode == OP_ERROR && ntohs(err.err_code) == ERR_UNAUTHORIZED) {
        printf("  -> Server Rejected: [code=%u] \"%s\"  [PASS]\n\n",
               ntohs(err.err_code), err.msg);
    } else {
        printf("  -> Unexpected response! [FAIL]\n\n");
    }

    /* Perform legitimate Login Handshake */
    PayloadLoginReq lreq = {.name = "SecAuditor", .pref_team = TEAM_RED, .is_bot = 1};
    PayloadLoginResp lresp;
    send_packet(fd, OP_LOGIN_REQ, 2, &lreq, sizeof(lreq));
    recv_packet(fd, &hdr, &lresp, sizeof(lresp), &blen);
    printf("[Login ] Handshake completed: player_id=%u, team=%s, spawn=(%u,%u)\n\n",
           ntohs(lresp.player_id), team_name(lresp.assigned_team),
           ntohs(lresp.spawn_x), ntohs(lresp.spawn_y));

    /* Test 2: CRC16 Integrity Gate (Send packet with forged/corrupted checksum 0xDEAD) */
    printf("[Test 2] Sending tampered packet with forged CRC16 checksum (0xDEAD)...\n");
    send_packet_raw(fd, OP_MOVE_PAINT, 3, 0xDEAD, 1, &mreq, sizeof(mreq));
    if (recv_packet(fd, &hdr, &err, sizeof(err), &blen) == PROTO_OK &&
        hdr.opcode == OP_ERROR && ntohs(err.err_code) == ERR_BAD_CHECKSUM) {
        printf("  -> Server Rejected: [code=%u] \"%s\"  [PASS]\n\n",
               ntohs(err.err_code), err.msg);
    } else {
        printf("  -> Unexpected response! [FAIL]\n\n");
    }

    /* Test 3: Server-Side Anti-Cheat Gate (Teleport hack dx=50, dy=50) */
    printf("[Test 3] Sending speed-hack / teleport packet (dx=50, dy=50)...\n");
    PayloadMovePaint hack = {.dx = 50, .dy = 50, .brush_radius = 10};
    send_packet(fd, OP_MOVE_PAINT, 4, &hack, sizeof(hack));
    if (recv_packet(fd, &hdr, &err, sizeof(err), &blen) == PROTO_OK &&
        hdr.opcode == OP_ERROR && ntohs(err.err_code) == ERR_ANTI_CHEAT) {
        printf("  -> Server Rejected: [code=%u] \"%s\"  [PASS]\n",
               ntohs(err.err_code), err.msg);
    } else {
        printf("  -> Unexpected response! [FAIL]\n");
    }

    printf("======================================================================\n");
    send_packet(fd, OP_LOGOUT, 5, NULL, 0);
    close(fd);
    return 0;
}

static void print_usage(const char *prog) {
    printf("Usage:\n");
    printf("  Interactive TUI : %s <host> <port> [--name NAME] [--team red|blue|yellow|green]\n", prog);
    printf("  Bot Stress Test : %s <host> <port> --stress <20|100|1000|2000> [--duration <sec>] [--delay <ms>] [--fast]\n", prog);
    printf("  Security Proof  : %s <host> <port> --test-security\n", prog);
    printf("\nOptions:\n");
    printf("  --delay <ms>    : Bot move interval in milliseconds (default: 80 ms; 0 = max load)\n");
    printf("  --fast          : Shorthand for --delay 0 (unthrottled maximum throughput)\n");
}

int main(int argc, char *argv[]) {
    signal(SIGPIPE, SIG_IGN);
    raise_fd_limit(8192);

    const char *host = "127.0.0.1";
    int         port = DEFAULT_PORT;

    int arg_idx = 1;
    if (arg_idx < argc && argv[arg_idx][0] != '-') {
        host = argv[arg_idx++];
    }
    if (arg_idx < argc && argv[arg_idx][0] != '-') {
        port = atoi(argv[arg_idx++]);
    }

    const char *name        = "Player1";
    uint8_t     team        = 0;
    int         stress_bots = 0;
    int         duration    = 15;
    int         delay_ms    = 80;
    int         sec_test    = 0;

    for (int i = arg_idx; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--team") == 0 && i + 1 < argc) {
            team = parse_team(argv[++i]);
        } else if (strcmp(argv[i], "--stress") == 0) {
            if (i + 1 < argc && argv[i + 1][0] != '-')
                stress_bots = atoi(argv[++i]);
            else
                stress_bots = 100;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--delay") == 0 || strcmp(argv[i], "--speed") == 0) &&
                   i + 1 < argc) {
            delay_ms = atoi(argv[++i]);
            if (delay_ms < 0) delay_ms = 0;
        } else if (strcmp(argv[i], "--fast") == 0) {
            delay_ms = 0;
        } else if (strcmp(argv[i], "--test-security") == 0) {
            sec_test = 1;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    if (sec_test) {
        return run_security_test(host, port);
    }
    if (stress_bots > 0) {
        return run_stress_test(host, port, stress_bots, duration, delay_ms);
    }
    return run_interactive_ui(host, port, name, team);
}
