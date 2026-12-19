/*
 * Read-only game files straight from an Xbox disc image. See xiso_vfs.h.
 *
 * XDVDFS in brief: the volume descriptor is sector 32 of the game partition
 * ("MICROSOFT*XBOX*MEDIA", root directory sector and size). A directory is a
 * table of entries forming a binary tree:
 *
 *   u16 left, u16 right     subtree offsets in 4-byte units (0 = none)
 *   u32 sector, u32 size    the file's data, or a subdirectory's table
 *   u8  attributes          0x10 = directory
 *   u8  name length, name
 *
 * An entry never crosses a 2048-byte sector; unused space is 0xFF. A trimmed
 * XISO has the partition at offset 0; a full XGD1/XGD2/XGD3 dump has it
 * further in, so the known partition offsets are tried in turn.
 */
#if !defined(_WIN32)

#include "xiso_vfs.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define XDVDFS_SECTOR   2048u
#define XISO_MAX_FD     4096
#define XISO_MAX_DEPTH  32

typedef struct {
    char     *path;      /* lower case, '/'-separated, relative to the root */
    uint64_t  offset;    /* byte offset in the image file */
    uint64_t  size;
    int       is_dir;
} xiso_entry;

typedef struct {
    int      active;
    int      is_dir;
    uint64_t base, size;
    int64_t  pos;        /* accessed with __atomic builtins */
} xiso_slice;

static xiso_entry *s_entries;
static size_t      s_count, s_cap;
static char        s_iso_path[PATH_MAX];
static char        s_root[2][PATH_MAX];     /* game dir as given, and resolved */
static size_t      s_root_len[2];
static uint64_t    s_part;                  /* game partition offset */
static time_t      s_iso_mtime;
static int         s_mounted;
static xiso_slice  s_slices[XISO_MAX_FD];

/* Defined in platform/win32_compat.c: called when a handle's fd is closed. */
extern void (*w32_fd_close_hook)(int fd);

/* ── Building the index ───────────────────────────────────────────────── */

static int add_entry(const char *path, uint64_t offset, uint64_t size, int is_dir)
{
    if (s_count == s_cap) {
        size_t cap = s_cap ? s_cap * 2 : 512;
        xiso_entry *e = realloc(s_entries, cap * sizeof(*e));
        if (!e)
            return 0;
        s_entries = e;
        s_cap = cap;
    }
    s_entries[s_count].path = strdup(path);
    if (!s_entries[s_count].path)
        return 0;
    for (char *p = s_entries[s_count].path; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    s_entries[s_count].offset = offset;
    s_entries[s_count].size = size;
    s_entries[s_count].is_dir = is_dir;
    s_count++;
    return 1;
}

static int walk_dir(int fd, uint32_t sector, uint32_t size, const char *prefix,
                    int depth)
{
    uint8_t *tab;
    uint32_t stack[1024];
    int sp = 0, ok = 1;

    if (!size || depth > XISO_MAX_DEPTH)
        return 1;
    tab = malloc(size);
    if (!tab)
        return 0;
    if (pread(fd, tab, size, (off_t)(s_part + (uint64_t)sector * XDVDFS_SECTOR))
            != (ssize_t)size) {
        free(tab);
        return 0;
    }

    stack[sp++] = 0;
    while (sp && ok) {
        uint32_t off = stack[--sp] * 4u;
        uint16_t left, right;
        uint32_t esec, esize;
        uint8_t attr, nlen;
        char path[PATH_MAX];

        if (off + 14 > size)
            continue;
        memcpy(&left, tab + off, 2);
        memcpy(&right, tab + off + 2, 2);
        if (left == 0xFFFF)
            continue;                       /* padding */
        memcpy(&esec, tab + off + 4, 4);
        memcpy(&esize, tab + off + 8, 4);
        attr = tab[off + 12];
        nlen = tab[off + 13];
        if (off + 14 + nlen > size)
            continue;
        if (left && sp < 1023)
            stack[sp++] = left;
        if (right && sp < 1023)
            stack[sp++] = right;

        snprintf(path, sizeof path, "%s%s%.*s", prefix, *prefix ? "/" : "",
                 (int)nlen, (const char *)tab + off + 14);
        if (attr & 0x10) {
            ok = add_entry(path, 0, 0, 1)
              && walk_dir(fd, esec, esize, path, depth + 1);
        } else {
            ok = add_entry(path, s_part + (uint64_t)esec * XDVDFS_SECTOR,
                           esize, 0);
        }
    }
    free(tab);
    return ok;
}

static int cmp_entry(const void *a, const void *b)
{
    return strcmp(((const xiso_entry *)a)->path, ((const xiso_entry *)b)->path);
}

static void set_root(int i, const char *dir)
{
    size_t n;

    snprintf(s_root[i], sizeof s_root[i], "%s", dir);
    n = strlen(s_root[i]);
    while (n > 1 && s_root[i][n - 1] == '/')
        s_root[i][--n] = '\0';
    s_root_len[i] = n;
}

static void fd_close_hook(int fd)
{
    xiso_forget_fd(fd);
}

int xiso_vfs_mount(const char *iso_path, const char *game_dir)
{
    static const uint64_t parts[] = {
        0, 0x18300000ull /* XGD1 */, 0xFD90000ull /* XGD2 */,
        0x89D80000ull /* XGD2 alt */, 0x2080000ull /* XGD3 */,
    };
    uint8_t vd[0x20];
    uint32_t root_sec = 0, root_size = 0;
    struct stat st;
    char resolved[PATH_MAX];
    int fd, found = 0;

    if (s_mounted || !iso_path || !game_dir)
        return s_mounted;
    fd = open(iso_path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "  [XISO] cannot open %s: %s\n", iso_path, strerror(errno));
        return 0;
    }
    for (size_t i = 0; i < sizeof parts / sizeof parts[0] && !found; i++) {
        if (pread(fd, vd, sizeof vd, (off_t)(parts[i] + 32u * XDVDFS_SECTOR))
                == (ssize_t)sizeof vd
                && memcmp(vd, "MICROSOFT*XBOX*MEDIA", 20) == 0) {
            s_part = parts[i];
            memcpy(&root_sec, vd + 20, 4);
            memcpy(&root_size, vd + 24, 4);
            found = 1;
        }
    }
    if (!found) {
        fprintf(stderr, "  [XISO] %s is not an Xbox disc image\n", iso_path);
        close(fd);
        return 0;
    }
    if (!walk_dir(fd, root_sec, root_size, "", 0)) {
        fprintf(stderr, "  [XISO] %s: directory tree unreadable\n", iso_path);
        close(fd);
        return 0;
    }
    qsort(s_entries, s_count, sizeof *s_entries, cmp_entry);
    if (fstat(fd, &st) == 0)
        s_iso_mtime = st.st_mtime;
    close(fd);

    snprintf(s_iso_path, sizeof s_iso_path, "%s", iso_path);
    set_root(0, game_dir);
    set_root(1, realpath(game_dir, resolved) ? resolved : game_dir);
    w32_fd_close_hook = fd_close_hook;
    s_mounted = 1;
    fprintf(stderr, "  [XISO] %s: %zu entries (partition at 0x%llX) served under %s\n",
            iso_path, s_count, (unsigned long long)s_part, s_root[0]);
    return 1;
}

int xiso_vfs_mounted(void)
{
    return s_mounted;
}

/* ── Lookup ───────────────────────────────────────────────────────────── */

static const xiso_entry *lookup(const char *host_path)
{
    char rel[PATH_MAX];
    const char *p = NULL;
    size_t n = 0;
    xiso_entry key;

    if (!s_mounted || !host_path)
        return NULL;
    for (int i = 0; i < 2 && !p; i++) {
        if (strncmp(host_path, s_root[i], s_root_len[i]) == 0
                && host_path[s_root_len[i]] == '/')
            p = host_path + s_root_len[i];
    }
    if (!p)
        return NULL;

    /* Normalise: lower case, no empty or "." components, '/' separators. */
    while (*p && n + 1 < sizeof rel) {
        if (*p == '/' || *p == '\\') {
            p++;
            continue;
        }
        if (p[0] == '.' && (p[1] == '/' || p[1] == '\\' || p[1] == '\0')) {
            p++;
            continue;
        }
        if (n)
            rel[n++] = '/';
        while (*p && *p != '/' && *p != '\\' && n + 1 < sizeof rel)
            rel[n++] = (char)tolower((unsigned char)*p++);
    }
    rel[n] = '\0';
    if (!n)
        return NULL;

    key.path = rel;
    return bsearch(&key, s_entries, s_count, sizeof *s_entries, cmp_entry);
}

static xiso_slice *slice_of(int fd)
{
    if (fd < 0 || fd >= XISO_MAX_FD || !s_slices[fd].active)
        return NULL;
    return &s_slices[fd];
}

void xiso_forget_fd(int fd)
{
    if (fd >= 0 && fd < XISO_MAX_FD)
        s_slices[fd].active = 0;
}

/* ── Wrappers ─────────────────────────────────────────────────────────── */

int xiso_open(const char *path, int flags, ...)
{
    const xiso_entry *e;
    int mode = 0, fd, err;

    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    fd = open(path, flags, mode);
    if (fd >= 0 || !s_mounted) {
        xiso_forget_fd(fd);
        return fd;
    }
    err = errno;
    e = lookup(path);
    if (!e || fd >= XISO_MAX_FD) {
        errno = err;
        return -1;
    }
    if (flags & (O_WRONLY | O_RDWR | O_TRUNC)) {
        errno = EROFS;
        return -1;
    }
    if (e->is_dir) {
        /* A handle a relative open can be made against (posix_obj_path joins
         * names to the handle's path, not its fd). The fd itself is the game
         * root; enumeration of image-only folders is not served. */
        fd = open(s_root[1], O_RDONLY | O_DIRECTORY);
    } else {
        if (flags & O_DIRECTORY) {
            errno = ENOTDIR;
            return -1;
        }
        fd = open(s_iso_path, O_RDONLY);
    }
    if (fd < 0)
        return -1;
    if (fd >= XISO_MAX_FD) {
        close(fd);
        errno = EMFILE;
        return -1;
    }
    s_slices[fd].is_dir = e->is_dir;
    s_slices[fd].base = e->offset;
    s_slices[fd].size = e->size;
    __atomic_store_n(&s_slices[fd].pos, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slices[fd].active, 1, __ATOMIC_RELEASE);
    return fd;
}

ssize_t xiso_read(int fd, void *buf, size_t len)
{
    xiso_slice *s = slice_of(fd);
    int64_t pos;
    ssize_t n;

    if (!s)
        return read(fd, buf, len);
    if (s->is_dir) {
        errno = EISDIR;
        return -1;
    }
    pos = __atomic_load_n(&s->pos, __ATOMIC_RELAXED);
    if (pos >= (int64_t)s->size)
        return 0;
    if ((uint64_t)pos + len > s->size)
        len = (size_t)(s->size - (uint64_t)pos);
    n = pread(fd, buf, len, (off_t)(s->base + (uint64_t)pos));
    if (n > 0)
        __atomic_add_fetch(&s->pos, n, __ATOMIC_RELAXED);
    return n;
}

off_t xiso_lseek(int fd, off_t off, int whence)
{
    xiso_slice *s = slice_of(fd);
    int64_t pos;

    if (!s)
        return lseek(fd, off, whence);
    switch (whence) {
    case SEEK_SET: pos = off; break;
    case SEEK_CUR: pos = __atomic_load_n(&s->pos, __ATOMIC_RELAXED) + off; break;
    case SEEK_END: pos = (int64_t)s->size + off; break;
    default: errno = EINVAL; return -1;
    }
    if (pos < 0) {
        errno = EINVAL;
        return -1;
    }
    __atomic_store_n(&s->pos, pos, __ATOMIC_RELAXED);
    return (off_t)pos;
}

static void fill_stat(const xiso_entry *e, struct stat *st)
{
    memset(st, 0, sizeof *st);
    st->st_mode = e->is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    st->st_size = (off_t)e->size;
    st->st_nlink = 1;
    st->st_blksize = XDVDFS_SECTOR;
    st->st_blocks = (blkcnt_t)((e->size + 511) / 512);
    st->st_mtime = st->st_atime = st->st_ctime = s_iso_mtime;
}

int xiso_fstat(int fd, struct stat *st)
{
    xiso_slice *s = slice_of(fd);
    int r = fstat(fd, st);

    if (!s || r != 0)
        return r;
    st->st_mode = s->is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    st->st_size = (off_t)s->size;
    st->st_nlink = 1;
    st->st_blocks = (blkcnt_t)((s->size + 511) / 512);
    return 0;
}

int xiso_stat(const char *path, struct stat *st)
{
    const xiso_entry *e;
    int r = stat(path, st), err = errno;

    if (r == 0 || !s_mounted)
        return r;
    e = lookup(path);
    if (!e) {
        errno = err;
        return r;
    }
    fill_stat(e, st);
    return 0;
}

#endif /* !_WIN32 */
