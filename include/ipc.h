#ifndef TURF_IPC_H
#define TURF_IPC_H

#include "common.h"
#include "proto.h"

/* Lifecycle: POSIX Shared Memory creation, initialization, and cleanup */
TurfSharedState *ipc_create_and_init(void);
void             ipc_destroy(TurfSharedState *shm);

/* Player session management (Protected by robust process-shared mutex) */
int  ipc_register_player(TurfSharedState *shm, const char *name,
                         uint8_t pref_team, uint8_t is_bot,
                         uint16_t *out_x, uint16_t *out_y, uint8_t *out_team);
void ipc_unregister_player(TurfSharedState *shm, int slot);
void ipc_touch_player(TurfSharedState *shm, int slot);
int  ipc_cleanup_stale_players(TurfSharedState *shm, int timeout_sec);

/* Game operations (Protected by process-shared rwlock, ACID guaranteed) */
void ipc_move_and_paint(TurfSharedState *shm, int slot,
                        int8_t dx, int8_t dy, uint8_t radius,
                        uint16_t *out_x, uint16_t *out_y, uint16_t *out_painted,
                        uint8_t out_dir_empty[RADAR_DIRS],
                        uint8_t out_dir_enemy[RADAR_DIRS]);

void ipc_build_map_sync(TurfSharedState *shm, uint8_t mode,
                        uint16_t view_x, uint16_t view_y,
                        PayloadMapSyncResp *resp);

/* Snapshot & ACID verification */
int      ipc_export_ppm(TurfSharedState *shm, const char *filename);
uint32_t ipc_verify_acid_total(TurfSharedState *shm, uint32_t out_counts[TEAM_COUNT]);

#endif /* TURF_IPC_H */
