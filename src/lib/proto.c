#include "proto.h"
#include "net.h"

#include <arpa/inet.h>
#include <string.h>

/* 64-bit symmetric rolling XOR key to prevent plaintext payload transmission */
static const uint8_t XOR_KEY[8] = {
    0x5A, 0xA5, 0xC3, 0x3C, 0x7E, 0xE7, 0x99, 0x66
};

/* CRC-16-CCITT (polynomial 0x1021) for payload integrity verification */
uint16_t calc_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 0x8000)
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

/* Symmetric XOR stream obfuscation */
void xor_cipher(uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        data[i] ^= XOR_KEY[i & 7];
    }
}

int send_packet_raw(int fd, uint16_t opcode, uint32_t seq_num,
                    uint16_t override_checksum, int use_override,
                    const void *body, uint32_t body_len) {
    if (body_len > MAX_PACKET_SIZE - sizeof(PacketHeader)) {
        return PROTO_ERR_INVALID;
    }

    uint8_t frame[MAX_PACKET_SIZE];
    uint32_t total_len = (uint32_t)sizeof(PacketHeader) + body_len;

    uint16_t csum = 0;
    if (body_len > 0 && body != NULL) {
        csum = calc_crc16((const uint8_t *)body, body_len);
        memcpy(frame + sizeof(PacketHeader), body, body_len);
        xor_cipher(frame + sizeof(PacketHeader), body_len);
    }
    if (use_override) {
        csum = override_checksum;
    }

    PacketHeader *hdr = (PacketHeader *)frame;
    hdr->length   = htonl(total_len);
    hdr->opcode   = htons(opcode);
    hdr->checksum = htons(csum);
    hdr->seq_num  = htonl(seq_num);

    if (write_n(fd, frame, total_len) != (ssize_t)total_len) {
        return PROTO_ERR_IO;
    }
    return PROTO_OK;
}

int send_packet(int fd, uint16_t opcode, uint32_t seq_num,
                const void *body, uint32_t body_len) {
    return send_packet_raw(fd, opcode, seq_num, 0, 0, body, body_len);
}

int recv_packet(int fd, PacketHeader *hdr_out,
                void *body_buf, uint32_t max_body_len, uint32_t *body_len_out) {
    PacketHeader raw_hdr;
    ssize_t n = read_n(fd, &raw_hdr, sizeof(PacketHeader));
    if (n <= 0) {
        return PROTO_ERR_IO;
    }

    hdr_out->length   = ntohl(raw_hdr.length);
    hdr_out->opcode   = ntohs(raw_hdr.opcode);
    hdr_out->checksum = ntohs(raw_hdr.checksum);
    hdr_out->seq_num  = ntohl(raw_hdr.seq_num);

    /* Strict packet length validation (OOM / malformed frame protection) */
    if (hdr_out->length < sizeof(PacketHeader) || hdr_out->length > MAX_PACKET_SIZE) {
        return PROTO_ERR_INVALID;
    }

    uint32_t body_len = hdr_out->length - (uint32_t)sizeof(PacketHeader);
    if (body_len > max_body_len) {
        return PROTO_ERR_INVALID;
    }
    if (body_len_out) {
        *body_len_out = body_len;
    }

    if (body_len > 0) {
        if (read_n(fd, body_buf, body_len) != (ssize_t)body_len) {
            return PROTO_ERR_IO;
        }
        /* Decrypt payload first, then verify plaintext CRC16 */
        xor_cipher((uint8_t *)body_buf, body_len);
        uint16_t actual_crc = calc_crc16((const uint8_t *)body_buf, body_len);
        if (actual_crc != hdr_out->checksum) {
            return PROTO_ERR_CHECKSUM;
        }
    } else if (hdr_out->checksum != 0) {
        return PROTO_ERR_CHECKSUM;
    }

    return PROTO_OK;
}
