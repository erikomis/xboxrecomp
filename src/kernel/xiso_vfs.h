/*
 * Read-only game files straight from an Xbox disc image (XISO / XDVDFS).
 *
 * The title's D:\ is normally a host folder holding the extracted disc. With
 * an image mounted, a path under that folder that does not exist on the host
 * is looked up in the image instead, case-insensitively, and opened as a
 * slice of the image file: an fd on the image plus (offset, size). Nothing
 * is extracted, so a phone or a full disk needs only the .iso.
 *
 * Host files win: anything present under the game folder (default.xbe, a
 * patched file) shadows the image's copy. Only regular files come from the
 * image; directory opens of image-only folders are reported and refused.
 *
 * POSIX only. kernel_file.c routes its open/read/lseek/fstat/stat through
 * the xiso_* wrappers below, which fall through to the real calls for every
 * fd and path that is not the image's.
 */
#ifndef XISO_VFS_H
#define XISO_VFS_H

#if !defined(_WIN32)

#include <stddef.h>
#include <sys/types.h>
#include <sys/stat.h>

/* Parse the image and serve its files under game_dir. 1 on success. */
int xiso_vfs_mount(const char *iso_path, const char *game_dir);
int xiso_vfs_mounted(void);

int     xiso_open(const char *path, int flags, ...);
ssize_t xiso_read(int fd, void *buf, size_t len);
off_t   xiso_lseek(int fd, off_t off, int whence);
int     xiso_fstat(int fd, struct stat *st);
int     xiso_stat(const char *path, struct stat *st);
/* The fd is being closed: forget its slice. Safe on any fd. */
void    xiso_forget_fd(int fd);

#endif
#endif /* XISO_VFS_H */
