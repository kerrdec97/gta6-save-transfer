/*
 * GTA VI Save Transfer - one-shot PS5 payload
 * Copies GTA VI save data from PPSA38500 into the existing PPSA01547 save
 * of the same user on the same console. Built with TRANSFER_REVERSE it copies
 * the other way, from PPSA01547 into PPSA38500.
 *
 * Copyright (C) 2026 kerrdec97
 *
 * Built on the save engine of garlic-worker by earthonion
 * (https://github.com/earthonion/garlic-worker), GPL-3.0.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * How it works, per user and per save pair (source = the title copied from,
 * target = the title copied into):
 *   1. A copy of the source image is mounted and every file outside
 *      sce_sys/ is copied out to a staging folder, keeping owner and mode.
 *   2. The installed target image is backed up to BACKUP_ROOT.
 *   3. A copy of the target image is mounted, its files outside sce_sys/
 *      are replaced by the staged files, and every file is checked. A target
 *      with the transaction layout (cow_save.c) is written in a transaction,
 *      then mounted again and compared byte for byte.
 *   4. Only then is the finished copy written back over the installed
 *      target image (temporary file + rename).
 * Targets with the transaction layout go first and are all prepared before one
 * of them is replaced. If that fails, nothing changes for that user.
 * sce_sys/ of the target save (keystone, param.sfo, ...) is kept, so the
 * save keeps its own title, region keystone and account. Only the save's
 * description in param.sfo (MAINTITLE, SUBTITLE, DETAIL,
 * SAVEDATA_LIST_PARAM) is copied from the source save, so the game's load
 * menu shows the transferred progress.
 * The installed source save is only read.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <ps5/kernel.h>

#include "savedata.h"
#include "chives_io.h"
#include "cow_save.h"
#include "util.h"
#include "log.h"
#include "sqlite3.h"

#ifndef TRANSFER_VERSION
#define TRANSFER_VERSION "dev"
#endif

#ifdef TRANSFER_REVERSE
#define SRC_TITLE   "PPSA01547"
#define DST_TITLE   "PPSA38500"
#else
#define SRC_TITLE   "PPSA38500"
#define DST_TITLE   "PPSA01547"
#endif
#define WORK_ROOT   "/data/gta6-save-transfer"
#define STAGE_DIR   WORK_ROOT "/stage"
#define BACKUP_ROOT WORK_ROOT "/backup"
/* Images are mounted from the folder garlic-worker itself uses. */
#define IMAGE_DIR   "/data/save_files"

#define MAX_IMAGES  64
#define MAX_ENTRIES 4096

/* ── SDK imports ───────────────────────────────────────────────── */
int sceUserServiceInitialize(void *);

typedef struct { char unused[45]; char message[3075]; } notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

static void notify(const char *fmt, ...) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    va_list a;
    va_start(a, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, a);
    va_end(a);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    garlic_log("[Transfer] %s\n", req.message);
}

/* ── Save image discovery ──────────────────────────────────────── */
typedef struct {
    char name[256];
    char path[MAX_PATH_LEN];
} image_t;

static int ends_with(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

/* PS5 save images in savedata_prospero/<title>/: regular files whose first
 * byte is 0x02. System backups (sdimg_sce_bu_*), key companions and our own
 * temporary files are skipped. */
static int list_images(const char *dir, image_t *out, int max) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) && n < max) {
        if (ent->d_name[0] == '.') continue;
        if (ends_with(ent->d_name, ".bin") || ends_with(ent->d_name, ".gst_tmp")) continue;
        if (strncmp(ent->d_name, "sdimg_sce_bu_", 13) == 0) continue;
        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) continue;
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        uint8_t hdr = 0;
        int ok = pread(fd, &hdr, 1, 0) == 1 && hdr == 0x02;
        close(fd);
        if (!ok) continue;
        snprintf(out[n].name, sizeof(out[n].name), "%s", ent->d_name);
        snprintf(out[n].path, sizeof(out[n].path), "%s", path);
        n++;
    }
    closedir(d);
    return n;
}

/* ── Staged file list (owner/mode kept from the source save) ───── */
typedef struct {
    char rel[512];
    int is_dir;
    uid_t uid;
    gid_t gid;
    mode_t mode;
    off_t size;
} entry_t;

static entry_t g_entries[MAX_ENTRIES];
static int g_entry_count;

static int is_sce_sys(const char *rel) {
    return strncmp(rel, "sce_sys", 7) == 0 && (rel[7] == '/' || rel[7] == '\0');
}

/* Copy src_root/rel (a mounted save) into STAGE_DIR/rel, skipping sce_sys/. */
static int stage_tree(const char *src_root, const char *rel) {
    char src_dir[MAX_PATH_LEN], stage_dir[MAX_PATH_LEN];
    snprintf(src_dir, sizeof(src_dir), "%s%s%s", src_root, rel[0] ? "/" : "", rel);
    snprintf(stage_dir, sizeof(stage_dir), "%s%s%s", STAGE_DIR, rel[0] ? "/" : "", rel);
    DIR *d = opendir(src_dir);
    if (!d) {
        garlic_log("[Transfer] Cannot open %s (errno %d)\n", src_dir, errno);
        return -1;
    }
    int rc = 0;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char child[512];
        if (snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", ent->d_name) >=
            (int)sizeof(child)) {
            garlic_log("[Transfer] Path too long under %s\n", src_dir);
            rc = -1;
            break;
        }
        if (is_sce_sys(child)) continue;
        if (g_entry_count >= MAX_ENTRIES) {
            garlic_log("[Transfer] More than %d entries in the save\n", MAX_ENTRIES);
            rc = -1;
            break;
        }
        char sp[MAX_PATH_LEN], dp[MAX_PATH_LEN];
        snprintf(sp, sizeof(sp), "%s/%s", src_dir, ent->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", stage_dir, ent->d_name);
        struct stat st;
        if (lstat(sp, &st) < 0) {
            garlic_log("[Transfer] Cannot stat %s (errno %d)\n", sp, errno);
            rc = -1;
            break;
        }
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
            garlic_log("[Transfer] Unsupported entry type: %s\n", child);
            rc = -1;
            break;
        }
        entry_t *e = &g_entries[g_entry_count++];
        snprintf(e->rel, sizeof(e->rel), "%s", child);
        e->is_dir = S_ISDIR(st.st_mode);
        e->uid = st.st_uid;
        e->gid = st.st_gid;
        e->mode = st.st_mode & 07777;
        e->size = e->is_dir ? 0 : st.st_size;
        if (e->is_dir) {
            if (mkdir(dp, 0777) < 0 && errno != EEXIST) {
                garlic_log("[Transfer] mkdir %s failed (errno %d)\n", dp, errno);
                rc = -1;
                break;
            }
            rc = stage_tree(src_root, child);
            if (rc < 0) break;
        } else {
            int r = copy_file(sp, dp);
            struct stat out;
            if (r < 0 || stat(dp, &out) < 0 || out.st_size != st.st_size) {
                garlic_log("[Transfer] Staging %s failed (rc=%d errno=%d)\n", child, r, errno);
                rc = -1;
                break;
            }
        }
    }
    closedir(d);
    return rc;
}

/* Remove everything at the root of a mounted save except sce_sys/. */
static int clear_save_data(const char *mnt) {
    DIR *d = opendir(mnt);
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        if (is_sce_sys(ent->d_name)) continue;
        char p[MAX_PATH_LEN];
        snprintf(p, sizeof(p), "%s/%s", mnt, ent->d_name);
        struct stat st;
        if (lstat(p, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) delete_recursive(p);
        else unlink(p);
    }
    closedir(d);

    /* Check that only sce_sys/ is left. */
    d = opendir(mnt);
    if (!d) return -1;
    int left = 0;
    while ((ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        if (!is_sce_sys(ent->d_name)) {
            garlic_log("[Transfer] Could not remove %s from the target save\n", ent->d_name);
            left++;
        }
    }
    closedir(d);
    return left ? -1 : 0;
}

/* Copy the staged entries into the mounted target save and check them. */
static int install_staged(const char *mnt) {
    int owner_kept = 0, owner_error = 0;
    umask(0);
    for (int i = 0; i < g_entry_count; i++) {
        const entry_t *e = &g_entries[i];
        char sp[MAX_PATH_LEN], dp[MAX_PATH_LEN];
        snprintf(sp, sizeof(sp), "%s/%s", STAGE_DIR, e->rel);
        snprintf(dp, sizeof(dp), "%s/%s", mnt, e->rel);
        if (e->is_dir) {
            if (mkdir(dp, 0777) < 0 && errno != EEXIST) {
                garlic_log("[Transfer] mkdir %s failed (errno %d)\n", dp, errno);
                return -1;
            }
        } else {
            int r = copy_file(sp, dp);
            if (r < 0) {
                garlic_log("[Transfer] Writing %s failed (rc=%d errno=%d) - target save full?\n",
                           e->rel, r, errno);
                return -1;
            }
        }
        /* The SDK's chown() is a bare system call: an error comes back as a
         * positive number, without errno. v1.1.0 did not see such errors, so
         * they are logged and do not stop a transfer that worked before. */
        int owner = chown(dp, e->uid, e->gid);
        if (owner == 0) owner_kept++;
        else owner_error = owner;
        if (chmod(dp, e->mode) < 0) {
            garlic_log("[Transfer] Setting mode on %s failed (errno %d)\n", e->rel, errno);
            return -1;
        }
    }
    sync();
    garlic_log("[Transfer] Owner set on %d of %d entries%s", owner_kept, g_entry_count,
               owner_error ? "" : "\n");
    if (owner_error) garlic_log(" (last error %d)\n", owner_error);

    /* The PS5 kernel can drop directory entries without failing write(),
     * so check every entry after the copy. */
    for (int i = 0; i < g_entry_count; i++) {
        const entry_t *e = &g_entries[i];
        char dp[MAX_PATH_LEN];
        snprintf(dp, sizeof(dp), "%s/%s", mnt, e->rel);
        struct stat st;
        if (stat(dp, &st) < 0 || (!e->is_dir && st.st_size != e->size) ||
            (e->is_dir && !S_ISDIR(st.st_mode))) {
            garlic_log("[Transfer] Check failed for %s\n", e->rel);
            return -1;
        }
    }
    return 0;
}

static int same_content(const char *a, const char *b) {
    static uint8_t ba[65536], bb[65536];
    int fa = open(a, O_RDONLY), fb = open(b, O_RDONLY);
    int same = fa >= 0 && fb >= 0;
    while (same) {
        ssize_t na = read(fa, ba, sizeof(ba)), nb = read(fb, bb, sizeof(bb));
        if (na < 0 || na != nb || memcmp(ba, bb, (size_t)na)) same = 0;
        else if (na == 0) break;
    }
    if (fa >= 0) close(fa);
    if (fb >= 0) close(fb);
    return same;
}

static int count_entries(const char *root, const char *rel) {
    char dir[MAX_PATH_LEN];
    snprintf(dir, sizeof(dir), "%s%s%s", root, rel[0] ? "/" : "", rel);
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    struct dirent *ent;
    while (n >= 0 && (ent = readdir(d))) {
        if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
        char child[512], path[MAX_PATH_LEN];
        if (snprintf(child, sizeof(child), "%s%s%s", rel, rel[0] ? "/" : "", ent->d_name) >=
            (int)sizeof(child)) {
            n = -1;
            break;
        }
        if (is_sce_sys(child)) continue;
        n++;
        snprintf(path, sizeof(path), "%s/%s", root, child);
        struct stat st;
        if (lstat(path, &st) < 0) n = -1;
        else if (S_ISDIR(st.st_mode)) {
            int sub = count_entries(root, child);
            n = sub < 0 ? -1 : n + sub;
        }
    }
    closedir(d);
    return n;
}

/* A finished save, mounted again: exactly the staged entries, byte for byte. */
static int compare_with_stage(const char *mnt) {
    for (int i = 0; i < g_entry_count; i++) {
        const entry_t *e = &g_entries[i];
        char sp[MAX_PATH_LEN], dp[MAX_PATH_LEN];
        snprintf(sp, sizeof(sp), "%s/%s", STAGE_DIR, e->rel);
        snprintf(dp, sizeof(dp), "%s/%s", mnt, e->rel);
        struct stat st;
        if (lstat(dp, &st) < 0 || (e->is_dir ? !S_ISDIR(st.st_mode)
                                             : !S_ISREG(st.st_mode) || !same_content(sp, dp))) {
            garlic_log("[Transfer] %s is not in the finished save as it should be\n", e->rel);
            return -1;
        }
        /* A read-only mount may show files without their write bits. */
        if ((st.st_mode & 07777) != e->mode)
            garlic_log("[Transfer] Note: %s has mode %o in the finished save, set was %o\n", e->rel,
                       (unsigned)(st.st_mode & 07777), (unsigned)e->mode);
        if ((st.st_mode ^ e->mode) & 07555) return -1;
        if (st.st_uid != e->uid || st.st_gid != e->gid)
            garlic_log("[Transfer] Note: %s belongs to %d:%d, in the %s save to %d:%d\n", e->rel,
                       (int)st.st_uid, (int)st.st_gid, SRC_TITLE, (int)e->uid, (int)e->gid);
    }
    int n = count_entries(mnt, "");
    if (n != g_entry_count) {
        garlic_log("[Transfer] The finished save has %d entries, expected %d\n", n, g_entry_count);
        return -1;
    }
    garlic_log("[Transfer] The finished save was read back and matches (%d entries)\n", n);
    return 0;
}

/* ── Save description (param.sfo) ──────────────────────────────── */
/* The game's load menu shows each save's description from param.sfo, which
 * stays with the target save. These fields are copied from the source save;
 * title ID, account, directory, size and keys are never copied. */
static const char *const g_label_keys[] = {
    "MAINTITLE", "SUBTITLE", "DETAIL", "SAVEDATA_LIST_PARAM",
};

typedef struct {
    uint16_t key_off, fmt;
    uint32_t len, max_len, data_off;
} sfo_entry_t;

static uint8_t g_src_sfo[0x8000];
static int g_src_sfo_len;

/* Find a key; returns the entry index or -1. Checks every bound. */
static int sfo_find(const uint8_t *sfo, int size, const char *name, sfo_entry_t *out) {
    if (size < 20 || memcmp(sfo, "\0PSF", 4)) return -1;
    uint32_t keys, data, count;
    memcpy(&keys, sfo + 8, 4);
    memcpy(&data, sfo + 12, 4);
    memcpy(&count, sfo + 16, 4);
    if (count > (uint32_t)(size - 20) / 16 || keys < 20 + count * 16 || keys > data ||
        data > (uint32_t)size)
        return -1;
    for (uint32_t i = 0; i < count; i++) {
        sfo_entry_t e;
        const uint8_t *p = sfo + 20 + i * 16;
        memcpy(&e.key_off, p, 2);
        memcpy(&e.fmt, p + 2, 2);
        memcpy(&e.len, p + 4, 4);
        memcpy(&e.max_len, p + 8, 4);
        memcpy(&e.data_off, p + 12, 4);
        if (keys + e.key_off >= data || e.len > e.max_len ||
            (uint64_t)data + e.data_off + e.max_len > (uint64_t)size)
            return -1;
        const char *k = (const char *)sfo + keys + e.key_off;
        if (strnlen(k, data - keys - e.key_off) == data - keys - e.key_off) return -1;
        if (strcmp(k, name) == 0) {
            *out = e;
            return (int)i;
        }
    }
    return -1;
}

static void sfo_log_value(const char *label, const uint8_t *sfo, int size, const char *name) {
    sfo_entry_t e;
    if (sfo_find(sfo, size, name, &e) < 0) {
        garlic_log("[Transfer]   %s %s: (none)\n", label, name);
        return;
    }
    uint32_t data;
    memcpy(&data, sfo + 12, 4);
    const uint8_t *v = sfo + data + e.data_off;
    if (e.fmt == 0x0404 && e.len >= 4) {
        uint32_t n;
        memcpy(&n, v, 4);
        garlic_log("[Transfer]   %s %s: %u\n", label, name, n);
    } else {
        char text[200];
        uint32_t n = e.len < sizeof(text) - 1 ? e.len : sizeof(text) - 1;
        for (uint32_t i = 0; i < n; i++) text[i] = (v[i] >= 0x20 && v[i] < 0x7f) ? v[i] : (v[i] ? '?' : ' ');
        text[n] = 0;
        garlic_log("[Transfer]   %s %s: %s\n", label, name, text);
    }
}

/* Remember the source save's param.sfo while it is mounted. */
static void capture_source_sfo(const char *mnt) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", mnt);
    int from_blob = 0;
    g_src_sfo_len = read_effective_param_sfo(path, g_src_sfo, sizeof(g_src_sfo), &from_blob);
    if (g_src_sfo_len <= 0) {
        garlic_log("[Transfer] %s param.sfo not readable (%d)\n", SRC_TITLE, g_src_sfo_len);
        g_src_sfo_len = 0;
        return;
    }
    garlic_log("[Transfer] %s param.sfo %d bytes%s\n", SRC_TITLE, g_src_sfo_len,
               from_blob ? " (PS5PARAM)" : "");
    for (size_t i = 0; i < sizeof(g_label_keys) / sizeof(g_label_keys[0]); i++)
        sfo_log_value(SRC_TITLE, g_src_sfo, g_src_sfo_len, g_label_keys[i]);
}

/* Copy the description fields into the mounted target's param.sfo.
 * Only saves whose real param.sfo is the file in sce_sys/ are changed;
 * a save that keeps it in the PS5PARAM header is left as it was. */
static void copy_description(const char *mnt) {
    if (!g_src_sfo_len) return;
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/sce_sys/param.sfo", mnt);
    static uint8_t dst[0x8000];
    int from_blob = 0;
    int size = read_effective_param_sfo(path, dst, sizeof(dst), &from_blob);
    if (size <= 0) {
        garlic_log("[Transfer] %s param.sfo not readable (%d), description not copied\n",
                   DST_TITLE, size);
        return;
    }
    if (from_blob) {
        garlic_log("[Transfer] %s keeps param.sfo in PS5PARAM, description not copied\n",
                   DST_TITLE);
        return;
    }
    for (size_t i = 0; i < sizeof(g_label_keys) / sizeof(g_label_keys[0]); i++)
        sfo_log_value(DST_TITLE " before", dst, size, g_label_keys[i]);

    uint32_t src_data, dst_data;
    memcpy(&src_data, g_src_sfo + 12, 4);
    memcpy(&dst_data, dst + 12, 4);
    int changed = 0;
    for (size_t i = 0; i < sizeof(g_label_keys) / sizeof(g_label_keys[0]); i++) {
        sfo_entry_t s, d;
        if (sfo_find(g_src_sfo, g_src_sfo_len, g_label_keys[i], &s) < 0) continue;
        int di = sfo_find(dst, size, g_label_keys[i], &d);
        if (di < 0 || s.fmt != d.fmt || s.len > d.max_len) {
            garlic_log("[Transfer] %s does not fit, kept as it was\n", g_label_keys[i]);
            continue;
        }
        uint8_t *dv = dst + dst_data + d.data_off;
        memset(dv, 0, d.max_len);
        memcpy(dv, g_src_sfo + src_data + s.data_off, s.len);
        memcpy(dst + 20 + di * 16 + 4, &s.len, 4);
        changed = 1;
    }
    if (!changed) return;
    int fd = open(path, O_WRONLY);
    if (fd < 0 || pwrite(fd, dst, size, 0) != size || fsync(fd) < 0) {
        garlic_log("[Transfer] Writing %s param.sfo failed (errno %d)\n", DST_TITLE, errno);
        if (fd >= 0) close(fd);
        return;
    }
    close(fd);
    for (size_t i = 0; i < sizeof(g_label_keys) / sizeof(g_label_keys[0]); i++)
        sfo_log_value(DST_TITLE " after", dst, size, g_label_keys[i]);
}

/* ── Mounting ──────────────────────────────────────────────────── */
static void log_image(const char *label, const char *img) {
    struct stat st;
    uint8_t head[16] = {0};
    int fd = open(img, O_RDONLY);
    if (fd >= 0) {
        pread(fd, head, sizeof(head), 0);
        close(fd);
    }
    garlic_log("[Transfer] %s image %s size=%lld head=%02x%02x%02x%02x %02x%02x%02x%02x\n",
               label, img, stat(img, &st) == 0 ? (long long)st.st_size : -1LL,
               head[0], head[1], head[2], head[3], head[8], head[9], head[10], head[11]);
    chives_geometry_t g;
    if (chives_read_image(img, &g) == 0)
        garlic_log("[Transfer] %s geometry: version=%llu block=%u blocks=%llu fs_ext=%u mode=0x%x\n",
                   label, (unsigned long long)g.version, g.block_size_bytes,
                   (unsigned long long)g.block_count, g.fs_ext, g.mode_raw);
    else
        garlic_log("[Transfer] %s geometry: header not recognised\n", label);
}

/* Copy an installed image into IMAGE_DIR. */
static int copy_image(const char *label, const image_t *img, char *work, size_t work_sz) {
    mkdir(IMAGE_DIR, 0777);
    snprintf(work, work_sz, "%s/_work_%s", IMAGE_DIR, img->name);
    if (copy_file(img->path, work) < 0) {
        garlic_log("[Transfer] Copying %s image failed (errno %d)\n", label, errno);
        unlink(work);
        work[0] = 0;
        return -1;
    }
    chmod(work, 0755);
    log_image(label, work);
    return 0;
}

/* Mount a copy of an installed image, the same way garlic-worker does
 * (PS5PARAM read first, then save_mount). If that fails, try once more under
 * the plain image name and a second mount point. */
static int mount_copy(const char *label, const image_t *img, char *work, size_t work_sz) {
    if (copy_image(label, img, work, work_sz) < 0) return -1;
    save_set_mount_point(0);
    ps5param_capture_for_image(work);
    int r = save_mount(work);
    if (r == 0) return 0;
    garlic_log("[Transfer] %s mount attempt 1 failed (0x%x)\n", label, r);

    char alt[MAX_PATH_LEN];
    snprintf(alt, sizeof(alt), "%s/%s", IMAGE_DIR, img->name);
    if (rename(work, alt) < 0) {
        garlic_log("[Transfer] Renaming %s failed (errno %d)\n", work, errno);
        unlink(work);
        work[0] = 0;
        return -1;
    }
    snprintf(work, work_sz, "%s", alt);
    save_set_mount_point(1);
    ps5param_capture_for_image(work);
    r = save_mount(work);
    if (r == 0) return 0;
    garlic_log("[Transfer] %s mount attempt 2 failed (0x%x)\n", label, r);
    save_set_mount_point(0);
    unlink(work);
    work[0] = 0;
    return -1;
}

static void unmount_copy(char *work) {
    if (save_is_mounted()) save_unmount();
    save_set_mount_point(0);
    if (work[0]) unlink(work);
    work[0] = 0;
}

/* ── One save pair ─────────────────────────────────────────────── */
static void timestamp(char *out, size_t n) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(out, n, "%Y%m%d-%H%M%S", &tmv);
}

/* Put the staged files into a copy of the target save. The finished copy is
 * left in work, unmounted. */
static int write_plain_target(const image_t *dst, char *work, size_t work_sz) {
    if (mount_copy(DST_TITLE, dst, work, work_sz) != 0) {
        garlic_log("[Transfer] Mounting the %s save failed\n", DST_TITLE);
        return -1;
    }
    const char *mnt = save_get_mount_point();
    int ok = clear_save_data(mnt) == 0 && install_staged(mnt) == 0;
    if (ok) copy_description(mnt);
    if (save_unmount() != 0) ok = 0;
    return ok ? 0 : -1;
}

/* The same for a save with the transaction layout. Its param.sfo is kept in
 * the image header, so its description stays as it was. */
static int write_cow_target(const image_t *dst, char *work, size_t work_sz) {
    cow_save_t save;
    if (cow_ready() < 0 || copy_image(DST_TITLE, dst, work, work_sz) < 0 ||
        cow_begin(&save, work) < 0) {
        garlic_log("[Transfer] Mounting the %s save failed\n", DST_TITLE);
        return -1;
    }
    if (clear_save_data(save.mnt) < 0 || install_staged(save.mnt) < 0) {
        cow_abort(&save);
        return -1;
    }
    if (cow_commit(&save) < 0) return -1;
    if (cow_open_readonly(&save, work) < 0) return -1;
    int ok = compare_with_stage(save.mnt) == 0;
    if (cow_abort(&save) < 0) ok = 0;
    return ok ? 0 : -1;
}

static void temp_name(const image_t *dst, char *out, size_t n) {
    snprintf(out, n, "%s.gst_tmp", dst->path);
}

/* Steps 1 to 3 and the temporary file of step 4. The installed target save is
 * still untouched afterwards; install_pair() replaces it. */
static int prepare_pair(const char *uid, const image_t *src, const image_t *dst, int cow) {
    char work[MAX_PATH_LEN] = {0};
    int rc = -1;

    garlic_log("[Transfer] User %s: %s/%s -> %s/%s\n", uid, SRC_TITLE, src->name,
               DST_TITLE, dst->name);

    struct stat dst_st;
    if (stat(dst->path, &dst_st) < 0) {
        garlic_log("[Transfer] Target image vanished: %s\n", dst->path);
        return -1;
    }
    if (cow < 0) {
        garlic_log("[Transfer] Layout of %s not recognised, save left as it is\n", dst->path);
        return -1;
    }

    /* 1. Mount a copy of the source save and stage its data. */
    delete_recursive(STAGE_DIR);
    mkdir_p(STAGE_DIR);
    g_entry_count = 0;
    g_src_sfo_len = 0;
    if (mount_copy(SRC_TITLE, src, work, sizeof(work)) != 0) {
        garlic_log("[Transfer] Mounting the %s save failed\n", SRC_TITLE);
        goto out;
    }
    int staged = stage_tree(save_get_mount_point(), "");
    capture_source_sfo(save_get_mount_point());
    unmount_copy(work);
    if (staged < 0) goto out;
    int files = 0;
    for (int i = 0; i < g_entry_count; i++) files += !g_entries[i].is_dir;
    if (!files) {
        garlic_log("[Transfer] The %s save has no game data outside sce_sys/\n", SRC_TITLE);
        goto out;
    }
    garlic_log("[Transfer] Staged %d entries (%d files)\n", g_entry_count, files);

    /* 2. Back up the installed target image before anything changes it. */
    char ts[32], backup_dir[MAX_PATH_LEN], backup[MAX_PATH_LEN];
    timestamp(ts, sizeof(ts));
    snprintf(backup_dir, sizeof(backup_dir), "%s/%s/%s", BACKUP_ROOT, uid, DST_TITLE);
    mkdir_p(backup_dir);
    snprintf(backup, sizeof(backup), "%s/%s_%s", backup_dir, ts, dst->name);
    if (copy_file(dst->path, backup) < 0) {
        garlic_log("[Transfer] Backup to %s failed (errno %d)\n", backup, errno);
        goto out;
    }
    garlic_log("[Transfer] Backup: %s\n", backup);

    /* 3. Mount a copy of the target save and replace its data. */
    if ((cow ? write_cow_target(dst, work, sizeof(work))
             : write_plain_target(dst, work, sizeof(work))) < 0)
        goto out;

    /* 4. Write the finished image back: temporary file, then rename. */
    char tmp[MAX_PATH_LEN];
    temp_name(dst, tmp, sizeof(tmp));
    struct stat work_st, tmp_st;
    if (stat(work, &work_st) < 0 || copy_file(work, tmp) < 0 ||
        stat(tmp, &tmp_st) < 0 || tmp_st.st_size != work_st.st_size) {
        garlic_log("[Transfer] Writing %s failed (errno %d)\n", tmp, errno);
        unlink(tmp);
        goto out;
    }
    int owner = chown(tmp, dst_st.st_uid, dst_st.st_gid);
    if (owner != 0) garlic_log("[Transfer] Setting the owner of %s failed (%d)\n", tmp, owner);
    chmod(tmp, dst_st.st_mode & 07777);
    rc = 0;

out:
    unmount_copy(work);
    delete_recursive(STAGE_DIR);
    return rc;
}

static int install_pair(const image_t *dst) {
    char tmp[MAX_PATH_LEN];
    temp_name(dst, tmp, sizeof(tmp));
    if (rename(tmp, dst->path) < 0) {
        garlic_log("[Transfer] Replacing %s failed (errno %d)\n", dst->path, errno);
        unlink(tmp);
        return -1;
    }
    sync();
    garlic_log("[Transfer] Done: %s\n", dst->path);
    return 0;
}

/* ── Console save list (savedata.db) ───────────────────────────── */
/* GTA VI's load menu lists manual saves from the console's save database,
 * not from the save images, so the target's rows are given the source
 * rows' description, list value and date. Nothing else in a row changes. */
static char g_done_src[MAX_IMAGES][256], g_done_dst[MAX_IMAGES][256];
static int g_done_count;

static void log_db_row(sqlite3 *db, const char *title, const char *dir) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db,
            "SELECT sub_title, user_param, mtime FROM savedata WHERE title_id=?1 AND dir_name=?2",
            -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(st, 1, title, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, dir, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW)
        garlic_log("[Transfer]   db %s/%s: \"%s\" param=%lld %s\n", title, dir,
                   sqlite3_column_text(st, 0) ? (const char *)sqlite3_column_text(st, 0) : "",
                   (long long)sqlite3_column_int64(st, 1),
                   sqlite3_column_text(st, 2) ? (const char *)sqlite3_column_text(st, 2) : "");
    else
        garlic_log("[Transfer]   db %s/%s: no row\n", title, dir);
    sqlite3_finalize(st);
}

static void update_save_list(const char *uid) {
    if (!g_done_count) return;
    char db_path[MAX_PATH_LEN];
    snprintf(db_path, sizeof(db_path), "/system_data/savedata_prospero/%s/db/user/savedata.db", uid);
    struct stat st;
    if (stat(db_path, &st) < 0) {
        garlic_log("[Transfer] No save list database at %s\n", db_path);
        return;
    }

    char ts[32], backup_dir[MAX_PATH_LEN], backup[MAX_PATH_LEN];
    timestamp(ts, sizeof(ts));
    snprintf(backup_dir, sizeof(backup_dir), "%s/%s/db", BACKUP_ROOT, uid);
    mkdir_p(backup_dir);
    snprintf(backup, sizeof(backup), "%s/%s_savedata.db", backup_dir, ts);
    if (copy_file(db_path, backup) < 0) {
        garlic_log("[Transfer] Backing up %s failed (errno %d), save list not changed\n",
                   db_path, errno);
        return;
    }
    garlic_log("[Transfer] Save list backup: %s\n", backup);

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(db_path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        garlic_log("[Transfer] Opening %s failed: %s\n", db_path, db ? sqlite3_errmsg(db) : "?");
        if (db) sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 5000);
    sqlite3_stmt *up = NULL;
    if (sqlite3_prepare_v2(db,
            "UPDATE savedata SET "
            "sub_title=(SELECT sub_title FROM savedata WHERE title_id=?1 AND dir_name=?3),"
            "detail=(SELECT detail FROM savedata WHERE title_id=?1 AND dir_name=?3),"
            "user_param=(SELECT user_param FROM savedata WHERE title_id=?1 AND dir_name=?3),"
            "mtime=(SELECT mtime FROM savedata WHERE title_id=?1 AND dir_name=?3) "
            "WHERE title_id=?2 AND dir_name=?4 AND "
            "EXISTS (SELECT 1 FROM savedata WHERE title_id=?1 AND dir_name=?3)",
            -1, &up, NULL) != SQLITE_OK) {
        garlic_log("[Transfer] Save list update not prepared: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        return;
    }
    int updated = 0;
    sqlite3_exec(db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
    for (int i = 0; i < g_done_count; i++) {
        /* Rows are keyed by the save's directory name, which is the image
         * name without "sdimg_". Try that first, then the full names. */
        const char *src_full = g_done_src[i], *dst_full = g_done_dst[i];
        const char *src_dir = strncmp(src_full, "sdimg_", 6) ? src_full : src_full + 6;
        const char *dst_dir = strncmp(dst_full, "sdimg_", 6) ? dst_full : dst_full + 6;
        log_db_row(db, SRC_TITLE, src_dir);
        log_db_row(db, DST_TITLE, dst_dir);
        for (int n = 0; n < 2; n++) {
            const char *a = n ? src_full : src_dir, *b = n ? dst_full : dst_dir;
            if (n == 1 && a == src_dir && b == dst_dir) break;
            sqlite3_reset(up);
            sqlite3_bind_text(up, 1, SRC_TITLE, -1, SQLITE_STATIC);
            sqlite3_bind_text(up, 2, DST_TITLE, -1, SQLITE_STATIC);
            sqlite3_bind_text(up, 3, a, -1, SQLITE_STATIC);
            sqlite3_bind_text(up, 4, b, -1, SQLITE_STATIC);
            if (sqlite3_step(up) != SQLITE_DONE) {
                garlic_log("[Transfer] Save list update for %s failed: %s\n", b,
                           sqlite3_errmsg(db));
                continue;
            }
            if (sqlite3_changes(db) > 0) {
                updated++;
                log_db_row(db, DST_TITLE, b);
                break;
            }
        }
    }
    sqlite3_finalize(up);
    if (sqlite3_exec(db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
        garlic_log("[Transfer] Save list commit failed: %s\n", sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        updated = 0;
    }
    sqlite3_close(db);
    garlic_log("[Transfer] Save list: %d of %d entries updated\n", updated, g_done_count);
}

/* ── Per user ──────────────────────────────────────────────────── */
static image_t g_src[MAX_IMAGES], g_dst[MAX_IMAGES];

static void note_done(const image_t *src, const image_t *dst, int *done) {
    (*done)++;
    if (g_done_count < MAX_IMAGES) {
        snprintf(g_done_src[g_done_count], sizeof(g_done_src[0]), "%s", src->name);
        snprintf(g_done_dst[g_done_count], sizeof(g_done_dst[0]), "%s", dst->name);
        g_done_count++;
    }
}

typedef struct { const image_t *src, *dst; int cow; } pair_t;

/* Transaction-layout targets first: all of them are prepared, then all are
 * installed. If one cannot be prepared nothing is changed for this user, so
 * that the player save and the manual saves stay from the same version.
 * Plain targets follow one by one. */
static void transfer_pairs(const char *uid, pair_t *p, int n, int *done, int *failed) {
    int bad = 0;
    for (int i = 0; i < n; i++) p[i].cow = cow_image(p[i].dst->path);
    for (int i = 0; i < n && !bad; i++)
        if (p[i].cow == 1 && prepare_pair(uid, p[i].src, p[i].dst, 1) != 0) bad = 1;
    if (bad) {
        for (int i = 0; i < n; i++) { /* also what a killed run left behind */
            char tmp[MAX_PATH_LEN];
            temp_name(p[i].dst, tmp, sizeof(tmp));
            if (p[i].cow == 1) unlink(tmp);
        }
        garlic_log("[Transfer] User %s: a save could not be prepared, nothing was changed\n", uid);
        (*failed) += n;
        return;
    }
    for (int i = 0; i < n; i++) {
        if (p[i].cow != 1) continue;
        if (install_pair(p[i].dst) == 0) note_done(p[i].src, p[i].dst, done);
        else (*failed)++;
    }
    for (int i = 0; i < n; i++) {
        if (p[i].cow == 1) continue;
        if (prepare_pair(uid, p[i].src, p[i].dst, p[i].cow) == 0 && install_pair(p[i].dst) == 0)
            note_done(p[i].src, p[i].dst, done);
        else (*failed)++;
    }
}

static void transfer_user(const char *uid, int *done, int *failed, int *users) {
    char src_dir[MAX_PATH_LEN], dst_dir[MAX_PATH_LEN];
    snprintf(src_dir, sizeof(src_dir), "/user/home/%s/savedata_prospero/%s", uid, SRC_TITLE);
    snprintf(dst_dir, sizeof(dst_dir), "/user/home/%s/savedata_prospero/%s", uid, DST_TITLE);
    int ns = list_images(src_dir, g_src, MAX_IMAGES);
    int nd = list_images(dst_dir, g_dst, MAX_IMAGES);
    if (ns <= 0 && nd <= 0) return;
    if (ns <= 0) {
        garlic_log("[Transfer] User %s: no %s save, skipped\n", uid, SRC_TITLE);
        return;
    }
    if (nd <= 0) {
        notify("User %s has no %s save yet. Start that version once and save, then run this again.",
               uid, DST_TITLE);
        (*failed)++;
        return;
    }
    (*users)++;
    g_done_count = 0;

    /* Pair saves with the same name. If that leaves exactly one save on each
     * side, pair those two. */
    int dst_used[MAX_IMAGES] = {0}, src_used[MAX_IMAGES] = {0}, pairs = 0;
    static pair_t pair[MAX_IMAGES];
    for (int i = 0; i < ns; i++) {
        for (int j = 0; j < nd; j++) {
            if (!dst_used[j] && strcmp(g_src[i].name, g_dst[j].name) == 0) {
                src_used[i] = dst_used[j] = 1;
                pair[pairs++] = (pair_t){&g_src[i], &g_dst[j], 0};
                break;
            }
        }
    }
    int si = -1, di = -1, src_left = 0, dst_left = 0;
    for (int i = 0; i < ns; i++) if (!src_used[i]) { src_left++; si = i; }
    for (int j = 0; j < nd; j++) if (!dst_used[j]) { dst_left++; di = j; }
    int last_pair = src_left == 1 && dst_left == 1;
    if (last_pair) pair[pairs++] = (pair_t){&g_src[si], &g_dst[di], 0};
    transfer_pairs(uid, pair, pairs, done, failed);
    if (!last_pair && src_left) {
        for (int i = 0; i < ns; i++)
            if (!src_used[i])
                garlic_log("[Transfer] User %s: no matching %s save for %s, skipped\n",
                           uid, DST_TITLE, g_src[i].name);
        notify("%d %s save(s) had no matching %s save. See %s/log.txt",
               src_left, SRC_TITLE, DST_TITLE, WORK_ROOT);
    }
    update_save_list(uid);
}

/* ── Main ──────────────────────────────────────────────────────── */
int main(void) {
    syscall(SYS_thr_set_name, -1, "gta6-save-transfer.elf");
    sceUserServiceInitialize(0);
    signal(SIGPIPE, SIG_IGN);

    /* Root credentials so /user/home and /dev/pfsmgr can be used. */
    pid_t pid = getpid();
    kernel_set_ucred_authid(pid, 0x4800000000000010ULL);
    uint8_t caps[16];
    if (kernel_get_ucred_caps(pid, caps) == 0) {
        caps[7] |= 0x40;
        kernel_set_ucred_caps(pid, caps);
    }
    setuid(0);

    mkdir_p(WORK_ROOT);
    mkdir(IMAGE_DIR, 0777);
    mkdir_p(BACKUP_ROOT);
    log_init();
    garlic_log("\n[Transfer] GTA VI Save Transfer %s (%s -> %s)\n", TRANSFER_VERSION,
               SRC_TITLE, DST_TITLE);
    garlic_log("[Transfer] Save engine: garlic-worker by earthonion (GPL-3.0)\n");
    garlic_log("[Transfer] Firmware 0x%08x\n", kernel_get_fw_version());

    savedata_init();
    notify("GTA VI Save Transfer: copying %s saves into %s. Keep GTA VI closed.",
           SRC_TITLE, DST_TITLE);

    int done = 0, failed = 0, users = 0;
    DIR *home = opendir("/user/home");
    if (!home) {
        notify("GTA VI Save Transfer: cannot read /user/home (errno %d)", errno);
        log_flush();
        return 1;
    }
    struct dirent *ue;
    while ((ue = readdir(home))) {
        if (ue->d_name[0] == '.') continue;
        transfer_user(ue->d_name, &done, &failed, &users);
    }
    closedir(home);

    if (!done && !failed && !users)
        notify("GTA VI Save Transfer: no user has both a %s and a %s save.", SRC_TITLE, DST_TITLE);
    else if (failed)
        notify("GTA VI Save Transfer: %d done, %d not transferred. Log: %s/log.txt", done, failed,
               WORK_ROOT);
    else
        notify("GTA VI Save Transfer: %d save(s) transferred. Backups in %s", done, BACKUP_ROOT);

    log_flush();
    return failed ? 1 : 0;
}
