/*
 * Writing into PS5 saves that use the transaction ("CoW") layout.
 *
 * Copyright (C) 2026 kerrdec97
 * GPL-3.0-or-later, see transfer_main.c and LICENSE.
 */
#ifndef COW_SAVE_H
#define COW_SAVE_H

#include <stdint.h>

typedef struct {
    char mnt[64];
    int mounted;      /* image is mounted on mnt */
    int handle;       /* value the mount call returned, needed to unmount */
    int64_t id;       /* transaction resource, -1 = none */
    int attached;     /* mnt is attached to the transaction resource */
} cow_save_t;

/* 1 = transaction layout, 0 = plain layout, -1 = not readable as a PS5 save.
 * The same header field the console's own sceFsSaveDataGetImageType tests. */
int cow_image(const char *img);

/* 0 = this firmware has every function needed and nothing from an earlier run
 * is still mounted. Check it before touching a working copy. */
int cow_ready(void);

/* Mount for writing inside a transaction. 0 = ok. On failure nothing stays mounted. */
int cow_begin(cow_save_t *s, const char *img);

/* Make the changes permanent and unmount. 0 = ok. */
int cow_commit(cow_save_t *s);

/* Drop the changes and unmount. Safe to call in any state. 0 = nothing left mounted. */
int cow_abort(cow_save_t *s);

/* Mount read-only, the way the console mounts it for the game; end with cow_abort. */
int cow_open_readonly(cow_save_t *s, const char *img);

#endif
