// FILE: user/apps/vos_cap_ffi.c
// Thin C FFI bridge for vLang apps (vview, vfiles) using vOS Capsicum capabilities.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "vos_cap.h"

int32_t vos_cap_enter_ffi(void)
{
    return (int32_t)vos_cap_enter();
}

int32_t vos_cap_getmode_ffi(void)
{
    unsigned int mode = 0;
    if (vos_cap_getmode(&mode) != 0) {
        return -1;
    }
    return (int32_t)mode;
}

int32_t vos_cap_limit_file_ro(int32_t fd)
{
    return (int32_t)vos_cap_rights_limit((int)fd, CAP_FILE_RO);
}

int32_t vos_cap_limit_dir_ro(int32_t fd)
{
    return (int32_t)vos_cap_rights_limit((int)fd, CAP_DIR_RO);
}

int32_t vos_cap_limit_socket_rw(int32_t fd)
{
    return (int32_t)vos_cap_rights_limit((int)fd, CAP_SOCKET_RW);
}

int32_t vos_cap_open_file_ro(const char *path)
{
    if (!path) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (vos_cap_rights_limit(fd, CAP_FILE_RO) != 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

int32_t vos_cap_open_dir_ro(const char *path)
{
    if (!path) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (vos_cap_rights_limit(fd, CAP_DIR_RO) != 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

int32_t vos_cap_openat_dir(int32_t dirfd, const char *name)
{
    if (dirfd < 0 || !name) {
        return -1;
    }
    int fd = openat((int)dirfd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (vos_cap_rights_limit(fd, CAP_DIR_RO) != 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

int32_t vos_cap_openat_file_ro(int32_t dirfd, const char *name)
{
    if (dirfd < 0 || !name) {
        return -1;
    }
    int fd = openat((int)dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (vos_cap_rights_limit(fd, CAP_FILE_RO) != 0) {
        close(fd);
        return -1;
    }
    return (int32_t)fd;
}

int64_t vos_cap_stat_mtime_at(int32_t dirfd, const char *name)
{
    if (dirfd < 0 || !name) {
        return 0;
    }
    struct stat st;
    if (fstatat((int)dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return 0;
    }
    return (int64_t)st.st_mtime;
}

int32_t vos_fmt_time(int64_t epoch, char *buf, int32_t cap)
{
    if (!buf || cap <= 0) {
        return 0;
    }
    if (epoch <= 0) {
        return snprintf(buf, (size_t)cap, "--");
    }
    time_t t = (time_t)epoch;
    struct tm tm;
    if (!localtime_r(&t, &tm)) {
        return snprintf(buf, (size_t)cap, "--");
    }
    return (int32_t)strftime(buf, (size_t)cap, "%Y-%m-%d %H:%M", &tm);
}

int64_t vos_cap_fd_size(int32_t fd)
{
    struct stat st;
    if (fstat((int)fd, &st) != 0) {
        return -1;
    }
    return (int64_t)st.st_size;
}

int64_t vos_cap_fd_read(int32_t fd, uint8_t *buf, int64_t len)
{
    if (!buf || len <= 0) {
        return 0;
    }
    return (int64_t)read((int)fd, buf, (size_t)len);
}

int32_t vos_cap_fd_close(int32_t fd)
{
    if (fd < 0) {
        return 0;
    }
    return (int32_t)close((int)fd);
}

// List directory entries from a capability dirfd as newline-separated names.
// Returns bytes written (excluding NUL), or -1 on error.
int32_t vos_cap_list_dir(int32_t dirfd, char *buf, int32_t cap)
{
    if (dirfd < 0 || !buf || cap <= 0) {
        return -1;
    }
    int dupfd = dup((int)dirfd);
    if (dupfd < 0) {
        return -1;
    }
    lseek(dupfd, 0, SEEK_SET);
    DIR *d = fdopendir(dupfd);
    if (!d) {
        close(dupfd);
        return -1;
    }
    int32_t used = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t n = strlen(ent->d_name);
        if (used + (int32_t)n + 2 > cap) {
            break;
        }
        memcpy(buf + used, ent->d_name, n);
        used += (int32_t)n;
        buf[used++] = '\n';
    }
    buf[used] = '\0';
    closedir(d);
    return used;
}

// fstatat relative to a capability dirfd.
// Writes kind ('d', 'l', 'f', or '?') into *kind_out and size into *size_out.
int32_t vos_cap_stat_at(int32_t dirfd, const char *name, int32_t *kind_out, int64_t *size_out)
{
    if (dirfd < 0 || !name) {
        return -1;
    }
    struct stat lst;
    int32_t is_link = 0;
    if (fstatat((int)dirfd, name, &lst, AT_SYMLINK_NOFOLLOW) != 0) {
        return -1;
    }
    if (S_ISLNK(lst.st_mode)) {
        is_link = 1;
    }
    struct stat st;
    if (fstatat((int)dirfd, name, &st, 0) != 0) {
        st = lst;
    }
    if (kind_out) {
        if (S_ISDIR(st.st_mode)) {
            *kind_out = 'd';
        } else if (is_link) {
            *kind_out = 'l';
        } else if (S_ISREG(st.st_mode)) {
            *kind_out = 'f';
        } else {
            *kind_out = '?';
        }
    }
    if (size_out) {
        *size_out = (int64_t)st.st_size;
    }
    return 0;
}

// Spawn `vview --fd <img_fd> --title <title>` with img_fd inherited (not CLOEXEC)
// and narrowed to CAP_FILE_RO. Closes parent's copy of img_fd on success.
int32_t vos_cap_spawn_vview_fd(const char *path, const char *title)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    if (vos_cap_rights_limit(fd, CAP_FILE_RO) != 0) {
        close(fd);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(fd);
        return -1;
    }
    if (pid == 0) {
        char fd_str[24];
        snprintf(fd_str, sizeof(fd_str), "%d", fd);
        // --path only names the file (for Set as Wallpaper); vview reads the descriptor
        char *argv[] = {"vview", "--fd", fd_str, "--title", (char *)(title ? title : "Image"),
                        "--path", (char *)path, NULL};
        execvp("vview", argv);
        _exit(127);
    }
    close(fd);
    return (int32_t)pid;
}
