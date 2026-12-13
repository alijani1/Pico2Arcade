/* pico_romfs.cpp — see pico_romfs.h. */
#include <Arduino.h>
#include <string.h>
#include "pico_romfs.h"
#include "pico_board.h"

#ifndef PICO_BOARD_TABLE
/* ── SD card backend (PicoCartReader) ─────────────────────────────────── */
#include <SD.h>

extern "C" bool pico_sd_init(void);

extern "C" bool romfs_init(void) { return pico_sd_init(); }

/* Games ask for "/roms/<name>.zip"; also accept the zip in /arcade, /mame,
 * /roms/arcade or /roms/mame (shared SD cards with per-project folders), or
 * in the root. Resolves into `buf`; false if none exists. */
static bool sd_resolve(const char *path, char *buf, size_t len) {
    if (SD.exists(path)) { strncpy(buf, path, len - 1); buf[len - 1] = 0; return true; }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    static const char *const DIRS[] = { "/arcade/", "/mame/", "/roms/arcade/", "/roms/mame/", "/" };
    for (const char *d : DIRS) {
        snprintf(buf, len, "%s%s", d, name);
        if (SD.exists(buf)) return true;
    }
    return false;
}

extern "C" bool romfs_exists(const char *path) {
    char p[64];
    return sd_resolve(path, p, sizeof(p));
}

extern "C" bool romfs_slurp(const char *path, uint8_t **out, size_t *out_sz) {
    char resolved[64];
    if (!sd_resolve(path, resolved, sizeof(resolved))) { Serial.printf("[romfs] not found: %s\n", path); return false; }
    path = resolved;
    File f = SD.open(path, FILE_READ);
    if (!f) { Serial.printf("[romfs] open failed: %s\n", path); return false; }
    size_t sz = f.size();
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) { Serial.printf("[romfs] malloc %u bytes failed\n", (unsigned)sz); f.close(); return false; }
    size_t got = f.read(buf, sz);
    f.close();
    if (got != sz) { Serial.printf("[romfs] short read: %u/%u\n", (unsigned)got, (unsigned)sz); free(buf); return false; }
    *out = buf; *out_sz = sz;
    return true;
}

extern "C" const char *romfs_where(void) { return "/roms/ on the SD card"; }

#else
/* ── Flash ROM drive backend (read-only FAT12/FAT16 over XIP) ───────────
 * Quad (chain-booted) and standalone Pico 2. The drive is read through XIP;
 * writing it (USB ROM drive mode, pico_drive.cpp) uses its physical offset. */
#include <hardware/structs/watchdog.h>
#include "pico_handoff.h"

#ifdef PICO_SD
/* ── the SD card (PICO_SD; the Fruit Jam's microSD slot) ──────────────────
 * As Pico2Atari8's (its pico_romfs.cpp, A8_SD): with a card in at start-up
 * the games come from it, else from the flash drive (USB drive mode then
 * shows the card; without one, the flash drive). The core's SD library on
 * SPI0 (the slot's pins) at PICO_SD_SPI_MHZ. A zip is looked up as on the
 * flash drive - /roms/<name>.zip, the name in ROMS, ARCADE, MAME, ROMS/ARCADE,
 * ROMS/MAME or the root - then by name in any folder 3 deep. It is read
 * whole into PSRAM (romfs_slurp; freed by the loader), so starting a game
 * from the card writes no flash. */
#include <SD.h>
#include <SPI.h>
#ifndef PICO_SD_SPI_MHZ
#define PICO_SD_SPI_MHZ 25
#endif
static bool sd_on = false;
static const int SD_SEARCH_DEPTH = 3;

static bool sd_begin(void) {
    SPI.setRX(PIN_SD_DAT0_MISO);
    SPI.setTX(PIN_SD_CMD_MOSI);
    SPI.setSCK(PIN_SD_CLK);
    const bool ok = SD.begin(PIN_SD_DAT3_CS, SD_SCK_MHZ(PICO_SD_SPI_MHZ), SPI);
    Serial.printf("[romfs] SD card (SPI, %d MHz): %s\n", PICO_SD_SPI_MHZ, ok ? "found" : "none");
    return ok;
}

/* A file `name` in folder `dir` (path, "" = root), folders `depth` deep. */
static bool sd_search(const char *dir, const char *name, int depth, char *out, size_t cap) {
    File d = SD.open(dir[0] ? dir : "/");
    if (!d || !d.isDirectory()) return false;
    bool found = false;
    char sub[128];
    for (File e = d.openNextFile(); e && !found; e = d.openNextFile()) {
        const char *nm = e.name();
        if (e.isDirectory()) {
            if (depth > 0 && nm[0] != '.' && strcasecmp(nm, "System Volume Information")) {
                snprintf(sub, sizeof(sub), "%s/%s", dir, nm);
                found = sd_search(sub, name, depth - 1, out, cap);
            }
        } else if (!strcasecmp(nm, name)) {
            snprintf(out, cap, "%s/%s", dir, nm);
            found = true;
        }
        e.close();
    }
    d.close();
    return found;
}

/* The card's path for a game's "/roms/<name>.zip" (or any path). */
static bool sd_find(const char *path, char *out, size_t cap) {
    if (SD.exists(path)) { snprintf(out, cap, "%s", path); return true; }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    static const char *const DIRS[] = { "/ROMS/", "/ARCADE/", "/MAME/", "/ROMS/ARCADE/", "/ROMS/MAME/", "/" };
    for (const char *d : DIRS) {
        snprintf(out, cap, "%s%s", d, name);
        if (SD.exists(out)) return true;
    }
    return sd_search("", name, SD_SEARCH_DEPTH, out, cap);
}

/* A whole file from the card into PSRAM (else the heap). */
static bool sd_slurp(const char *path, uint8_t **out, size_t *out_sz) {
    char p[128];
    if (!sd_find(path, p, sizeof(p))) { Serial.printf("[romfs] not on the card: %s\n", path); return false; }
    File f = SD.open(p, FILE_READ);
    if (!f) { Serial.printf("[romfs] open failed: %s\n", p); return false; }
    const size_t sz = f.size();
    uint8_t *buf = (uint8_t *)pmalloc(sz);
    if (!buf) buf = (uint8_t *)malloc(sz);
    if (!buf) { Serial.printf("[romfs] no memory for %u bytes\n", (unsigned)sz); f.close(); return false; }
    const size_t got = f.read(buf, sz);
    f.close();
    if (got != sz) { Serial.printf("[romfs] short read: %u of %u\n", (unsigned)got, (unsigned)sz); free(buf); return false; }
    *out = buf;
    *out_sz = sz;
    return true;
}

extern "C" bool romfs_on_card(void) { return sd_on; }

/* The card's sectors as they are, for USB drive mode (pico_drive.cpp): the
 * PC gets the whole card, with its own file system, as PicoCartReader and
 * Pico2Atari8 do. A card of its own (SdFat's), started anew - the file
 * system above is not used again before the restart. SPI: PICO_SD_SPI_MHZ,
 * else slower if the card won't take it; the bus is the card's alone
 * (DEDICATED_SPI). */
static SdCard *sd_raw = nullptr;

extern "C" uint32_t romfs_card_raw_open(void) {
    if (!sd_on) return 0;
    static SdCardFactory *factory = nullptr;
    if (!factory) factory = new SdCardFactory;
    static const int mhz[] = { PICO_SD_SPI_MHZ, 12, 4 };
    for (int m : mhz) {
        if (m > PICO_SD_SPI_MHZ) continue;
        sd_raw = factory->newCard(SdSpiConfig(PIN_SD_DAT3_CS, DEDICATED_SPI, SD_SCK_MHZ(m), &SPI));
        if (sd_raw && !sd_raw->errorCode()) {
            Serial.printf("[romfs] SD card as a USB drive: SPI %d MHz\n", m);
            break;
        }
        sd_raw = nullptr;
    }
    return sd_raw ? (uint32_t)sd_raw->sectorCount() : 0;
}
extern "C" bool romfs_card_raw_read(uint32_t lba, void *buf, uint32_t n) {
    return sd_raw && sd_raw->readSectors(lba, (uint8_t *)buf, n);
}
extern "C" bool romfs_card_raw_write(uint32_t lba, const void *buf, uint32_t n) {
    return sd_raw && sd_raw->writeSectors(lba, (const uint8_t *)buf, n);
}
extern "C" void romfs_card_raw_sync(void) {
    if (sd_raw) sd_raw->syncDevice();
}
#endif  /* PICO_SD */

/* Hosted builds: where the host's ROM drive is if it didn't pass it (set per
 * env in platformio.ini; defaults = the Quad). */
#ifndef PICO_HOST_FAT_WINDOW_OFS
#define PICO_HOST_FAT_WINDOW_OFS 0x60000u    /* Quad: 0x3C0000 - 0x360000 */
#endif
#ifndef PICO_HOST_FAT_PHYS
#define PICO_HOST_FAT_PHYS       0x3C0000u   /* Quad: physical flash offset */
#endif
#ifndef PICO_HOST_FAT_SIZE
#define PICO_HOST_FAT_SIZE       0x40000u    /* 256 KB */
#endif
#ifndef PICO_DRIVE_PHYS
#define PICO_DRIVE_PHYS          0x200000u   /* standalone: drive at 2 MB ... */
#endif
#ifndef PICO_DRIVE_SIZE
#define PICO_DRIVE_SIZE          0x100000u   /* ... 1 MB */
#endif

static const uint8_t *vol = nullptr;         /* start of the FAT volume (XIP), when formatted */
static uint32_t volSize = 0;
static const uint8_t *s_xip = nullptr;       /* drive location, formatted or not */
static uint32_t s_phys = 0, s_size = 0;

static void locate_drive(void);
/* romfs_slurp's buffer back: not one in flash (0x10000000-0x10ffffff: the
 * Duo XL's file read in place; PSRAM, at 0x11000000, is freed). */
extern "C" void romfs_release(uint8_t *buf) {
    const uintptr_t a = (uintptr_t)buf;
    if (a >= 0x10000000u && a < 0x11000000u) return;
    free(buf);
}

extern "C" void romfs_location(const uint8_t **xip, uint32_t *phys, uint32_t *size) {
    if (!s_xip) locate_drive();
    *xip = s_xip; *phys = s_phys; *size = s_size;
}

/* Where is the drive? Chain-booted by the Quad: it tags scratch[0] with the
 * drive's physical offset and passes its offset/size in our window in
 * scratch[2]/[3]. Otherwise: the Quad build's defaults, or (standalone) our
 * own drive, which XIP sees at its physical offset. */
static void locate_drive(void) {
    uint32_t s0 = watchdog_hw->scratch[HANDOFF_SCRATCH_HOST];
    if ((s0 & 0xFFFF0000u) == HANDOFF_HOST_QUAD_TAG) {
        uint32_t ofs = PICO_HOST_FAT_WINDOW_OFS, size = PICO_HOST_FAT_SIZE;
        uint32_t s2 = watchdog_hw->scratch[HANDOFF_SCRATCH_FATOFS];
        uint32_t s3 = watchdog_hw->scratch[HANDOFF_SCRATCH_FATSIZE];
        if ((s2 & 0xFFFF0000u) == HANDOFF_FATOFS_TAG)  ofs  = (s2 & 0xFFFFu) << 12;
        if ((s3 & 0xFFFF0000u) == HANDOFF_FATSIZE_TAG) size = (s3 & 0xFFFFu) << 12;
        s_xip = (const uint8_t *)(XIP_BASE + ofs);
        s_phys = (s0 & 0xFFFFu) << 12;
        s_size = size;
    } else {
#ifdef PICO_HOSTED
        s_xip = (const uint8_t *)(XIP_BASE + PICO_HOST_FAT_WINDOW_OFS);
        s_phys = PICO_HOST_FAT_PHYS;
        s_size = PICO_HOST_FAT_SIZE;
#else
        s_xip = (const uint8_t *)(XIP_BASE + PICO_DRIVE_PHYS);
        s_phys = PICO_DRIVE_PHYS;
        s_size = PICO_DRIVE_SIZE;
#endif
    }
}
static uint32_t bps, spc, fatOfs, rootOfs, rootEntries, dataOfs, clusterBytes, clusterCount;
static bool fat16 = false;

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Next cluster in the chain; >= 0xFF8 (FAT12) / 0xFFF8 (FAT16) = end. */
static uint32_t fat_next(uint32_t c) {
    if (fat16) return rd16(vol + fatOfs + c * 2);
    uint16_t v = rd16(vol + fatOfs + c + c / 2);
    return (c & 1) ? (v >> 4) : (v & 0x0FFF);
}
static bool fat_eoc(uint32_t c) { return fat16 ? c >= 0xFFF8 : c >= 0x0FF8; }
static bool cluster_ok(uint32_t c) { return c >= 2 && c < clusterCount + 2; }
static uint32_t cluster_ofs(uint32_t c) { return dataOfs + (c - 2) * clusterBytes; }

#ifdef PICO_SD
/* The card if there's one, and the flash drive (USB ROM drive mode writes it
 * when there's no card, and it holds the games then) - as Pico2Atari8. */
static bool romfs_init_flash(void);
extern "C" bool romfs_init(void) {
    sd_on = sd_begin();
    const bool flash_ok = romfs_init_flash();
    if (sd_on) Serial.println("[romfs] games: the SD card");
    return sd_on || flash_ok;
}
static bool romfs_init_flash(void) {
#else
extern "C" bool romfs_init(void) {
#endif
    if (!s_xip) locate_drive();
    vol = s_xip;
    volSize = s_size;
    uint32_t ofs = s_phys;

    if (vol[510] != 0x55 || vol[511] != 0xAA) {
        Serial.printf("[romfs] no FAT volume at 0x%lx (format it: ROM Drive mode)\n", (unsigned long)ofs);
        vol = nullptr; return false;
    }
    bps = rd16(vol + 11);
    spc = vol[13];
    uint32_t rsvd = rd16(vol + 14), nfats = vol[16], spf = rd16(vol + 22);
    rootEntries = rd16(vol + 17);
    uint32_t totSec = rd16(vol + 19);
    if (totSec == 0) totSec = rd32(vol + 32);
    if (bps != 512 || spc == 0 || nfats == 0 || spf == 0 || totSec * bps > volSize) {
        Serial.println("[romfs] unsupported FAT geometry");
        vol = nullptr; return false;
    }
    fatOfs = rsvd * bps;
    rootOfs = (rsvd + nfats * spf) * bps;
    uint32_t rootSec = (rootEntries * 32 + bps - 1) / bps;
    dataOfs = rootOfs + rootSec * bps;
    clusterBytes = spc * bps;
    clusterCount = (totSec * bps - dataOfs) / clusterBytes;
    fat16 = clusterCount >= 4085;
    Serial.printf("[romfs] FAT%d ROM drive at +0x%lx: %lu clusters x %lu B\n",
                  fat16 ? 16 : 12, (unsigned long)ofs,
                  (unsigned long)clusterCount, (unsigned long)clusterBytes);
    return true;
}

/* "galaga.zip" -> "GALAGA  ZIP" (8.3, space padded). False if not 8.3. */
static bool to_83(const char *name, char out[11]) {
    memset(out, ' ', 11);
    const char *dot = strrchr(name, '.');
    size_t base = dot ? (size_t)(dot - name) : strlen(name);
    if (base == 0 || base > 8) return false;
    for (size_t i = 0; i < base; i++) out[i] = toupper((unsigned char)name[i]);
    if (dot) {
        size_t ext = strlen(dot + 1);
        if (ext > 3) return false;
        for (size_t i = 0; i < ext; i++) out[8 + i] = toupper((unsigned char)dot[1 + i]);
    }
    return true;
}

/* Look for `name83` among `count` 32-byte entries at `dir`. */
static const uint8_t *scan_dir(const uint8_t *dir, uint32_t count, const char *name83, uint8_t wantAttr) {
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = dir + i * 32;
        if (e[0] == 0x00) return nullptr;                 /* end of directory */
        if (e[0] == 0xE5) continue;                        /* deleted */
        uint8_t attr = e[11];
        if (attr == 0x0F || (attr & 0x08)) continue;       /* LFN piece / volume label */
        if ((attr & 0x10) != wantAttr) continue;           /* file vs. directory */
        if (memcmp(e, name83, 11) == 0) return e;
    }
    return nullptr;
}

/* Find a directory entry in a subdirectory's cluster chain (wantAttr: 0 =
 * file, 0x10 = folder). */
static const uint8_t *scan_subdir(uint32_t cluster, const char *name83, uint8_t wantAttr = 0) {
    for (int guard = 0; cluster_ok(cluster) && guard < 4096; guard++) {
        const uint8_t *e = scan_dir(vol + cluster_ofs(cluster), clusterBytes / 32, name83, wantAttr);
        if (e) return e;
        cluster = fat_next(cluster);
        if (fat_eoc(cluster)) break;
    }
    return nullptr;
}

/* Folders searched after the root, in order — so the drive can be shared
 * with other projects that keep their ROMs in their own folders:
 * ARCADE, MAME, ROMS, ROMS/ARCADE, ROMS/MAME. */
static const char DIR_ARCADE[11] = {'A','R','C','A','D','E',' ',' ',' ',' ',' '};
static const char DIR_MAME[11]   = {'M','A','M','E',' ',' ',' ',' ',' ',' ',' '};
static const char DIR_ROMS[11]   = {'R','O','M','S',' ',' ',' ',' ',' ',' ',' '};

/* Look for `n83` in the folder `dir83` found among the root entries, or (when
 * `parent` != 0) inside the folder starting at cluster `parent`. */
static const uint8_t *find_in_folder(uint32_t parent, const char *dir83, const char *n83) {
    const uint8_t *d = parent ? scan_subdir(parent, dir83, 0x10)
                              : scan_dir(vol + rootOfs, rootEntries, dir83, 0x10);
    return d ? scan_subdir(rd16(d + 26), n83) : nullptr;
}

/* Directory entry for the zip named by `path`: the root, then the folders
 * above. */
static const uint8_t *find_file(const char *path) {
    if (!vol) return nullptr;
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char n83[11];
    if (!to_83(name, n83)) return nullptr;
    const uint8_t *e = scan_dir(vol + rootOfs, rootEntries, n83, 0);
    if (e) return e;
    if ((e = find_in_folder(0, DIR_ARCADE, n83))) return e;
    if ((e = find_in_folder(0, DIR_MAME, n83)))   return e;
    if ((e = find_in_folder(0, DIR_ROMS, n83)))   return e;
    const uint8_t *roms = scan_dir(vol + rootOfs, rootEntries, DIR_ROMS, 0x10);
    if (roms) {
        uint32_t c = rd16(roms + 26);
        if ((e = find_in_folder(c, DIR_ARCADE, n83))) return e;
        if ((e = find_in_folder(c, DIR_MAME, n83)))   return e;
    }
    return nullptr;
}

#ifdef PICO_SD
extern "C" bool romfs_exists(const char *path) {
    if (sd_on) { char p[128]; return sd_find(path, p, sizeof(p)); }
    return find_file(path) != nullptr;
}
#else
extern "C" bool romfs_exists(const char *path) { return find_file(path) != nullptr; }
#endif

extern "C" bool romfs_slurp(const char *path, uint8_t **out, size_t *out_sz) {
#ifdef PICO_SD
    if (sd_on) return sd_slurp(path, out, out_sz);   /* (the card: into PSRAM) */
#endif
    const uint8_t *e = find_file(path);
    if (!e) { Serial.printf("[romfs] not found: %s\n", path); return false; }
    uint32_t size = rd32(e + 28), cluster = rd16(e + 26);
    if (size == 0 || size > volSize) return false;
#if defined(PICO_FRUITJAM)   /* (the Duo XL too: its PSRAM if fitted, bench 2026-12-13) */
    /* Fruit Jam: in PSRAM (read once, by the unpacking) - the SRAM heap is
     * short with HDMI sound's 36 KB queue, and Xevious needs ~200 KB to load */
    uint8_t *buf = (uint8_t *)pmalloc(size);
#ifdef PICO_DUO_XL
    /* no PSRAM: a file in one run of clusters is read where it is, through
     * XIP - no copy (Xevious failed to load: its zip and tables are more than
     * the XL's ~187 KB heap); romfs_release doesn't free it */
    if (!buf) {
        uint32_t c = cluster, n = clusterBytes;
        bool run = true;
        while (n < size) {
            const uint32_t next = fat_next(c);
            if (!cluster_ok(next) || next != c + 1) { run = false; break; }
            c = next;
            n += clusterBytes;
        }
        if (run && cluster_ok(cluster)) {
            *out = (uint8_t *)(vol + cluster_ofs(cluster));
            *out_sz = size;
            return true;
        }
    }
#endif
    if (!buf) buf = (uint8_t *)malloc(size);
#else
    uint8_t *buf = (uint8_t *)malloc(size);
#endif
    if (!buf) { Serial.printf("[romfs] malloc %lu bytes failed\n", (unsigned long)size); return false; }
    /* Copy cluster by cluster (the file may be fragmented). */
    uint32_t done = 0;
    while (done < size) {
        if (!cluster_ok(cluster)) { free(buf); Serial.println("[romfs] broken cluster chain"); return false; }
        uint32_t n = size - done;
        if (n > clusterBytes) n = clusterBytes;
        memcpy(buf + done, vol + cluster_ofs(cluster), n);
        done += n;
        if (done < size) cluster = fat_next(cluster);
    }
    *out = buf; *out_sz = size;
    return true;
}

/* Every flash board's drive is labelled ARCADE ROMS (the Quad's first drives
 * were "QUAD ROMS"; only the label differs). */
#ifdef PICO_SD
extern "C" const char *romfs_where(void) { return sd_on ? "the SD card" : "the ARCADE ROMS drive"; }
#else
extern "C" const char *romfs_where(void) { return "the ARCADE ROMS drive"; }
#endif
#endif
