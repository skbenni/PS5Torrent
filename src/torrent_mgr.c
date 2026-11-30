#include "torrent_mgr.h"
#include "net_utils.h"
#include "sha1.h"
#include "http_server.h"
#include "resume.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <errno.h>
#include <time.h>
#include <stdarg.h>

#define REQUEST_TIMEOUT_MS 10000
#define SAVE_INTERVAL_MS 10000
#define VERIFY_CHUNK (64 * 1024)
#define TRACKER_TIMEOUT_SEC 5

static managed_torrent_t torrents[MAX_TORRENTS];
static int num_torrents = 0;

static const char *extra_trackers[] = {
    "udp://explodie.org:6969/announce",
    "udp://tracker-udp.gbitt.info:80/announce",
    "udp://tracker1.bt.moack.co.kr:80/announce",
    "udp://tracker.internetwarriors.net:1337/announce",
    "udp://23.157.120.14:6969/announce",
    "udp://109.201.134.183:80/announce",
    "udp://156.234.201.18:80/announce",
    "udp://138.186.10.167:1337/announce",
    "udp://103.224.182.247:6969/announce",
    "udp://13.224.68.75:1337/announce",
    "udp://211.75.210.221:2710/announce",
    "udp://104.21.57.182:2710/announce"
};

static void add_extra_trackers(torrent_t *t)
{
    if (!t) return;
    for (size_t i = 0; i < sizeof(extra_trackers) / sizeof(extra_trackers[0]); i++)
        torrent_add_tracker_url(t, extra_trackers[i]);
}

static int ensure_directory_tree(const char *path)
{
    char current[512];
    size_t len;

    if (!path || path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    len = strlen(path);
    if (!len || len >= sizeof(current)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(current, path, len + 1);
    while (len > 1 && current[len - 1] == '/') current[--len] = '\0';

    for (char *cursor = current + 1;; cursor++) {
        if (*cursor != '/' && *cursor != '\0') continue;
        char separator = *cursor;
        struct stat st;
        *cursor = '\0';
        if (mkdir(current, 0755) < 0 && errno != EEXIST) {
            *cursor = separator;
            return -1;
        }
        if (stat(current, &st) < 0 || !S_ISDIR(st.st_mode)) {
            *cursor = separator;
            errno = ENOTDIR;
            return -1;
        }
        *cursor = separator;
        if (separator == '\0') break;
    }
    return 0;
}

static uint64_t get_time_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)(ts.tv_nsec / 1000000);
}

static uint64_t downloaded_from_bitfield(const managed_torrent_t *mt)
{
    if (!mt->torrent || !mt->piece_mgr.num_pieces) return 0;
    uint64_t total = 0;
    for (size_t i = 0; i < mt->piece_mgr.num_pieces; i++) {
        if (piece_mgr_bitfield(&mt->piece_mgr)[i >> 3] &
            (1 << (7 - (i & 7))))
            total += piece_mgr_piece_size(&mt->piece_mgr, i);
    }
    return total;
}

static int verify_piece(size_t index, void *ctx)
{
    managed_torrent_t *mt = ctx;
    if (!mt || !mt->torrent || index >= mt->piece_mgr.num_pieces) return -1;
    size_t size = piece_mgr_piece_size(&mt->piece_mgr, index);
    if (!size) return -1;

    unsigned char *buffer = malloc(VERIFY_CHUNK);
    if (!buffer) return -1;

    sha1_ctx_t sha;
    sha1_init(&sha);
    int ok = 0;
    for (size_t pos = 0; pos < size; pos += VERIFY_CHUNK) {
        size_t chunk = size - pos < VERIFY_CHUNK ? size - pos : VERIFY_CHUNK;
        int64_t offset = (int64_t)index * mt->torrent->piece_length + (int64_t)pos;
        if (file_writer_read_block(&mt->file_writer, offset,
                                   buffer, chunk) < 0)
            goto done;
        sha1_update(&sha, buffer, chunk);
    }
    unsigned char digest[SHA1_DIGEST_SIZE];
    sha1_final(&sha, digest);
    ok = memcmp(digest, mt->torrent->pieces + index * SHA1_DIGEST_SIZE,
                SHA1_DIGEST_SIZE) == 0 ? 0 : -1;

done:
    free(buffer);
    return ok;
}

static int state_to_resume(torrent_state_t state)
{
    if (state == TORRENT_DONE || state == TORRENT_SEEDING) return RESUME_DONE;
    if (state == TORRENT_DOWNLOADING) return RESUME_DOWNLOADING;
    return RESUME_STOPPED;
}

static void save_torrent_state(managed_torrent_t *mt)
{
    if (!mt || !mt->torrent || !mt->id[0]) return;
    resume_save(mt->id, mt->save_path, state_to_resume(mt->state),
                piece_mgr_bitfield(&mt->piece_mgr),
                piece_mgr_bitfield_len(&mt->piece_mgr),
                mt->downloaded);
    mt->dirty = 0;
    mt->last_save = get_time_ms();
}

static int load_torrent_state(managed_torrent_t *mt)
{
    int state = RESUME_STOPPED;
    size_t bf_len = 0;
    unsigned char bitfield[131072];
    uint64_t downloaded = 0;
    char path[512] = {0};

    if (resume_load(mt->id, path, sizeof(path), &state,
                    bitfield, sizeof(bitfield), &bf_len, &downloaded) < 0)
        return -1;

    mt->resumed = 1;
    piece_mgr_restore(&mt->piece_mgr, bitfield, bf_len);
    mt->downloaded = downloaded_from_bitfield(mt);
    mt->uploaded = 0;
    mt->progress = piece_mgr_progress(&mt->piece_mgr);
    (void)downloaded;
    return state;
}

void torrent_mgr_init(void)
{
    memset(torrents, 0, sizeof(torrents));
    num_torrents = 0;
    resume_init();

    char hashes[MAX_TORRENTS][41];
    int count = resume_list(hashes, MAX_TORRENTS);
    for (int i = 0; i < count; i++) {
        char torrent_path[600];
        snprintf(torrent_path, sizeof(torrent_path), "%s/%s.torrent",
                 resume_dir(), hashes[i]);
        torrent_t *t = torrent_parse_file(torrent_path);
        if (!t) continue;

        char resume_path[512] = {0};
        int saved_state = RESUME_STOPPED;
        resume_load(hashes[i], resume_path, sizeof(resume_path),
                    &saved_state, NULL, 0, NULL, NULL);
        if (!resume_path[0]) {
            torrent_free(t);
            continue;
        }

        int idx = torrent_mgr_add(t, resume_path, 0, NULL);
        if (idx < 0) {
            torrent_free(t);
            continue;
        }
        torrents[idx].resumed = 1;
        if (saved_state == RESUME_DOWNLOADING && torrent_mgr_start(idx) < 0)
            torrents[idx].state = TORRENT_STOPPED;
    }
}

static void free_peer(torrent_peer_t *peer)
{
    free(peer->bitfield);
    peer->bitfield = NULL;
    peer->bitfield_len = 0;
}

int torrent_mgr_add(torrent_t *torrent, const char *save_path,
                    int is_magnet, const char *magnet_uri)
{
    if (!torrent || !save_path || num_torrents >= MAX_TORRENTS) return -1;

    int idx = num_torrents++;
    managed_torrent_t *mt = &torrents[idx];
    memset(mt, 0, sizeof(*mt));

    torrent_info_hash_str(torrent, mt->id);
    if (torrent->name)
        strncpy(mt->name, torrent->name, sizeof(mt->name) - 1);
    else
        snprintf(mt->name, sizeof(mt->name), "Torrent_%s", mt->id);
    strncpy(mt->save_path, save_path, sizeof(mt->save_path) - 1);
    memcpy(mt->info_hash, torrent->info_hash, 20);
    mt->torrent = torrent;
    mt->total_size = torrent->total_size;
    mt->is_magnet = is_magnet;
    if (magnet_uri)
        strncpy(mt->magnet_uri, magnet_uri, sizeof(mt->magnet_uri) - 1);

    mt->peers = calloc(MAX_PEERS_PER_TORRENT, sizeof(torrent_peer_t));
    if (!mt->peers) {
        num_torrents--;
        return -1;
    }
    for (int i = 0; i < MAX_PEERS_PER_TORRENT; i++) {
        mt->peers[i].sock = -1;
        peer_parser_init(&mt->peers[i].parser);
    }

    tracker_generate_peer_id(mt->peer_id);
    mt->state = TORRENT_STOPPED;
    return idx;
}

int torrent_mgr_add_raw(const unsigned char *data, size_t data_len,
                        const char *save_path)
{
    torrent_t *t = torrent_parse(data, data_len);
    if (!t) return -1;
    int idx = torrent_mgr_add(t, save_path, 0, NULL);
    if (idx < 0) {
        torrent_free(t);
        return -1;
    }
    resume_save_torrent(torrents[idx].id, data, data_len);
    return idx;
}

int torrent_mgr_add_magnet(const char *magnet_uri, const char *save_path)
{
    if (!magnet_uri || strncmp(magnet_uri, "magnet:", 7) != 0) return -1;
    const char *xt = strstr(magnet_uri, "xt=urn:btih:");
    if (!xt || strlen(xt + 12) < 40) return -1;
    xt += 12;

    unsigned char info_hash[20];
    char hash_str[41];
    memcpy(hash_str, xt, 40);
    hash_str[40] = '\0';
    for (int i = 0; i < 20; i++) {
        char byte[3] = {hash_str[i * 2], hash_str[i * 2 + 1], 0};
        info_hash[i] = (unsigned char)strtol(byte, NULL, 16);
    }

    const char *cache_dirs[] = {
        resume_dir(),
        "/data/PS5Torrent",
        "/data/PS5Torrent/torrents",
        "/data/pldmgr/payloads/local/ps5torrent"
    };
    for (size_t i = 0; i < sizeof(cache_dirs) / sizeof(cache_dirs[0]); i++) {
        if (!cache_dirs[i] || !cache_dirs[i][0]) continue;
        char cached_path[600];
        snprintf(cached_path, sizeof(cached_path), "%s/%s.torrent",
                 cache_dirs[i], hash_str);
        torrent_t *cached = torrent_parse_file(cached_path);
        if (!cached) continue;
        if (memcmp(cached->info_hash, info_hash, 20) != 0) {
            torrent_free(cached);
            continue;
        }
        add_extra_trackers(cached);
        int idx = torrent_mgr_add(cached, save_path, 1, magnet_uri);
        if (idx < 0) torrent_free(cached);
        return idx;
    }

    char display_name[256] = {0};
    const char *dn = strstr(magnet_uri, "dn=");
    if (dn) {
        dn += 3;
        size_t pos = 0;
        while (*dn && *dn != '&' && pos < sizeof(display_name) - 1)
            display_name[pos++] = *dn++;
        http_url_decode(display_name);
    }
    if (!display_name[0]) snprintf(display_name, sizeof(display_name), "%s", hash_str);

    torrent_t *t = calloc(1, sizeof(torrent_t));
    if (!t) return -1;
    memcpy(t->info_hash, info_hash, 20);
    t->name = strdup(display_name);
    t->name_len = t->name ? strlen(t->name) : 0;
    t->announce_list = calloc(64, sizeof(char *));
    if (!t->announce_list) {
        torrent_free(t);
        return -1;
    }

    const char *tr_ptr = magnet_uri;
    while ((tr_ptr = strstr(tr_ptr, "tr=")) != NULL &&
           t->announce_list_count < 64) {
        tr_ptr += 3;
        const char *end = strchr(tr_ptr, '&');
        size_t len = end ? (size_t)(end - tr_ptr) : strlen(tr_ptr);
        char *url = malloc(len + 1);
        if (url) {
            memcpy(url, tr_ptr, len);
            url[len] = '\0';
            http_url_decode(url);
            t->announce_list[t->announce_list_count++] = url;
            if (!t->announce) t->announce = strdup(url);
        }
        if (!end) break;
        tr_ptr = end;
    }

    add_extra_trackers(t);
    int idx = torrent_mgr_add(t, save_path, 1, magnet_uri);
    if (idx < 0) {
        torrent_free(t);
        return -1;
    }
    return idx;
}

int torrent_mgr_start(int index)
{
    if (index < 0 || index >= num_torrents) return -1;
    managed_torrent_t *mt = &torrents[index];
    if (mt->state != TORRENT_STOPPED && mt->state != TORRENT_ERROR)
        return -1;
    if (!mt->torrent) return -1;

    if (mt->piece_mgr.states || mt->piece_mgr.blocks_done ||
        mt->piece_mgr.bitfield || mt->piece_mgr.inflight)
        piece_mgr_destroy(&mt->piece_mgr);
    if (mt->file_writer.base_path) file_writer_destroy(&mt->file_writer);

    mt->error_type = TERR_NONE;
    mt->error_msg[0] = '\0';

    if (ensure_directory_tree(mt->save_path) < 0) {
        int saved_errno = errno;
        mt->state = TORRENT_ERROR;
        mt->error_type = TERR_WRITE_FAILED;
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Não foi possível criar %s: %s",
                 mt->save_path, strerror(saved_errno));
        return -1;
    }

    if (mt->is_magnet && !mt->torrent->num_pieces) {
        mt->state = TORRENT_ERROR;
        mt->error_type = TERR_PARSE_FAILED;
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Magnet links exigem metadados BEP-9; use um arquivo .torrent");
        return -1;
    }

    piece_mgr_init(&mt->piece_mgr, mt->torrent->num_pieces,
                   mt->torrent->piece_length, mt->torrent->total_size,
                   mt->torrent->pieces);
    if (!mt->piece_mgr.num_pieces) {
        mt->state = TORRENT_ERROR;
        mt->error_type = TERR_PARSE_FAILED;
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Metainfo inválido: nenhuma peça");
        return -1;
    }

    load_torrent_state(mt);

    if (file_writer_init(&mt->file_writer, mt->torrent, mt->save_path) < 0) {
        int saved_errno = errno;
        piece_mgr_destroy(&mt->piece_mgr);
        mt->state = TORRENT_ERROR;
        mt->error_type = TERR_WRITE_FAILED;
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Não foi possível abrir os arquivos em %s: %s",
                 mt->save_path, strerror(saved_errno));
        return -1;
    }

    mt->state = TORRENT_DOWNLOADING;
    mt->start_time = get_time_ms();
    mt->last_announce_time = 0;
    mt->last_progress_time = mt->start_time;
    mt->last_progress_downloaded = mt->downloaded;
    mt->next_tracker = 0;
    mt->pending_count = 0;
    mt->last_peer_connect = 0;
    mt->last_speed_calc = mt->start_time;
    mt->last_downloaded = mt->downloaded;
    mt->last_uploaded = mt->uploaded;
    mt->last_save = mt->start_time;
    mt->dirty = 1;
    return 0;
}

static void close_peer(managed_torrent_t *mt, int idx)
{
    torrent_peer_t *p = &mt->peers[idx];
    if (p->sock < 0) return;
    for (int i = 0; i < PEER_MAX_REQUESTS; i++) {
        if (p->requests[i].active) {
            piece_mgr_release(&mt->piece_mgr, p->requests[i].index,
                              p->requests[i].begin, p->requests[i].len);
            p->requests[i].active = 0;
        }
    }
    net_close(p->sock);
    p->sock = -1;
    mt->peer_closed++;
    free_peer(p);
    peer_parser_init(&p->parser);
    if (mt->active_peers > 0) mt->active_peers--;
}

void torrent_mgr_stop(int index)
{
    if (index < 0 || index >= num_torrents) return;
    managed_torrent_t *mt = &torrents[index];
    if (!mt->peers) return;

    for (int i = 0; i < MAX_PEERS_PER_TORRENT; i++)
        close_peer(mt, i);
    mt->num_peers = 0;
    mt->speed_down = 0;
    mt->speed_up = 0;
    file_writer_finish(&mt->file_writer);
    if (mt->state != TORRENT_DONE) mt->state = TORRENT_STOPPED;
    save_torrent_state(mt);
}

void torrent_mgr_remove(int index)
{
    if (index < 0 || index >= num_torrents) return;
    managed_torrent_t *mt = &torrents[index];
    torrent_mgr_stop(index);
    resume_remove(mt->id);
    piece_mgr_destroy(&mt->piece_mgr);
    file_writer_destroy(&mt->file_writer);
    torrent_free(mt->torrent);
    free(mt->peers);
    memset(mt, 0, sizeof(*mt));

    for (int i = index; i < num_torrents - 1; i++)
        torrents[i] = torrents[i + 1];
    num_torrents--;
    memset(&torrents[num_torrents], 0, sizeof(managed_torrent_t));
}

int torrent_mgr_recheck(int index)
{
    if (index < 0 || index >= num_torrents) return -1;
    managed_torrent_t *mt = &torrents[index];
    if (!mt->torrent || !mt->file_writer.torrent) return -1;

    torrent_state_t previous = mt->state;
    if (previous == TORRENT_DOWNLOADING) {
        for (int i = 0; i < MAX_PEERS_PER_TORRENT; i++) close_peer(mt, i);
    }
    piece_mgr_verify_all(&mt->piece_mgr, verify_piece, mt);
    mt->downloaded = downloaded_from_bitfield(mt);
    mt->progress = piece_mgr_progress(&mt->piece_mgr);
    save_torrent_state(mt);
    if (previous == TORRENT_DOWNLOADING) {
        if (piece_mgr_is_done(&mt->piece_mgr)) {
            mt->state = TORRENT_DONE;
            file_writer_finish(&mt->file_writer);
        } else {
            mt->last_announce_time = 0;
        }
    }
    return 0;
}

managed_torrent_t *torrent_mgr_get(int index)
{
    if (index < 0 || index >= num_torrents) return NULL;
    return &torrents[index];
}

int torrent_mgr_count(void) { return num_torrents; }
int torrent_mgr_capacity(void) { return MAX_TORRENTS; }

int torrent_mgr_find(const unsigned char info_hash[20])
{
    for (int i = 0; i < num_torrents; i++)
        if (memcmp(torrents[i].info_hash, info_hash, 20) == 0) return i;
    return -1;
}

const char *torrent_mgr_error_str(torrent_error_t err)
{
    switch (err) {
    case TERR_NONE: return "No error";
    case TERR_PARSE_FAILED: return "Parse failed";
    case TERR_TRACKER_FAILED: return "Tracker failed";
    case TERR_NO_PEERS: return "No peers found";
    case TERR_WRITE_FAILED: return "Write failed";
    case TERR_HASH_MISMATCH: return "Hash mismatch";
    default: return "Unknown error";
    }
}

static void queue_peer(managed_torrent_t *mt, peer_addr_t addr)
{
    for (int i = 0; i < mt->num_peers; i++) {
        torrent_peer_t *existing = &mt->peers[i];
        if (existing->sock >= 0 && existing->addr.ip == addr.ip &&
            existing->addr.port == addr.port)
            return;
    }
    for (int i = 0; i < mt->pending_count; i++) {
        if (mt->pending_peers[i].ip == addr.ip &&
            mt->pending_peers[i].port == addr.port)
            return;
    }
    if (mt->pending_count >= (int)(sizeof(mt->pending_peers) /
                                  sizeof(mt->pending_peers[0])))
        return;
    mt->pending_peers[mt->pending_count++] = addr;
}

static void process_one_pending_peer(managed_torrent_t *mt)
{
    if (mt->pending_count <= 0) return;
    peer_addr_t addr = mt->pending_peers[0];
    memmove(mt->pending_peers, mt->pending_peers + 1,
            (size_t)(mt->pending_count - 1) * sizeof(peer_addr_t));
    mt->pending_count--;

    int slot = -1;
    for (int j = 0; j < MAX_PEERS_PER_TORRENT; j++) {
        torrent_peer_t *existing = &mt->peers[j];
        if (existing->sock >= 0 && existing->addr.ip == addr.ip &&
            existing->addr.port == addr.port)
            return;
        if (slot < 0 && existing->sock < 0) slot = j;
    }
    if (slot < 0) return;

    int sock = net_tcp_connect(addr.ip, ntohs(addr.port));
    if (sock < 0) {
        mt->connect_fail++;
        return;
    }
    net_set_timeout(sock, 5);

    uint8_t remote_id[20];
    if (peer_handshake(sock, mt->torrent->info_hash,
                       mt->peer_id, remote_id) < 0) {
        net_close(sock);
        mt->handshake_fail++;
        return;
    }
    net_tune_socket(sock);
    net_set_nonblocking(sock);

    torrent_peer_t *p = &mt->peers[slot];
    free_peer(p);
    memset(p, 0, sizeof(*p));
    p->sock = sock;
    p->addr = addr;
    memcpy(p->peer_id, remote_id, 20);
    p->choked = 1;
    p->choked_since = get_time_ms();
    size_t bf_len = piece_mgr_bitfield_len(&mt->piece_mgr);
    p->bitfield = malloc(bf_len ? bf_len : 1);
    peer_parser_init(&p->parser);
    if (p->bitfield) {
        memset(p->bitfield, 0, bf_len);
        p->bitfield_len = 0;
    }
    peer_send_interested(sock);
    p->am_interested = 1;
    mt->active_peers++;
    mt->error_type = TERR_NONE;
    mt->error_msg[0] = '\0';
    if (slot >= mt->num_peers) mt->num_peers = slot + 1;
}

static int announce_to_tracker(managed_torrent_t *mt)
{
    if (!mt->torrent) return -1;
    if (!mt->torrent->announce && !mt->torrent->announce_list_count) return -1;

    tracker_params_t params;
    params.info_hash = mt->torrent->info_hash;
    params.peer_id = mt->peer_id;
    params.port = 6881;
    params.uploaded = (int64_t)mt->uploaded;
    params.downloaded = (int64_t)mt->downloaded;
    params.left = (int64_t)(mt->total_size > mt->downloaded
                            ? mt->total_size - mt->downloaded : 0);
    params.compact = 1;

    int contacted = 0;
    int peers_reported = 0;
    mt->tracker_announces++;

    size_t url_count = mt->torrent->announce_list_count +
                       (mt->torrent->announce ? 1u : 0u);
    size_t start = (size_t)(mt->next_tracker % (int)url_count);
    for (size_t k = 0; k < url_count; k++) {
        size_t url_index = (start + k) % url_count;
        const char *url = url_index == 0 && mt->torrent->announce
                        ? mt->torrent->announce
                        : mt->torrent->announce_list[
                            url_index - (mt->torrent->announce ? 1u : 0u)];
        if (!url || (strncmp(url, "http://", 7) != 0 &&
                     strncmp(url, "udp://", 6) != 0)) continue;

        tracker_response_t *tr = tracker_announce(url, &params);
        if (!tr) continue;
        contacted++;
        if (tr->failure_reason) {
            tracker_response_free(tr);
            continue;
        }
        if (tr->interval > 60) mt->tracker_interval = tr->interval;
        peers_reported += tr->num_peers;

        for (int i = 0; i < tr->num_peers && tr->peers; i++)
            queue_peer(mt, tr->peers[i]);
        tracker_response_free(tr);
        mt->next_tracker = (int)((url_index + 1) % url_count);
        break;
    }

    if (mt->active_peers > 0) {
        mt->error_type = TERR_NONE;
        mt->error_msg[0] = '\0';
        return 0;
    }
    if (contacted == 0)
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Nenhum tracker respondeu; tentando novamente");
    else if (peers_reported == 0)
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Trackers responderam sem peers; tentando novamente");
    else
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Peers encontrados, mas as conexões falharam");
    mt->error_type = TERR_NO_PEERS;
    return -1;
}

static void fill_pipeline(managed_torrent_t *mt, torrent_peer_t *p)
{
    if (p->choked || mt->state != TORRENT_DOWNLOADING) return;

    uint64_t now = get_time_ms();
    for (int i = 0; i < PEER_MAX_REQUESTS; i++) {
        if (!p->requests[i].active) continue;
        if (now - p->requests[i].time_ms < REQUEST_TIMEOUT_MS) continue;
        peer_send_cancel(p->sock, p->requests[i].index,
                         p->requests[i].begin, p->requests[i].len);
        piece_mgr_release(&mt->piece_mgr, p->requests[i].index,
                          p->requests[i].begin, p->requests[i].len);
        p->requests[i].active = 0;
    }

    for (int i = 0; i < PEER_MAX_REQUESTS; i++) {
        if (p->requests[i].active) continue;
        uint32_t index, begin, len;
        if (piece_mgr_find_block(&mt->piece_mgr,
                                 p->bitfield_len ? p->bitfield : NULL,
                                 p->bitfield_len, &index, &begin, &len) < 0)
            return;
        if (piece_mgr_reserve(&mt->piece_mgr, index, begin, len) < 0)
            continue;
        if (peer_send_request(p->sock, index, begin, len) < 0) {
            piece_mgr_release(&mt->piece_mgr, index, begin, len);
            return;
        }
        p->requests[i].index = index;
        p->requests[i].begin = begin;
        p->requests[i].len = len;
        p->requests[i].time_ms = now;
        p->requests[i].active = 1;
    }
}

static void handle_piece(managed_torrent_t *mt, torrent_peer_t *p,
                         const peer_event_t *ev)
{
    uint32_t index = ev->index;
    uint32_t begin = ev->begin;
    uint32_t len = ev->len;
    if (!len || !ev->data || index >= mt->piece_mgr.num_pieces) return;

    int slot = -1;
    for (int i = 0; i < PEER_MAX_REQUESTS; i++) {
        if (!p->requests[i].active) continue;
        if (p->requests[i].index == index &&
            p->requests[i].begin == begin) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return;
    p->requests[slot].active = 0;
    piece_mgr_release(&mt->piece_mgr, index, begin, len);

    int64_t offset = (int64_t)index * mt->torrent->piece_length + begin;
    if (file_writer_write_block(&mt->file_writer, offset,
                                ev->data, len) < 0) {
        mt->error_type = TERR_WRITE_FAILED;
        snprintf(mt->error_msg, sizeof(mt->error_msg),
                 "Falha ao gravar dados: %s", strerror(errno));
        return;
    }
    if (piece_mgr_block(&mt->piece_mgr, index, begin, len,
                        verify_piece, mt) == 0) {
        mt->downloaded += len;
        p->downloaded += len;
        mt->blocks_ok++;
    } else {
        mt->blocks_bad++;
    }
    mt->dirty = 1;
}

static void process_peer(managed_torrent_t *mt, int peer_index)
{
    torrent_peer_t *p = &mt->peers[peer_index];
    if (p->sock < 0) return;

    peer_event_t ev;
    int result = peer_recv_event(&p->parser, p->sock, &ev,
                                 p->bitfield,
                                 piece_mgr_bitfield_len(&mt->piece_mgr),
                                 &p->bitfield_len);
    if (result == PEER_EV_ERROR) {
        close_peer(mt, peer_index);
        return;
    }

    switch (ev.type) {
    case PEER_EV_UNCHOKE:
        p->choked = 0;
        p->choked_since = 0;
        mt->error_type = TERR_NONE;
        mt->error_msg[0] = '\0';
        if (!p->am_interested && peer_send_interested(p->sock) == 0)
            p->am_interested = 1;
        break;
    case PEER_EV_CHOKE:
        p->choked = 1;
        p->choked_since = get_time_ms();
        for (int i = 0; i < PEER_MAX_REQUESTS; i++) {
            if (!p->requests[i].active) continue;
            piece_mgr_release(&mt->piece_mgr, p->requests[i].index,
                              p->requests[i].begin, p->requests[i].len);
            p->requests[i].active = 0;
        }
        break;
    case PEER_EV_BITFIELD:
        break;
    case PEER_EV_HAVE:
        if (p->bitfield && ev.index / 8 < p->bitfield_len)
            p->bitfield[ev.index / 8] |= (uint8_t)(1 << (7 - (ev.index % 8)));
        break;
    case PEER_EV_PIECE:
        handle_piece(mt, p, &ev);
        break;
    default:
        break;
    }

    fill_pipeline(mt, p);
}

int torrent_mgr_tick(void)
{
    int active = 0;
    uint64_t now = get_time_ms();

    for (int i = 0; i < num_torrents; i++) {
        managed_torrent_t *mt = &torrents[i];
        if (mt->state != TORRENT_DOWNLOADING) continue;
        active++;

        if (piece_mgr_is_done(&mt->piece_mgr)) {
            file_writer_finish(&mt->file_writer);
            mt->state = TORRENT_DONE;
            mt->progress = 1.0f;
            mt->speed_down = 0;
            mt->speed_up = 0;
            save_torrent_state(mt);
            continue;
        }

        mt->progress = piece_mgr_progress(&mt->piece_mgr);
        if (mt->total_size > 0) {
            float byte_progress = (float)((double)mt->downloaded /
                                          (double)mt->total_size);
            if (byte_progress > mt->progress) mt->progress = byte_progress;
        }

        uint64_t elapsed = now > mt->last_speed_calc
                         ? now - mt->last_speed_calc : 0;
        if (mt->downloaded != mt->last_progress_downloaded) {
            mt->last_progress_downloaded = mt->downloaded;
            mt->last_progress_time = now;
        }

        for (int j = 0; j < mt->num_peers; j++) {
            torrent_peer_t *p = &mt->peers[j];
            if (p->sock >= 0 && p->choked && p->choked_since &&
                now - p->choked_since >= 30000) {
                mt->choke_timeouts++;
                close_peer(mt, j);
            }
        }

        if (elapsed >= 1000) {
            mt->speed_down = (mt->downloaded - mt->last_downloaded) * 1000 / elapsed;
            mt->speed_up = (mt->uploaded - mt->last_uploaded) * 1000 / elapsed;
            mt->last_speed_calc = now;
            mt->last_downloaded = mt->downloaded;
            mt->last_uploaded = mt->uploaded;
        }

        if (mt->last_announce_time == 0 ||
            (now - mt->last_announce_time >= 30000 &&
             ((mt->tracker_interval > 0 &&
               (now - mt->last_announce_time) / 1000 >=
                   (uint64_t)mt->tracker_interval) ||
              (mt->active_peers == 0 &&
               now - mt->last_announce_time >= 10000) ||
              now - mt->last_progress_time >= 30000 ||
              now - mt->last_announce_time >= 60000))) {
            announce_to_tracker(mt);
            mt->last_announce_time = now;
        }

        if (mt->pending_count > 0 &&
            now - mt->last_peer_connect >= 250) {
            process_one_pending_peer(mt);
            mt->last_peer_connect = now;
        }

        if (mt->peers && mt->num_peers > 0) {
            fd_set readfds;
            FD_ZERO(&readfds);
            int max_fd = -1;
            for (int p = 0; p < mt->num_peers; p++) {
                int sock = mt->peers[p].sock;
                if (sock < 0) continue;
                if (sock >= FD_SETSIZE) {
                    close_peer(mt, p);
                    continue;
                }
                FD_SET(sock, &readfds);
                if (sock > max_fd) max_fd = sock;
            }
            if (max_fd >= 0) {
                struct timeval tv = {0, 0};
                if (select(max_fd + 1, &readfds, NULL, NULL, &tv) > 0) {
                    for (int p = 0; p < mt->num_peers; p++) {
                        if (mt->peers[p].sock >= 0 &&
                            FD_ISSET(mt->peers[p].sock, &readfds))
                            process_peer(mt, p);
                    }
                }
            }
        }

        if (elapsed >= 1000) {
            for (int p = 0; p < mt->num_peers; p++) {
                if (mt->peers[p].sock >= 0)
                    fill_pipeline(mt, &mt->peers[p]);
            }
        }

        if (mt->dirty && now - mt->last_save >= SAVE_INTERVAL_MS)
            save_torrent_state(mt);
    }
    return active;
}

typedef struct {
    char *buf;
    size_t size;
    size_t pos;
} json_writer_t;

static void json_writef(json_writer_t *writer, const char *fmt, ...)
{
    if (!writer || !writer->buf || writer->pos >= writer->size) return;
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(writer->buf + writer->pos,
                            writer->size - writer->pos, fmt, args);
    va_end(args);
    if (written < 0) return;
    if ((size_t)written >= writer->size - writer->pos) {
        writer->pos = writer->size - 1;
        writer->buf[writer->pos] = '\0';
        return;
    }
    writer->pos += (size_t)written;
}

static void json_write_string(json_writer_t *writer, const char *value)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)(value ? value : "");
    json_writef(writer, "\"");
    while (*p && writer->pos + 7 < writer->size) {
        unsigned char c = *p++;
        if (c == '\"' || c == '\\') json_writef(writer, "\\%c", c);
        else if (c == '\n') json_writef(writer, "\\n");
        else if (c == '\r') json_writef(writer, "\\r");
        else if (c == '\t') json_writef(writer, "\\t");
        else if (c < 0x20) {
            char escaped[7] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15], 0};
            json_writef(writer, "%s", escaped);
        } else json_writef(writer, "%c", c);
    }
    json_writef(writer, "\"");
}

void torrent_mgr_status_json(char *buf, size_t bufsz)
{
    if (!buf || bufsz < 128) return;
    json_writer_t writer = {buf, bufsz, 0};
    uint64_t now = get_time_ms();
    json_writef(&writer, "{\"torrents\":[");

    for (int i = 0; i < num_torrents; i++) {
        managed_torrent_t *mt = &torrents[i];
        if (i) json_writef(&writer, ",");
        const char *state_str = "stopped";
        switch (mt->state) {
        case TORRENT_DOWNLOADING: state_str = "downloading"; break;
        case TORRENT_SEEDING: state_str = "seeding"; break;
        case TORRENT_ERROR: state_str = "error"; break;
        case TORRENT_DONE: state_str = "done"; break;
        default: break;
        }
        uint64_t remaining = mt->total_size > mt->downloaded
                           ? mt->total_size - mt->downloaded : 0;
        uint64_t elapsed = mt->start_time && now >= mt->start_time
                          ? (now - mt->start_time) / 1000 : 0;
        int peer_choked = -1;
        int peer_interested = 0;
        int active_requests = 0;
        for (int p = 0; p < mt->num_peers; p++) {
            torrent_peer_t *peer = &mt->peers[p];
            if (peer->sock < 0) continue;
            peer_choked = peer->choked;
            peer_interested = peer->am_interested;
            for (int r = 0; r < PEER_MAX_REQUESTS; r++)
                active_requests += peer->requests[r].active ? 1 : 0;
        }

        json_writef(&writer,
            "{\"id\":%d,\"name\":", i);
        json_write_string(&writer, mt->name);
        json_writef(&writer, ",\"hash\":");
        json_write_string(&writer, mt->id);
        json_writef(&writer,
            ",\"state\":\"%s\",\"progress\":%.4f,"
            "\"size\":%llu,\"downloaded\":%llu,\"uploaded\":%llu,"
            "\"remaining\":%llu,\"speed_down\":%llu,\"speed_up\":%llu,"
            "\"peers\":%d,\"active_peers\":%d,\"pending_peers\":%d,"
            "\"pieces_done\":%zu,\"pieces_total\":%zu,"
            "\"peer_choked\":%d,\"peer_interested\":%d,"
            "\"active_requests\":%d,"
            "\"connect_fail\":%d,\"handshake_fail\":%d,"
            "\"peer_closed\":%d,\"choke_timeouts\":%d,"
            "\"blocks_ok\":%d,\"blocks_bad\":%d,"
            "\"elapsed\":%llu,\"tracker_announces\":%d,"
            "\"is_magnet\":%s,\"resumed\":%s,\"save_path\":",
            state_str, (double)mt->progress,
            (unsigned long long)mt->total_size,
            (unsigned long long)mt->downloaded,
            (unsigned long long)mt->uploaded,
            (unsigned long long)remaining,
            (unsigned long long)mt->speed_down,
            (unsigned long long)mt->speed_up,
            mt->num_peers, mt->active_peers, mt->pending_count,
            mt->piece_mgr.num_complete, mt->piece_mgr.num_pieces,
            peer_choked, peer_interested, active_requests,
            mt->connect_fail, mt->handshake_fail,
            mt->peer_closed, mt->choke_timeouts,
            mt->blocks_ok, mt->blocks_bad,
            (unsigned long long)elapsed, mt->tracker_announces,
            mt->is_magnet ? "true" : "false",
            mt->resumed ? "true" : "false");
        json_write_string(&writer, mt->save_path);
        json_writef(&writer, ",\"error\":");
        json_write_string(&writer, mt->error_msg[0] ? mt->error_msg : "");
        json_writef(&writer, "}");
    }
    json_writef(&writer, "]}");
}

void torrent_mgr_save_all(void)
{
    for (int i = 0; i < num_torrents; i++)
        if (torrents[i].torrent && torrents[i].dirty)
            save_torrent_state(&torrents[i]);
}

void torrent_mgr_shutdown(void)
{
    torrent_mgr_save_all();
    for (int i = num_torrents - 1; i >= 0; i--) torrent_mgr_remove(i);
    num_torrents = 0;
}
