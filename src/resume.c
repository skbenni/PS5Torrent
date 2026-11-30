#include "resume.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir_portable(path) _mkdir(path)
#else
#define mkdir_portable(path) mkdir(path, 0755)
#endif

static char state_dir[512];

static int valid_hash(const char *hash)
{
    if (!hash || strlen(hash) != 40) return 0;
    for (int i = 0; i < 40; i++) {
        char c = hash[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static int state_path(const char *hash, const char *suffix,
                      char *out, size_t out_len)
{
    if (!state_dir[0] || !valid_hash(hash)) return -1;
    int n = snprintf(out, out_len, "%s/%s%s", state_dir, hash, suffix);
    return n >= 0 && (size_t)n < out_len ? 0 : -1;
}

void resume_init(void)
{
#ifdef _WIN32
    static char temp_dir[512];
    const char *temp = getenv("TEMP");
    if (temp && *temp) {
        snprintf(temp_dir, sizeof(temp_dir), "%s/PS5Torrent", temp);
        for (char *p = temp_dir; *p; p++) if (*p == '\\') *p = '/';
    }
    const char *candidates[] = {
        temp_dir,
        "/data/PS5Torrent",
        "/mnt/usb0/PS5Torrent",
        "/tmp/PS5Torrent"
    };
#else
    static const char *candidates[] = {
        "/data/PS5Torrent",
        "/data",
        "/mnt/usb0/PS5Torrent",
        "/tmp/PS5Torrent"
    };
#endif

    char readable_dir[512] = {0};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (!candidates[i][0]) continue;
        if (mkdir_portable(candidates[i]) < 0 && errno != EEXIST) continue;
        if (access(candidates[i], W_OK | X_OK) == 0) {
            strncpy(state_dir, candidates[i], sizeof(state_dir) - 1);
            return;
        }
        if (!readable_dir[0] && access(candidates[i], R_OK | X_OK) == 0)
            strncpy(readable_dir, candidates[i], sizeof(readable_dir) - 1);
    }
    if (readable_dir[0])
        strncpy(state_dir, readable_dir, sizeof(state_dir) - 1);
    else
        state_dir[0] = '\0';
}

const char *resume_dir(void)
{
    return state_dir;
}

int resume_save_torrent(const char *hash, const unsigned char *data,
                        size_t len)
{
    char path[600];
    if (state_path(hash, ".torrent", path, sizeof(path)) < 0 || !data)
        return -1;

    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t written = fwrite(data, 1, len, f);
    int ok = written == len;
    if (fclose(f) != 0) ok = 0;
    if (!ok) remove(path);
    return ok ? 0 : -1;
}

int resume_save(const char *hash, const char *path, int state,
                const unsigned char *bitfield, size_t bitfield_len,
                uint64_t downloaded)
{
    char state_path_buf[600];
    char tmp_path[620];
    if (state_path(hash, ".state", state_path_buf, sizeof(state_path_buf)) < 0)
        return -1;
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", state_path_buf);

    FILE *f = fopen(tmp_path, "wb");
    if (!f) return -1;

    fprintf(f, "version=2\n");
    fprintf(f, "path=%s\n", path ? path : "");
    fprintf(f, "state=%d\n", state);
    fprintf(f, "downloaded=%llu\n", (unsigned long long)downloaded);
    fprintf(f, "bitfield=");
    for (size_t i = 0; i < bitfield_len; i++)
        fprintf(f, "%02x", bitfield[i]);
    fprintf(f, "\n");

    if (fclose(f) != 0) {
        remove(tmp_path);
        return -1;
    }
#ifdef _WIN32
    remove(state_path_buf);
#endif
    if (rename(tmp_path, state_path_buf) < 0) {
        remove(tmp_path);
        return -1;
    }
    return 0;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int resume_load(const char *hash, char *path, size_t path_len, int *state,
                unsigned char *bitfield, size_t bitfield_cap,
                size_t *bitfield_len, uint64_t *downloaded)
{
    char filename[600];
    if (state_path(hash, ".state", filename, sizeof(filename)) < 0) return -1;
    FILE *f = fopen(filename, "rb");
    if (!f) return -1;

    if (path && path_len) path[0] = '\0';
    if (state) *state = RESUME_STOPPED;
    if (downloaded) *downloaded = 0;
    if (bitfield_len) *bitfield_len = 0;

    char line[1200];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        if (!len || line[0] == '#') continue;

        if (strncmp(line, "path=", 5) == 0 && path && path_len) {
            strncpy(path, line + 5, path_len - 1);
            path[path_len - 1] = '\0';
        } else if (strncmp(line, "state=", 6) == 0 && state) {
            *state = atoi(line + 6);
        } else if (strncmp(line, "downloaded=", 11) == 0 && downloaded) {
            *downloaded = strtoull(line + 11, NULL, 10);
        } else if (strncmp(line, "bitfield=", 9) == 0 && bitfield) {
            const char *hex = line + 9;
            size_t bytes = strlen(hex) / 2;
            if (bytes > bitfield_cap) bytes = bitfield_cap;
            for (size_t i = 0; i < bytes; i++) {
                int hi = hex_value(hex[i * 2]);
                int lo = hex_value(hex[i * 2 + 1]);
                if (hi < 0 || lo < 0) break;
                bitfield[i] = (unsigned char)((hi << 4) | lo);
                if (bitfield_len) *bitfield_len = i + 1;
            }
        }
    }
    fclose(f);
    return 0;
}

int resume_list(char hashes[][41], int capacity)
{
    if (!state_dir[0] || capacity <= 0) return 0;
    DIR *dir = opendir(state_dir);
    if (!dir) return 0;

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < capacity) {
        const char *name = entry->d_name;
        size_t len = strlen(name);
        if (len != 48 || strcmp(name + 40, ".torrent") != 0) continue;
        char hash[41];
        memcpy(hash, name, 40);
        hash[40] = '\0';
        if (!valid_hash(hash)) continue;
        memcpy(hashes[count], hash, 41);
        count++;
    }
    closedir(dir);
    return count;
}

int resume_remove(const char *hash)
{
    char path[600];
    if (state_path(hash, ".state", path, sizeof(path)) == 0) remove(path);
    if (state_path(hash, ".torrent", path, sizeof(path)) == 0) remove(path);
    return 0;
}
