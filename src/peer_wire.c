#include "peer_wire.h"
#include "net_utils.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>

static void parser_reset(peer_parser_t *parser);

void peer_parser_init(peer_parser_t *parser)
{
    if (parser) parser_reset(parser);
}

void peer_handshake_init(peer_handshake_t *hs,
                         const unsigned char info_hash[20],
                         const unsigned char peer_id[20])
{
    memset(hs, 0, sizeof(*hs));
    hs->pstrlen = 19;
    memcpy(hs->pstr, "BitTorrent protocol", 19);
    memcpy(hs->info_hash, info_hash, 20);
    memcpy(hs->peer_id, peer_id, 20);
}

int peer_handshake(int sock, const unsigned char info_hash[20],
                   const unsigned char peer_id[20],
                   unsigned char peer_id_out[20])
{
    peer_handshake_t out;
    peer_handshake_init(&out, info_hash, peer_id);
    if (net_send_all(sock, &out, sizeof(out)) < 0) return -1;

    peer_handshake_t in;
    if (net_recv_exact(sock, &in, sizeof(in)) < 0) return -1;
    if (in.pstrlen != 19) return -1;
    if (memcmp(in.pstr, "BitTorrent protocol", 19) != 0) return -1;
    if (memcmp(in.info_hash, info_hash, 20) != 0) return -1;
    if (peer_id_out) memcpy(peer_id_out, in.peer_id, 20);
    return 0;
}

static int send_message(int sock, uint8_t id,
                        const unsigned char *payload, uint32_t payload_len)
{
    unsigned char header[5];
    uint32_t len = htonl(payload_len + 1);
    memcpy(header, &len, 4);
    header[4] = id;
    if (net_send_all(sock, header, sizeof(header)) < 0) return -1;
    if (payload_len && net_send_all(sock, payload, payload_len) < 0) return -1;
    return 0;
}

int peer_send_interested(int sock)
{
    return send_message(sock, PEER_MSG_INTERESTED, NULL, 0);
}

int peer_send_request(int sock, uint32_t index, uint32_t begin, uint32_t len)
{
    unsigned char payload[12];
    uint32_t a = htonl(index);
    uint32_t b = htonl(begin);
    uint32_t c = htonl(len);
    memcpy(payload, &a, 4);
    memcpy(payload + 4, &b, 4);
    memcpy(payload + 8, &c, 4);
    return send_message(sock, PEER_MSG_REQUEST, payload, sizeof(payload));
}

int peer_send_cancel(int sock, uint32_t index, uint32_t begin, uint32_t len)
{
    unsigned char payload[12];
    uint32_t a = htonl(index);
    uint32_t b = htonl(begin);
    uint32_t c = htonl(len);
    memcpy(payload, &a, 4);
    memcpy(payload + 4, &b, 4);
    memcpy(payload + 8, &c, 4);
    return send_message(sock, PEER_MSG_CANCEL, payload, sizeof(payload));
}

int peer_send_have(int sock, uint32_t index)
{
    unsigned char payload[4];
    uint32_t a = htonl(index);
    memcpy(payload, &a, 4);
    return send_message(sock, PEER_MSG_HAVE, payload, 4);
}

static void parser_reset(peer_parser_t *parser)
{
    parser->have = 0;
    parser->need = 4;
    parser->msg_len = 0;
    parser->skip_remaining = 0;
    parser->reading_payload = 0;
}

static int recv_chunk(int sock, unsigned char *buf, size_t len)
{
    ssize_t n = recv(sock, buf, len, 0);
    if (n > 0) return (int)n;
    if (n == 0) return -1;
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return 0;
    return -1;
}

int peer_recv_event(peer_parser_t *parser, int sock, peer_event_t *event,
                    unsigned char *bitfield, size_t bitfield_cap,
                    size_t *bitfield_len)
{
    if (!parser || !event) return PEER_EV_ERROR;
    event->type = PEER_EV_NONE;
    event->data = NULL;

    unsigned char discard[256];

    for (int attempt = 0; attempt < 16; attempt++) {
        if (parser->skip_remaining > 0) {
            size_t chunk = parser->skip_remaining < sizeof(discard)
                         ? parser->skip_remaining : sizeof(discard);
            int n = recv_chunk(sock, discard, chunk);
            if (n < 0) {
                event->type = PEER_EV_ERROR;
                return PEER_EV_ERROR;
            }
            if (n == 0) return PEER_EV_NONE;
            parser->skip_remaining -= (size_t)n;
            if (!parser->skip_remaining) parser_reset(parser);
            continue;
        }

        if (parser->need > PEER_PARSER_CAP ||
            parser->have > parser->need) return PEER_EV_ERROR;
        int got = recv_chunk(sock, parser->buffer + parser->have,
                             parser->need - parser->have);
        if (got < 0) {
            event->type = PEER_EV_ERROR;
            return PEER_EV_ERROR;
        }
        if (got == 0) return PEER_EV_NONE;
        parser->have += (size_t)got;
        if (parser->have < parser->need) return PEER_EV_NONE;

        if (!parser->reading_payload) {
            uint32_t net_len;
            memcpy(&net_len, parser->buffer, 4);
            parser->msg_len = ntohl(net_len);
            if (parser->msg_len == 0) {
                parser_reset(parser);
                event->type = PEER_EV_KEEPALIVE;
                return PEER_EV_KEEPALIVE;
            }
            if (4 + (uint64_t)parser->msg_len > PEER_PARSER_CAP) {
                uint32_t skip = parser->msg_len;
                parser_reset(parser);
                parser->skip_remaining = skip;
                continue;
            }
            parser->need = 4 + parser->msg_len;
            parser->reading_payload = 1;
            continue;
        }

        uint8_t id = parser->buffer[4];
        uint32_t payload_len = parser->msg_len - 1;
        const unsigned char *payload = parser->buffer + 5;
        int result = PEER_EV_NONE;

        switch (id) {
        case PEER_MSG_CHOKE:
            result = PEER_EV_CHOKE;
            break;
        case PEER_MSG_UNCHOKE:
            result = PEER_EV_UNCHOKE;
            break;
        case PEER_MSG_HAVE:
            if (payload_len >= 4) {
                uint32_t net_index;
                memcpy(&net_index, payload, 4);
                event->index = ntohl(net_index);
                result = PEER_EV_HAVE;
            }
            break;
        case PEER_MSG_BITFIELD:
            if (bitfield && bitfield_len) {
                size_t copy = payload_len < bitfield_cap
                            ? payload_len : bitfield_cap;
                memcpy(bitfield, payload, copy);
                *bitfield_len = copy;
                result = PEER_EV_BITFIELD;
            }
            break;
        case PEER_MSG_PIECE:
            if (payload_len >= 8) {
                uint32_t net_index, net_begin;
                memcpy(&net_index, payload, 4);
                memcpy(&net_begin, payload + 4, 4);
                event->index = ntohl(net_index);
                event->begin = ntohl(net_begin);
                event->len = payload_len - 8;
                event->data = payload + 8;
                result = PEER_EV_PIECE;
            }
            break;
        default:
            break;
        }

        parser_reset(parser);
        if (result != PEER_EV_NONE) {
            event->type = result;
            return result;
        }
    }
    return PEER_EV_NONE;
}
