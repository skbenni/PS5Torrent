#include "file_io.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
static int mkdir_portable(const char *path)
{
    return _mkdir(path);
}

static int fsync_portable(int fd)
{
    return _commit(fd);
}

static ssize_t pread_portable(int fd, unsigned char *data, size_t len,
                              int64_t offset)
{
    if (_lseeki64(fd, offset, SEEK_SET) == -1) return -1;
    return _read(fd, data, (unsigned int)len);
}

static ssize_t pwrite_portable(int fd, const unsigned char *data, size_t len,
                               int64_t offset)
{
    if (_lseeki64(fd, offset, SEEK_SET) == -1) return -1;
    return _write(fd, data, (unsigned int)len);
}
#else
#define mkdir_portable(path) mkdir(path, 0755)
#define fsync_portable(fd) fsync(fd)
#define pread_portable(fd, data, len, offset) \
    pread(fd, data, len, (off_t)(offset))
#define pwrite_portable(fd, data, len, offset) \
    pwrite(fd, data, len, (off_t)(offset))
#endif

static int safe_relative_path(const char *path)
{
    if (!path || !path[0] || path[0] == '/') return 0;
    for (const char *p = path; *p; p++) {
        if ((unsigned char)*p < 0x20 || *p == '\\') return 0;
        if (*p == '.' && (p == path || p[-1] == '/') &&
            (p[1] == '/' || p[1] == '\0' ||
             (p[1] == '.' && (p[2] == '/' || p[2] == '\0'))))
            return 0;
    }
    return 1;
}

static int create_parent_directories(const char *full_path)
{
    char path[1024];
    size_t len = strlen(full_path);
    if (len >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(path, full_path, len + 1);

    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir_portable(path) < 0 && errno != EEXIST) {
            *p = '/';
            return -1;
        }
        *p = '/';
    }
    return 0;
}

static int build_path(const file_writer_t *fw, size_t file_index,
                      char *out, size_t out_size)
{
    const char *relative;
    if (!fw->multi_file)
        relative = fw->torrent->file_name
                 ? fw->torrent->file_name : fw->torrent->name;
    else
        relative = file_index < fw->torrent->num_files
                 ? fw->torrent->files[file_index].path : NULL;

    if (!safe_relative_path(relative)) {
        errno = EINVAL;
        return -1;
    }
    int n = snprintf(out, out_size, "%s/%s", fw->base_path, relative);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int file_writer_init(file_writer_t *fw, torrent_t *torrent,
                     const char *base_path)
{
    if (!fw || !torrent || !base_path) return -1;
    memset(fw, 0, sizeof(*fw));
    fw->torrent = torrent;
    fw->multi_file = torrent->is_multi_file;
    fw->base_path = strdup(base_path);
    if (!fw->base_path) return -1;

    for (int i = 0; i < FW_FILE_CACHE; i++) fw->cache_fd[i] = -1;
    fw->single_fd = -1;
    fw->cache_used = calloc(FW_FILE_CACHE, sizeof(uint64_t));
    if (!fw->cache_used) goto fail;

    size_t entries = torrent->is_multi_file ? torrent->num_files + 1 : 0;
    if (entries) {
        fw->file_offsets = calloc(entries, sizeof(int64_t));
        if (!fw->file_offsets) goto fail;
        int64_t pos = 0;
        for (size_t i = 0; i < torrent->num_files; i++) {
            fw->file_offsets[i] = pos;
            pos += torrent->files[i].length;
        }
        fw->file_offsets[torrent->num_files] = pos;
    }

    char path[1024];
    if (build_path(fw, 0, path, sizeof(path)) < 0) goto fail;
    if (create_parent_directories(path) < 0) goto fail;

    if (!fw->multi_file) {
        fw->single_fd = open(path, O_RDWR | O_CREAT, 0644);
        if (fw->single_fd < 0) goto fail;
        if (ftruncate(fw->single_fd, torrent->total_size) < 0) goto fail;
    } else {
        for (size_t i = 0; i < torrent->num_files && i < FW_FILE_CACHE; i++) {
            if (build_path(fw, i, path, sizeof(path)) < 0) goto fail;
            if (create_parent_directories(path) < 0) goto fail;
            int fd = open(path, O_RDWR | O_CREAT, 0644);
            if (fd < 0) goto fail;
            if (ftruncate(fd, torrent->files[i].length) < 0) {
                close(fd);
                goto fail;
            }
            fw->cache_fd[i] = fd;
            fw->cache_file[i] = i;
            fw->cache_used[i] = 0;
        }
    }
    return 0;

fail:
    file_writer_destroy(fw);
    return -1;
}

static int open_cached_file(file_writer_t *fw, size_t file_index)
{
    for (int i = 0; i < FW_FILE_CACHE; i++) {
        if (fw->cache_fd[i] >= 0 && fw->cache_file[i] == file_index) {
            fw->cache_used[i] = ++fw->cache_clock;
            return fw->cache_fd[i];
        }
    }

    int victim = 0;
    for (int i = 1; i < FW_FILE_CACHE; i++) {
        if (fw->cache_used[i] < fw->cache_used[victim]) victim = i;
    }

    char path[1024];
    if (build_path(fw, file_index, path, sizeof(path)) < 0) return -1;
    if (create_parent_directories(path) < 0) return -1;

    if (fw->cache_fd[victim] >= 0) {
        fsync_portable(fw->cache_fd[victim]);
        close(fw->cache_fd[victim]);
        fw->cache_fd[victim] = -1;
    }

    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size < fw->torrent->files[file_index].length) {
        if (ftruncate(fd, fw->torrent->files[file_index].length) < 0) {
            close(fd);
            return -1;
        }
    }
    fw->cache_fd[victim] = fd;
    fw->cache_file[victim] = file_index;
    fw->cache_used[victim] = ++fw->cache_clock;
    return fd;
}

static size_t find_file(const file_writer_t *fw, int64_t offset)
{
    size_t lo = 0;
    size_t hi = fw->torrent->num_files;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (fw->file_offsets[mid] <= offset) lo = mid + 1;
        else hi = mid;
    }
    return lo ? lo - 1 : 0;
}

static int io_all(int fd, unsigned char *data, size_t len, int64_t offset, int write_mode)
{
    size_t done = 0;
    while (done < len) {
        ssize_t n = write_mode
                  ? pwrite_portable(fd, data + done, len - done, offset + done)
                  : pread_portable(fd, data + done, len - done, offset + done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int file_writer_io(file_writer_t *fw, int64_t offset,
                          unsigned char *data, size_t len, int write_mode)
{
    if (!fw || !data || !len || offset < 0) return -1;
    if (!fw->multi_file) {
        if (fw->single_fd < 0) return -1;
        if (offset + (int64_t)len > fw->torrent->total_size) return -1;
        return io_all(fw->single_fd, data, len, offset, write_mode);
    }

    if (!fw->file_offsets || !fw->torrent->num_files) return -1;
    size_t done = 0;
    while (done < len) {
        int64_t pos = offset + (int64_t)done;
        size_t index = find_file(fw, pos);
        if (index >= fw->torrent->num_files) return -1;
        int64_t file_start = fw->file_offsets[index];
        int64_t file_end = fw->file_offsets[index + 1];
        if (pos >= file_end) return -1;
        size_t chunk = (size_t)(file_end - pos);
        if (chunk > len - done) chunk = len - done;

        int fd = open_cached_file(fw, index);
        if (fd < 0) return -1;
        if (io_all(fd, data + done, chunk, pos - file_start, write_mode) < 0)
            return -1;
        done += chunk;
    }
    return 0;
}

int file_writer_write_block(file_writer_t *fw, int64_t offset,
                            const unsigned char *data, size_t len)
{
    int result = file_writer_io(fw, offset, (unsigned char *)data, len, 1);
    if (result == 0) fw->written += (int64_t)len;
    return result;
}

int file_writer_read_block(file_writer_t *fw, int64_t offset,
                           unsigned char *data, size_t len)
{
    return file_writer_io(fw, offset, data, len, 0);
}

void file_writer_finish(file_writer_t *fw)
{
    if (!fw) return;
    if (fw->single_fd >= 0) {
        fsync_portable(fw->single_fd);
        close(fw->single_fd);
        fw->single_fd = -1;
    }
    for (int i = 0; i < FW_FILE_CACHE; i++) {
        if (fw->cache_fd[i] >= 0) {
            fsync_portable(fw->cache_fd[i]);
            close(fw->cache_fd[i]);
            fw->cache_fd[i] = -1;
        }
    }
}

void file_writer_destroy(file_writer_t *fw)
{
    if (!fw) return;
    file_writer_finish(fw);
    free(fw->base_path);
    free(fw->file_offsets);
    free(fw->cache_used);
    memset(fw, 0, sizeof(*fw));
    fw->single_fd = -1;
    for (int i = 0; i < FW_FILE_CACHE; i++) fw->cache_fd[i] = -1;
}
