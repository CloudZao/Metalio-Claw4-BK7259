#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int nn_vfs_file_size(const char *path, uint32_t *out_size);
int nn_vfs_read_all(const char *path, uint8_t *buf, uint32_t size);
int nn_vfs_write_all(const char *path, const void *data, uint32_t size);
int nn_vfs_mkdir(const char *path);

/* Fill names[0..max_n) with directory entries. Returns count, or <0 on error. */
int nn_vfs_list_dirs(const char *path, char names[][128], int max_n);

#ifdef __cplusplus
}
#endif
