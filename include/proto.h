#ifndef TURF_PROTO_H
#define TURF_PROTO_H

#include <stdint.h>
#include <stddef.h>

/* === Protocol Limits & Return Codes === */
#define MAX_PACKET_SIZE     16384
#define MAX_BODY_SIZE       (MAX_PACKET_SIZE - sizeof(PacketHeader))

#define PROTO_OK             0
#define PROTO_ERR_IO        -1   /* Disconnected or socket timeout */
#define PROTO_ERR_CHECKSUM  -2   /* CRC16 integrity check failed */
#define PROTO_ERR_INVALID   -3   /* Malformed packet length */

/* === Custom Application-Layer OpCodes (NO HTTP / WebSocket) === */
#define OP_LOGIN_REQ        0x0001
#define OP_LOGIN_RESP       0x0002
#define OP_MOVE_PAINT       0x0003
#define OP_MOVE_ACK         0x0004
#define OP_MAP_SYNC_REQ     0x0005
#define OP_MAP_SYNC_RESP    0x0006
#define OP_HEARTBEAT        0x0010
#define OP_HEARTBEAT_ACK    0x0011
#define OP_LOGOUT           0x0012
#define OP_ERROR            0x00FF

/* === Error Codes for OP_ERROR === */
#define ERR_UNAUTHORIZED    1
#define ERR_BAD_CHECKSUM    2
#define ERR_ANTI_CHEAT      3
#define ERR_SERVER_FULL     4
#define ERR_UNKNOWN_OP      5

/* === Fixed 12-Byte Binary Header (Network Byte Order / Big-Endian) === */
typedef struct __attribute__((packed)) {
    uint32_t length;      /* Total packet size = 12 + body_len */
    uint16_t opcode;      /* Operation Code */
    uint16_t checksum;    /* CRC-16-CCITT of plaintext body */
    uint32_t seq_num;     /* Monotonic sequence number */
} PacketHeader;

/* === Packet Body Structures === */

/* 0x0001: Client -> Server Login Handshake */
typedef struct __attribute__((packed)) {
    char    name[16];
    uint8_t pref_team;    /* 0 = auto-balance, 1..4 = specific team */
    uint8_t is_bot;       /* 0 = human Ncurses player, 1 = stress bot */
} PayloadLoginReq;

/* 0x0002: Server -> Client Login Response */
typedef struct __attribute__((packed)) {
    uint16_t player_id;
    uint8_t  assigned_team;
    uint16_t spawn_x;
    uint16_t spawn_y;
} PayloadLoginResp;

/* 0x0003: Client -> Server Move & Paint */
typedef struct __attribute__((packed)) {
    int8_t  dx;           /* -3 .. +3 */
    int8_t  dy;           /* -3 .. +3 */
    uint8_t brush_radius; /* 0 .. 2 (2 = 5x5 area) */
} PayloadMovePaint;

/* 0x0004: Server -> Client Lightweight Move Ack + 8-Way Local Radar */
typedef struct __attribute__((packed)) {
    uint8_t  status;          /* 0 = OK, >0 = rejected */
    uint16_t new_x;
    uint16_t new_y;
    uint16_t painted_count;   /* Number of newly captured tiles */
    uint8_t  dir_empty[8];    /* Unclaimed tile count (0..18) per compass dir, or 0xFF if wall */
    uint8_t  dir_enemy[8];    /* Enemy-occupied tile count (0..18) per compass dir */
} PayloadMoveAck;

/* 0x0005: Client -> Server Map Sync Request */
typedef struct __attribute__((packed)) {
    uint8_t  mode;        /* 0 = 100x100 Overview, 1 = 60x30 1:1 Zoom */
    uint16_t view_x;      /* Center X for Zoom mode */
    uint16_t view_y;      /* Center Y for Zoom mode */
} PayloadMapSyncReq;

/* Human player marker for UI rendering */
typedef struct __attribute__((packed)) {
    uint16_t id;
    uint8_t  team;
    uint16_t x;
    uint16_t y;
} PlayerMarker;

/* 0x0006: Server -> Client Map & Scoreboard Sync Response */
typedef struct __attribute__((packed)) {
    uint32_t     team_tiles[5];    /* Tiles held by NONE, RED, BLUE, YELLOW, GREEN */
    uint32_t     total_paint_ops;  /* Cumulative paint requests processed */
    uint16_t     online_players;   /* Active connections */
    uint16_t     marker_count;     /* Up to 16 human player markers */
    PlayerMarker markers[16];
    uint8_t      map_data[5000];   /* 4-bit compressed cells (2 tiles per byte) */
} PayloadMapSyncResp;

/* 0x0010 / 0x0011: Heartbeat & Ack */
typedef struct __attribute__((packed)) {
    uint64_t timestamp_ms;
} PayloadHeartbeat;

/* 0x00FF: Error Response */
typedef struct __attribute__((packed)) {
    uint16_t err_code;
    char     msg[64];
} PayloadError;

/* === Protocol API (Implemented in libturf.a) === */
uint16_t calc_crc16(const uint8_t *data, size_t len);
void     xor_cipher(uint8_t *data, size_t len);

int send_packet(int fd, uint16_t opcode, uint32_t seq_num,
                const void *body, uint32_t body_len);

/* Raw sender allowing custom checksum for security tamper testing */
int send_packet_raw(int fd, uint16_t opcode, uint32_t seq_num,
                    uint16_t override_checksum, int use_override,
                    const void *body, uint32_t body_len);

int recv_packet(int fd, PacketHeader *hdr_out,
                void *body_buf, uint32_t max_body_len, uint32_t *body_len_out);

#endif /* TURF_PROTO_H */
