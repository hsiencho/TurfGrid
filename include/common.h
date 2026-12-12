#ifndef TURF_COMMON_H
#define TURF_COMMON_H

#include <stdint.h>
#include <time.h>
#include <pthread.h>

/* === Map & Game Constants === */
#define MAP_W               500
#define MAP_H               500
#define TOTAL_TILES         (MAP_W * MAP_H)   /* 250,000 tiles */

#define OVERVIEW_W          100               /* 500 / 5 = 100 cols */
#define OVERVIEW_H          100               /* 500 / 5 = 100 rows (50 half-block rows) */
#define ZOOM_W              60                /* 1:1 local zoom width */
#define ZOOM_H              30                /* 1:1 local zoom height */
#define MAP_PACKED_BYTES    5000              /* 100 * 100 / 2 (4-bit per cell) */

#define MAX_PLAYERS         4096
#define MAX_STEP_DELTA      3                 /* Anti-cheat: max dx/dy per move */
#define MAX_BRUSH_RADIUS    2                 /* 5x5 brush (radius = 2) */
#define RADAR_DIRS          8                 /* 8-way local sensor (N,NE,E,SE,S,SW,W,NW) */
#define RADAR_WALL          0xFFU             /* Marks out-of-bounds radar probe */

/* === Server & IPC Constants === */
#define DEFAULT_PORT        8888
#define NUM_WORKERS         8                 /* Preforked Worker Process Pool size */
#define HEARTBEAT_SEC       3                 /* Client sends heartbeat every 3s */
#define CLIENT_TIMEOUT_SEC  10                /* Server drops idle client after 10s */
#define SHM_NAME            "/turfgrid_shm"
#define SHM_READY_MAGIC     0x54555246U       /* "TURF" */
#define PPM_OUTPUT_FILE     "final_turf_500x500.ppm"

/* === Faction / Team Definitions === */
typedef enum {
    TEAM_NONE   = 0,
    TEAM_RED    = 1,
    TEAM_BLUE   = 2,
    TEAM_YELLOW = 3,
    TEAM_GREEN  = 4,
    TEAM_COUNT  = 5
} TeamID;

static inline const char *team_name(uint8_t team) {
    switch (team) {
        case TEAM_RED:    return "RED";
        case TEAM_BLUE:   return "BLUE";
        case TEAM_YELLOW: return "YELLOW";
        case TEAM_GREEN:  return "GREEN";
        default:          return "NONE";
    }
}

/* === Player Slot in Shared Memory === */
typedef struct {
    uint8_t  active;
    uint8_t  team;
    uint8_t  is_bot;
    uint16_t x;
    uint16_t y;
    time_t   last_seen;
    char     name[16];
} PlayerSlot;

/* === POSIX Shared Memory Structure (~410 KB) ===
 * Synchronized across Master, Worker Pool, and Monitor processes via
 * PTHREAD_PROCESS_SHARED locks to guarantee ACID data consistency.
 */
typedef struct {
    uint32_t         ready_magic;             /* Set after Master finishes init */
    volatile int     running;                 /* 1 = running, 0 = graceful shutdown */

    /* Process-shared Locks (Never nested -> 100% deadlock-free) */
    pthread_rwlock_t map_lock;                /* Protects grid, team_tiles, total_paint_ops */
    pthread_mutex_t  player_lock;             /* Protects players[] & online_count */

    /* Territory Canvas & ACID Score Invariant: sum(team_tiles[0..4]) == 250,000 */
    uint8_t          grid[MAP_H][MAP_W];
    uint32_t         team_tiles[TEAM_COUNT];
    uint64_t         total_paint_ops;
    uint64_t         map_version;

    /* Active Player Registry */
    uint32_t         online_count;
    PlayerSlot       players[MAX_PLAYERS];
} TurfSharedState;

#endif /* TURF_COMMON_H */
