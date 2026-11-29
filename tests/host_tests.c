#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha1.h"
#include "torrent.h"
#include "piece_mgr.h"
#include "file_io.h"
#include "resume.h"

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} buf_t;

static void append(buf_t *b, const void *data, size_t len)
{
    if (b->len + len > b->cap) {
        size_t cap = (b->len + len) * 2 + 64;
        unsigned char *p = realloc(b->data, cap);
        assert(p);
        b->data = p;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

static void append_str(buf_t *b, const char *s)
{
    append(b, s, strlen(s));
}

static void append_bytes(buf_t *b, const unsigned char *data, size_t len)
{
    char prefix[32];
    int n = snprintf(prefix, sizeof(prefix), "%zu:", len);
    append(b, prefix, (size_t)n);
    append(b, data, len);
}

static int verify_stub(size_t index, void *ctx)
{
    (void)index;
    (void)ctx;
    return 0;
}

static void test_sha1(void)
{
    unsigned char digest[20];
    sha1_hash((const unsigned char *)"abc", 3, digest);
    static const unsigned char expected[20] = {
        0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
        0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d
    };
    assert(memcmp(digest, expected, 20) == 0);
    printf("PASS sha1\n");
}

static torrent_t *make_torrent(int multi)
{
    buf_t info = {0};
    append_str(&info, "d");
    if (multi) {
        append_str(&info, "5:filesld4:pathl3:sub5:a.txte6:lengthi100ee"
                          "d4:pathl5:b.txte6:lengthi50eee");
    } else {
        append_str(&info, "6:lengthi150e");
    }
    append_str(&info, "4:name5:test1" "12:piece lengthi64e6:pieces");
    unsigned char hashes[60] = {0};
    append_bytes(&info, hashes, sizeof(hashes));
    append_str(&info, "e");

    buf_t root = {0};
    append_str(&root, "d8:announce13:http://local/4:info");
    append_bytes(&root, info.data, info.len);
    append_str(&root, "e");

    torrent_t *t = torrent_parse(root.data, root.len);
    free(root.data);
    free(info.data);
    return t;
}

static void test_torrent(void)
{
    torrent_t *t = make_torrent(0);
    assert(t);
    assert(t->total_size == 150);
    assert(t->num_pieces == 3);
    assert(t->piece_length == 64);
    assert(strcmp(t->name, "test1") == 0);
    assert(t->announce_list_count == 1);
    torrent_free(t);

    t = make_torrent(1);
    assert(t);
    assert(t->is_multi_file == 1);
    assert(t->num_files == 2);
    assert(t->total_size == 150);
    assert(strcmp(t->files[0].path, "sub/a.txt") == 0);
    assert(strcmp(t->files[1].path, "b.txt") == 0);
    torrent_free(t);
    printf("PASS torrent parser\n");
}

static void test_pieces(void)
{
    piece_mgr_t pm;
    piece_mgr_init(&pm, 3, 64, 150, NULL);
    assert(pm.num_pieces == 3);
    assert(piece_mgr_piece_size(&pm, 2) == 22);

    uint32_t index, begin, len;
    assert(piece_mgr_find_block(&pm, NULL, 0, &index, &begin, &len) == 0);
    assert(index == 0 && begin == 0 && len == 64);
    assert(piece_mgr_reserve(&pm, index, begin, len) == 0);
    assert(piece_mgr_block(&pm, index, begin, len, verify_stub, NULL) == 0);
    assert(piece_mgr_is_done(&pm) == 0);

    assert(piece_mgr_find_block(&pm, NULL, 0, &index, &begin, &len) == 0);
    assert(piece_mgr_reserve(&pm, index, begin, len) == 0);
    assert(piece_mgr_block(&pm, index, begin, len, verify_stub, NULL) == 0);
    assert(piece_mgr_find_block(&pm, NULL, 0, &index, &begin, &len) == 0);
    assert(index == 2 && len == 22);
    assert(piece_mgr_reserve(&pm, index, begin, len) == 0);
    assert(piece_mgr_block(&pm, index, begin, len, verify_stub, NULL) == 0);
    assert(piece_mgr_is_done(&pm) == 1);

    unsigned char restored[1] = {0xE0};
    piece_mgr_t pm2;
    piece_mgr_init(&pm2, 3, 64, 150, NULL);
    piece_mgr_restore(&pm2, restored, 1);
    assert(piece_mgr_progress(&pm2) > 0.6f);
    piece_mgr_destroy(&pm2);
    piece_mgr_destroy(&pm);
    printf("PASS piece manager\n");
}

static void test_file_io(void)
{
    torrent_t *t = make_torrent(1);
    assert(t);
    const char *base = "tests/tmp/host_files";
    file_writer_t fw;
    assert(file_writer_init(&fw, t, base) == 0);

    unsigned char data[20];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i + 1);
    assert(file_writer_write_block(&fw, 90, data, sizeof(data)) == 0);

    unsigned char readback[20] = {0};
    assert(file_writer_read_block(&fw, 90, readback, sizeof(readback)) == 0);
    assert(memcmp(data, readback, sizeof(data)) == 0);

    file_writer_destroy(&fw);
    torrent_free(t);
    printf("PASS file writer\n");
}

static void test_resume(void)
{
    resume_init();
    const char *hash = "0123456789abcdef0123456789abcdef01234567";
    unsigned char payload[] = {1, 2, 3, 4};
    assert(resume_save_torrent(hash, payload, sizeof(payload)) == 0);

    unsigned char bits[2] = {0xA5, 0x0F};
    assert(resume_save(hash, "/mnt/usb0/torrents/", RESUME_DOWNLOADING,
                       bits, sizeof(bits), 12345) == 0);

    char path[256] = {0};
    int state = -1;
    unsigned char loaded[2] = {0};
    size_t len = 0;
    uint64_t downloaded = 0;
    assert(resume_load(hash, path, sizeof(path), &state,
                       loaded, sizeof(loaded), &len, &downloaded) == 0);
    assert(strcmp(path, "/mnt/usb0/torrents/") == 0);
    assert(state == RESUME_DOWNLOADING);
    assert(len == 2 && memcmp(loaded, bits, 2) == 0);
    assert(downloaded == 12345);

    char hashes[4][41];
    int count = resume_list(hashes, 4);
    assert(count >= 1);
    resume_remove(hash);
    printf("PASS resume state\n");
}

int main(int argc, char **argv)
{
    test_sha1();
    test_torrent();
    test_pieces();
    test_file_io();
    test_resume();

    if (argc > 1) {
        torrent_t *real = torrent_parse_file(argv[1]);
        if (!real) {
            fprintf(stderr, "FAIL real torrent: %s\n", argv[1]);
            return 1;
        }
        char hash[41];
        torrent_info_hash_str(real, hash);
        printf("PASS real torrent: %s pieces=%zu files=%zu size=%lld hash=%s\n",
               real->name, real->num_pieces, real->num_files,
               (long long)real->total_size, hash);
        torrent_free(real);
    }

    printf("ALL TESTS PASSED\n");
    return 0;
}
