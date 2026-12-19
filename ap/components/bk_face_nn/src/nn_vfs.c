#include "nn_vfs.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "bk_posix.h"
#include <os/str.h>
#include <os/mem.h>
#include <components/log.h>

/* FatFS f_mkdir. Do not include ff.h here: it redefines DIR. FR_OK=0, FR_EXIST=8. */
int f_mkdir(const char *path);
#define NN_FR_OK    0
#define NN_FR_EXIST 8

#define TAG "nn_vfs"
#define LOGI(...) BK_LOGI(TAG, ##__VA_ARGS__)
#define LOGE(...) BK_LOGE(TAG, ##__VA_ARGS__)

#define NN_VFS_CHUNK 4096u

static const char *nn_vfs_norm(const char *path, char *buf, size_t buf_len)
{
    if (path == NULL || path[0] == '\0') {
        return NULL;
    }
    if (path[0] == '1' && path[1] == ':') {
        int n = snprintf(buf, buf_len, "/sd0%s", path + 2);
        if (n <= 0 || n >= (int)buf_len) {
            return NULL;
        }
        return buf;
    }
    return path;
}

int nn_vfs_file_size(const char *path, uint32_t *out_size)
{
    char tmp[160];
    const char *p = nn_vfs_norm(path, tmp, sizeof(tmp));
    struct stat st;

    if (p == NULL || out_size == NULL) {
        return -1;
    }
    os_memset(&st, 0, sizeof(st));
    if (bk_vfs_stat(p, &st) != 0 || st.st_size <= 0) {
        LOGE("stat %s failed\r\n", p);
        return -1;
    }
    *out_size = (uint32_t)st.st_size;
    return 0;
}

int nn_vfs_read_all(const char *path, uint8_t *buf, uint32_t size)
{
    char tmp[160];
    const char *p = nn_vfs_norm(path, tmp, sizeof(tmp));
    int fd;
    uint32_t total = 0;

    if (p == NULL || buf == NULL || size == 0) {
        return -1;
    }
    fd = bk_vfs_open(p, O_RDONLY);
    if (fd < 0) {
        LOGE("open %s failed (%d)\r\n", p, fd);
        return -1;
    }
    while (total < size) {
        uint32_t chunk = size - total;
        int n;

        if (chunk > NN_VFS_CHUNK) {
            chunk = NN_VFS_CHUNK;
        }
        n = bk_vfs_read(fd, buf + total, chunk);
        if (n <= 0) {
            LOGE("read %s failed at %u/%u br=%d\r\n", p, (unsigned)total,
                 (unsigned)size, n);
            bk_vfs_close(fd);
            return -1;
        }
        total += (uint32_t)n;
    }
    bk_vfs_close(fd);
    return 0;
}

int nn_vfs_write_all(const char *path, const void *data, uint32_t size)
{
    char tmp[160];
    const char *p = nn_vfs_norm(path, tmp, sizeof(tmp));
    int fd;
    uint32_t total = 0;
    const uint8_t *src = (const uint8_t *)data;

    if (p == NULL || data == NULL) {
        return -1;
    }
    fd = bk_vfs_open(p, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        LOGE("open %s for write failed (%d)\r\n", p, fd);
        return -1;
    }
    while (total < size) {
        uint32_t chunk = size - total;
        int n;

        if (chunk > NN_VFS_CHUNK) {
            chunk = NN_VFS_CHUNK;
        }
        n = bk_vfs_write(fd, src + total, chunk);
        if (n <= 0) {
            LOGE("write %s failed at %u/%u\r\n", p, (unsigned)total, (unsigned)size);
            bk_vfs_close(fd);
            return -1;
        }
        total += (uint32_t)n;
    }
    bk_vfs_close(fd);
    return 0;
}

int nn_vfs_mkdir(const char *path)
{
    char tmp[160];
    const char *p = nn_vfs_norm(path, tmp, sizeof(tmp));
    struct stat st;
    int ret;

    if (p == NULL) {
        return -1;
    }
    os_memset(&st, 0, sizeof(st));
    if (bk_vfs_stat(p, &st) == 0) {
        return 0;
    }
    ret = bk_vfs_mkdir(p, 0777);
    os_memset(&st, 0, sizeof(st));
    if (ret == 0 || bk_vfs_stat(p, &st) == 0) {
        return 0;
    }
    if (os_strncmp(p, "/sd0", 4) == 0) {
        char fat[160];
        int n = snprintf(fat, sizeof(fat), "1:%s", p + 4);
        int fr;

        if (n > 0 && n < (int)sizeof(fat)) {
            fr = f_mkdir(fat);
            if (fr == NN_FR_OK || fr == NN_FR_EXIST) {
                LOGI("f_mkdir %s fr=%d\r\n", fat, fr);
                return 0;
            }
            LOGE("f_mkdir %s fr=%d\r\n", fat, fr);
        }
    }
    LOGE("mkdir %s failed vfs=%d\r\n", p, ret);
    return -1;
}

int nn_vfs_list_dirs(const char *path, char names[][128], int max_n)
{
    char tmp[160];
    const char *p = nn_vfs_norm(path, tmp, sizeof(tmp));
    DIR *dir;
    struct dirent *ent;
    int n = 0;

    if (p == NULL || names == NULL || max_n <= 0) {
        return -1;
    }
    dir = bk_vfs_opendir(p);
    if (dir == NULL) {
        return 0;
    }
    while ((ent = bk_vfs_readdir(dir)) != NULL && n < max_n) {
        if (ent->d_name[0] == '.' || ent->d_type != DT_DIR) {
            continue;
        }
        os_strncpy(names[n], ent->d_name, 127);
        names[n][127] = '\0';
        n++;
    }
    bk_vfs_closedir(dir);
    return n;
}
