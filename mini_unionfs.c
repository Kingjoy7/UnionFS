/*
 * Mini-UnionFS: A simplified Union File System using FUSE
 *
 * Implements:
 *   - Layer stacking (lower read-only + upper read-write)
 *   - Copy-on-Write (CoW)
 *   - Whiteout files for deletions
 *   - Full POSIX ops: getattr, readdir, read, write, create,
 *                     unlink, mkdir, rmdir, open, truncate,
 *                     rename, chmod, chown, utimens, symlink,
 *                     readlink, link, statfs
 *
 * Build: see Makefile
 * Usage: ./mini_unionfs <lower_dir> <upper_dir> <mount_point> [fuse options]
 */

#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <limits.h>
#include <libgen.h>
#include <stdarg.h>

/* ─────────────────────────── Global State ─────────────────────────── */

struct mini_unionfs_state {
    char *lower_dir;   /* read-only base layer  */
    char *upper_dir;   /* read-write top layer   */
    int   debug;
};

#define UFS_DATA  ((struct mini_unionfs_state *) fuse_get_context()->private_data)

/* Whiteout prefix (same as OverlayFS) */
#define WH_PREFIX   ".wh."
#define WH_PFXLEN   4

/* ─────────────────────────── Debug Helper ──────────────────────────── */

static void ufs_log(const char *fmt, ...)
{
    struct mini_unionfs_state *st = UFS_DATA;
    if (!st || !st->debug) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[mini_unionfs] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* ─────────────────────────── Path Helpers ──────────────────────────── */

/*
 * Build an absolute path inside a given root dir.
 * buf must be at least PATH_MAX bytes.
 */
static void build_path(char *buf, const char *root, const char *relpath)
{
    snprintf(buf, PATH_MAX, "%s%s", root, relpath);
}

/*
 * Build the whiteout path for a given file path.
 * e.g.  /foo/bar.txt  ->  upper/.wh.bar.txt  (in the same directory)
 */
static void build_whiteout_path(char *buf, const char *upper_root,
                                const char *relpath)
{
    /* Split into directory and filename */
    char tmp[PATH_MAX];
    strncpy(tmp, relpath, PATH_MAX - 1);
    tmp[PATH_MAX - 1] = '\0';

    char *dir  = dirname(tmp);          /* modifies tmp */
    char tmp2[PATH_MAX];
    strncpy(tmp2, relpath, PATH_MAX - 1);
    char *base = basename(tmp2);

    if (strcmp(dir, ".") == 0 || strcmp(dir, "/") == 0)
        snprintf(buf, PATH_MAX, "%s/" WH_PREFIX "%s", upper_root, base);
    else
        snprintf(buf, PATH_MAX, "%s%s/" WH_PREFIX "%s",
                 upper_root, dir, base);
}

/*
 * Check if a whiteout file exists for 'relpath' in upper_dir.
 * Returns 1 if whiteout exists, 0 otherwise.
 */
static int whiteout_exists(const char *relpath)
{
    char wh[PATH_MAX];
    build_whiteout_path(wh, UFS_DATA->upper_dir, relpath);
    return (access(wh, F_OK) == 0);
}

/*
 * resolve_path – find the real on-disk location of 'relpath'.
 *
 * Algorithm:
 *   1. If whiteout exists in upper  -> ENOENT (file is deleted)
 *   2. If file exists in upper      -> return upper path
 *   3. If file exists in lower      -> return lower path
 *   4. Otherwise                    -> ENOENT
 *
 * resolved must be PATH_MAX bytes.
 * Returns 0 on success, -errno on failure.
 */
static int resolve_path(const char *relpath, char *resolved)
{
    char upper[PATH_MAX], lower[PATH_MAX];

    build_path(upper, UFS_DATA->upper_dir, relpath);
    build_path(lower, UFS_DATA->lower_dir, relpath);

    /* Step 1: whiteout? */
    if (whiteout_exists(relpath)) {
        ufs_log("resolve_path: %s -> WHITEOUT", relpath);
        return -ENOENT;
    }

    /* Step 2: upper layer */
    if (access(upper, F_OK) == 0) {
        snprintf(resolved, PATH_MAX, "%s", upper);
        ufs_log("resolve_path: %s -> upper (%s)", relpath, resolved);
        return 0;
    }

    /* Step 3: lower layer */
    if (access(lower, F_OK) == 0) {
        snprintf(resolved, PATH_MAX, "%s", lower);
        ufs_log("resolve_path: %s -> lower (%s)", relpath, resolved);
        return 0;
    }

    ufs_log("resolve_path: %s -> ENOENT", relpath);
    return -ENOENT;
}

/* ─────────────────────────── CoW Helper ────────────────────────────── */

/*
 * Recursively create directories in upper_dir to mirror the path.
 */
static int ensure_upper_dir(const char *relpath)
{
    char tmp[PATH_MAX];
    strncpy(tmp, relpath, PATH_MAX - 1);
    char *dir = dirname(tmp);

    if (strcmp(dir, ".") == 0 || strcmp(dir, "/") == 0)
        return 0;   /* nothing to create */

    char upper_dir[PATH_MAX];
    snprintf(upper_dir, PATH_MAX, "%s%s", UFS_DATA->upper_dir, dir);

    /* mkdir -p */
    char path[PATH_MAX];
    snprintf(path, PATH_MAX, "%s", upper_dir);
    for (char *p = path + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(path, 0755) < 0 && errno != EEXIST)
                return -errno;
            *p = '/';
        }
    }
    if (mkdir(path, 0755) < 0 && errno != EEXIST)
        return -errno;
    return 0;
}

/*
 * Copy a file from lower_dir to upper_dir (Copy-on-Write).
 * Preserves permissions, ownership and timestamps.
 * Returns 0 on success, -errno on failure.
 */
static int cow_copy(const char *relpath)
{
    char lower[PATH_MAX], upper[PATH_MAX];
    build_path(lower, UFS_DATA->lower_dir, relpath);
    build_path(upper, UFS_DATA->upper_dir, relpath);

    ufs_log("CoW: copying %s -> %s", lower, upper);

    /* Ensure parent directory exists in upper */
    int rc = ensure_upper_dir(relpath);
    if (rc < 0) return rc;

    /* Open source */
    int src = open(lower, O_RDONLY);
    if (src < 0) return -errno;

    /* Stat source for permissions */
    struct stat st;
    if (fstat(src, &st) < 0) { close(src); return -errno; }

    /* Open destination */
    int dst = open(upper, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (dst < 0) { close(src); return -errno; }

    /* Copy contents */
    char buf[65536];
    ssize_t n;
    while ((n = read(src, buf, sizeof(buf))) > 0) {
        if (write(dst, buf, n) != n) {
            close(src); close(dst);
            return -EIO;
        }
    }
    close(src);

    /* Preserve ownership (best-effort, ignore error if not root) */
    if (fchown(dst, st.st_uid, st.st_gid) < 0) { /* ignore */ }

    close(dst);
    return 0;
}

/*
 * Ensure the file at relpath is in upper_dir (trigger CoW if necessary).
 * Returns 0 on success, -errno on failure.
 */
static int ensure_in_upper(const char *relpath)
{
    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, relpath);

    if (access(upper, F_OK) == 0)
        return 0;   /* already in upper */

    char lower[PATH_MAX];
    build_path(lower, UFS_DATA->lower_dir, relpath);
    if (access(lower, F_OK) != 0)
        return -ENOENT;

    return cow_copy(relpath);
}

/* ─────────────────────────── FUSE Operations ───────────────────────── */

/* getattr ------------------------------------------------------------ */
static int unionfs_getattr(const char *path, struct stat *stbuf,
                           struct fuse_file_info *fi)
{
    (void) fi;
    char resolved[PATH_MAX];
    int rc = resolve_path(path, resolved);
    if (rc < 0) return rc;

    if (lstat(resolved, stbuf) < 0) return -errno;
    return 0;
}

/* readdir ------------------------------------------------------------ */
/*
 * Merged directory listing:
 *   - Entries from upper_dir take precedence.
 *   - Whiteout files are hidden; the files they mask are also hidden.
 *   - Entries only in lower_dir (not whiteout-ed) are shown.
 */
static int unionfs_readdir(const char *path, void *buf,
                           fuse_fill_dir_t filler, off_t offset,
                           struct fuse_file_info *fi,
                           enum fuse_readdir_flags flags)
{
    (void) offset; (void) fi; (void) flags;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    char upper[PATH_MAX], lower[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);
    build_path(lower, UFS_DATA->lower_dir, path);

    /*
     * We collect all names seen so we don't duplicate,
     * and all whiteout-ed names so we can hide them.
     * Use a simple dynamic string array (good enough for a project).
     */
#define MAX_ENTRIES 4096
    char *seen[MAX_ENTRIES];
    char *whited[MAX_ENTRIES];
    int nseen = 0, nwhited = 0;

    /* Pass 1: scan upper_dir */
    DIR *dp = opendir(upper);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 ||
                strcmp(de->d_name, "..") == 0)
                continue;

            /* Is this a whiteout file? */
            if (strncmp(de->d_name, WH_PREFIX, WH_PFXLEN) == 0) {
                /* Record the real name that is hidden */
                if (nwhited < MAX_ENTRIES)
                    whited[nwhited++] = strdup(de->d_name + WH_PFXLEN);
                continue;
            }

            /* Regular entry from upper */
            struct stat st;
            char full[PATH_MAX * 2];
            snprintf(full, sizeof(full), "%s/%s", upper, de->d_name);
            lstat(full, &st);
            filler(buf, de->d_name, &st, 0, 0);

            if (nseen < MAX_ENTRIES)
                seen[nseen++] = strdup(de->d_name);
        }
        closedir(dp);
    }

    /* Pass 2: scan lower_dir */
    dp = opendir(lower);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 ||
                strcmp(de->d_name, "..") == 0)
                continue;

            /* Skip if whiteout-ed */
            int wo = 0;
            for (int i = 0; i < nwhited; i++) {
                if (strcmp(whited[i], de->d_name) == 0) { wo = 1; break; }
            }
            if (wo) continue;

            /* Skip if already seen (upper takes precedence) */
            int already = 0;
            for (int i = 0; i < nseen; i++) {
                if (strcmp(seen[i], de->d_name) == 0) { already = 1; break; }
            }
            if (already) continue;

            struct stat st;
            char full[PATH_MAX * 2];
            snprintf(full, sizeof(full), "%s/%s", lower, de->d_name);
            lstat(full, &st);
            filler(buf, de->d_name, &st, 0, 0);
        }
        closedir(dp);
    }

    /* Cleanup */
    for (int i = 0; i < nseen;   i++) free(seen[i]);
    for (int i = 0; i < nwhited; i++) free(whited[i]);

    return 0;
}

/* open --------------------------------------------------------------- */
static int unionfs_open(const char *path, struct fuse_file_info *fi)
{
    char resolved[PATH_MAX];
    int rc = resolve_path(path, resolved);
    if (rc < 0) return rc;

    /* If opening for writing and file is in lower_dir -> trigger CoW */
    if (fi->flags & (O_WRONLY | O_RDWR | O_APPEND | O_TRUNC)) {
        char upper[PATH_MAX];
        build_path(upper, UFS_DATA->upper_dir, path);
        if (access(upper, F_OK) != 0) {
            rc = cow_copy(path);
            if (rc < 0) return rc;
        }
        /* Open the upper copy - NOT the original resolved (lower) path */
        int fd = open(upper, fi->flags);
        if (fd < 0) return -errno;
        fi->fh = fd;
        return 0;
    }

    int fd = open(resolved, fi->flags);
    if (fd < 0) return -errno;

    fi->fh = fd;
    return 0;
}

/* read --------------------------------------------------------------- */
static int unionfs_read(const char *path, char *buf, size_t size,
                        off_t offset, struct fuse_file_info *fi)
{
    (void) path;
    ssize_t n = pread(fi->fh, buf, size, offset);
    if (n < 0) return -errno;
    return (int) n;
}

/* write -------------------------------------------------------------- */
static int unionfs_write(const char *path, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi)
{
    (void) path;
    ssize_t n = pwrite(fi->fh, buf, size, offset);
    if (n < 0) return -errno;
    return (int) n;
}

/* release ------------------------------------------------------------ */
static int unionfs_release(const char *path, struct fuse_file_info *fi)
{
    (void) path;
    close(fi->fh);
    return 0;
}

/* create ------------------------------------------------------------- */
static int unionfs_create(const char *path, mode_t mode,
                          struct fuse_file_info *fi)
{
    /* Ensure parent dirs exist in upper */
    int rc = ensure_upper_dir(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    /* Remove any whiteout that might exist */
    char wh[PATH_MAX];
    build_whiteout_path(wh, UFS_DATA->upper_dir, path);
    unlink(wh);     /* ignore errors */

    int fd = open(upper, fi->flags | O_CREAT, mode);
    if (fd < 0) return -errno;

    fi->fh = fd;
    return 0;
}

/* unlink ------------------------------------------------------------- */
static int unionfs_unlink(const char *path)
{
    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    char lower[PATH_MAX];
    build_path(lower, UFS_DATA->lower_dir, path);

    int in_upper = (access(upper, F_OK) == 0);
    int in_lower = (access(lower, F_OK) == 0);

    if (in_upper) {
        /* Remove from upper */
        if (unlink(upper) < 0) return -errno;
    }

    /* If it also (or only) exists in lower, create whiteout */
    if (in_lower) {
        int rc = ensure_upper_dir(path);
        if (rc < 0) return rc;

        char wh[PATH_MAX];
        build_whiteout_path(wh, UFS_DATA->upper_dir, path);
        int fd = open(wh, O_CREAT | O_WRONLY | O_TRUNC, 0000);
        if (fd < 0) return -errno;
        close(fd);
        ufs_log("unlink: created whiteout %s", wh);
    }

    if (!in_upper && !in_lower) return -ENOENT;
    return 0;
}

/* mkdir -------------------------------------------------------------- */
static int unionfs_mkdir(const char *path, mode_t mode)
{
    int rc = ensure_upper_dir(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    if (mkdir(upper, mode) < 0) return -errno;
    return 0;
}

/* rmdir -------------------------------------------------------------- */
static int unionfs_rmdir(const char *path)
{
    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    char lower[PATH_MAX];
    build_path(lower, UFS_DATA->lower_dir, path);

    int in_upper = (access(upper, F_OK) == 0);

    if (in_upper) {
        if (rmdir(upper) < 0) return -errno;
    }

    /* Create whiteout for lower-only directory */
    if (access(lower, F_OK) == 0) {
        int rc = ensure_upper_dir(path);
        if (rc < 0) return rc;
        char wh[PATH_MAX];
        build_whiteout_path(wh, UFS_DATA->upper_dir, path);
        int fd = open(wh, O_CREAT | O_WRONLY | O_TRUNC, 0000);
        if (fd < 0) return -errno;
        close(fd);
    }

    if (!in_upper && access(lower, F_OK) != 0) return -ENOENT;
    return 0;
}

/* truncate ----------------------------------------------------------- */
static int unionfs_truncate(const char *path, off_t size,
                            struct fuse_file_info *fi)
{
    if (fi && fi->fh) {
        if (ftruncate(fi->fh, size) < 0) return -errno;
        return 0;
    }

    /* CoW if needed */
    int rc = ensure_in_upper(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    if (truncate(upper, size) < 0) return -errno;
    return 0;
}

/* rename ------------------------------------------------------------- */
static int unionfs_rename(const char *from, const char *to,
                          unsigned int flags)
{
    (void) flags;

    /* Ensure 'from' is in upper (CoW if necessary) */
    int rc = ensure_in_upper(from);
    if (rc < 0) return rc;

    int rc2 = ensure_upper_dir(to);
    if (rc2 < 0) return rc2;

    char upper_from[PATH_MAX], upper_to[PATH_MAX];
    build_path(upper_from, UFS_DATA->upper_dir, from);
    build_path(upper_to,   UFS_DATA->upper_dir, to);

    if (rename(upper_from, upper_to) < 0) return -errno;

    /* If 'from' existed in lower, whiteout it */
    char lower_from[PATH_MAX];
    build_path(lower_from, UFS_DATA->lower_dir, from);
    if (access(lower_from, F_OK) == 0) {
        char wh[PATH_MAX];
        build_whiteout_path(wh, UFS_DATA->upper_dir, from);
        int fd = open(wh, O_CREAT | O_WRONLY | O_TRUNC, 0000);
        if (fd >= 0) close(fd);
    }

    return 0;
}

/* chmod -------------------------------------------------------------- */
static int unionfs_chmod(const char *path, mode_t mode,
                         struct fuse_file_info *fi)
{
    (void) fi;
    int rc = ensure_in_upper(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    if (chmod(upper, mode) < 0) return -errno;
    return 0;
}

/* chown -------------------------------------------------------------- */
static int unionfs_chown(const char *path, uid_t uid, gid_t gid,
                         struct fuse_file_info *fi)
{
    (void) fi;
    int rc = ensure_in_upper(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    if (lchown(upper, uid, gid) < 0) return -errno;
    return 0;
}

/* utimens ------------------------------------------------------------ */
static int unionfs_utimens(const char *path,
                           const struct timespec ts[2],
                           struct fuse_file_info *fi)
{
    (void) fi;
    int rc = ensure_in_upper(path);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, path);

    if (utimensat(AT_FDCWD, upper, ts, AT_SYMLINK_NOFOLLOW) < 0)
        return -errno;
    return 0;
}

/* symlink ------------------------------------------------------------ */
static int unionfs_symlink(const char *target, const char *linkpath)
{
    int rc = ensure_upper_dir(linkpath);
    if (rc < 0) return rc;

    char upper[PATH_MAX];
    build_path(upper, UFS_DATA->upper_dir, linkpath);

    if (symlink(target, upper) < 0) return -errno;
    return 0;
}

/* readlink ----------------------------------------------------------- */
static int unionfs_readlink(const char *path, char *buf, size_t size)
{
    char resolved[PATH_MAX];
    int rc = resolve_path(path, resolved);
    if (rc < 0) return rc;

    ssize_t n = readlink(resolved, buf, size - 1);
    if (n < 0) return -errno;
    buf[n] = '\0';
    return 0;
}

/* link --------------------------------------------------------------- */
static int unionfs_link(const char *from, const char *to)
{
    /* CoW the source */
    int rc = ensure_in_upper(from);
    if (rc < 0) return rc;

    rc = ensure_upper_dir(to);
    if (rc < 0) return rc;

    char upper_from[PATH_MAX], upper_to[PATH_MAX];
    build_path(upper_from, UFS_DATA->upper_dir, from);
    build_path(upper_to,   UFS_DATA->upper_dir, to);

    if (link(upper_from, upper_to) < 0) return -errno;
    return 0;
}

/* statfs ------------------------------------------------------------- */
static int unionfs_statfs(const char *path, struct statvfs *stbuf)
{
    (void) path;
    char upper[PATH_MAX];
    snprintf(upper, PATH_MAX, "%s", UFS_DATA->upper_dir);
    if (statvfs(upper, stbuf) < 0) return -errno;
    return 0;
}

/* flush -------------------------------------------------------------- */
static int unionfs_flush(const char *path, struct fuse_file_info *fi)
{
    (void) path;
    /* Duplicate fd and close the duplicate to flush */
    int fd = dup(fi->fh);
    if (fd < 0) return -errno;
    if (close(fd) < 0) return -errno;
    return 0;
}

/* fsync -------------------------------------------------------------- */
static int unionfs_fsync(const char *path, int datasync,
                         struct fuse_file_info *fi)
{
    (void) path;
    if (datasync)
        fdatasync(fi->fh);
    else
        fsync(fi->fh);
    return 0;
}

/* ─────────────────────────── Operations Table ──────────────────────── */

static struct fuse_operations unionfs_oper = {
    .getattr   = unionfs_getattr,
    .readdir   = unionfs_readdir,
    .open      = unionfs_open,
    .read      = unionfs_read,
    .write     = unionfs_write,
    .release   = unionfs_release,
    .create    = unionfs_create,
    .unlink    = unionfs_unlink,
    .mkdir     = unionfs_mkdir,
    .rmdir     = unionfs_rmdir,
    .truncate  = unionfs_truncate,
    .rename    = unionfs_rename,
    .chmod     = unionfs_chmod,
    .chown     = unionfs_chown,
    .utimens   = unionfs_utimens,
    .symlink   = unionfs_symlink,
    .readlink  = unionfs_readlink,
    .link      = unionfs_link,
    .statfs    = unionfs_statfs,
    .flush     = unionfs_flush,
    .fsync     = unionfs_fsync,
};

/* ─────────────────────────── main ──────────────────────────────────── */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s <lower_dir> <upper_dir> <mount_point> [fuse options]\n"
        "\n"
        "  lower_dir   – read-only base layer (source image)\n"
        "  upper_dir   – read-write top layer  (container layer)\n"
        "  mount_point – where the unified FS is mounted\n"
        "\n"
        "FUSE options (pass after mount_point):\n"
        "  -d          – debug mode (implies -f)\n"
        "  -f          – foreground\n"
        "  -s          – single-threaded\n",
        prog);
}

int main(int argc, char *argv[])
{
    if (argc < 4) {
        usage(argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    if (!state) { perror("calloc"); return 1; }

    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        perror("realpath");
        free(state);
        return 1;
    }

    /* Check debug flag */
    for (int i = 4; i < argc; i++)
        if (strcmp(argv[i], "-d") == 0) state->debug = 1;

    fprintf(stderr,
        "Mini-UnionFS starting:\n"
        "  lower  = %s\n"
        "  upper  = %s\n"
        "  mount  = %s\n",
        state->lower_dir, state->upper_dir, argv[3]);

    /*
     * Build a new argv for fuse_main:
     *   argv_fuse[0] = program name
     *   argv_fuse[1] = mount_point
     *   argv_fuse[2..] = remaining fuse options
     */
    int fuse_argc = argc - 2;           /* drop lower_dir and upper_dir */
    char **fuse_argv = malloc(sizeof(char *) * (fuse_argc + 1));
    if (!fuse_argv) { perror("malloc"); return 1; }

    fuse_argv[0] = argv[0];             /* program name */
    fuse_argv[1] = argv[3];             /* mount_point  */
    for (int i = 2; i < fuse_argc; i++)
        fuse_argv[i] = argv[i + 2];     /* extra fuse opts */
    fuse_argv[fuse_argc] = NULL;

    int ret = fuse_main(fuse_argc, fuse_argv, &unionfs_oper, state);

    free(fuse_argv);
    free(state->lower_dir);
    free(state->upper_dir);
    free(state);
    return ret;
}