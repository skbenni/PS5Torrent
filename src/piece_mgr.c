#include "piece_mgr.h"
#include <stdlib.h>
#include <string.h>

static int bit_get(const unsigned char *bits, size_t index)
{
    return (bits[index >> 3] >> (7 - (index & 7))) & 1;
}

static void bit_set(unsigned char *bits, size_t index)
{
    bits[index >> 3] |= (unsigned char)(1 << (7 - (index & 7)));
}

static void bit_clear(unsigned char *bits, size_t index)
{
    bits[index >> 3] &= (unsigned char)~(1 << (7 - (index & 7)));
}

void piece_mgr_init(piece_mgr_t *pm, size_t num_pieces,
                    int64_t piece_length, int64_t total_size,
                    const unsigned char *expected_hashes)
{
    memset(pm, 0, sizeof(*pm));
    if (!num_pieces || piece_length <= 0 || total_size < 0) return;

    size_t per_piece = (size_t)((piece_length + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE);
    if (!per_piece) return;

    if (num_pieces > SIZE_MAX / sizeof(uint32_t)) return;
    size_t total_blocks = num_pieces * per_piece;
    if (total_blocks > SIZE_MAX / 8) return;

    pm->num_pieces = num_pieces;
    pm->piece_length = piece_length;
    pm->total_size = total_size;
    pm->blocks_per_piece = per_piece;
    pm->expected_hashes = expected_hashes;
    pm->bitfield_len = (num_pieces + 7) / 8;
    pm->inflight_len = (total_blocks + 7) / 8;

    pm->states = calloc(num_pieces, 1);
    pm->blocks_done = calloc(num_pieces, sizeof(uint32_t));
    pm->block_cursor = calloc(num_pieces, sizeof(uint32_t));
    pm->bitfield = calloc(pm->bitfield_len, 1);
    pm->inflight = calloc(pm->inflight_len, 1);
    pm->received = calloc(pm->inflight_len, 1);

    if (!pm->states || !pm->blocks_done || !pm->block_cursor ||
        !pm->bitfield || !pm->inflight || !pm->received) {
        piece_mgr_destroy(pm);
    }
}

static void mark_complete(piece_mgr_t *pm, size_t index)
{
    if (pm->states[index] == PM_PIECE_COMPLETE) return;
    pm->states[index] = PM_PIECE_COMPLETE;
    pm->num_complete++;
    bit_set(pm->bitfield, index);
}

static void mark_received(piece_mgr_t *pm, size_t index,
                          uint32_t begin, uint32_t len)
{
    if (!pm || !pm->received || !len) return;
    size_t first = begin / PM_BLOCK_SIZE;
    size_t last = ((size_t)begin + len - 1) / PM_BLOCK_SIZE;
    for (size_t b = first; b <= last; b++)
        bit_set(pm->received, index * pm->blocks_per_piece + b);
}

int piece_mgr_restore(piece_mgr_t *pm, const unsigned char *bitfield,
                      size_t bitfield_len)
{
    if (!pm || !pm->num_pieces || !bitfield) return -1;

    size_t len = bitfield_len < pm->bitfield_len ? bitfield_len : pm->bitfield_len;
    memcpy(pm->bitfield, bitfield, len);

    pm->num_complete = 0;
    for (size_t i = 0; i < pm->num_pieces; i++) {
        if (!bit_get(pm->bitfield, i)) {
            pm->states[i] = PM_PIECE_FREE;
            pm->blocks_done[i] = 0;
            continue;
        }
        pm->states[i] = PM_PIECE_COMPLETE;
        pm->blocks_done[i] = (uint32_t)(
            (piece_mgr_piece_size(pm, i) + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE);
        for (uint32_t b = 0; b < pm->blocks_done[i]; b++)
            bit_set(pm->received, i * pm->blocks_per_piece + b);
        pm->num_complete++;
    }
    return 0;
}

size_t piece_mgr_piece_size(const piece_mgr_t *pm, size_t index)
{
    if (!pm || index >= pm->num_pieces || pm->piece_length <= 0) return 0;
    int64_t start = (int64_t)index * pm->piece_length;
    if (start >= pm->total_size) return 0;
    int64_t remaining = pm->total_size - start;
    return (size_t)(remaining < pm->piece_length ? remaining : pm->piece_length);
}

int piece_mgr_is_done(const piece_mgr_t *pm)
{
    return pm && pm->num_pieces > 0 && pm->num_complete >= pm->num_pieces;
}

float piece_mgr_progress(const piece_mgr_t *pm)
{
    if (!pm || !pm->num_pieces) return 0.0f;
    return (float)pm->num_complete / (float)pm->num_pieces;
}

const unsigned char *piece_mgr_bitfield(const piece_mgr_t *pm)
{
    return pm ? pm->bitfield : NULL;
}

size_t piece_mgr_bitfield_len(const piece_mgr_t *pm)
{
    return pm ? pm->bitfield_len : 0;
}

int piece_mgr_find_block(piece_mgr_t *pm, const unsigned char *peer_bf,
                         size_t peer_bf_len, uint32_t *index,
                         uint32_t *begin, uint32_t *len)
{
    if (!pm || !pm->num_pieces || !pm->inflight || !index || !begin || !len)
        return -1;

    for (size_t n = 0; n < pm->num_pieces; n++) {
        size_t i = (pm->cursor + n) % pm->num_pieces;
        if (pm->states[i] == PM_PIECE_COMPLETE) continue;
        if (peer_bf) {
            if (i >= peer_bf_len * 8 || !bit_get(peer_bf, i)) continue;
        }

        size_t size = piece_mgr_piece_size(pm, i);
        size_t blocks = (size + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE;
        size_t start = pm->block_cursor[i] < blocks ? pm->block_cursor[i] : 0;
        int found = 0;

        for (size_t b = 0; b < blocks; b++) {
            size_t block = (start + b) % blocks;
            size_t bit = i * pm->blocks_per_piece + block;
            if (bit_get(pm->inflight, bit) || bit_get(pm->received, bit))
                continue;
            size_t offset = block * PM_BLOCK_SIZE;
            size_t remaining = size - offset;
            *index = (uint32_t)i;
            *begin = (uint32_t)offset;
            *len = (uint32_t)(remaining < PM_BLOCK_SIZE
                              ? remaining : PM_BLOCK_SIZE);
            pm->block_cursor[i] = block + 1;
            found = 1;
            break;
        }
        if (found) return 0;
        pm->block_cursor[i] = 0;
        pm->cursor = (uint32_t)((i + 1) % pm->num_pieces);
    }
    return -1;
}

int piece_mgr_reserve(piece_mgr_t *pm, uint32_t index,
                      uint32_t begin, uint32_t len)
{
    if (!pm || index >= pm->num_pieces || !len || !pm->inflight) return -1;
    size_t size = piece_mgr_piece_size(pm, index);
    if (begin % PM_BLOCK_SIZE || (size_t)begin + len > size) return -1;
    if (len > PM_BLOCK_SIZE) return -1;

    size_t first = begin / PM_BLOCK_SIZE;
    size_t last = ((size_t)begin + len - 1) / PM_BLOCK_SIZE;
    for (size_t b = first; b <= last; b++) {
        size_t bit = (size_t)index * pm->blocks_per_piece + b;
        if (bit >= pm->inflight_len * 8 || bit_get(pm->inflight, bit))
            return -1;
    }
    for (size_t b = first; b <= last; b++)
        bit_set(pm->inflight, (size_t)index * pm->blocks_per_piece + b);
    if (pm->states[index] == PM_PIECE_FREE)
        pm->states[index] = PM_PIECE_REQUESTED;
    return 0;
}

void piece_mgr_release(piece_mgr_t *pm, uint32_t index,
                       uint32_t begin, uint32_t len)
{
    if (!pm || index >= pm->num_pieces || !len || !pm->inflight) return;
    size_t size = piece_mgr_piece_size(pm, index);
    if ((size_t)begin + len > size) return;

    size_t first = begin / PM_BLOCK_SIZE;
    size_t last = ((size_t)begin + len - 1) / PM_BLOCK_SIZE;
    for (size_t b = first; b <= last; b++) {
        size_t bit = (size_t)index * pm->blocks_per_piece + b;
        if (bit < pm->inflight_len * 8) bit_clear(pm->inflight, bit);
    }
}

int piece_mgr_block(piece_mgr_t *pm, uint32_t index,
                    uint32_t begin, uint32_t len,
                    piece_verify_cb cb, void *ctx)
{
    if (!pm || index >= pm->num_pieces || !len) return -1;
    size_t size = piece_mgr_piece_size(pm, index);
    if ((size_t)begin + len > size) return -1;

    piece_mgr_release(pm, index, begin, len);
    mark_received(pm, index, begin, len);
    if (pm->states[index] == PM_PIECE_COMPLETE) return 0;

    size_t expected = (size_t)((size + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE);
    if (pm->blocks_done[index] >= expected) return 0;
    pm->blocks_done[index]++;

    if (pm->blocks_done[index] < expected) return 0;
    if (cb && cb(index, ctx) != 0) {
        piece_mgr_clear_piece(pm, index);
        return -1;
    }
    mark_complete(pm, index);
    return 0;
}

void piece_mgr_clear_piece(piece_mgr_t *pm, uint32_t index)
{
    if (!pm || index >= pm->num_pieces) return;
    pm->states[index] = PM_PIECE_FREE;
    pm->blocks_done[index] = 0;
    pm->block_cursor[index] = 0;
    if (pm->bitfield) bit_clear(pm->bitfield, index);
    if (pm->num_complete) pm->num_complete--;
    if (!pm->inflight) return;
    size_t size = piece_mgr_piece_size(pm, index);
    size_t blocks = (size + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE;
    for (size_t b = 0; b < blocks; b++) {
        bit_clear(pm->inflight, (size_t)index * pm->blocks_per_piece + b);
        if (pm->received)
            bit_clear(pm->received, (size_t)index * pm->blocks_per_piece + b);
    }
}

int piece_mgr_verify_all(piece_mgr_t *pm, piece_verify_cb cb, void *ctx)
{
    if (!pm || !pm->num_pieces || !cb) return -1;
    pm->num_complete = 0;
    memset(pm->bitfield, 0, pm->bitfield_len);
    for (size_t i = 0; i < pm->num_pieces; i++) {
        pm->states[i] = PM_PIECE_FREE;
        pm->blocks_done[i] = 0;
        pm->block_cursor[i] = 0;
        if (cb(i, ctx) == 0) {
            mark_complete(pm, i);
            pm->blocks_done[i] = (uint32_t)(
                (piece_mgr_piece_size(pm, i) + PM_BLOCK_SIZE - 1) / PM_BLOCK_SIZE);
            for (uint32_t b = 0; b < pm->blocks_done[i]; b++)
                bit_set(pm->received, i * pm->blocks_per_piece + b);
        }
    }
    return 0;
}

void piece_mgr_destroy(piece_mgr_t *pm)
{
    if (!pm) return;
    free(pm->states);
    free(pm->blocks_done);
    free(pm->block_cursor);
    free(pm->bitfield);
    free(pm->inflight);
    free(pm->received);
    memset(pm, 0, sizeof(*pm));
}
