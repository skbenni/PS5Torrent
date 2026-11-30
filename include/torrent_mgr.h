#ifndef PS5TORRENT_TORRENT_MGR_H
#define PS5TORRENT_TORRENT_MGR_H

#include <stdint.h>
#include <stddef.h>
#include "torrent.h"
#include "piece_mgr.h"
#include "file_io.h"
#include "tracker.h"
#include "peer_wire.h"

#define MAX_TORRENTS 8
#define MAX_PEERS_PER_TORRENT 60
#define PEER_MAX_REQUESTS 16

typedef enum {
    TORRENT_STOPPED,
    TORRENT_DOWNLOADING,
    TORRENT_SEEDING,
    TORRENT_ERROR,
    TORRENT_DONE
} torrent_state_t;

typedef enum {
    TERR_NONE,
    TERR_PARSE_FAILED,
    TERR_TRACKER_FAILED,
    TERR_NO_PEERS,
    TERR_WRITE_FAILED,
    TERR_HASH_MISMATCH
} torrent_error_t;

typedef struct {
    int       sock;
    peer_addr_t addr;
    uint8_t   peer_id[20];
    int       choked;
    uint64_t  choked_since;
    int       am_interested;
    unsigned char *bitfield;
    size_t    bitfield_len;
    peer_parser_t parser;
    struct {
        uint32_t index;
        uint32_t begin;
        uint32_t len;
        uint64_t time_ms;
        int      active;
    } requests[PEER_MAX_REQUESTS];
    uint64_t  downloaded;
    uint64_t  uploaded;
} torrent_peer_t;

typedef struct {
    char            id[64];
    char            name[256];
    char            save_path[512];
    unsigned char   info_hash[20];

    torrent_state_t  state;
    torrent_error_t  error_type;
    char             error_msg[256];

    torrent_t       *torrent;
    piece_mgr_t      piece_mgr;
    file_writer_t    file_writer;

    unsigned char    peer_id[20];
    torrent_peer_t  *peers;
    int              num_peers;
    int              active_peers;
    peer_addr_t      pending_peers[128];
    int              pending_count;
    uint64_t         last_peer_connect;
    int              connect_fail;
    int              handshake_fail;
    int              peer_closed;
    int              choke_timeouts;
    int              blocks_ok;
    int              blocks_bad;

    uint64_t  downloaded;
    uint64_t  uploaded;
    uint64_t  total_size;
    int       tracker_announces;
    int       tracker_interval;
    int       next_tracker;
    float     progress;
    uint64_t  speed_down;
    uint64_t  speed_up;

    uint64_t  last_announce_time;
    uint64_t  last_progress_time;
    uint64_t  last_progress_downloaded;
    uint64_t  last_speed_calc;
    uint64_t  last_downloaded;
    uint64_t  last_uploaded;
    uint64_t  start_time;
    uint64_t  last_save;
    uint64_t  last_verify;
    int       dirty;
    int       resumed;

    int       is_magnet;
    char      magnet_uri[1024];
} managed_torrent_t;

void torrent_mgr_init(void);
int torrent_mgr_add(torrent_t *torrent, const char *save_path,
                    int is_magnet, const char *magnet_uri);
int torrent_mgr_add_raw(const unsigned char *data, size_t data_len,
                        const char *save_path);
int torrent_mgr_add_magnet(const char *magnet_uri, const char *save_path);
int torrent_mgr_start(int index);
void torrent_mgr_stop(int index);
void torrent_mgr_remove(int index);
int torrent_mgr_recheck(int index);
void torrent_mgr_save_all(void);
managed_torrent_t *torrent_mgr_get(int index);
int torrent_mgr_count(void);
int torrent_mgr_capacity(void);
int torrent_mgr_find(const unsigned char info_hash[20]);
int torrent_mgr_tick(void);
void torrent_mgr_status_json(char *buf, size_t bufsz);
const char *torrent_mgr_error_str(torrent_error_t err);
void torrent_mgr_shutdown(void);

#endif
