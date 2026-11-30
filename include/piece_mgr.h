#ifndef PS5TORRENT_PIECE_MGR_H
#define PS5TORRENT_PIECE_MGR_H

#include <stdint.h>
#include <stddef.h>
#include "sha1.h"

#define PM_BLOCK_SIZE 16384

#define PM_PIECE_FREE     0
#define PM_PIECE_REQUESTED 1
#define PM_PIECE_COMPLETE 2

typedef int (*piece_verify_cb)(size_t index, void *ctx);

typedef struct {
    unsigned char       *states;
    uint32_t            *blocks_done;
    uint32_t            *block_cursor;
    size_t               num_pieces;
    int64_t              piece_length;
    int64_t              total_size;
    size_t               num_complete;
    size_t               blocks_per_piece;
    unsigned char       *bitfield;
    size_t               bitfield_len;
    unsigned char       *inflight;
    unsigned char       *received;
    size_t               inflight_len;
    uint32_t             cursor;
    const unsigned char *expected_hashes;
} piece_mgr_t;

void piece_mgr_init(piece_mgr_t *pm, size_t num_pieces,
                    int64_t piece_length, int64_t total_size,
                    const unsigned char *expected_hashes);
int piece_mgr_restore(piece_mgr_t *pm, const unsigned char *bitfield,
                      size_t bitfield_len);
int piece_mgr_verify_all(piece_mgr_t *pm, piece_verify_cb cb, void *ctx);
int piece_mgr_find_block(piece_mgr_t *pm, const unsigned char *peer_bf,
                         size_t peer_bf_len, uint32_t *index,
                         uint32_t *begin, uint32_t *len);
int piece_mgr_reserve(piece_mgr_t *pm, uint32_t index,
                      uint32_t begin, uint32_t len);
void piece_mgr_release(piece_mgr_t *pm, uint32_t index,
                       uint32_t begin, uint32_t len);
int piece_mgr_block(piece_mgr_t *pm, uint32_t index,
                    uint32_t begin, uint32_t len,
                    piece_verify_cb cb, void *ctx);
void piece_mgr_clear_piece(piece_mgr_t *pm, uint32_t index);
size_t piece_mgr_piece_size(const piece_mgr_t *pm, size_t index);
const unsigned char *piece_mgr_bitfield(const piece_mgr_t *pm);
size_t piece_mgr_bitfield_len(const piece_mgr_t *pm);
int piece_mgr_is_done(const piece_mgr_t *pm);
float piece_mgr_progress(const piece_mgr_t *pm);
void piece_mgr_destroy(piece_mgr_t *pm);

#endif
