/* pico_config.cpp — persistent settings on SD (/gal.cfg).
 *
 * Byte 0: '0' portrait / '1' landscape.
 * Byte 1: '0' / '1' show the FPS overlay (missing = off, so older
 *         one-byte files still load).
 * Loaded once at boot BEFORE Video::begin() runs so the video code can
 * pick rotation + downscale path. The menu writes it; the orientation
 * toggle soft-reboots, the FPS toggle takes effect immediately.
 * Default (no file present) is portrait, FPS overlay off. */

#include <Arduino.h>
#include "pico_board.h"      /* PICO_HOSTED */

#ifdef PICO_FRUITJAM
/* On the RP2350 the SDK's flash functions re-enter XIP in the boot ROM's slow
 * default mode (they save / restore only the PSRAM chip select, m[1]). On the
 * Fruit Jam the HDMI driver's start-up has set faster flash timings, and left
 * like that everything run from flash afterwards — both cores — ran many
 * times slower (Pico2Atari8: games at 1-5 fps; its a8_flash.cpp). So the
 * flash's read settings (QMI m[0] timing / rcmd / rfmt) are put back right
 * after, in RAM. Called with interrupts off and the other core parked.
 * (Here, before the hosted / standalone halves: the Duo XL, hosted, uses it
 * too - pico_hiscore.cpp, pico_drive.cpp.) */
#include <hardware/flash.h>
#include <hardware/structs/qmi.h>
extern "C" void __no_inline_not_in_flash_func(pico_flash_erase_program)(uint32_t ofs, const uint8_t *data,
                                                                        size_t len) {
    uint32_t timing = qmi_hw->m[0].timing, rcmd = qmi_hw->m[0].rcmd, rfmt = qmi_hw->m[0].rfmt;
    flash_range_erase(ofs, FLASH_SECTOR_SIZE);
    flash_range_program(ofs, data, len);
    qmi_hw->m[0].timing = timing;
    qmi_hw->m[0].rcmd = rcmd;
    qmi_hw->m[0].rfmt = rfmt;
    __compiler_memory_barrier();
}
#endif

#ifdef PICO_HOSTED
/* Quad Ultimate CX: no SD card and the flash ROM drive is read-only to us.
 * The display orientation is kept by the Quad instead: it passes it in the
 * handoff flags (watchdog scratch[1], HANDOFF_FLAG_PORTRAIT) on launch, we
 * write it back when it changes (the menu then relaunches us), and the Quad
 * saves it in its settings on return. Default landscape (the panel is mounted
 * that way; portrait = turn the Quad sideways for a full-size picture). The FPS
 * overlay and the landscape Scale ride in the same flags (HANDOFF_FLAG_SHOW_FPS,
 * _SCALE_*): kept across our relaunches, and across a power-off once the host
 * saves the whole flags byte — until then they are back to off / Smooth. */
#include "pico_handoff.h"
extern "C" {
    volatile int g_landscape_mode = 1;
    volatile int g_show_fps       = 0;
}
#if defined(PICO_GALAGINO_LANDSCAPE_AREA) || defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)   /* Duo: the 160x80 panel's (Duo XL: HDMI's) */
extern "C" volatile int g_scale_mode;    /* video.cpp */
extern "C" volatile int g_stretch;       /* video.cpp: landscape Width step */
#endif
#ifdef PICO_DUO_XL
/* Duo XL: the adapter passes and keeps only the portrait flag (its
 * arcadeLaunch / arcadeTakeReturnState) - Show FPS, Scale, Width and the rest
 * were lost on every return to it. So they're kept here too, in the sector
 * the adapter's XL flash map leaves free below the high scores (its
 * include/arcade.hpp: 0x9A1000-0x9FEFFF unused), written by
 * pico_config_flush - when a game is picked and before every restart, as on
 * the Fruit Jam (a flash write stops the HDMI picture for a moment). */
/* (0x9FE000: two sectors below the drive. Seen through the chain-boot
 * window, as the high scores are - pico_hiscore.cpp hs_locate: XIP_BASE +
 * 0x9FE000 is outside the window and faulted, bench 2026-12-12.) */
#include "pico_romfs.h"
static uint32_t xl_cfg_phys;
static const uint8_t *xl_cfg_xip;
static void xl_cfg_locate(void) {
    const uint8_t *xip; uint32_t phys, size;
    romfs_location(&xip, &phys, &size);
    xl_cfg_phys = phys - 2 * FLASH_SECTOR_SIZE;
    xl_cfg_xip  = xip - 2 * FLASH_SECTOR_SIZE;
}
#include <hardware/flash.h>
#include <hardware/sync.h>
#include "pico_audio.h"
struct XlCfg { uint32_t magic; uint8_t show_fps, scale, stretch, hdmi_mode, sound, game_screen, pad[2]; };
static const uint32_t XL_CFG_MAGIC = 0x58434647u;   /* "GFCX" */
extern "C" volatile int g_hdmi_mode;      /* video.cpp */
extern "C" volatile int g_xl_game_screen; /* video.cpp */
extern "C" void __no_inline_not_in_flash_func(pico_flash_erase_program)(uint32_t ofs, const uint8_t *data, size_t len);
extern "C" bool pico_hiscore_core1_parked(void);   /* pico_hiscore.cpp: core 1 already parked (a save, then the exit) */
#ifdef PICO_USB_HOST
extern "C" void pico_input_flash_written(void);
#endif
static void xl_cfg_now(XlCfg &c) {
    memset(&c, 0, sizeof(c));
    c.magic = XL_CFG_MAGIC;
    c.show_fps = g_show_fps ? 1 : 0;
    c.scale = (uint8_t)g_scale_mode;
    c.stretch = (uint8_t)g_stretch;
    c.hdmi_mode = (uint8_t)(g_hdmi_mode >= 0 ? g_hdmi_mode + 1 : 0);
#ifdef A8_HDMI_AUDIO
    c.sound = (uint8_t)(pico_audio_get_sound_output() + 1);
#endif
    c.game_screen = (uint8_t)(g_xl_game_screen + 1);
}
static void xl_cfg_load(void) {
    xl_cfg_locate();
    const XlCfg *f = (const XlCfg *)xl_cfg_xip;
    if (f->magic != XL_CFG_MAGIC) return;
    g_show_fps = f->show_fps ? 1 : 0;
    if (f->scale <= SCALE_DROP) g_scale_mode = f->scale;
    if (f->stretch <= 7) g_stretch = f->stretch;
    g_hdmi_mode = (f->hdmi_mode >= 1 && f->hdmi_mode <= 16) ? f->hdmi_mode - 1 : -1;
#ifdef A8_HDMI_AUDIO
    if (f->sound >= 1 && f->sound <= 5) pico_audio_set_sound_output(f->sound - 1);
#endif
    if (f->game_screen >= 1 && f->game_screen <= 4) g_xl_game_screen = f->game_screen - 1;
    Serial.printf("[cfg] Duo XL settings from flash: fps %d, scale %d, width %d, mode %d, sound %d, game screen %d\n",
                  f->show_fps, f->scale, f->stretch, f->hdmi_mode, f->sound, f->game_screen);
}
#endif
static void flags_update(int clear, int set) {
    int f = handoff_flags_read();
    if (f < 0) f = 0;
    handoff_flags_write((f & ~clear) | set);
}
extern "C" void pico_config_load(void) {
    int f = handoff_flags_read();
    if (f >= 0) {
        g_landscape_mode = (f & HANDOFF_FLAG_PORTRAIT) ? 0 : 1;
        g_show_fps = (f & HANDOFF_FLAG_SHOW_FPS) ? 1 : 0;
#if defined(PICO_GALAGINO_LANDSCAPE_AREA) || defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)
        int sc = (f & HANDOFF_FLAG_SCALE_MASK) >> HANDOFF_FLAG_SCALE_SHIFT;
        g_scale_mode = sc <= SCALE_DROP ? sc : SCALE_SMOOTH;
        g_stretch = (f & HANDOFF_FLAG_WIDTH_MASK) >> HANDOFF_FLAG_WIDTH_SHIFT;
#endif
    }
#ifdef PICO_DUO_XL
    xl_cfg_load();          /* Show FPS, Scale, Width, screen mode, Sound, Game screen: our own flash */
#endif
    Serial.printf("[cfg] landscape=%d show_fps=%d (from Quad)\n", g_landscape_mode, g_show_fps);
}
extern "C" void pico_config_save_landscape(int on) {
    g_landscape_mode = on ? 1 : 0;
    int f = handoff_flags_read();
    if (f < 0) f = 0;
    f = on ? (f & ~HANDOFF_FLAG_PORTRAIT) : (f | HANDOFF_FLAG_PORTRAIT);
    handoff_flags_write(f);
}
extern "C" void pico_config_save_show_fps(int on) {
    g_show_fps = on ? 1 : 0;
    flags_update(HANDOFF_FLAG_SHOW_FPS, on ? HANDOFF_FLAG_SHOW_FPS : 0);
}
extern "C" void pico_config_save_scale(int mode) {
    flags_update(HANDOFF_FLAG_SCALE_MASK, (mode << HANDOFF_FLAG_SCALE_SHIFT) & HANDOFF_FLAG_SCALE_MASK);
}
#if defined(PICO_GALAGINO_LANDSCAPE_AREA) || defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)
extern "C" void pico_config_save_stretch(int idx) {
    g_stretch = (idx >= 0 && idx <= 7) ? idx : 0;
    flags_update(HANDOFF_FLAG_WIDTH_MASK, (g_stretch << HANDOFF_FLAG_WIDTH_SHIFT) & HANDOFF_FLAG_WIDTH_MASK);
}
#endif
#ifdef PICO_HDMI
/* Duo XL PCB (hosted, HDMI): Scale / Width ride in the handoff flags above;
 * the screen mode and the Sound row's output are kept for this run only (the
 * host keeps no room for them; the adapter's settings / our high-score
 * sector would need a format change).
 * TODO: keep the HDMI screen mode and the sound output across launches.
 * (Done on the Duo XL: its own flash sector, xl_cfg_load / pico_config_flush.) */
extern "C" volatile int g_hdmi_mode;     /* video.cpp */
extern "C" void pico_config_save_hdmi_mode(int m) { g_hdmi_mode = m; }   /* (Duo XL: written by pico_config_flush) */
#ifdef A8_HDMI_AUDIO
extern "C" void pico_config_save_sound_output(int o) { (void)o; }
#endif
#ifdef PICO_DUO_XL
/* The Game screen row (video.cpp g_xl_game_screen): kept in our flash
 * (pico_config_flush, above), as the sound output and the screen mode. */
extern "C" void pico_config_save_game_screen(int s) { g_xl_game_screen = (s >= 0 && s <= 3) ? s : 0; }
#endif
#ifdef PICO_DUO_XL
extern "C" void pico_config_flush(void) {   /* (the flags are written at once; the rest here) */
    XlCfg c;
    xl_cfg_now(c);
    if (!xl_cfg_xip) xl_cfg_locate();
    if (memcmp(xl_cfg_xip, &c, sizeof(c)) == 0) return;   /* unchanged */
    static uint8_t page[FLASH_PAGE_SIZE];
    memset(page, 0xFF, sizeof(page));
    memcpy(page, &c, sizeof(c));
    const bool parked = pico_hiscore_core1_parked();
    if (!parked) rp2040.idleOtherCore();
    pico_audio_suspend();
    uint32_t irq = save_and_disable_interrupts();
    pico_flash_erase_program(xl_cfg_phys, page, FLASH_PAGE_SIZE);
    restore_interrupts(irq);
    pico_audio_resume();
    if (!parked) rp2040.resumeOtherCore();
#ifdef PICO_USB_HOST
    pico_input_flash_written();
#endif
    Serial.printf("[cfg] Duo XL settings saved\n");
    xl_dbg("[cfg] %6lu ms  Duo XL settings written to flash\n", (unsigned long)millis());
}
#else
extern "C" void pico_config_flush(void) {}   /* (nothing in flash: the flags are written at once) */
#endif
#endif
extern "C" int  pico_config_volume(void) { return -1; }        /* the Quad keeps it */
extern "C" void pico_config_save_volume(int pct) { (void)pct; }
#elif defined(PICO_STANDALONE)
/* Plain Pico 2: no SD card — settings live in one 4 KB flash sector just
 * above the 1 MB ROM drive (the firmware is far below). Only written from
 * the menu on core 0 (core 1 is still parked in setup1 then). Default:
 * portrait (full-size picture on a 240x320 panel), FPS off, volume 50%. */
#include <hardware/flash.h>
#include <hardware/sync.h>
#include "pico_audio.h"

#ifndef PICO_CONFIG_PHYS
#define PICO_CONFIG_PHYS 0x300000u
#endif
static const uint32_t CFG_MAGIC = 0x47434647u;          /* "GCFG" */
/* scale: the 160x80 panel's Scale row (SCALE_*; was padding, so 0 = Smooth) */
/* stretch: the 160x80 panel's landscape Width (0-7 = 62, 62 crop, 75, 75 crop,
 * 112, 112 crop, 160, 160 crop); older
 * settings end before it, so it reads the erased 0xFF there = 62 */
struct Cfg { uint32_t magic; uint8_t landscape, show_fps, volume, scale, stretch, pad[3]; };
/* The Duo's 160x80 panel starts in landscape, the way the Duo is held. */
#ifdef PICO_TINY_SCREEN
#define PICO_DEFAULT_LANDSCAPE 1
#else
#define PICO_DEFAULT_LANDSCAPE 0
#endif
#ifdef PICO_HDMI
static Cfg s_cfg = { CFG_MAGIC, PICO_DEFAULT_LANDSCAPE, 0, 50, 0, 2 };   /* HDMI: Smooth, Width 448 */
#else
static Cfg s_cfg = { CFG_MAGIC, PICO_DEFAULT_LANDSCAPE, 0, 50, 0 };
#endif

#if defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)   /* (HDMI: Scale / Width too) */
extern "C" volatile int g_scale_mode;    /* video.cpp */
extern "C" volatile int g_stretch;       /* video.cpp */
#endif
#ifdef PICO_HDMI
/* The Fruit Jam's HDMI mode (video.cpp g_hdmi_mode): pad[0] = mode + 1 (0 = the
 * default - also what older settings have there; 0xFF erased = the default). */
extern "C" volatile int g_hdmi_mode;
#endif
extern "C" {
    volatile int g_landscape_mode = PICO_DEFAULT_LANDSCAPE;   /* default: portrait */
    volatile int g_show_fps       = 0;   /* default: off */
}

extern "C" void pico_config_load(void) {
    const Cfg *f = (const Cfg *)(XIP_BASE + PICO_CONFIG_PHYS);
    if (f->magic == CFG_MAGIC) s_cfg = *f;
    if (s_cfg.volume > 100) s_cfg.volume = 100;
    g_landscape_mode = s_cfg.landscape ? 1 : 0;
    g_show_fps = s_cfg.show_fps ? 1 : 0;
#if defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)
    g_scale_mode = s_cfg.scale <= SCALE_DROP ? s_cfg.scale : SCALE_SMOOTH;
#ifdef PICO_HDMI
    if (s_cfg.stretch > 7) s_cfg.stretch = 2;          /* (not set: 448) */
#else
    if (s_cfg.stretch > 7) s_cfg.stretch = 0;
#endif
    g_stretch = s_cfg.stretch;
#ifdef PICO_HDMI
    g_hdmi_mode = (s_cfg.pad[0] >= 1 && s_cfg.pad[0] <= 16) ? s_cfg.pad[0] - 1 : -1;
#ifdef A8_HDMI_AUDIO
    /* pad[1] = the Sound row's output + 1 (0 = Auto: older settings too) */
    if (s_cfg.pad[1] >= 1 && s_cfg.pad[1] <= 5) pico_audio_set_sound_output(s_cfg.pad[1] - 1);
#endif
#endif
#endif
    Serial.printf("[cfg] landscape=%d show_fps=%d volume=%d (%s)\n", g_landscape_mode,
                  g_show_fps, s_cfg.volume, f->magic == CFG_MAGIC ? "flash" : "defaults");
}

#ifdef PICO_HDMI
/* HDMI (Fruit Jam): a flash write runs with interrupts off on core 0, which
 * has the HDMI line interrupt - the picture dropped out and the display
 * resynced on every Volume step. So a change is only noted here and written
 * by pico_config_flush: when a game is picked (behind its "Loading" screen)
 * and before any restart (exit, back to the game list, ROM drive mode) - as
 * Pico2Atari8 saves its settings when a game starts or ends. */
static bool s_cfg_dirty = false;
static void pico_config_write(void);
static void pico_config_save(void) { s_cfg_dirty = true; }
extern "C" void pico_config_flush(void) {
    if (!s_cfg_dirty) return;
    s_cfg_dirty = false;
    pico_config_write();
}
static void pico_config_write(void) {
#else
static void pico_config_save(void) {
#endif
    s_cfg.magic = CFG_MAGIC;
    s_cfg.landscape = g_landscape_mode ? 1 : 0;
    s_cfg.show_fps = g_show_fps ? 1 : 0;
    const Cfg *f = (const Cfg *)(XIP_BASE + PICO_CONFIG_PHYS);
    if (memcmp(f, &s_cfg, sizeof(s_cfg)) == 0) return;          /* unchanged */
    static uint8_t page[FLASH_PAGE_SIZE];
    memset(page, 0xFF, sizeof(page));
    memcpy(page, &s_cfg, sizeof(s_cfg));
    rp2040.idleOtherCore();
    pico_audio_suspend();                    /* PWM audio DMA can't miss IRQs (pico_audio.cpp) */
    uint32_t irq = save_and_disable_interrupts();
#ifdef PICO_FRUITJAM
    pico_flash_erase_program(PICO_CONFIG_PHYS, page, FLASH_PAGE_SIZE);
#else
    flash_range_erase(PICO_CONFIG_PHYS, FLASH_SECTOR_SIZE);
    flash_range_program(PICO_CONFIG_PHYS, page, FLASH_PAGE_SIZE);
#endif
    restore_interrupts(irq);
    pico_audio_resume();
    rp2040.resumeOtherCore();
#ifdef PICO_USB_HOST
    pico_input_flash_written();
#endif
    Serial.printf("[cfg] saved landscape=%d show_fps=%d volume=%d\n",
                  s_cfg.landscape, s_cfg.show_fps, s_cfg.volume);
}

extern "C" void pico_config_save_landscape(int on) {
    g_landscape_mode = on ? 1 : 0;
    pico_config_save();
}
extern "C" void pico_config_save_show_fps(int on) {
    g_show_fps = on ? 1 : 0;
    pico_config_save();
}
#if defined(PICO_TINY_SCREEN) || defined(PICO_HDMI)
extern "C" void pico_config_save_scale(int mode) {
    s_cfg.scale = (uint8_t)mode;
    pico_config_save();
}
extern "C" void pico_config_save_stretch(int idx) {
    g_stretch = (idx >= 0 && idx <= 7) ? idx : 0;
    s_cfg.stretch = (uint8_t)g_stretch;
    pico_config_save();
}
#endif
#ifdef PICO_HDMI
#ifdef A8_HDMI_AUDIO
extern "C" void pico_config_save_sound_output(int o) {
    s_cfg.pad[1] = (uint8_t)(o >= 0 && o <= 4 ? o + 1 : 0);
    pico_config_save();
}
#endif
extern "C" void pico_config_save_hdmi_mode(int m) {
    g_hdmi_mode = m;
    s_cfg.pad[0] = (uint8_t)(m >= 0 ? m + 1 : 0);
    pico_config_save();
}
#endif
/* Stored volume (0..100) — the menu uses it when no handoff volume is set. */
extern "C" int pico_config_volume(void) { return s_cfg.volume; }
extern "C" void pico_config_save_volume(int pct) {
    if (pct < 0 || pct > 100 || pct == s_cfg.volume) return;
    s_cfg.volume = (uint8_t)pct;
    pico_config_save();
}
#else
#include <SD.h>

extern "C" {
    volatile int g_landscape_mode = 0;   /* default: portrait */
    volatile int g_show_fps       = 0;   /* default: off */
}

extern "C" void pico_config_load(void) {
    File f = SD.open("/gal.cfg", FILE_READ);
    if (!f) return;
    int b   = f.read();
    int fps = f.read();                  /* -1 on older one-byte files */
    f.close();
    if (b == '1') g_landscape_mode = 1;
    else if (b == '0') g_landscape_mode = 0;
    g_show_fps = (fps == '1');
    Serial.printf("[cfg] landscape=%d show_fps=%d (from /gal.cfg)\n",
                  g_landscape_mode, g_show_fps);
}

static void pico_config_save(void) {
    SD.remove("/gal.cfg");
    File f = SD.open("/gal.cfg", FILE_WRITE);
    if (!f) { Serial.println("[cfg] SD write failed"); return; }
    f.write((uint8_t)(g_landscape_mode ? '1' : '0'));
    f.write((uint8_t)(g_show_fps ? '1' : '0'));
    f.close();
    Serial.printf("[cfg] saved landscape=%d show_fps=%d\n",
                  g_landscape_mode, g_show_fps);
}

extern "C" void pico_config_save_landscape(int on) {
    g_landscape_mode = on ? 1 : 0;
    pico_config_save();
}

extern "C" void pico_config_save_show_fps(int on) {
    g_show_fps = on ? 1 : 0;
    pico_config_save();
}
/* The CartReader keeps the volume itself (handoff). */
extern "C" int  pico_config_volume(void) { return -1; }
extern "C" void pico_config_save_volume(int pct) { (void)pct; }
#endif  /* !PICO_HOSTED */
