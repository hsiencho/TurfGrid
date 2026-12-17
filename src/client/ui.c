#include "client_app.h"
#include "common.h"
#include "net.h"
#include "proto.h"

#include <arpa/inet.h>
#include <locale.h>
#include <ncurses.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Shared state between UI Thread (Main) and Network Sync/Heartbeat Thread */
typedef struct {
    char               host[64];
    int                port;
    char               name[16];
    uint8_t            pref_team;

    pthread_mutex_t    sock_lock;    /* Serializes RPC request/response on sockfd */
    pthread_mutex_t    state_lock;   /* Protects cached map & player state */

    int                sockfd;
    int                connected;
    volatile int       running;
    uint32_t           seq_num;

    uint16_t           player_id;
    uint8_t            team;
    uint16_t           pos_x;
    uint16_t           pos_y;
    uint8_t            zoom_mode;    /* 0 = 500x500 Overview, 1 = 1:1 Local Zoom */

    PayloadMapSyncResp latest_sync;
    int                has_sync;
} ClientUIContext;

static inline uint8_t unpack_cell(const uint8_t *buf, int idx) {
    if ((idx & 1) == 0)
        return (buf[idx >> 1] >> 4) & 0x0F;
    else
        return buf[idx >> 1] & 0x0F;
}

/* Connect (or Auto-Reconnect) and perform Login Handshake */
static int ui_connect_and_login(ClientUIContext *ctx) {
    int fd = connect_to_server(ctx->host, ctx->port);
    if (fd < 0) return -1;
    set_socket_timeout(fd, 3);

    PayloadLoginReq req;
    memset(&req, 0, sizeof(req));
    snprintf(req.name, sizeof(req.name), "%s", ctx->name);
    req.pref_team = ctx->pref_team;
    req.is_bot    = 0;

    uint32_t seq = ++ctx->seq_num;
    if (send_packet(fd, OP_LOGIN_REQ, seq, &req, sizeof(req)) != PROTO_OK) {
        close(fd);
        return -1;
    }

    PacketHeader hdr;
    PayloadLoginResp resp;
    uint32_t blen = 0;
    if (recv_packet(fd, &hdr, &resp, sizeof(resp), &blen) != PROTO_OK ||
        hdr.opcode != OP_LOGIN_RESP) {
        close(fd);
        return -1;
    }

    pthread_mutex_lock(&ctx->state_lock);
    ctx->player_id = ntohs(resp.player_id);
    ctx->team      = resp.assigned_team;
    ctx->pos_x     = ntohs(resp.spawn_x);
    ctx->pos_y     = ntohs(resp.spawn_y);
    pthread_mutex_unlock(&ctx->state_lock);

    ctx->sockfd    = fd;
    ctx->connected = 1;
    return 0;
}

/* Background Thread: 12 FPS Map Synchronization + 3s Heartbeat + Auto-Reconnect */
static void *network_sync_thread(void *arg) {
    ClientUIContext *ctx = (ClientUIContext *)arg;
    uint64_t last_hb_ms = now_ms();

    while (ctx->running) {
        pthread_mutex_lock(&ctx->sock_lock);

        /* Automatic Reconnection if connection dropped */
        if (!ctx->connected) {
            ui_connect_and_login(ctx);
            pthread_mutex_unlock(&ctx->sock_lock);
            usleep(500000);
            continue;
        }

        /* 1. Request Map & Scoreboard Snapshot */
        PayloadMapSyncReq sreq;
        pthread_mutex_lock(&ctx->state_lock);
        sreq.mode   = ctx->zoom_mode;
        sreq.view_x = htons(ctx->pos_x);
        sreq.view_y = htons(ctx->pos_y);
        pthread_mutex_unlock(&ctx->state_lock);

        PacketHeader hdr;
        PayloadMapSyncResp sresp;
        uint32_t blen = 0;

        int ok = (send_packet(ctx->sockfd, OP_MAP_SYNC_REQ, ++ctx->seq_num,
                              &sreq, sizeof(sreq)) == PROTO_OK) &&
                 (recv_packet(ctx->sockfd, &hdr, &sresp,
                              sizeof(sresp), &blen) == PROTO_OK) &&
                 (hdr.opcode == OP_MAP_SYNC_RESP);

        if (ok) {
            pthread_mutex_lock(&ctx->state_lock);
            ctx->latest_sync = sresp;
            ctx->has_sync    = 1;
            pthread_mutex_unlock(&ctx->state_lock);
        } else {
            close(ctx->sockfd);
            ctx->sockfd    = -1;
            ctx->connected = 0;
        }

        /* 2. Periodic Keep-Alive Heartbeat every 3 seconds */
        uint64_t now = now_ms();
        if (ctx->connected && (now - last_hb_ms) >= (HEARTBEAT_SEC * 1000ULL)) {
            PayloadHeartbeat hb;
            hb.timestamp_ms = now;
            PayloadHeartbeat ack;
            if (send_packet(ctx->sockfd, OP_HEARTBEAT, ++ctx->seq_num, &hb, sizeof(hb)) != PROTO_OK ||
                recv_packet(ctx->sockfd, &hdr, &ack, sizeof(ack), &blen) != PROTO_OK) {
                close(ctx->sockfd);
                ctx->sockfd    = -1;
                ctx->connected = 0;
            }
            last_hb_ms = now;
        }

        pthread_mutex_unlock(&ctx->sock_lock);
        usleep(80000); /* ~12.5 FPS sync interval */
    }
    return NULL;
}

/* Send move & paint command from UI Thread */
static void ui_send_move(ClientUIContext *ctx, int8_t dx, int8_t dy) {
    pthread_mutex_lock(&ctx->sock_lock);
    if (!ctx->connected) {
        pthread_mutex_unlock(&ctx->sock_lock);
        return;
    }

    PayloadMovePaint req;
    req.dx           = dx;
    req.dy           = dy;
    req.brush_radius = MAX_BRUSH_RADIUS;

    PacketHeader hdr;
    uint8_t buf[128];
    uint32_t blen = 0;

    if (send_packet(ctx->sockfd, OP_MOVE_PAINT, ++ctx->seq_num, &req, sizeof(req)) == PROTO_OK &&
        recv_packet(ctx->sockfd, &hdr, buf, sizeof(buf), &blen) == PROTO_OK) {
        if (hdr.opcode == OP_MOVE_ACK && blen >= sizeof(PayloadMoveAck)) {
            PayloadMoveAck *ack = (PayloadMoveAck *)buf;
            pthread_mutex_lock(&ctx->state_lock);
            ctx->pos_x = ntohs(ack->new_x);
            ctx->pos_y = ntohs(ack->new_y);
            pthread_mutex_unlock(&ctx->state_lock);
        }
    } else {
        close(ctx->sockfd);
        ctx->sockfd    = -1;
        ctx->connected = 0;
    }
    pthread_mutex_unlock(&ctx->sock_lock);
}

static void init_turf_colors(void) {
    start_color();
    static const short TEAM_CURSES_COLOR[TEAM_COUNT] = {
        COLOR_BLACK,  /* NONE */
        COLOR_RED,    /* RED */
        COLOR_BLUE,   /* BLUE */
        COLOR_YELLOW, /* YELLOW */
        COLOR_GREEN   /* GREEN */
    };

    /* Pairs 1..25: Foreground = Top Half-Block, Background = Bottom Half-Block */
    for (int top = 0; top < TEAM_COUNT; top++) {
        for (int bot = 0; bot < TEAM_COUNT; bot++) {
            int pair_id = top * TEAM_COUNT + bot + 1;
            init_pair((short)pair_id, TEAM_CURSES_COLOR[top], TEAM_CURSES_COLOR[bot]);
        }
    }
    /* Pairs 30..34: Solid Faction Text / Bar Colors */
    init_pair(30, COLOR_WHITE,  COLOR_BLACK);
    init_pair(31, COLOR_RED,    COLOR_BLACK);
    init_pair(32, COLOR_CYAN,   COLOR_BLACK);
    init_pair(33, COLOR_YELLOW, COLOR_BLACK);
    init_pair(34, COLOR_GREEN,  COLOR_BLACK);
    init_pair(35, COLOR_BLACK,  COLOR_WHITE); /* Player '@' highlight */
}

static void draw_bar(int row, int col, const char *label, int color_pair,
                     uint32_t tiles) {
    double pct = (tiles * 100.0) / (double)TOTAL_TILES;
    int filled = (int)((pct / 100.0) * 18.0 + 0.5);
    if (filled > 18) filled = 18;

    attron(COLOR_PAIR(color_pair) | A_BOLD);
    mvprintw(row, col, "%-4s [", label);
    for (int i = 0; i < 18; i++) {
        addch(i < filled ? '#' : ' ');
    }
    printw("] %5.1f%% (%6u)", pct, tiles);
    attroff(COLOR_PAIR(color_pair) | A_BOLD);
}

static void render_frame(ClientUIContext *ctx) {
    int term_h, term_w;
    getmaxyx(stdscr, term_h, term_w);

    pthread_mutex_lock(&ctx->state_lock);
    int connected  = ctx->connected;
    int has_sync   = ctx->has_sync;
    uint8_t mode   = ctx->zoom_mode;
    uint8_t myteam = ctx->team;
    uint16_t px    = ctx->pos_x;
    uint16_t py    = ctx->pos_y;
    PayloadMapSyncResp sync = ctx->latest_sync;
    pthread_mutex_unlock(&ctx->state_lock);

    erase();

    uint32_t tiles[TEAM_COUNT] = {TOTAL_TILES, 0, 0, 0, 0};
    uint16_t online = 0;
    uint32_t ops    = 0;
    if (has_sync) {
        for (int i = 0; i < TEAM_COUNT; i++) tiles[i] = ntohl(sync.team_tiles[i]);
        online = ntohs(sync.online_players);
        ops    = ntohl(sync.total_paint_ops);
    }

    /* 1. Top Status Bar */
    attron(COLOR_PAIR(30) | A_BOLD);
    mvprintw(0, 1, "=== TurfGrid (500x500) === [%s] [Team:%s] [Pos:(%3u,%3u)] [Online:%u] [Ops:%u] %s",
             mode == 0 ? "OVERVIEW" : "ZOOM 1:1",
             team_name(myteam), px, py, online, ops,
             connected ? "" : "[RECONNECTING...]");
    attroff(COLOR_PAIR(30) | A_BOLD);

    /* Responsive viewport dimensions fitting any terminal size cleanly */
    int max_box_w = (mode == 0) ? OVERVIEW_W : ZOOM_W;
    int max_box_h = (mode == 0) ? (OVERVIEW_H / 2) : ZOOM_H;
    int view_w    = term_w - 4;
    int view_h    = term_h - 7;
    if (view_w > max_box_w) view_w = max_box_w;
    if (view_h > max_box_h) view_h = max_box_h;

    if (mode == 0) {
        /* Lock 1:1 visual square for Linux monospace fonts (~2.25:1 cell height:width -> 9:4) */
        if (view_w * 4 > view_h * 9) {
            view_w = (view_h * 9) / 4;
        } else {
            view_h = (view_w * 4) / 9;
            view_w = (view_h * 9) / 4;
        }
    }

    if (view_w < 20 || view_h < 8) {
        mvprintw(2, 2, "Terminal too small! Please enlarge window (current: %dx%d).", term_w, term_h);
        refresh();
        return;
    }

    /* 2. Map Border */
    mvaddch(1, 1, '+');
    mvaddch(1, 2 + view_w, '+');
    mvaddch(2 + view_h, 1, '+');
    mvaddch(2 + view_h, 2 + view_w, '+');
    for (int x = 0; x < view_w; x++) {
        mvaddch(1, 2 + x, '-');
        mvaddch(2 + view_h, 2 + x, '-');
    }
    for (int y = 0; y < view_h; y++) {
        mvaddch(2 + y, 1, '|');
        mvaddch(2 + y, 2 + view_w, '|');
    }

    /* 3. Render Canvas */
    if (has_sync) {
        if (mode == 0) {
            /* Overview Mode: Unicode Upper Half-Block '▀' packs 2 vertical cells per char */
            for (int sy = 0; sy < view_h; sy++) {
                int by_top = (sy * 2) * OVERVIEW_H / (view_h * 2);
                int by_bot = (sy * 2 + 1) * OVERVIEW_H / (view_h * 2);
                if (by_bot >= OVERVIEW_H) by_bot = OVERVIEW_H - 1;

                for (int sx = 0; sx < view_w; sx++) {
                    int bx = sx * OVERVIEW_W / view_w;
                    uint8_t t_top = unpack_cell(sync.map_data, by_top * OVERVIEW_W + bx);
                    uint8_t t_bot = unpack_cell(sync.map_data, by_bot * OVERVIEW_W + bx);
                    if (t_top >= TEAM_COUNT) t_top = 0;
                    if (t_bot >= TEAM_COUNT) t_bot = 0;

                    int pair = t_top * TEAM_COUNT + t_bot + 1;
                    attron(COLOR_PAIR(pair));
                    mvaddstr(2 + sy, 2 + sx, "\xE2\x96\x80"); /* UTF-8 '▀' */
                    attroff(COLOR_PAIR(pair));
                }
            }
            /* Player Marker '@' */
            int marker_x = (int)px * view_w / MAP_W;
            int marker_y = (int)py * view_h / MAP_H;
            if (marker_x >= 0 && marker_x < view_w && marker_y >= 0 && marker_y < view_h) {
                attron(COLOR_PAIR(35) | A_BOLD);
                mvaddch(2 + marker_y, 2 + marker_x, '@');
                attroff(COLOR_PAIR(35) | A_BOLD);
            }
        } else {
            /* Zoom 1:1 Mode: Exact tile-level view around player */
            int x0 = (int)px - ZOOM_W / 2;
            int y0 = (int)py - ZOOM_H / 2;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x0 + ZOOM_W > MAP_W) x0 = MAP_W - ZOOM_W;
            if (y0 + ZOOM_H > MAP_H) y0 = MAP_H - ZOOM_H;

            for (int sy = 0; sy < view_h; sy++) {
                for (int sx = 0; sx < view_w; sx++) {
                    uint8_t t = unpack_cell(sync.map_data, sy * ZOOM_W + sx);
                    if (t >= TEAM_COUNT) t = 0;
                    int pair = t * TEAM_COUNT + t + 1; /* Solid block: fg == bg */
                    attron(COLOR_PAIR(pair));
                    mvaddch(2 + sy, 2 + sx, ' ');
                    attroff(COLOR_PAIR(pair));
                }
            }
            int mx = (int)px - x0;
            int my = (int)py - y0;
            if (mx >= 0 && mx < view_w && my >= 0 && my < view_h) {
                attron(COLOR_PAIR(35) | A_BOLD);
                mvaddch(2 + my, 2 + mx, '@');
                attroff(COLOR_PAIR(35) | A_BOLD);
            }
        }
    }

    /* 4. Live Four-Faction Percentage Scoreboard */
    int srow = 3 + view_h;
    draw_bar(srow,     1,  "RED",  31, tiles[TEAM_RED]);
    draw_bar(srow,     43, "YEL",  33, tiles[TEAM_YELLOW]);
    draw_bar(srow + 1, 1,  "BLUE", 32, tiles[TEAM_BLUE]);
    draw_bar(srow + 1, 43, "GRN",  34, tiles[TEAM_GREEN]);

    double empty_pct = (tiles[TEAM_NONE] * 100.0) / (double)TOTAL_TILES;
    mvprintw(srow + 2, 1, "[WASD / Arrows: Move & Paint]  [Z: Toggle Overview / 1:1 Zoom]  [Q: Quit]  Empty: %.1f%%",
             empty_pct);

    refresh();
}

int run_interactive_ui(const char *host, int port, const char *player_name, uint8_t pref_team) {
    ClientUIContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.host, sizeof(ctx.host), "%s", host);
    snprintf(ctx.name, sizeof(ctx.name), "%s", player_name);
    ctx.port      = port;
    ctx.pref_team = pref_team;
    ctx.sockfd    = -1;
    ctx.running   = 1;

    pthread_mutex_init(&ctx.sock_lock, NULL);
    pthread_mutex_init(&ctx.state_lock, NULL);

    if (ui_connect_and_login(&ctx) < 0) {
        fprintf(stderr, "[ERROR] Could not connect/login to %s:%d\n", host, port);
        return 1;
    }

    setlocale(LC_ALL, "");
    initscr();
    cbreak();
    noecho();
    curs_set(0);
    keypad(stdscr, TRUE);
    timeout(40); /* Non-blocking getch (~25 FPS UI loop) */
    if (has_colors()) init_turf_colors();

    pthread_t net_tid;
    pthread_create(&net_tid, NULL, network_sync_thread, &ctx);

    while (ctx.running) {
        int ch = getch();
        int step = (ctx.zoom_mode == 0) ? 3 : 1;

        switch (ch) {
            case 'q': case 'Q':
                ctx.running = 0;
                break;
            case 'z': case 'Z':
                pthread_mutex_lock(&ctx.state_lock);
                ctx.zoom_mode = !ctx.zoom_mode;
                pthread_mutex_unlock(&ctx.state_lock);
                break;
            case 'w': case 'W': case KEY_UP:
                ui_send_move(&ctx, 0, (int8_t)(-step));
                break;
            case 's': case 'S': case KEY_DOWN:
                ui_send_move(&ctx, 0, (int8_t)(step));
                break;
            case 'a': case 'A': case KEY_LEFT:
                ui_send_move(&ctx, (int8_t)(-step), 0);
                break;
            case 'd': case 'D': case KEY_RIGHT:
                ui_send_move(&ctx, (int8_t)(step), 0);
                break;
            default:
                break;
        }
        render_frame(&ctx);
    }

    pthread_join(net_tid, NULL);
    endwin();

    if (ctx.connected && ctx.sockfd >= 0) {
        send_packet(ctx.sockfd, OP_LOGOUT, ++ctx.seq_num, NULL, 0);
        close(ctx.sockfd);
    }
    pthread_mutex_destroy(&ctx.sock_lock);
    pthread_mutex_destroy(&ctx.state_lock);
    return 0;
}
