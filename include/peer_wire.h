#ifndef PS5TORRENT_PEER_WIRE_H
#define PS5TORRENT_PEER_WIRE_H

#include <stdint.h>
#include <stddef.h>
#include "sha1.h"
#include "tracker.h"
#include "piece_mgr.h"

#define PEER_HANDSHAKE_LEN   68
#define PEER_BLOCK_SIZE      PM_BLOCK_SIZE
#define PEER_PARSER_CAP      (PEER_BLOCK_SIZE + 64)
#define PEER_MSG_KEEPALIVE   -1
#define PEER_MSG_CHOKE       0
#define PEER_MSG_UNCHOKE     1
#define PEER_MSG_INTERESTED  2
#define PEER_MSG_NOT_INTERESTED 3
#define PEER_MSG_HAVE        4
#define PEER_MSG_BITFIELD    5
#define PEER_MSG_REQUEST     6
#define PEER_MSG_PIECE       7
#define PEER_MSG_CANCEL      8

#define PEER_EV_NONE      0
#define PEER_EV_PIECE     1
#define PEER_EV_UNCHOKE   2
#define PEER_EV_CHOKE     3
#define PEER_EV_HAVE      4
#define PEER_EV_BITFIELD  5
#define PEER_EV_KEEPALIVE 6
#define PEER_EV_ERROR     -1

typedef struct {
    uint8_t pstrlen;
    uint8_t pstr[19];
    uint8_t reserved[8];
    uint8_t info_hash[SHA1_DIGEST_SIZE];
    uint8_t peer_id[20];
} __attribute__((packed)) peer_handshake_t;

typedef struct {
    unsigned char buffer[PEER_PARSER_CAP];
    size_t        have;
    size_t        need;
    uint32_t      msg_len;
    size_t        skip_remaining;
    int           reading_payload;
} peer_parser_t;

typedef struct {
    int                  type;
    uint32_t             index;
    uint32_t             begin;
    uint32_t             len;
    const unsigned char *data;
} peer_event_t;

void peer_parser_init(peer_parser_t *parser);
void peer_handshake_init(peer_handshake_t *hs,
                         const unsigned char info_hash[20],
                         const unsigned char peer_id[20]);
int peer_handshake(int sock, const unsigned char info_hash[20],
                   const unsigned char peer_id[20],
                   unsigned char peer_id_out[20]);
int peer_send_interested(int sock);
int peer_send_request(int sock, uint32_t index, uint32_t begin, uint32_t len);
int peer_send_cancel(int sock, uint32_t index, uint32_t begin, uint32_t len);
int peer_send_have(int sock, uint32_t index);
int peer_recv_event(peer_parser_t *parser, int sock, peer_event_t *event,
                    unsigned char *bitfield, size_t bitfield_cap,
                    size_t *bitfield_len);

#endif
