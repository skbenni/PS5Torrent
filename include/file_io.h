#ifndef PS5TORRENT_FILE_IO_H
#define PS5TORRENT_FILE_IO_H

#include <stdint.h>
#include <stddef.h>
#include "torrent.h"

#define FW_FILE_CACHE 8

typedef struct {
    char     *base_path;
    torrent_t *torrent;
    int       multi_file;
    int       single_fd;
    int64_t   written;
    int64_t  *file_offsets;
    int       cache_fd[FW_FILE_CACHE];
    size_t    cache_file[FW_FILE_CACHE];
    uint64_t  cache_clock;
    uint64_t *cache_used;
} file_writer_t;

int file_writer_init(file_writer_t *fw, torrent_t *torrent,
                     const char *base_path);
int file_writer_write_block(file_writer_t *fw, int64_t offset,
                            const unsigned char *data, size_t len);
int file_writer_read_block(file_writer_t *fw, int64_t offset,
                           unsigned char *data, size_t len);
void file_writer_finish(file_writer_t *fw);
void file_writer_destroy(file_writer_t *fw);

#endif
