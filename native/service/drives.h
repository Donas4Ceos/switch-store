// Download destinations: console storage, USB drives and PS5 extra storage.
// Included by switchd.c; kept apart so host tests can build it on a PC.
#pragma once
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include "svc.h"

#ifndef DRIVE_MNT
#define DRIVE_MNT "/mnt"
#endif

typedef struct {
    char key[8];    /* "data", "usb0".."usb7", "ext0", "ext1" */
    char label[32];
    char root[64];
    char games[96]; /* where base games go */
    char work[96];  /* our own temporary folder, on the same drive */
} drive_t;

static const char* const DRIVE_KEYS[] = {"data", "usb0", "usb1", "usb2", "usb3", "usb4",
                                         "usb5", "usb6", "usb7", "ext1", "ext0"};
#define DRIVE_COUNT ((int)(sizeof DRIVE_KEYS / sizeof DRIVE_KEYS[0]))

/* Fill the paths of a known key. Returns 0, or -1 for anything else (keys come
   from the local API, so they never reach a path unchecked). */
static int drive_from_key(const char* key, drive_t* d) {
    memset(d, 0, sizeof *d);
    int known = 0;
    for (int i = 0; key && i < DRIVE_COUNT; i++)
        if (!strcmp(key, DRIVE_KEYS[i])) known = 1;
    if (!known) return -1;
    snprintf(d->key, sizeof d->key, "%s", key);
    if (!strcmp(key, "data")) {
        snprintf(d->label, sizeof d->label, "Console storage");
        snprintf(d->root, sizeof d->root, "/data");
        snprintf(d->games, sizeof d->games, "%s", EGL_ROMS);
        snprintf(d->work, sizeof d->work, "%s", DL_DIR);
        return 0;
    }
    snprintf(d->root, sizeof d->root, DRIVE_MNT "/%s", key);
    snprintf(d->work, sizeof d->work, "%s/.actionman", d->root);
    if (key[0] == 'u') {
        /* EglantinePS5 lists <usb>/games by itself */
        snprintf(d->label, sizeof d->label, "USB drive %d", key[3] - '0' + 1);
        snprintf(d->games, sizeof d->games, "%s/games", d->root);
    } else {
        snprintf(d->label, sizeof d->label, "%s", key[3] == '1' ? "M.2 SSD" : "Extended storage");
        snprintf(d->games, sizeof d->games, "%s/eglantineps5/roms", d->root);
    }
    return 0;
}

/* The PS5 keeps /mnt/usbN and /mnt/extN as plain folders when nothing is
   plugged in, so writing there would fill the system partition: only a folder
   on a device of its own is a drive (same test as FileDen's fs_places). */
static int drive_online(const drive_t* d) {
    if (!strcmp(d->key, "data")) return 1;
    struct stat st, mnt;
    if (stat(d->root, &st) != 0 || !S_ISDIR(st.st_mode) || stat(DRIVE_MNT, &mnt) != 0) return 0;
    return st.st_dev != mnt.st_dev;
}

/* Free/total bytes, or -1 when they cannot be read. */
static void drive_space(const drive_t* d, double* free_b, double* total_b) {
    *free_b = *total_b = -1;
    (void)d;
#ifndef SWITCHD_INPROC /* statvfs() crashes the native title runtime */
    struct statvfs v;
    if (statvfs(d->root, &v) != 0) return;
    *free_b = (double)v.f_bavail * (double)v.f_frsize;
    *total_b = (double)v.f_blocks * (double)v.f_frsize;
#endif
}

/* Bytes that must be free before writing `size` more: an archive is unpacked
   next to itself, so it needs its own size a second time. */
static double drive_bytes_needed(double size, double have, int is_archive) {
    return size - have + (is_archive ? size : 0);
}
