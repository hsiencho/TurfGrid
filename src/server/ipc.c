#include "ipc.h"
#include "logger.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Robust mutex lock helper: recovers automatically if a worker crashed mid-lock */
static void lock_players(TurfSharedState *shm) {
    int rc = pthread_mutex_lock(&shm->player_lock);
    if (rc == EOWNERDEAD) {
        LOGW("IPC", "Recovered robust player_lock from terminated worker!");
        pthread_mutex_consistent(&shm->player_lock);
    }
}

static void unlock_players(TurfSharedState *shm) {
    pthread_mutex_unlock(&shm->player_lock);
}

/* Paint a square brush around (cx, cy) under map_lock write-lock */
static uint16_t paint_area_locked(TurfSharedState *shm, int cx, int cy,
                                  int radius, uint8_t team) {
    uint16_t painted = 0;
    for (int dy = -radius; dy <= radius; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= MAP_H) continue;
        for (int dx = -radius; dx <= radius; dx++) {
            int px = cx + dx;
            if (px < 0 || px >= MAP_W) continue;

            uint8_t old_team = shm->grid[py][px];
            if (old_team != team) {
                shm->grid[py][px] = team;
                /* Atomic ACID transfer: sum(team_tiles[0..4]) always == 250,000 */
                shm->team_tiles[old_team]--;
                shm->team_tiles[team]++;
                painted++;
            }
        }
    }
    shm->total_paint_ops++;
    shm->map_version++;
    return painted;
}

TurfSharedState *ipc_create_and_init(void) {
    /* Remove stale shared memory from any previous uncleaned crash */
    shm_unlink(SHM_NAME);

    int fd = shm_open(SHM_NAME, O_CREAT | O_EXCL | O_RDWR, 0666);
    if (fd < 0) {
        LOGE("IPC", "shm_open failed: %s", strerror(errno));
        return NULL;
    }

    if (ftruncate(fd, sizeof(TurfSharedState)) < 0) {
        LOGE("IPC", "ftruncate failed: %s", strerror(errno));
        close(fd);
        shm_unlink(SHM_NAME);
        return NULL;
    }

    TurfSharedState *shm = mmap(NULL, sizeof(TurfSharedState),
                                PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (shm == MAP_FAILED) {
        LOGE("IPC", "mmap failed: %s", strerror(errno));
        shm_unlink(SHM_NAME);
        return NULL;
    }

    memset(shm, 0, sizeof(TurfSharedState));

    /* 1. Initialize Process-Shared Read-Write Lock for 500x500 Grid */
    pthread_rwlockattr_t rw_attr;
    pthread_rwlockattr_init(&rw_attr);
    pthread_rwlockattr_setpshared(&rw_attr, PTHREAD_PROCESS_SHARED);
    pthread_rwlock_init(&shm->map_lock, &rw_attr);
    pthread_rwlockattr_destroy(&rw_attr);

    /* 2. Initialize Process-Shared Robust Mutex for Player Table */
    pthread_mutexattr_t mtx_attr;
    pthread_mutexattr_init(&mtx_attr);
    pthread_mutexattr_setpshared(&mtx_attr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&mtx_attr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&shm->player_lock, &mtx_attr);
    pthread_mutexattr_destroy(&mtx_attr);

    /* 3. Set Initial Territory Invariant: All 250,000 tiles belong to TEAM_NONE */
    shm->team_tiles[TEAM_NONE] = TOTAL_TILES;
    shm->running               = 1;
    shm->ready_magic           = SHM_READY_MAGIC;

    return shm;
}

void ipc_destroy(TurfSharedState *shm) {
    if (!shm) return;
    pthread_rwlock_destroy(&shm->map_lock);
    pthread_mutex_destroy(&shm->player_lock);
    munmap(shm, sizeof(TurfSharedState));
    shm_unlink(SHM_NAME);
}

int ipc_register_player(TurfSharedState *shm, const char *name,
                        uint8_t pref_team, uint8_t is_bot,
                        uint16_t *out_x, uint16_t *out_y, uint8_t *out_team) {
    int slot = -1;
    uint8_t team = pref_team;
    uint16_t sx = MAP_W / 2, sy = MAP_H / 2;

    lock_players(shm);
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (!shm->players[i].active) {
            slot = i;
            break;
        }
    }

    if (slot >= 0) {
        if (team < TEAM_RED || team > TEAM_GREEN) {
            team = (uint8_t)((slot % 4) + 1);
        }

        /* Four-corner faction spawn bases with dispersed 60x60 home zone */
        int jitter_x = (slot * 17) % 60;
        int jitter_y = (slot * 31) % 60;
        switch (team) {
            case TEAM_RED:    sx = 15 + jitter_x;            sy = 15 + jitter_y;            break;
            case TEAM_BLUE:   sx = (MAP_W - 16) - jitter_x;  sy = 15 + jitter_y;            break;
            case TEAM_YELLOW: sx = 15 + jitter_x;            sy = (MAP_H - 16) - jitter_y;  break;
            case TEAM_GREEN:  sx = (MAP_W - 16) - jitter_x;  sy = (MAP_H - 16) - jitter_y;  break;
        }

        PlayerSlot *p = &shm->players[slot];
        p->active    = 1;
        p->team      = team;
        p->is_bot    = is_bot;
        p->x         = sx;
        p->y         = sy;
        p->last_seen = time(NULL);
        snprintf(p->name, sizeof(p->name), "%s", name);
        shm->online_count++;
    }
    unlock_players(shm);

    if (slot >= 0) {
        /* Paint spawn area */
        pthread_rwlock_wrlock(&shm->map_lock);
        paint_area_locked(shm, sx, sy, MAX_BRUSH_RADIUS, team);
        pthread_rwlock_unlock(&shm->map_lock);

        *out_x    = sx;
        *out_y    = sy;
        *out_team = team;
    }
    return slot;
}

void ipc_unregister_player(TurfSharedState *shm, int slot) {
    if (slot < 0 || slot >= MAX_PLAYERS) return;
    lock_players(shm);
    if (shm->players[slot].active) {
        shm->players[slot].active = 0;
        if (shm->online_count > 0) shm->online_count--;
    }
    unlock_players(shm);
}

void ipc_touch_player(TurfSharedState *shm, int slot) {
    if (slot < 0 || slot >= MAX_PLAYERS) return;
    lock_players(shm);
    if (shm->players[slot].active) {
        shm->players[slot].last_seen = time(NULL);
    }
    unlock_players(shm);
}

int ipc_cleanup_stale_players(TurfSharedState *shm, int timeout_sec) {
    int cleaned = 0;
    time_t now = time(NULL);

    lock_players(shm);
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (shm->players[i].active && (now - shm->players[i].last_seen) > timeout_sec) {
            shm->players[i].active = 0;
            if (shm->online_count > 0) shm->online_count--;
            cleaned++;
        }
    }
    unlock_players(shm);
    return cleaned;
}

/* Sample 8 compass directions around (cx, cy) while holding map_lock.
 * Probes near (dist=6) and mid-range (dist=14) 3x3 windows (max 18 tiles/dir)
 * so each AI bot can independently evaluate blank vs. enemy territory weights.
 */
static void sample_local_radar_locked(const TurfSharedState *shm, int cx, int cy,
                                      uint8_t team,
                                      uint8_t out_empty[RADAR_DIRS],
                                      uint8_t out_enemy[RADAR_DIRS]) {
    static const int R_DX[RADAR_DIRS] = { 0,  1,  1,  1,  0, -1, -1, -1 };
    static const int R_DY[RADAR_DIRS] = {-1, -1,  0,  1,  1,  1,  0, -1 };
    static const int PROBE_DIST[2]    = { 6, 14 };

    for (int d = 0; d < RADAR_DIRS; d++) {
        int near_x = cx + R_DX[d] * PROBE_DIST[0];
        int near_y = cy + R_DY[d] * PROBE_DIST[0];

        if (near_x < 2 || near_x >= MAP_W - 2 || near_y < 2 || near_y >= MAP_H - 2) {
            out_empty[d] = (uint8_t)RADAR_WALL;
            out_enemy[d] = 0;
            continue;
        }

        uint8_t empty_cnt = 0;
        uint8_t enemy_cnt = 0;
        for (int p = 0; p < 2; p++) {
            int px_c = cx + R_DX[d] * PROBE_DIST[p];
            int py_c = cy + R_DY[d] * PROBE_DIST[p];
            for (int oy = -1; oy <= 1; oy++) {
                int py = py_c + oy;
                if (py < 0 || py >= MAP_H) continue;
                const uint8_t *row = shm->grid[py];
                for (int ox = -1; ox <= 1; ox++) {
                    int px = px_c + ox;
                    if (px < 0 || px >= MAP_W) continue;
                    uint8_t t = row[px];
                    if (t == TEAM_NONE) {
                        empty_cnt++;
                    } else if (t != team) {
                        enemy_cnt++;
                    }
                }
            }
        }
        out_empty[d] = empty_cnt;
        out_enemy[d] = enemy_cnt;
    }
}

void ipc_move_and_paint(TurfSharedState *shm, int slot,
                        int8_t dx, int8_t dy, uint8_t radius,
                        uint16_t *out_x, uint16_t *out_y, uint16_t *out_painted,
                        uint8_t out_dir_empty[RADAR_DIRS],
                        uint8_t out_dir_enemy[RADAR_DIRS]) {
    uint8_t team = TEAM_NONE;
    int nx = 0, ny = 0;

    /* Step 1: Update player coordinates (player_lock only) */
    lock_players(shm);
    if (slot >= 0 && slot < MAX_PLAYERS && shm->players[slot].active) {
        nx = (int)shm->players[slot].x + dx;
        ny = (int)shm->players[slot].y + dy;
        if (nx < 0) nx = 0;
        if (nx >= MAP_W) nx = MAP_W - 1;
        if (ny < 0) ny = 0;
        if (ny >= MAP_H) ny = MAP_H - 1;

        shm->players[slot].x         = (uint16_t)nx;
        shm->players[slot].y         = (uint16_t)ny;
        shm->players[slot].last_seen = time(NULL);
        team                         = shm->players[slot].team;
    }
    unlock_players(shm);

    if (team == TEAM_NONE) {
        *out_x = 0; *out_y = 0; *out_painted = 0;
        memset(out_dir_empty, 0, RADAR_DIRS);
        memset(out_dir_enemy, 0, RADAR_DIRS);
        return;
    }

    /* Step 2: Paint brush & sample 8-way radar on 500x500 grid (map_lock only -> zero deadlock risk) */
    if (radius > MAX_BRUSH_RADIUS) radius = MAX_BRUSH_RADIUS;
    pthread_rwlock_wrlock(&shm->map_lock);
    uint16_t painted = paint_area_locked(shm, nx, ny, (int)radius, team);
    sample_local_radar_locked(shm, nx, ny, team, out_dir_empty, out_dir_enemy);
    pthread_rwlock_unlock(&shm->map_lock);

    *out_x       = (uint16_t)nx;
    *out_y       = (uint16_t)ny;
    *out_painted = painted;
}

/* Pack two 4-bit team IDs into one byte: high nibble = even cell, low nibble = odd cell */
static inline void pack_cell(uint8_t *buf, int cell_idx, uint8_t team) {
    if ((cell_idx & 1) == 0)
        buf[cell_idx >> 1] = (uint8_t)((team & 0x0F) << 4);
    else
        buf[cell_idx >> 1] |= (uint8_t)(team & 0x0F);
}

void ipc_build_map_sync(TurfSharedState *shm, uint8_t mode,
                        uint16_t view_x, uint16_t view_y,
                        PayloadMapSyncResp *resp) {
    memset(resp, 0, sizeof(*resp));

    /* 1. Snapshot online count and human player markers */
    lock_players(shm);
    resp->online_players = htons((uint16_t)shm->online_count);
    uint16_t mcnt = 0;
    for (int i = 0; i < MAX_PLAYERS && mcnt < 16; i++) {
        if (shm->players[i].active && !shm->players[i].is_bot) {
            resp->markers[mcnt].id   = htons((uint16_t)i);
            resp->markers[mcnt].team = shm->players[i].team;
            resp->markers[mcnt].x    = htons(shm->players[i].x);
            resp->markers[mcnt].y    = htons(shm->players[i].y);
            mcnt++;
        }
    }
    resp->marker_count = htons(mcnt);
    unlock_players(shm);

    /* 2. Concurrent Read-Lock on 500x500 canvas for scoreboard + downsampling */
    pthread_rwlock_rdlock(&shm->map_lock);

    for (int t = 0; t < TEAM_COUNT; t++) {
        resp->team_tiles[t] = htonl(shm->team_tiles[t]);
    }
    resp->total_paint_ops = htonl((uint32_t)shm->total_paint_ops);

    if (mode == 0) {
        /* Mode 0: Downsample 500x500 -> 100x100 (5x5 block dominant faction) */
        int idx = 0;
        for (int by = 0; by < OVERVIEW_H; by++) {
            int y0 = by * 5;
            for (int bx = 0; bx < OVERVIEW_W; bx++) {
                int x0 = bx * 5;
                int cnt[TEAM_COUNT] = {0, 0, 0, 0, 0};
                for (int dy = 0; dy < 5; dy++) {
                    const uint8_t *row = shm->grid[y0 + dy];
                    for (int dx = 0; dx < 5; dx++) {
                        cnt[row[x0 + dx]]++;
                    }
                }
                /* Pick dominant colored faction if any, else TEAM_NONE */
                uint8_t dom = TEAM_NONE;
                int best = 0;
                for (uint8_t t = TEAM_RED; t <= TEAM_GREEN; t++) {
                    if (cnt[t] > best) {
                        best = cnt[t];
                        dom  = t;
                    }
                }
                pack_cell(resp->map_data, idx++, dom);
            }
        }
    } else {
        /* Mode 1: 1:1 Local Zoom (60x30 centered at view_x, view_y) */
        int x0 = (int)view_x - ZOOM_W / 2;
        int y0 = (int)view_y - ZOOM_H / 2;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x0 + ZOOM_W > MAP_W) x0 = MAP_W - ZOOM_W;
        if (y0 + ZOOM_H > MAP_H) y0 = MAP_H - ZOOM_H;

        int idx = 0;
        for (int dy = 0; dy < ZOOM_H; dy++) {
            const uint8_t *row = shm->grid[y0 + dy];
            for (int dx = 0; dx < ZOOM_W; dx++) {
                pack_cell(resp->map_data, idx++, row[x0 + dx]);
            }
        }
    }

    pthread_rwlock_unlock(&shm->map_lock);
}

uint32_t ipc_verify_acid_total(TurfSharedState *shm, uint32_t out_counts[TEAM_COUNT]) {
    uint32_t sum = 0;
    pthread_rwlock_rdlock(&shm->map_lock);
    for (int t = 0; t < TEAM_COUNT; t++) {
        out_counts[t] = shm->team_tiles[t];
        sum += shm->team_tiles[t];
    }
    pthread_rwlock_unlock(&shm->map_lock);
    return sum;
}

int ipc_export_ppm(TurfSharedState *shm, const char *filename) {
    FILE *fp = fopen(filename, "wb");
    if (!fp) return -1;

    /* Binary PPM (P6) 500x500 RGB image */
    fprintf(fp, "P6\n%d %d\n255\n", MAP_W, MAP_H);

    static const uint8_t PALETTE[TEAM_COUNT][3] = {
        { 30,  34,  42}, /* NONE:   Dark Slate */
        {235,  64,  52}, /* RED:    Coral Red  */
        { 52, 152, 235}, /* BLUE:   Cyan Blue  */
        {245, 197,  66}, /* YELLOW: Gold       */
        { 46, 204, 113}  /* GREEN:  Emerald    */
    };

    uint8_t row_rgb[MAP_W * 3];

    pthread_rwlock_rdlock(&shm->map_lock);
    for (int y = 0; y < MAP_H; y++) {
        for (int x = 0; x < MAP_W; x++) {
            uint8_t t = shm->grid[y][x];
            if (t >= TEAM_COUNT) t = TEAM_NONE;
            row_rgb[x * 3 + 0] = PALETTE[t][0];
            row_rgb[x * 3 + 1] = PALETTE[t][1];
            row_rgb[x * 3 + 2] = PALETTE[t][2];
        }
        fwrite(row_rgb, 1, sizeof(row_rgb), fp);
    }
    pthread_rwlock_unlock(&shm->map_lock);

    fclose(fp);
    return 0;
}
