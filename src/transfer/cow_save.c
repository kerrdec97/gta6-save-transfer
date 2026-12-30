/*
 * Writing into PS5 saves that use the transaction ("CoW") layout.
 *
 * Copyright (C) 2026 kerrdec97
 * GPL-3.0-or-later, see transfer_main.c and LICENSE.
 *
 * Saves made by a game that asks for system blocks keep spare blocks, so that
 * a change only becomes permanent when a transaction is committed. Those
 * images are not written through the plain save mount here. The order below is
 * the one the console's own save code uses when it changes a file in a save:
 *   mount, create a transaction resource, attach the mount, write,
 *   commit, detach, unmount, destroy the resource
 * and, when something fails:
 *   cancel, detach, destroy, unmount.
 *
 * The functions are looked up at run time, so on a firmware that lacks one of
 * them only the saves with this layout are skipped.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dlfcn.h>
#include <sys/param.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <ps5/kernel.h>

#include "cow_save.h"
#include "chives_io.h"
#include "log.h"

#define COW_MOUNT_PARENT "/data/gta6-save-transfer"
#define COW_MOUNT_POINT  COW_MOUNT_PARENT "/mnt"
#define TXN_DEVICE       "/dev/transactionid.ctl"
#define TXN_COMMIT       0xc0287412UL
#define TXN_COMMIT_MODE  2                    /* the mode the console uses */
#define TXN_COMMIT_FW    0x05000000u          /* older firmware: sceFsTransactionCommit */
#define TXN_MOUNT_REFUSED 0x81900201u

typedef struct { uint8_t readonly; const char *budgetid; } cow_mount_opt_t;
typedef struct { uint8_t bytes[16]; } cow_umount_opt_t;

static int (*p_init_mount)(cow_mount_opt_t *, int);
static int (*p_mount)(cow_mount_opt_t *, const char *, const char *);
static int (*p_umount)(cow_umount_opt_t *, const char *, int, int);
static int (*p_create)(uint64_t, int, int64_t *);
static int (*p_attach)(int64_t, const char *);
static int (*p_detach)(int64_t);
static int (*p_destroy)(int64_t);
static int (*p_cancel)(int64_t, int);
static int (*p_commit_old)(int64_t, int);

static int cow_load(void) {
    static int state; /* 0 = not tried, 1 = ready, -1 = not available */
    if (state) return state > 0 ? 0 : -1;
    state = -1;
    void *lib = dlopen("libSceFsInternalForVsh.sprx", RTLD_LAZY);
    if (!lib) {
        garlic_log("[Transfer] libSceFsInternalForVsh.sprx not loaded\n");
        return -1;
    }
    const struct { void *slot; const char *name; } names[] = {
        { &p_init_mount, "sceFsTransactionSaveDataInitMountOpt" },
        { &p_mount,      "sceFsTransactionPprSaveDataMount" },
        { &p_umount,     "sceFsTransactionSaveDataUmount" },
        { &p_create,     "sceFsTransactionResourceCreateWithPid" },
        { &p_attach,     "sceFsTransactionResourceAttach" },
        { &p_detach,     "sceFsTransactionResourceDetach" },
        { &p_destroy,    "sceFsTransactionResourceDestroy" },
        { &p_cancel,     "sceFsTransactionCancel" },
        { &p_commit_old, "sceFsTransactionCommit" }, /* last: only for older firmware */
    };
    size_t count = sizeof(names) / sizeof(names[0]);
    if (kernel_get_fw_version() >= TXN_COMMIT_FW) count--;
    for (size_t i = 0; i < count; i++) {
        void *f = dlsym(lib, names[i].name);
        if (!f) {
            garlic_log("[Transfer] %s is not available on this firmware\n", names[i].name);
            return -1;
        }
        memcpy(names[i].slot, &f, sizeof(f));
    }
    state = 1;
    return 0;
}

int cow_image(const char *img) {
    chives_geometry_t g;
    if (chives_read_image(img, &g) != 0 || !g.has_fs_ext) return -1;
    return g.fs_ext != 0;
}

/* 1 = something is mounted on COW_MOUNT_POINT, 0 = nothing, -1 = unknown.
 * The SDK's statfs() is a bare system call: an error comes back as a positive
 * number, without errno. */
static int cow_point_in_use(void) {
    struct statfs here, parent;
    memset(&here, 0, sizeof(here));
    memset(&parent, 0, sizeof(parent));
    int a = statfs(COW_MOUNT_POINT, &here), b = statfs(COW_MOUNT_PARENT, &parent);
    if (a != 0 || b != 0 || !here.f_mntonname[0] || !parent.f_mntonname[0]) {
        garlic_log("[Transfer] Mount state of %s unknown (%d/%d)\n", COW_MOUNT_POINT, a, b);
        return -1;
    }
    return strcmp(here.f_mntonname, parent.f_mntonname) != 0;
}

int cow_ready(void) {
    if (cow_load() < 0) return -1;
    mkdir(COW_MOUNT_POINT, 0700);
    int used = cow_point_in_use();
    if (used == 1)
        garlic_log("[Transfer] %s is still mounted from before, restart the console\n",
                   COW_MOUNT_POINT);
    return used == 0 ? 0 : -1;
}

static int cow_mount(cow_save_t *s, const char *img, int readonly) {
    memset(s, 0, sizeof(*s));
    s->id = -1;
    s->handle = -1;
    if (cow_ready() < 0) return -1;
    snprintf(s->mnt, sizeof(s->mnt), "%s", COW_MOUNT_POINT);
    cow_mount_opt_t opt;
    memset(&opt, 0, sizeof(opt));
    int r = p_init_mount(&opt, 0);
    if (r < 0) {
        garlic_log("[Transfer] Transaction mount options failed (0x%x)\n", r);
        return -1;
    }
    opt.readonly = readonly ? 1 : 0;
    opt.budgetid = "system";
    r = p_mount(&opt, img, s->mnt);
    if (r < 0) {
        garlic_log("[Transfer] Transaction mount of %s failed (0x%x)\n", img, r);
        if ((uint32_t)r == TXN_MOUNT_REFUSED)
            garlic_log("[Transfer] The console refused it, or the game was stopped while saving. "
                       "Start that version, save, close it and try again.\n");
        return -1;
    }
    s->handle = r;
    s->mounted = 1;
    if (cow_point_in_use() != 1) {
        garlic_log("[Transfer] Transaction mount of %s is not there\n", img);
        cow_abort(s);
        return -1;
    }
    garlic_log("[Transfer] Transaction mount%s of %s (handle=%d)\n",
               readonly ? " (read-only)" : "", img, r);
    return 0;
}

static int cow_unmount(cow_save_t *s) {
    if (!s->mounted) return 0;
    cow_umount_opt_t opt;
    memset(&opt, 0, sizeof(opt));
    int r = p_umount(&opt, s->mnt, s->handle, 0);
    if (r < 0) {
        garlic_log("[Transfer] Transaction unmount failed (0x%x)\n", r);
        return -1;
    }
    s->mounted = 0;
    sync();
    return 0;
}

static int cow_detach(cow_save_t *s) {
    if (!s->attached) return 0;
    int r = p_detach(s->id);
    s->attached = 0;
    if (r < 0) garlic_log("[Transfer] Transaction detach failed (0x%x)\n", r);
    return r < 0 ? -1 : 0;
}

static void cow_destroy(cow_save_t *s) {
    if (s->id == -1) return;
    int r = p_destroy(s->id);
    if (r < 0) garlic_log("[Transfer] Transaction destroy failed (0x%x)\n", r);
    s->id = -1;
}

int cow_open_readonly(cow_save_t *s, const char *img) {
    return cow_mount(s, img, 1);
}

int cow_begin(cow_save_t *s, const char *img) {
    if (cow_mount(s, img, 0) < 0) return -1;
    int64_t id = -1;
    int r = p_create(0, getpid(), &id);
    if (r < 0 || id == -1) {
        garlic_log("[Transfer] Transaction create failed (0x%x)\n", r);
        cow_abort(s);
        return -1;
    }
    s->id = (int32_t)id; /* the console's own code keeps the low 32 bits only */
    r = p_attach(s->id, s->mnt);
    if (r < 0) {
        garlic_log("[Transfer] Transaction attach failed (0x%x)\n", r);
        cow_abort(s);
        return -1;
    }
    s->attached = 1;
    return 0;
}

/* Firmware 4.xx commits with sceFsTransactionCommit. From 5.00 on the console
 * uses a library function without a known name, so its request is made here.
 * EINPROGRESS counts as accepted, as it does in the console's library. */
static int cow_commit_request(int64_t id) {
    if (kernel_get_fw_version() < TXN_COMMIT_FW) {
        int r = p_commit_old(id, TXN_COMMIT_MODE);
        garlic_log("[Transfer] Transaction commit: ret=0x%x\n", r);
        return r < 0 ? -1 : 0;
    }
    uint32_t info[2] = {0, 0};
    struct {
        int64_t id;
        uint32_t mode, pad;
        uint32_t *info0, *info1;
        void *error;
    } arg = {id, TXN_COMMIT_MODE, 0, &info[0], &info[1], NULL};
    _Static_assert(sizeof(arg) == 0x28, "commit request size");
    int fd = open(TXN_DEVICE, O_RDONLY);
    if (fd < 0) {
        garlic_log("[Transfer] Opening %s failed (errno %d)\n", TXN_DEVICE, errno);
        return -1;
    }
    int r = ioctl(fd, TXN_COMMIT, &arg);
    int err = r < 0 ? errno : 0;
    close(fd);
    garlic_log("[Transfer] Transaction commit: ret=%d errno=%d info=%u/%u\n", r, err,
               info[0], info[1]);
    return err && err != EINPROGRESS ? -1 : 0;
}

int cow_commit(cow_save_t *s) {
    if (!s->mounted || !s->attached || cow_commit_request(s->id) < 0) {
        cow_abort(s);
        return -1;
    }
    int ok = cow_detach(s) == 0;
    if (cow_unmount(s) < 0) ok = 0;
    cow_destroy(s);
    return ok ? 0 : -1;
}

int cow_abort(cow_save_t *s) {
    if (s->attached) {
        int r = p_cancel(s->id, 0);
        if (r < 0) garlic_log("[Transfer] Transaction cancel failed (0x%x)\n", r);
        cow_detach(s);
    }
    cow_destroy(s);
    return cow_unmount(s);
}
