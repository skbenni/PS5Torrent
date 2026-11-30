#ifndef PS5TORRENT_TORRENT_H
#define PS5TORRENT_TORRENT_H

#include <stdint.h>
#include <stddef.h>
#include "sha1.h"

typedef struct {
    char    *path;
    size_t   path_len;
    int64_t  length;
} torrent_file_t;

typedef struct {
    char    *announce;
    size_t   announce_len;
    char   **announce_list;
    size_t   announce_list_count;
    unsigned char *info_dict_raw;
    size_t         info_dict_len;
    unsigned char  info_hash[SHA1_DIGEST_SIZE];
    char    *name;
    size_t   name_len;
    int64_t  piece_length;
    unsigned char *pieces;
    size_t   pieces_len;
    size_t   num_pieces;
    int      is_multi_file;
    int64_t  total_size;
    int64_t  length;
    char    *file_name;
    torrent_file_t *files;
    size_t   num_files;
} torrent_t;

torrent_t *torrent_parse(const unsigned char *data, size_t data_len);
torrent_t *torrent_parse_file(const char *path);
int torrent_read_file(const char *path, unsigned char **data, size_t *len);
int torrent_add_tracker_url(torrent_t *torrent, const char *url);
void torrent_info_hash_str(const torrent_t *torrent, char *buf);
void torrent_free(torrent_t *torrent);

#endif
