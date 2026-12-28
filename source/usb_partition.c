// Lists the partitions (MBR, GPT, or none) of the USB drives with their sector size and file system, and mounts one.
// Looking at a partition only reads from it. libfat may write to a partition when it mounts or unmounts it (free space
// record), so only the one that's used gets mounted.
// No WHBLogConsoleDraw() here: neither the plugin nor the launcher has an OSScreen console (calling it crashed both).
// Same file in the plugin and the launcher.
#include "usb_partition.h"
#include "ntfs.h"
#include "ntfs_dev.h"
#include "usb_disc.h"
#include <fat.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <whb/log.h>

#define BUF_SIZE 4096 // largest sector size libfat supports

static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t) le32(p + 4) << 32; }

// "Microsoft basic data" partition type GUID EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, as stored on disk
// (first three fields little-endian). Windows uses it for FAT32, exFAT and NTFS partitions on GPT disks.
static const uint8_t GPT_BASIC_DATA[16] = {0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                                           0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};

static bool readSectors(uint32_t sector, uint32_t count, uint8_t *buf) {
    return UsbLdr_usb_disc_interface.readSectors(sector, count, buf);
}

static void setLabel(UsbPartition *p, const uint8_t *raw) { // 11 characters, padded with spaces
    char s[12];
    int n = 0;
    for (int i = 0; i < 11 && raw[i]; i++) s[n++] = raw[i] >= 0x20 && raw[i] < 0x7F ? (char) raw[i] : '?';
    while (n && s[n - 1] == ' ') n--;
    s[n] = 0;
    strcpy(p->label, strcmp(s, "NO NAME") ? s : "");
}

// Fills in what a boot sector says. Returns false if it isn't one, or if it's made for another sector size.
static bool identify(const uint8_t *b, UsbPartition *p) {
    const uint32_t ss = p->sectorSize, spc = b[13];
    if (b[510] != 0x55 || b[511] != 0xAA) return false;
    if (memcmp(b + 3, "EXFAT   ", 8) == 0) {
        if (b[108] > 12 || 1u << b[108] != ss) return false;
        p->fs    = USB_FS_EXFAT;
        p->total = le64(b + 72);
        return true;
    }
    if (le16(b + 11) != ss) return false;
    if (memcmp(b + 3, "NTFS    ", 8) == 0) {
        p->fs     = USB_FS_NTFS;
        p->total  = le64(b + 40);
        p->serial = le32(b + 0x48);
        return true;
    }
    if ((b[0] != 0xEB && b[0] != 0xE9) || !spc || (spc & (spc - 1)) || !le16(b + 14) || b[16] < 1 || b[16] > 2) return false;
    const bool fat32 = le16(b + 22) == 0;
    p->fs     = USB_FS_FAT;
    p->total  = le16(b + 19) ? le16(b + 19) : le32(b + 32);
    p->serial = le32(b + (fat32 ? 0x43 : 0x27));
    setLabel(p, b + (fat32 ? 0x47 : 0x2B));
    return true;
}

typedef struct { uint32_t fat, data, spc, ss, clusters; } Geometry;

// Looks for a folder by its short name in the directory at cluster. Returns its first cluster, or 0. With label, also
// takes the volume label: Windows keeps the real one in the root directory, not in the boot sector.
static uint32_t findFolder(const Geometry *g, uint32_t cluster, const char *name, UsbPartition *label, uint8_t *buf) {
    uint32_t found = 0;
    for (int n = 0; n < 256 && cluster >= 2 && cluster - 2 < g->clusters; n++) {
        uint32_t sector = g->data + (cluster - 2) * g->spc, step = BUF_SIZE / g->ss;
        if (step > g->spc) step = g->spc;
        for (uint32_t s = 0; s < g->spc; s += step) {
            if (!readSectors(sector + s, step, buf)) return found;
            for (const uint8_t *e = buf; e < buf + step * g->ss; e += 32) {
                if (!e[0]) return found; // end of the directory
                if (e[0] == 0xE5 || (e[11] & 0x3F) == 0x0F) continue; // deleted, or part of a long name
                if (e[11] & 0x08) {
                    if (label) setLabel(label, e);
                } else if ((e[11] & 0x10) && !memcmp(e, name, 11)) {
                    found = le16(e + 26) | (le16(e + 20) & 0x0FFF) << 16;
                    if (!label) return found;
                }
            }
        }
        if (!readSectors(g->fat + cluster / (g->ss / 4), 1, buf)) return found;
        cluster = le32(buf + cluster % (g->ss / 4) * 4) & 0x0FFFFFFF;
    }
    return found;
}

bool usbUsable(const UsbPartition *p) { return p->fs == USB_FS_FAT || p->fs == USB_FS_NTFS; }

static void lookInside(UsbPartition *p, uint8_t *buf) { // buf: its boot sector
    if (p->fs == USB_FS_NTFS) { // never written to, so it can simply be opened
        NtfsVolume *v = ntfsOpenVolume(usbDiscRead, p->start, p->sectorSize, 0);
        NtfsEntry e;
        char label[128];
        if (!v) { // damaged, or something ntfs.c doesn't know
            p->fs = USB_FS_OTHER;
            return;
        }
        ntfsLabel(v, label, sizeof label);
        snprintf(p->label, sizeof p->label, "%.*s", (int) sizeof p->label - 1, label);
        for (int i = (int) strlen(p->label); i && (p->label[i - 1] & 0xC0) == 0x80;) p->label[--i] = 0; // no half character
        if (p->label[0] && (p->label[strlen(p->label) - 1] & 0x80)) p->label[strlen(p->label) - 1] = 0;
        p->hasGames = ntfsFind(v, "wiiu/games", &e) == 0 && e.isDir;
        ntfsCloseVolume(v);
        return;
    }
    if (p->fs != USB_FS_FAT || le16(buf + 22) || le16(buf + 17)) return; // FAT12/16 keeps its root directory elsewhere
    Geometry g;
    const uint32_t root = le32(buf + 44), used = le16(buf + 14) + buf[16] * le32(buf + 36);
    g.ss       = p->sectorSize;
    g.spc      = buf[13];
    g.fat      = p->start + le16(buf + 14);
    g.data     = p->start + used;
    g.clusters = p->total > used ? (uint32_t) (p->total - used) / g.spc : 0;
    uint32_t wiiu = findFolder(&g, root, "WIIU       ", p, buf);
    p->hasGames   = wiiu && findFolder(&g, wiiu, "GAMES      ", NULL, buf);
}

typedef struct {
    UsbPartition *out;
    int max, n, known; // known: how many have a file system that fits the sector size
    const char *device;
    uint32_t ss;
    uint8_t *buf, *boot;
} List;

static void add(List *l, uint32_t start, uint64_t total, int number) {
    if (l->n >= l->max) return;
    UsbPartition *p = &l->out[l->n];
    memset(p, 0, sizeof *p);
    snprintf(p->device, sizeof p->device, "%s", l->device);
    p->sectorSize = l->ss;
    p->start      = start;
    p->total      = total;
    p->number     = number;
    if (readSectors(start, 1, l->boot) && identify(l->boot, p)) {
        l->known++;
        lookInside(p, l->boot);
    }
    l->n++;
}

// Lists the open drive's partitions, read in the given sector size.
static void scanDrive(List *l) {
    uint8_t *buf = l->buf;
    usbDiscSetSectorSize(l->ss);
    if (!readSectors(0, 1, buf)) return;
    UsbPartition whole;
    memset(&whole, 0, sizeof whole);
    whole.sectorSize = l->ss;
    if (identify(buf, &whole)) { // no partition table
        add(l, 0, whole.total, 0);
        return;
    }
    if (buf[510] != 0x55 || buf[511] != 0xAA) return;

    int number = 0;
    if (buf[0x1C2] == 0xEE) { // protective MBR: the real table is GPT, header at sector 1
        if (!readSectors(1, 1, buf) || memcmp(buf, "EFI PART", 8) != 0) return;
        const uint32_t first = le32(buf + 72), count = le32(buf + 80), size = le32(buf + 84);
        if (size < 128 || size > 512 || size % 128 || l->ss % size || count > 128) return;
        const uint32_t per = l->ss / size;
        for (uint32_t i = 0; i < count; i++) {
            if (i % per == 0 && !readSectors(first + i / per, 1, buf)) return;
            const uint8_t *e = buf + i % per * size;
            const uint64_t start = le64(e + 32), end = le64(e + 40);
            static const uint8_t none[16];
            if (memcmp(e, none, 16)) number++; // counts the system partitions too, like a PC does
            if (memcmp(e, GPT_BASIC_DATA, 16) || !start || start >> 32 || end < start) continue;
            add(l, (uint32_t) start, end - start + 1, number);
        }
        return;
    }
    uint32_t extended = 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = buf + 0x1BE + i * 16;
        const uint32_t type = e[4], start = le32(e + 8), total = le32(e + 12);
        if (!type || !start) continue;
        number++;
        if (type == 0x05 || type == 0x0F || type == 0x85) extended = start;
        else if (type != 0xEF) add(l, start, total, number); // not the EFI system partition
    }
    // Logical partitions: a chain of small tables, each with one partition and the way to the next table
    uint32_t table = extended;
    number         = 4;
    for (int i = 0; i < 32 && table; i++) {
        if (!readSectors(table, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) return;
        const uint8_t *e = buf + 0x1BE;
        number++;
        const uint32_t next = le32(e + 16 + 8);
        if (e[4] && le32(e + 8)) add(l, table + le32(e + 8), le32(e + 12), number);
        table = e[16 + 4] && next ? extended + next : 0;
    }
}

int usbListPartitions(UsbPartition *out, int max) {
    uint8_t *buf = memalign(0x40, BUF_SIZE * 2); // FSA wants 64-byte aligned buffers
    int n = 0;
    if (!buf) return 0;
    for (int d = 1; d <= USB_DISC_MAX && n < max; d++) {
        char dev[16], t[160];
        snprintf(dev, sizeof dev, "/dev/usb%02d", d);
        usbDiscSelect(dev);
        if (!UsbLdr_usb_disc_interface.startup()) continue;
        // The size IOSU reports, then 512, then 4096: the right one is where the partition table leads to a boot sector
        // that says the same size.
        const uint32_t hint = usbDiscQuerySectorSize(), sizes[3] = {hint, 512, 4096};
        List l = {out + n, max - n, 0, 0, dev, 0, buf, buf + BUF_SIZE};
        for (int i = 0; i < 3 && !l.known; i++) {
            if ((sizes[i] != 512 && sizes[i] != 4096) || (i > 0 && sizes[i] == hint)) continue;
            l.ss = sizes[i];
            l.n  = 0;
            scanDrive(&l);
        }
        if (!l.known) { // nothing usable: one entry for the drive
            memset(l.out, 0, sizeof *l.out);
            snprintf(l.out->device, sizeof l.out->device, "%s", dev);
            l.out->sectorSize = 512;
            l.n               = 1;
        }
        for (int i = 0; i < l.n; i++) {
            static const char *const fs[] = {"other", "FAT", "exFAT", "NTFS"};
            const UsbPartition *p = &l.out[i];
            snprintf(t, sizeof t, "%s partition %d: %s '%s' at %lu, %llu sectors of %lu, serial %08lX%s", dev, p->number, fs[p->fs],
                     p->label, (unsigned long) p->start, (unsigned long long) p->total, (unsigned long) p->sectorSize,
                     (unsigned long) p->serial, p->hasGames ? ", has wiiu/games" : "");
            WHBLogPrint(t);
        }
        n += l.n;
    }
    usbDiscSelect(NULL);
    free(buf);
    return n;
}

int usbAutoPartition(const UsbPartition *list, int count) {
    int first = -1;
    for (int i = 0; i < count; i++) {
        if (!usbUsable(&list[i])) continue;
        if (list[i].hasGames) return i;
        if (first < 0) first = i;
    }
    return first;
}

static bool same(const UsbPartition *a, const UsbPartition *b) {
    return usbUsable(a) && a->serial == b->serial && a->start == b->start && a->total == b->total && a->sectorSize == b->sectorSize;
}

int usbFindPartition(const UsbPartition *list, int count, const UsbPartition *p) {
    int found = -1;
    for (int i = 0; i < count; i++) {
        if (!same(&list[i], p)) continue;
        if (!strcmp(list[i].device, p->device)) return i; // a copied drive can have the same numbers
        if (found < 0) found = i;
    }
    return found;
}

void usbPartitionToText(const UsbPartition *p, char *out, int size) {
    snprintf(out, size, "%s,%lu,%lu,%llu,%08lX", p->device, (unsigned long) p->sectorSize, (unsigned long) p->start,
             (unsigned long long) p->total, (unsigned long) p->serial);
}

bool usbPartitionFromText(const char *text, UsbPartition *p) {
    unsigned long ss, start, serial;
    unsigned long long total;
    memset(p, 0, sizeof *p);
    if (sscanf(text, "%15[^,],%lu,%lu,%llu,%lx", p->device, &ss, &start, &total, &serial) != 5) return false;
    if (strncmp(p->device, "/dev/usb", 8) || (ss != 512 && ss != 4096)) return false;
    p->sectorSize = ss;
    p->start      = start;
    p->total      = total;
    p->serial     = serial;
    p->fs         = USB_FS_FAT;
    return true;
}

// Whether the partition is still where p says, without looking at the other drives.
static bool stillThere(UsbPartition *p) { // sets p's file system, which isn't in the text
    uint8_t *buf = memalign(0x40, BUF_SIZE);
    if (!buf) return false;
    UsbPartition now;
    memset(&now, 0, sizeof now);
    now.sectorSize = p->sectorSize;
    now.start      = p->start;
    usbDiscSelect(p->device);
    bool ok = UsbLdr_usb_disc_interface.startup();
    if (ok) {
        usbDiscSetSectorSize(p->sectorSize);
        ok = readSectors(p->start, 1, buf) && identify(buf, &now) && same(&now, p);
        p->fs = now.fs;
    }
    free(buf);
    return ok;
}

bool usbMountPartition(const char *name, const UsbPartition *p, uint32_t cachePages) {
    if (!usbUsable(p)) return false;
    usbDiscSelect(p->device);
    if (UsbLdr_usb_disc_interface.startup()) {
        usbDiscSetSectorSize(p->sectorSize);
        if (p->fs == USB_FS_NTFS) {
            if (ntfsMount(name, p->start, p->sectorSize, cachePages)) return true;
        } else // 32 KB pages whatever the sector size: 64 sectors of 512 bytes, 8 of 4096
        if (fatMount(name, &UsbLdr_usb_disc_interface, p->start, cachePages, 32768 / p->sectorSize)) return true;
    }
    UsbLdr_usb_disc_interface.shutdown();
    return false;
}

bool usbMountText(const char *name, const char *text, uint32_t cachePages) {
    static UsbPartition list[USB_MAX_PARTITIONS];
    UsbPartition want;
    const bool given = text[0] != 0;
    if (given && !usbPartitionFromText(text, &want)) return false;
    if (given && stillThere(&want)) return usbMountPartition(name, &want, cachePages);
    const int n = usbListPartitions(list, USB_MAX_PARTITIONS), i = given ? usbFindPartition(list, n, &want) : usbAutoPartition(list, n);
    return i >= 0 && usbMountPartition(name, &list[i], cachePages);
}

void usbUnmount(const char *name) {
    if (!ntfsUnmount(name)) fatUnmount(name);
}

void usbForget(const char *name) {
    if (!ntfsUnmount(name)) fatForget(name);
}

int usbFileExtents(const devoptab_t *dev, void *fileStruct, FAT_EXTENT *out, int max, uint32_t *bytesPerSector) {
    if (ntfsIsDevice(dev)) return ntfsFileExtents(fileStruct, out, max, bytesPerSector);
    return fatFileExtents(fileStruct, out, max, bytesPerSector, NULL);
}
