#include "torrent.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

typedef struct {
    const unsigned char *p;
    const unsigned char *end;
} span_t;

static span_t dict_value_name(span_t info);
static int read_string(span_t value, span_t *out);

static int scan_string(span_t *s, span_t *out)
{
    size_t len = 0;
    while (s->p < s->end && *s->p >= '0' && *s->p <= '9') {
        if (len > (SIZE_MAX - (size_t)(*s->p - '0')) / 10) return -1;
        len = len * 10 + (size_t)(*s->p - '0');
        s->p++;
    }
    if (s->p >= s->end || *s->p != ':') return -1;
    s->p++;
    if (len > (size_t)(s->end - s->p)) return -1;
    if (out) {
        out->p = s->p;
        out->end = s->p + len;
    }
    s->p += len;
    return 0;
}

static int scan_value(span_t *s)
{
    if (s->p >= s->end) return -1;
    unsigned char c = *s->p;
    if (c == 'i') {
        s->p++;
        while (s->p < s->end && *s->p != 'e') s->p++;
        if (s->p >= s->end) return -1;
        s->p++;
        return 0;
    }
    if (c == 'l' || c == 'd') {
        s->p++;
        while (s->p < s->end && *s->p != 'e') {
            if (c == 'd' && scan_string(s, NULL) < 0) return -1;
            if (scan_value(s) < 0) return -1;
        }
        if (s->p >= s->end) return -1;
        s->p++;
        return 0;
    }
    return scan_string(s, NULL);
}

static int dict_find(span_t dict, const char *key, span_t *value)
{
    span_t s = dict;
    if (s.p >= s.end || *s.p != 'd') return -1;
    s.p++;

    size_t key_len = strlen(key);
    while (s.p < s.end && *s.p != 'e') {
        span_t k;
        if (scan_string(&s, &k) < 0) return -1;
        const unsigned char *start = s.p;
        if (start < s.end && *start >= '0' && *start <= '9') {
            span_t raw = {start, s.end};
            span_t str;
            if (read_string(raw, &str) < 0) return -1;
            start = str.p;
        }
        if (scan_value(&s) < 0) return -1;
        if ((size_t)(k.end - k.p) == key_len &&
            memcmp(k.p, key, key_len) == 0) {
            if (value) {
                value->p = start;
                value->end = s.p;
            }
            return 0;
        }
    }
    return -1;
}

static int list_next(span_t *list, span_t *item)
{
    if (!list || list->p >= list->end || *list->p == 'e') return 0;
    const unsigned char *start = list->p;
    span_t s = *list;
    if (scan_value(&s) < 0) return -1;
    if (item) {
        item->p = start;
        item->end = s.p;
    }
    *list = s;
    return 1;
}

static int read_string(span_t value, span_t *out)
{
    span_t s = value;
    return scan_string(&s, out);
}

static int read_int(span_t value, int64_t *out)
{
    span_t s = value;
    if (s.p >= s.end || *s.p != 'i') return -1;
    s.p++;
    int neg = 0;
    if (s.p < s.end && *s.p == '-') {
        neg = 1;
        s.p++;
    }
    uint64_t val = 0;
    while (s.p < s.end && *s.p >= '0' && *s.p <= '9') {
        unsigned digit = (unsigned)(*s.p - '0');
        if (val > (UINT64_MAX - digit) / 10) return -1;
        val = val * 10 + digit;
        s.p++;
    }
    if (s.p >= s.end || *s.p != 'e') return -1;
    if (neg) {
        if (val > (uint64_t)INT64_MAX + 1) return -1;
        *out = val == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)val;
    } else {
        if (val > (uint64_t)INT64_MAX) return -1;
        *out = (int64_t)val;
    }
    return 0;
}

static char *copy_string(span_t value, size_t *len_out)
{
    if (!value.p || !value.end || value.end < value.p) return NULL;
    size_t len = (size_t)(value.end - value.p);
    char *copy = malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, value.p, len);
    copy[len] = '\0';
    if (len_out) *len_out = len;
    return copy;
}

static int add_tracker(torrent_t *t, span_t url)
{
    size_t len = (size_t)(url.end - url.p);
    if (!len) return 0;
    for (size_t i = 0; i < t->announce_list_count; i++) {
        if (strlen(t->announce_list[i]) == len &&
            memcmp(t->announce_list[i], url.p, len) == 0) return 0;
    }
    char **list = realloc(t->announce_list,
                          (t->announce_list_count + 1) * sizeof(char *));
    if (!list) return -1;
    t->announce_list = list;
    t->announce_list[t->announce_list_count] = malloc(len + 1);
    if (!t->announce_list[t->announce_list_count]) return -1;
    memcpy(t->announce_list[t->announce_list_count], url.p, len);
    t->announce_list[t->announce_list_count][len] = '\0';
    t->announce_list_count++;
    return 0;
}

int torrent_add_tracker_url(torrent_t *t, const char *url)
{
    if (!t || !url || !*url) return -1;
    span_t s;
    s.p = (const unsigned char *)url;
    s.end = s.p + strlen(url);
    return add_tracker(t, s);
}

static int parse_trackers(torrent_t *t, span_t root)
{
    span_t alist;
    if (dict_find(root, "announce-list", &alist) == 0 &&
        alist.p < alist.end && *alist.p == 'l') {
        span_t tiers = alist;
        tiers.p++;
        span_t tier;
        while (list_next(&tiers, &tier) > 0) {
            if (tier.p >= tier.end || *tier.p != 'l') continue;
            span_t urls = tier;
            urls.p++;
            span_t url;
            while (list_next(&urls, &url) > 0) {
                span_t str;
                if (read_string(url, &str) == 0) add_tracker(t, str);
            }
        }
    }
    span_t announce;
    if (dict_find(root, "announce", &announce) == 0)
        add_tracker(t, announce);
    if (t->announce_list_count && !t->announce)
        t->announce = strdup(t->announce_list[0]);
    return 0;
}

static int parse_files(torrent_t *t, span_t info)
{
    span_t files;
    if (dict_find(info, "files", &files) != 0) {
        t->is_multi_file = 0;
        span_t length;
        if (dict_find(info, "length", &length) == 0)
            read_int(length, &t->length);
        if (t->length < 0) return -1;
        t->total_size = t->length;
        t->file_name = copy_string(dict_value_name(info), NULL);
        if (!t->file_name) return -1;
        return 0;
    }

    t->is_multi_file = 1;
    if (files.p >= files.end || *files.p != 'l') return -1;

    span_t scan = files;
    scan.p++;
    size_t count = 0;
    span_t entry;
    int ret;
    while ((ret = list_next(&scan, &entry)) > 0) count++;
    if (ret < 0) return -1;
    if (!count || count > SIZE_MAX / sizeof(torrent_file_t)) return -1;

    t->files = calloc(count, sizeof(torrent_file_t));
    if (!t->files) return -1;
    t->num_files = count;

    scan = files;
    scan.p++;
    for (size_t i = 0; i < count; i++) {
        if (list_next(&scan, &entry) <= 0) return -1;
        span_t length;
        if (dict_find(entry, "length", &length) == 0)
            read_int(length, &t->files[i].length);
        if (t->files[i].length < 0) return -1;
        if (t->total_size > INT64_MAX - t->files[i].length) return -1;
        t->total_size += t->files[i].length;

        span_t path;
        if (dict_find(entry, "path", &path) == 0 &&
            path.p < path.end && *path.p == 'l') {
            span_t parts = path;
            parts.p++;
            size_t total = 0;
            span_t part;
            while (list_next(&parts, &part) > 0) {
                span_t str;
                if (read_string(part, &str) < 0) return -1;
                total += (size_t)(str.end - str.p) + 1;
            }
            if (total > 1024) return -1;
            t->files[i].path = malloc(total + 1);
            if (!t->files[i].path) return -1;
            size_t pos = 0;
            parts = path;
            parts.p++;
            while (list_next(&parts, &part) > 0) {
                span_t str;
                if (read_string(part, &str) < 0) return -1;
                if (pos) t->files[i].path[pos++] = '/';
                for (const unsigned char *c = str.p; c < str.end; c++) {
                    if (*c == '/' || *c < 0x20 || *c == '\\') return -1;
                    t->files[i].path[pos++] = (char)*c;
                }
            }
            t->files[i].path[pos] = '\0';
            t->files[i].path_len = pos;
        }
        if (!t->files[i].path) return -1;
    }
    return 0;
}

static span_t dict_value_name(span_t info)
{
    span_t value;
    if (dict_find(info, "name", &value) != 0) return (span_t){NULL, NULL};
    return value;
}

torrent_t *torrent_parse(const unsigned char *data, size_t data_len)
{
    if (!data || !data_len) return NULL;
    span_t root = {data, data + data_len};
    if (root.p >= root.end || *root.p != 'd') return NULL;

    torrent_t *t = calloc(1, sizeof(torrent_t));
    if (!t) return NULL;

    span_t info;
    if (dict_find(root, "info", &info) != 0) goto fail;
    t->info_dict_raw = malloc((size_t)(info.end - info.p));
    if (!t->info_dict_raw) goto fail;
    t->info_dict_len = (size_t)(info.end - info.p);
    memcpy(t->info_dict_raw, info.p, t->info_dict_len);
    sha1_hash(t->info_dict_raw, t->info_dict_len, t->info_hash);

    t->name = copy_string(dict_value_name(info), &t->name_len);
    if (!t->name) goto fail;

    span_t piece_length;
    if (dict_find(info, "piece length", &piece_length) != 0 ||
        read_int(piece_length, &t->piece_length) != 0 ||
        t->piece_length <= 0 || t->piece_length > INT64_MAX / 16384)
        goto fail;

    if (parse_files(t, info) < 0) goto fail;
    if (t->total_size <= 0) goto fail;

    size_t expected = (size_t)((t->total_size + t->piece_length - 1) /
                               t->piece_length);
    if (!expected || expected > SIZE_MAX / SHA1_DIGEST_SIZE) goto fail;

    span_t pieces;
    if (dict_find(info, "pieces", &pieces) != 0) goto fail;
    size_t available = (size_t)(pieces.end - pieces.p) / SHA1_DIGEST_SIZE;
    if (available < expected) goto fail;

    t->num_pieces = expected;
    t->pieces_len = expected * SHA1_DIGEST_SIZE;
    t->pieces = malloc(t->pieces_len);
    if (!t->pieces) goto fail;
    memcpy(t->pieces, pieces.p, t->pieces_len);

    parse_trackers(t, root);
    return t;

fail:
    torrent_free(t);
    return NULL;
}

int torrent_read_file(const char *path, unsigned char **data, size_t *len)
{
    if (!path || !data || !len) return -1;
    *data = NULL;
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long size = ftell(f);
    if (size <= 0 || size > 64 * 1024 * 1024 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return -1;
    }
    unsigned char *buf = malloc((size_t)size);
    if (!buf) {
        fclose(f);
        return -1;
    }
    size_t read_len = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (read_len != (size_t)size) {
        free(buf);
        return -1;
    }
    *data = buf;
    *len = read_len;
    return 0;
}

torrent_t *torrent_parse_file(const char *path)
{
    unsigned char *data = NULL;
    size_t len = 0;
    if (torrent_read_file(path, &data, &len) < 0) return NULL;
    torrent_t *t = torrent_parse(data, len);
    free(data);
    return t;
}

void torrent_info_hash_str(const torrent_t *torrent, char *buf)
{
    if (!torrent || !buf) return;
    for (int i = 0; i < SHA1_DIGEST_SIZE; i++)
        sprintf(buf + (i * 2), "%02x", torrent->info_hash[i]);
    buf[40] = '\0';
}

void torrent_free(torrent_t *torrent)
{
    if (!torrent) return;
    free(torrent->announce);
    if (torrent->announce_list) {
        for (size_t i = 0; i < torrent->announce_list_count; i++)
            free(torrent->announce_list[i]);
        free(torrent->announce_list);
    }
    free(torrent->info_dict_raw);
    free(torrent->name);
    free(torrent->pieces);
    free(torrent->file_name);
    if (torrent->files) {
        for (size_t i = 0; i < torrent->num_files; i++)
            free(torrent->files[i].path);
        free(torrent->files);
    }
    free(torrent);
}
