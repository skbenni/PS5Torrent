#ifndef PS5TORRENT_RESUME_H
#define PS5TORRENT_RESUME_H

#include <stdint.h>
#include <stddef.h>

#define RESUME_STOPPED     0
#define RESUME_DOWNLOADING 1
#define RESUME_DONE        2

void resume_init(void);
const char *resume_dir(void);
int resume_save_torrent(const char *hash, const unsigned char *data,
                        size_t len);
int resume_save(const char *hash, const char *path, int state,
                const unsigned char *bitfield, size_t bitfield_len,
                uint64_t downloaded);
int resume_load(const char *hash, char *path, size_t path_len, int *state,
                unsigned char *bitfield, size_t bitfield_cap,
                size_t *bitfield_len, uint64_t *downloaded);
int resume_list(char hashes[][41], int capacity);
int resume_remove(const char *hash);

#endif
