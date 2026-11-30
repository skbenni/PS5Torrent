#include "tracker.h"
#include "net_utils.h"
#include "bencode.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>

/**
 * Parse HTTP response, extract headers and body.
 */
static int parse_http_response(const unsigned char *resp, size_t resp_len,
                               int *status_code,
                               const unsigned char **body, size_t *body_len)
{
    /* Find "HTTP/1.x " and extract status code */
    const char *p = (const char *)resp;
    const char *end = p + resp_len;

    /* Skip HTTP version */
    while (p < end && *p != ' ') p++;
    if (p >= end) return -1;
    p++; // skip space

    /* Read status code */
    if (p + 3 > end) return -1;
    *status_code = (p[0] - '0') * 100 + (p[1] - '0') * 10 + (p[2] - '0');

    /* Find double CRLF (empty line separating headers from body) */
    const char *body_start = NULL;
    for (const char *s = p; s + 3 < end; s++) {
        if (s[0] == '\r' && s[1] == '\n' && s[2] == '\r' && s[3] == '\n') {
            body_start = s + 4;
            break;
        }
    }

    if (!body_start) return -1;

    *body = (const unsigned char *)body_start;
    *body_len = (size_t)(end - body_start);

    return 0;
}

static void put_be16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static void put_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static void put_be64(unsigned char *p, uint64_t v)
{
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

static uint32_t get_be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t get_be64(const unsigned char *p)
{
    return ((uint64_t)get_be32(p) << 32) | (uint64_t)get_be32(p + 4);
}

static int resolve_tracker_host(const char *host, uint32_t *addr_out)
{
    static const struct {
        const char *name;
        const char *ip;
    } known[] = {
        {"tracker.opentrackr.org", "93.158.213.92"},
        {"open.stealth.si", "151.242.104.187"},
        {"tracker.torrent.eu.org", "89.234.156.205"},
        {"explodie.org", "23.157.120.14"},
        {"tracker-udp.gbitt.info", "109.201.134.183"},
        {"tracker1.bt.moack.co.kr", "156.234.201.18"},
        {"tracker.internetwarriors.net", "138.186.10.167"}
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcmp(host, known[i].name) == 0)
            return inet_pton(AF_INET, known[i].ip, addr_out) == 1 ? 0 : -1;
    }
    return net_resolve(host, addr_out);
}

static int wait_for_udp(int sock, int timeout_ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock, &rfds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(sock + 1, &rfds, NULL, NULL, &tv);
}

static tracker_response_t *tracker_announce_udp(const char *tracker_url,
                                                 const tracker_params_t *params)
{
    const char *url = tracker_url + 6;
    const char *path = strchr(url, '/');
    if (!path) return NULL;

    char host[256];
    int port = 80;
    const char *colon = memchr(url, ':', (size_t)(path - url));
    size_t host_len = colon ? (size_t)(colon - url) : (size_t)(path - url);
    if (!host_len || host_len >= sizeof(host)) return NULL;
    memcpy(host, url, host_len);
    host[host_len] = '\0';
    if (colon) {
        const char *p = colon + 1;
        port = 0;
        while (p < path && *p >= '0' && *p <= '9')
            port = port * 10 + (*p++ - '0');
    }
    if (port <= 0 || port > 65535) return NULL;

    uint32_t addr;
    if (resolve_tracker_host(host, &addr) < 0) return NULL;

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return NULL;
    net_set_timeout(sock, 10);

    struct sockaddr_in server;
    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_port = htons((uint16_t)port);
    server.sin_addr.s_addr = addr;

    uint32_t tx = (uint32_t)time(NULL) ^ (uint32_t)(uintptr_t)params;
    unsigned char connect_req[16];
    put_be64(connect_req, 0x41727101980ULL);
    put_be32(connect_req + 8, 0);
    put_be32(connect_req + 12, tx);

    unsigned char buf[2048];
    if (sendto(sock, connect_req, sizeof(connect_req), 0,
               (struct sockaddr *)&server, sizeof(server)) < 0) {
        net_close(sock);
        return NULL;
    }
    int ready = wait_for_udp(sock, 1000);
    if (ready <= 0) {
        net_close(sock);
        return NULL;
    }
    ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, NULL, NULL);
    if (n < 16 || get_be32(buf) != 0 || get_be32(buf + 4) != tx) {
        net_close(sock);
        return NULL;
    }

    uint64_t connection_id = get_be64(buf + 8);
    uint32_t tx2 = tx + 1;
    unsigned char announce_req[100];
    memset(announce_req, 0, sizeof(announce_req));
    put_be64(announce_req, connection_id);
    put_be32(announce_req + 8, 1);
    put_be32(announce_req + 12, tx2);
    memcpy(announce_req + 16, params->info_hash, 20);
    memcpy(announce_req + 36, params->peer_id, 20);
    put_be64(announce_req + 56, params->downloaded);
    put_be64(announce_req + 64, params->left);
    put_be64(announce_req + 72, params->uploaded);
    put_be32(announce_req + 80, 0);
    put_be32(announce_req + 84, 0);
    put_be32(announce_req + 88, 0);
    put_be32(announce_req + 92, MAX_TRACKER_PEERS);
    put_be16(announce_req + 96, params->port);

    if (sendto(sock, announce_req, sizeof(announce_req), 0,
               (struct sockaddr *)&server, sizeof(server)) < 0) {
        net_close(sock);
        return NULL;
    }
    ready = wait_for_udp(sock, 1000);
    if (ready <= 0) {
        net_close(sock);
        return NULL;
    }
    n = recvfrom(sock, buf, sizeof(buf), 0, NULL, NULL);
    net_close(sock);
    if (n < 20 || get_be32(buf) != 1 || get_be32(buf + 4) != tx2) return NULL;

    tracker_response_t *tr = calloc(1, sizeof(tracker_response_t));
    if (!tr) return NULL;
    tr->interval = (int)get_be32(buf + 8);
    if (tr->interval < 60) tr->interval = 60;
    tr->incomplete = (int)get_be32(buf + 12);
    tr->complete = (int)get_be32(buf + 16);

    size_t peer_bytes = (size_t)n - 20;
    int num_peers = (int)(peer_bytes / 6);
    if (num_peers > MAX_TRACKER_PEERS) num_peers = MAX_TRACKER_PEERS;
    if (num_peers > 0) {
        tr->peers = calloc((size_t)num_peers, sizeof(peer_addr_t));
        if (tr->peers) {
            tr->num_peers = num_peers;
            for (int i = 0; i < num_peers; i++) {
                memcpy(&tr->peers[i].ip, buf + 20 + (size_t)i * 6, 4);
                memcpy(&tr->peers[i].port, buf + 24 + (size_t)i * 6, 2);
            }
        }
    }
    return tr;
}

tracker_response_t *tracker_announce(const char *tracker_url,
                                      const tracker_params_t *params)
{
    if (!tracker_url || !params) return NULL;
    if (strncmp(tracker_url, "udp://", 6) == 0)
        return tracker_announce_udp(tracker_url, params);

    /* Parse tracker URL: http://host:port/announce */
    const char *url = tracker_url;

    /* Check for http:// */
    if (strncmp(url, "http://", 7) != 0) return NULL;
    url += 7;

    /* Find host[:port]/path */
    const char *path_start = strchr(url, '/');
    if (!path_start) return NULL;

    /* Parse host and optional port */
    char host[256];
    int port = 80; // default HTTP port
    const char *port_str = NULL;
    size_t host_len;

    const char *colon = memchr(url, ':', (size_t)(path_start - url));
    if (colon) {
        host_len = (size_t)(colon - url);
        port_str = colon + 1;
        port = 0;
        while (*port_str >= '0' && *port_str <= '9' && port_str < path_start) {
            port = port * 10 + (*port_str++ - '0');
        }
    } else {
        host_len = (size_t)(path_start - url);
    }

    if (host_len >= sizeof(host)) return NULL;
    memcpy(host, url, host_len);
    host[host_len] = '\0';

    /* Build announce URL parameters */
    char info_hash_enc[100];
    net_url_encode(params->info_hash, 20, info_hash_enc);

    char peer_id_enc[100];
    net_url_encode(params->peer_id, 20, peer_id_enc);

    char request[4096];
    int req_len = snprintf(request, sizeof(request),
        "GET %s%cinfo_hash=%s"
        "&peer_id=%s"
        "&port=%u"
        "&uploaded=%lld"
        "&downloaded=%lld"
        "&left=%lld"
        "&compact=%d"
        "&numwant=%d"
        " HTTP/1.0\r\n"
        "Host: %s\r\n"
        "User-Agent: PS5Torrent/1.0\r\n"
        "Connection: close\r\n"
        "\r\n",
        path_start,
        strchr(path_start, '?') ? '&' : '?',
        info_hash_enc,
        peer_id_enc,
        (unsigned int)params->port,
        (long long)params->uploaded,
        (long long)params->downloaded,
        (long long)params->left,
        params->compact ? 1 : 0,
        MAX_TRACKER_PEERS,
        host);

    if (req_len < 0 || (size_t)req_len >= sizeof(request)) return NULL;

    /* Resolve host and connect */
    uint32_t addr;
    if (net_resolve(host, &addr) < 0) return NULL;

    int sock = net_tcp_connect(addr, (uint16_t)port);
    if (sock < 0) return NULL;

    /* Set timeout */
    net_set_timeout(sock, 5);

    /* Send HTTP request */
    if (net_send_all(sock, request, (size_t)req_len) < 0) {
        net_close(sock);
        return NULL;
    }

    /* Receive response (use a large buffer) */
    unsigned char resp_buf[HTTP_BUF_SIZE * 4];
    size_t resp_pos = 0;

    while (resp_pos < sizeof(resp_buf)) {
        int n = net_recv_some(sock, resp_buf + resp_pos,
                              sizeof(resp_buf) - resp_pos);
        if (n <= 0) break;
        resp_pos += (size_t)n;
    }

    net_close(sock);

    if (resp_pos == 0) return NULL;

    /* Parse HTTP response */
    int status_code;
    const unsigned char *body;
    size_t body_len;

    if (parse_http_response(resp_buf, resp_pos, &status_code, &body, &body_len) < 0)
        return NULL;

    tracker_response_t *tr = calloc(1, sizeof(tracker_response_t));
    if (!tr) return NULL;

    if (status_code != 200) {
        /* Try to extract failure reason */
        bcode_node_t *root = bcode_parse(body, body_len);
        if (root) {
            bcode_node_t *fr = bcode_dict_get(root, "failure reason");
            if (fr && fr->type == BCODE_STR) {
                tr->failure_reason = malloc(fr->str_len + 1);
                if (tr->failure_reason) {
                    memcpy(tr->failure_reason, fr->str_val, fr->str_len);
                    tr->failure_reason[fr->str_len] = '\0';
                }
            }
            bcode_free(root);
        }
        if (!tr->failure_reason) {
            tr->failure_reason = strdup("Unknown tracker error");
        }
        return tr;
    }

    /* Parse bencoded tracker response */
    bcode_node_t *root = bcode_parse(body, body_len);
    if (!root) {
        tr->failure_reason = strdup("Failed to parse tracker response");
        return tr;
    }

    /* Check for failure */
    bcode_node_t *fr = bcode_dict_get(root, "failure reason");
    if (fr && fr->type == BCODE_STR) {
        tr->failure_reason = malloc(fr->str_len + 1);
        if (tr->failure_reason) {
            memcpy(tr->failure_reason, fr->str_val, fr->str_len);
            tr->failure_reason[fr->str_len] = '\0';
        }
        bcode_free(root);
        return tr;
    }

    /* Parse interval */
    bcode_node_t *interval = bcode_dict_get(root, "interval");
    if (interval) tr->interval = (int)bcode_int_val(interval);
    if (tr->interval < 60) tr->interval = 60; // Minimum 60 seconds

    /* Parse complete/incomplete */
    bcode_node_t *comp = bcode_dict_get(root, "complete");
    if (comp) tr->complete = (int)bcode_int_val(comp);

    bcode_node_t *incomp = bcode_dict_get(root, "incomplete");
    if (incomp) tr->incomplete = (int)bcode_int_val(incomp);

    /* Parse peers */
    bcode_node_t *peers = bcode_dict_get(root, "peers");
    if (peers && peers->type == BCODE_STR) {
        /* Compact response: 6 bytes per peer (4 IP + 2 port) */
        int num_peers = (int)(peers->str_len / 6);
        if (num_peers > MAX_TRACKER_PEERS) num_peers = MAX_TRACKER_PEERS;

        tr->peers = calloc((size_t)num_peers, sizeof(peer_addr_t));
        if (tr->peers) {
            tr->num_peers = num_peers;
            for (int i = 0; i < num_peers; i++) {
                memcpy(&tr->peers[i].ip, peers->str_val + (size_t)i * 6, 4);
                memcpy(&tr->peers[i].port, peers->str_val + (size_t)i * 6 + 4, 2);
            }
        }
    }

    bcode_free(root);
    return tr;
}

void tracker_response_free(tracker_response_t *resp)
{
    if (!resp) return;
    free(resp->peers);
    free(resp->failure_reason);
    free(resp);
}

void tracker_generate_peer_id(unsigned char peer_id[20])
{
    /* Azureus-style peer ID: -PS5T- + random 12 hex digits */
    static const char hex[] = "0123456789abcdef";
    peer_id[0] = '-';
    peer_id[1] = 'P';
    peer_id[2] = 'S';
    peer_id[3] = '5';
    peer_id[4] = 'T';
    peer_id[5] = '-';

    /* Simple pseudo-random - use address or other entropy sources */
    for (int i = 6; i < 20; i++) {
        /* In a real implementation, use a proper PRNG.
         * For the PS5, we use a simple linear congruential generator */
        static unsigned int seed = 0x12345678;
        seed = seed * 1103515245 + 12345;
        peer_id[i] = hex[(seed >> 16) & 0x0F];
    }
}
