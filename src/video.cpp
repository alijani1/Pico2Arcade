/* video.cpp — Pico2Arcade: TFT_eSPI backend for the Video class.
 *
 * Galagino streams the game frame as 36 sequential 224x8-pixel strips
 * top-to-bottom via repeated write() calls.
 *
 * On boot we run a raw-throughput benchmark against a full-size buffer
 * using three different push strategies. The results tell us whether
 * the current per-strip render is CPU-bound in Galagino, or if the
 * display itself is the ceiling.
 */

#include <Arduino.h>
#include <TFT_eSPI.h>
#include "video.h"
#include "config.h"
#include "pico_board.h"   /* PICO_ROT_LANDSCAPE / PICO_ROT_PORTRAIT */
#include "hardware/clocks.h"
#include "hardware/spi.h"

static TFT_eSPI tft;

static const int GAME_W = 224;
static const int GAME_H = 288;

/* Landscape mode — set on the build command line via -DPICO_GALAGINO_LANDSCAPE
 * (or in config.h). Rotates the panel to 320x240 and downscales the 288-row
 * game framebuffer to 240 rows with a 6:5 fixed-point bilinear filter so the
 * game fills the shorter dimension of the landscape display. Extra 48px on
 * each horizontal side stays black. */
#ifdef PICO_GALAGINO_LANDSCAPE
static const int LANDSCAPE_H = 240;
#ifdef PICO_GALAGINO_LANDSCAPE_HSCALE
static const int LANDSCAPE_W = 186;
#else
static const int LANDSCAPE_W = GAME_W;
#endif
/* Quad / Duo 5200: Scale + Width rows, any width 186-320, scaled band by band
 * into two small buffers (push_landscape_wide) instead of a whole frame. */
#if defined(PICO_GALAGINO_LANDSCAPE_AREA) && defined(PICO_GALAGINO_LANDSCAPE_HSCALE)
#  define LANDSCAPE_WIDE 1
#else
static uint16_t scaled_buf[LANDSCAPE_W * LANDSCAPE_H];
#endif

/* Runtime landscape flag, defined in pico_config.cpp, loaded from SD
 * before Video::begin() runs. Video::begin() reads it ONCE and caches
 * into is_landscape_locked so the per-frame push has no volatile read
 * and no runtime tft.width()/height() calls — matches the hot-path
 * cost of the earlier compile-time-only landscape build. */
extern "C" volatile int g_landscape_mode;
static int is_landscape_locked = 0;
static int push_x_off = 0;
#endif
#ifdef PICO_DUO_XL
/* Duo XL PCB: the LCD, landscape 320 x 240, next to HDMI - the game scaled for
 * it with the Quad / Duo 5200's landscape scaler (LANDSCAPE_WIDE below:
 * wide_build / wide_scale_rows), sent from a timer (the PICO_DUO_XL block
 * further down). */
static const int LANDSCAPE_H = 240;
#  define LANDSCAPE_WIDE 1
static void xl_lcd_to_game(void);                      /* hdmi_game_start: the canvas goes */
/* core 0 renders a game frame (from the HDMI vertical blank to Video::write's
 * last strip): the LCD's timer makes no game band meanwhile */
static volatile bool lcd_render_busy = false;
/* (Since, bench 2026-12-13: the LCD's game frame follows the render instead -
 * started with it, each band made once its source rows are drawn, so an LCD
 * frame is one game frame and its bands also go out during the render. Before,
 * its 20 bands went out only in the ~5 ms after the render, a frame over 2-4
 * game frames: moving things doubled ("ghosts"), 15 frames/s in Both.)
 * lcd_rows_ready: frame_buf's rows done in this frame (Video::write). */
static volatile int lcd_rows_ready = GAME_H;
static void xl_lcd_render_start(void);
static bool lcd_step(void);
static volatile bool lcd_worked = false;           /* lcd_step made a band this time */
static Video *volatile xl_stats_video = nullptr;   /* Video::write: the once-a-second numbers are due */
static void xl_wait_extras(void);
/* The menu's Game screen row (pico_config.cpp pad[2]): 0 Auto - a TV on the
 * HDMI port (its EDID answers: pico_input_xl_tv_present) = the game on HDMI
 * only, else on the LCD only (SPI1 at SPI_FREQUENCY); 1 HDMI only; 2 LCD
 * only; 3 both, the LCD at XL_LCD_BOTH_HZ. (Bench 2026-12-12: with the LCD
 * sent whole every 2nd frame at 120 MHz HDMI showed garbled lines and lost
 * sync; at 60 MHz nearly clean; with no LCD in the game clean. Weaker LCD
 * pins at 120 MHz didn't help: it follows the rate.) */
extern "C" { volatile int g_xl_game_screen = 0; }
extern "C" bool pico_input_xl_tv_present(void);   /* pico_input.cpp */
#ifndef XL_LCD_BOTH_HZ
#define XL_LCD_BOTH_HZ 60000000
#endif
static bool xl_lcd_game_on = true;                 /* xl_lcd_to_game: the LCD shows the game */
static bool xl_tv_seen = false;                    /* Auto: a TV answered last time (xl_tv_watch) */
/* The LCD's FPS box: two short lines (fps, CPU %), byte-swapped RGB565,
 * made once a second (hdmi_overlay_fps) - it fits the side bar */
static const int LCD_OV_W = 24, LCD_OV_H = 28;    /* (3 lines: game fps, the LCD's own fps "L..", CPU %) */
static uint32_t xl_lcd_frames_now(void);           /* the LCD's frames so far (below) */
static uint16_t lcd_ov_px[LCD_OV_W * LCD_OV_H];
static volatile bool lcd_ov_have = false, lcd_ov_dirty = false;
static uint32_t xl_gs_toast_until = 0;             /* hdmi_overlay_draw: "Screen: X" till then (Yellow) */
static void xl_tv_watch(void);
static uint32_t lcd_step_max = 0;                  /* video_hdmi_wait_vblank: the longest LCD step, us */
#ifndef XL_LCD_GUARD_US
#define XL_LCD_GUARD_US 300
#endif
extern "C" bool pico_input_xl_held(int bit);           /* pico_input.cpp: an expander button down */
#endif

static int cur_row = 0;

/* Single buffer (double-buffer variant kept as commented-out reference).
 * At 200 MHz sys / 100 MHz SPI, blocking pushImage may be fast enough to
 * still hit real speed with half the RAM footprint. */
/* (HDMI: the menu canvas's 77 KB are the start of this buffer too — HdmiCanvas
 * below. As a canvas of its own on the heap, next to this idle buffer,
 * Xevious (~200 KB of heap at its peak while loading) failed to load on the
 * Fruit Jam; made on the heap at game start instead, the freed zip and canvas
 * left no 129 KB in one piece after the load.) */
#ifdef PICO_HDMI
/* (word-aligned: the line interrupt's 5:3 path reads its rows a word at a time) */
static uint16_t __attribute__((aligned(4))) frame_buf[GAME_W * GAME_H];
#else
static uint16_t frame_buf[GAME_W * GAME_H];
#endif

#ifdef PICO_HDMI
/* ---- HDMI output (Adafruit Fruit Jam) -------------------------------------
 * 800x480 at 60 Hz (by default; see HDMI_MODES) through Pimoroni's dvhstx
 * driver (from Adafruit's Adafruit-DVI-HSTX library; only its driver is
 * built, at the end of this file) in scanline mode: there is no frame buffer
 * for the output. The driver's DMA interrupt asks for each output line just
 * before it goes out, and hdmi_line() makes it, two RGB565 pixels a word. It
 * runs on core 0 (the renderer's; at first core 1, the emulator's — see
 * hdmi_start) at the highest priority, from RAM, and reads only RAM.
 * The layout follows Pico2Atari8's src/a8_display.cpp (HDMI half) and its
 * docs/FRUITJAM_PORTING.md.
 *
 * In a game: the lines come straight from frame_buf (Galagino's 224x288 frame,
 * byte-swapped RGB565, filled strip by strip by Video::write on core 0),
 * scaled to the mode's full height with square pixels: 480 lines = 5:3 both
 * ways (373 x 480 in the middle of 800, black at the sides), 576 = exactly
 * 2x. Nearest neighbour through a column map and a row map built when the
 * output starts. An output line whose source row is the one before's (a
 * scale above 1) is copied from a one-line cache instead of being made again.
 *
 * Menus (game list, load errors, ROM drive mode): the existing TFT_eSPI
 * drawing code draws into an 8-bit (RGB332) sprite, the 320x240 canvas,
 * shown doubled (640x480) through a palette of doubled RGB565 words. Its
 * pixels are the first 77 KB of frame_buf (HdmiCanvas::attach), which the
 * game takes over when it starts.
 *
 * Clock: the driver's start-up moves clk_sys to PLL_USB / 2 = 240 MHz and
 * runs HSTX from PLL_SYS at the mode's exact clock; platformio.ini leaves
 * f_cpu at 150 MHz so the core's main() doesn't set clk_sys back.
 *
 * TODO: tearing — Video::write fills frame_buf (30 Hz, half-rate pacing in
 * galagino.cpp update_screen) while the lines are read (60 Hz); if a tear line
 * shows, fill it at the HDMI vblank.
 * (Done: it showed in Xevious - a wavy, flickering scrolling background. On
 * HDMI update_screen now renders every frame whole from the vertical blank,
 * video_hdmi_wait_vblank.)
 * TODO: flash writes (high scores, settings, ROM drive) park core 1
 * (rp2040.idleOtherCore), and with it maybe the line interrupt: the picture
 * may drop out for that moment (the driver restarts its stream after).
 * TODO: the FPS overlay (Show FPS) is on the serial log only here.
 * TODO: a Screen mode setting (tried for 10 s before it is kept, button held
 * at power-on back to the default) as in Pico2Atari8's a8_settings.cpp. */
#include "drivers/dvhstx/dvhstx.hpp"
#include "hardware/structs/hstx_ctrl.h"
#include "hardware/structs/hstx_fifo.h"
#include "hardware/structs/xip_ctrl.h"
#include "hardware/gpio.h"

static pimoroni::DVHSTX hdmi;
#if defined(PICO_DUO_XL) && !defined(XL_HDMI_NO_AUDIO)
#define XL_HDMI_NO_AUDIO 0               /* 1: HDMI without sound (a split test) */
#endif

#ifdef PICO_DUO_XL
/* The driver's line interrupt reads its mode's timing (*timing_mode: porches,
 * sync, active pixels) on every line, from a const table in flash. With the
 * flash clock at 80 MHz (xl_set_flash_clock) and the XIP cache shared with
 * the emulator, a miss there can hold the interrupt past its line: the DMA
 * runs a stale buffer, the driver restarts its stream, and the display loses
 * sync for a moment - HDMI dropping out every few seconds on the bench,
 * 2026-12-11 (the adapter's HDMI didn't: its hdmi_out.cpp,
 * keep_running_during_flash_writes, has had this copy all along). A copy in
 * RAM, pointed to right after each init (hdmi_start). Everything else the
 * interrupt and the sound feed touch per line or packet is in RAM already
 * (checked in the .elf: the handlers, hdmi_line, the queue, the islands, the
 * maps and palettes). timing_mode is private: reached the standard way, an
 * explicit instantiation (which skips access checks) handing out its
 * member pointer. */
struct xl_timing_tag { typedef const struct dvi_timing *pimoroni::DVHSTX::*type; friend type xl_member(xl_timing_tag); };
template <typename Tag, typename Tag::type M> struct xl_member_of { friend typename Tag::type xl_member(Tag) { return M; } };
template struct xl_member_of<xl_timing_tag, &pimoroni::DVHSTX::timing_mode>;
static struct dvi_timing xl_timing_ram;
/* (the same way to the driver's line counter: where the beam is) */
struct xl_scanline_tag { typedef volatile int pimoroni::DVHSTX::*type; friend type xl_member(xl_scanline_tag); };
template struct xl_member_of<xl_scanline_tag, &pimoroni::DVHSTX::v_scanline>;
/* Diagnosis of the tearing (bench 2026-12-12: Galaga too, which the Fruit Jam
 * shows clean): at each render's start (galagino.cpp update_screen) - is core
 * 1 still in its emulated frame (it then changes the game's video memory
 * under the render), and how far the beam is already (the output line: 0 to
 * the blanking's lines are the vertical blank, the picture after). */
extern "C" volatile unsigned long g_emu_busy, g_emu_busy_max;
static volatile uint32_t xl_render_overlap = 0, xl_render_late_max = 0, xl_render_n = 0;
/* The once-a-second numbers (Video::write left them due), timed: on the
 * bench a 21 ms hold-up of core 0 came once a second. */
static uint32_t xl_stats_us = 0;
/* HDMI sync loss hunt (bench 2026-12-13: the TV loses the picture a few
 * times a game, HDMI only too; the driver's frame count stays 60): the line
 * interrupt's gaps (hdmi_line) - one late by more than XL_GAP_US means the
 * driver's DMA may have run out of lines for the HSTX - and the HSTX FIFO's
 * level as it sees it; a line on the debug UART at once (xl_hdmi_watch), with
 * what was going on, to match with the TV's blank-outs. */
#ifndef XL_GAP_US
#define XL_GAP_US 100
#endif
static volatile uint32_t xl_gap_n = 0, xl_gap_us = 0, xl_gap_line = 0, xl_gap_row = 0, xl_gap_ms = 0;
static volatile uint32_t xl_gap_max = 0, xl_fifo_min = 0xFF, xl_fifo_empty = 0;
static volatile bool xl_gap_lcd = false, xl_gap_emu = false;
static volatile uint32_t xl_probe_ms = 0, xl_probe_us = 0;     /* the TV check (Auto): when, how long */
/* (Later, 2026-12-13: the blank-outs stayed with 3 cables, 2 monitors, on
 * battery. dvhstx restarts its stream - DMA aborted, the HSTX reset, the
 * frame begun again mid-way - when its interrupt comes too late for the DMA
 * ring (4 channels with sound: each active line is 2 transfers, so 2 lines
 * of slack, half of what it has without), and the frame count per second
 * stays ~60: that check couldn't see one. Here each frame's length (from
 * its first picture line, hdmi_line): one off by more than XL_ODD_US from
 * the one before = a restart (or a mode change), a line at once with what
 * was going on.) */
#ifndef XL_ODD_US
#define XL_ODD_US 100
#endif
static volatile uint32_t xl_odd_n = 0, xl_odd_us = 0, xl_odd_prev = 0, xl_odd_ms = 0, xl_odd_row = 0;
static volatile bool xl_odd_lcd = false, xl_odd_emu = false;
static void xl_hdmi_watch(void);
static bool lcd_y_now(void);                               /* an LCD frame going (below) */
static void xl_wait_extras(void) {
  xl_hdmi_watch();
  Video *v = xl_stats_video;
  if (!v) return;
  xl_stats_video = nullptr;
#if defined(XL_STATS) && !XL_STATS
  return;                                   /* (a test, -DXL_STATS=0: no numbers - do the blank-outs follow them?) */
#endif
  const uint32_t t0 = time_us_32();
  v->xl_stats_tick();
  const uint32_t d = time_us_32() - t0;
  if (d > 1000) xl_stats_us = d;            /* (the second the numbers went out) */
}
void video_xl_render_start(void) {
  xl_render_n++;
  if (g_emu_busy) xl_render_overlap++;
  const uint32_t line = (uint32_t)(hdmi.*xl_member(xl_scanline_tag()));
  if (line > xl_render_late_max) xl_render_late_max = line;
}
/* (Also: the DMA first on the bus. Only in a game, HDMI lost sync every few
 * seconds (bench 2026-12-11, the arcade and Pico2Atari8 alike, never on the
 * game list): then both cores hammer SRAM (the emulator, the render, the
 * LCD's scaler) and the HSTX's DMA, round-robin with them, can fall behind
 * the HSTX FIFO - the TMDS stream breaks without the driver noticing (no
 * stream restart). dvhstx doesn't set the bus priority; PicoDVI does, for
 * this. The other DMA users - the LCD's SPI, I2S - are a few MB/s.) */
#include "hardware/structs/bus_ctrl.h"
/* (A test: -DXL_HSTX_DRIVE_MA=8 / 12 and -DXL_HSTX_SLEW_FAST=1 - the HSTX
 * pads (GPIO 12-19) stronger than dvhstx's 4 mA, slow slew. The stream never
 * restarts when the display loses sync in games (60 HDMI frames every
 * second, bench 2026-12-12): the link itself may be marginal on this board.)
 * Default 8 mA, slow slew since 2026-12-13: bench, 5 m cable - at 4 mA the TV
 * lost the picture several times a game, at 8 mA and at 12 mA + fast slew
 * about once (no late line interrupts, the FIFO never empty: the link); 8 mA
 * slow, the gentler edges of the two (less noise). */
#ifndef XL_HSTX_DRIVE_MA
#define XL_HSTX_DRIVE_MA 8
#endif
#ifndef XL_HSTX_SLEW_FAST
#define XL_HSTX_SLEW_FAST 0
#endif
static void xl_hdmi_pins_reset(void);       /* video.cpp, the Duo XL's LCD part */
static void xl_hdmi_pins(bool on);
#if XL_DEBUG_UART
/* The blank-out hunt, 2026-12-13: the restarts (a frame of 9450 us) come with
 * HDMI sound only - each active line is two DMA transfers then, and the
 * driver's interrupt has ~40 us (2 headers + 1 line of pixels) before its
 * ring runs a stale buffer and it restarts the stream - while the line
 * interrupt gaps (hdmi_line, every 2nd line) never passed 69 us. DMA_IRQ_2 is
 * at the highest priority: only interrupts off on core 0 (or a bus stall) can
 * hold it up. Here the driver's handler is wrapped: each entry timed from the
 * one before (32 us at most: a blanking line); one later than XL_IRQ_LATE_US
 * keeps where core 0 was when it got in - the stacked PC, the instruction
 * after the one that let interrupts back on (the ELF names it). */
#include "hardware/irq.h"
#ifndef XL_IRQ_LATE_US
#define XL_IRQ_LATE_US 40
#endif
extern "C" { irq_handler_t xl_dma2_orig_c = nullptr; }
static volatile uint32_t xl_irq_last = 0, xl_irq_late_n = 0, xl_irq_gap_max = 0, xl_irq_pend_max = 0;
/* the last 16 late entries (a ring: printed when a restart is seen, so the
 * log's own output - a late entry too, xl_uart_puts - comes after them) */
struct XlLate { uint32_t us, pc, lr, ms, pend; };
static XlLate xl_late_ring[16];
extern "C" void __not_in_flash_func(xl_irq_probe)(const uint32_t *frame) {
  const uint32_t now = timer_hw->timerawl;
  const uint32_t gap = now - xl_irq_last;
  xl_irq_last = now;
  const uint32_t pend = (uint32_t)__builtin_popcount(dma_hw->intr & ((1u << pimoroni::DVHSTX::NUM_AUDIO_CHANS) - 1));
  if (pend > xl_irq_pend_max) xl_irq_pend_max = pend;
  if (gap >= 100000) return;                /* (the first, or after a mode change) */
  if (gap > xl_irq_gap_max) xl_irq_gap_max = gap;
  if (gap > XL_IRQ_LATE_US) {
    XlLate &e = xl_late_ring[xl_irq_late_n & 15];
    e.us = gap;
    e.pc = frame[6];                        /* (the exception frame: r0-r3, r12, lr, pc, xpsr) */
    e.lr = frame[5];
    e.ms = now / 1000;
    e.pend = pend;
    xl_irq_late_n++;
  }
}
extern "C" __attribute__((naked, section(".time_critical.xl_dma2_wrap"))) void xl_dma2_wrap(void) {
  __asm volatile(
    "tst lr, #4\n\t"
    "ite eq\n\t"
    "mrseq r0, msp\n\t"
    "mrsne r0, psp\n\t"
    "push {r0, lr}\n\t"
    "bl xl_irq_probe\n\t"
    "pop {r0, lr}\n\t"
    "ldr r1, =xl_dma2_orig_c\n\t"
    "ldr r1, [r1]\n\t"
    "bx r1\n\t"
    ".ltorg\n\t");
}
/* After each hdmi.init (xl_timing_to_ram): the driver's handler, wrapped */
static void xl_irq_wrap(void) {
  const irq_handler_t cur = irq_get_exclusive_handler(DMA_IRQ_2);
  if (!cur || cur == xl_dma2_wrap) return;
  const uint32_t s = save_and_disable_interrupts();
  irq_remove_handler(DMA_IRQ_2, cur);
  xl_dma2_orig_c = cur;
  irq_set_exclusive_handler(DMA_IRQ_2, xl_dma2_wrap);
  xl_irq_last = timer_hw->timerawl - 200000;  /* (the next entry: not timed) */
  restore_interrupts(s);
}
#endif
static void xl_timing_to_ram(void) {
  bus_ctrl_hw->priority = BUSCTRL_BUS_PRIORITY_DMA_W_BITS | BUSCTRL_BUS_PRIORITY_DMA_R_BITS;
  for (int i = 12; i <= 19; ++i) {
    gpio_set_drive_strength(i, XL_HSTX_DRIVE_MA >= 12 ? GPIO_DRIVE_STRENGTH_12MA :
                               XL_HSTX_DRIVE_MA >= 8 ? GPIO_DRIVE_STRENGTH_8MA : GPIO_DRIVE_STRENGTH_4MA);
    gpio_set_slew_rate(i, XL_HSTX_SLEW_FAST ? GPIO_SLEW_RATE_FAST : GPIO_SLEW_RATE_SLOW);
  }
  xl_hdmi_pins_reset();                     /* (the driver's start gave the pins to the HSTX again) */
#if XL_DEBUG_UART
  xl_irq_wrap();
#endif
  const struct dvi_timing *t = hdmi.*xl_member(xl_timing_tag());
  if (!t || t == &xl_timing_ram) return;
  xl_timing_ram = *t;
  __dmb();
  hdmi.*xl_member(xl_timing_tag()) = &xl_timing_ram;   /* (one word: the interrupt sees one or the other, the same values) */
}
#endif

/* The menus' canvas. fillScreen() fills TFT_eSPI's _width x _height, which a
 * sprite leaves at the panel size of the build flags (240 x 320 — init() never
 * runs on it), so it takes its real size (as Pico2Atari8's A8Canvas). */
class HdmiCanvas : public TFT_eSprite {
public:
  explicit HdmiCanvas(TFT_eSPI *parent) : TFT_eSprite(parent) {}
  void set_screen_size(int32_t w, int32_t h) {
    _init_width = _width = w;
    _init_height = _height = h;
  }
  /* An 8-bit sprite on memory we own (the start of frame_buf), set up as
   * TFT_eSprite::createSprite does — it has no way to take a buffer, and its
   * fields are protected. Never deleteSprite() it (that would free the
   * buffer): detach() instead. */
  uint8_t *attach(uint8_t *buf, int16_t w, int16_t h) {
    setColorDepth(8);
    _iwidth = _dwidth = _bitwidth = w;
    _iheight = _dheight = h;
    cursor_x = cursor_y = 0;
    _sx = _sy = 0;
    _sw = w;
    _sh = h;
    _scolor = TFT_BLACK;
    _img8 = _img8_1 = _img8_2 = buf;
    _img = (uint16_t *)buf;
    _img4 = buf;
    _created = true;
    rotation = 0;
    setViewport(0, 0, _dwidth, _dheight);
    setPivot(_iwidth / 2, _iheight / 2);
    return buf;
  }
  void detach(void) {
    _created = false;
    _img8 = _img8_1 = _img8_2 = nullptr;
    _img = nullptr;
    _img4 = nullptr;
    _vpOoB = true;
  }
};
static HdmiCanvas canvas(&tft);
TFT_eSPI &video_tft(void) { return canvas; }

static const int CANVAS_W = 320, CANVAS_H = 240;
static uint8_t * volatile canvas8 = nullptr;           /* the canvas's pixels (RGB332) */
static uint32_t hdmi_pal[256];                          /* RGB332 -> an RGB565 pixel twice */

/* The video mode: w x h the driver's frame size; scanline mode doubles it
 * (the callback draws whole output lines). Displays differ in what they take
 * (Pico2Atari8's first one: nothing at 640x480, but 720x400, 720x576 and
 * 800x480; 800x600 only sometimes). The 800x600 timing is fixed at the end of
 * this file. */
/* (Since: the game list's Screen row picks one, tried for 10 s before it is
 * kept (pico_menu.cpp), saved; button 3 held at power-on = the default -
 * as Pico2Atari8's Settings > Screen mode. hz: the game still runs at 60 Hz
 * in the 50 / 70 Hz modes, video_hdmi_emu_frames.) */
struct HdmiMode { uint16_t w, h; const char *name; uint8_t hz; };
static const HdmiMode HDMI_MODES[] = {
  { 320, 240, "640x480 60 Hz", 60 },
  { 360, 200, "720x400 70 Hz", 70 },
  { 360, 240, "720x480 60 Hz", 60 },
  { 360, 288, "720x576 50 Hz", 50 },
  { 400, 300, "800x600 60 Hz", 60 },
  { 400, 240, "800x480 60 Hz", 60 },
};
static const int HDMI_NMODES = sizeof(HDMI_MODES) / sizeof(HDMI_MODES[0]);
#ifndef PICO_HDMI_MODE
#define PICO_HDMI_MODE 5                                /* index into HDMI_MODES: 800x480 @ 60 Hz */
#endif
/* The mode to start in: pico_config.cpp's (saved; -1 = the default). */
extern "C" { volatile int g_hdmi_mode = -1; }
extern "C" void pico_config_save_hdmi_mode(int m);      /* pico_config.cpp (-1: the default) */
extern "C" int video_hdmi_mode_default(void);
static int hdmi_vmode = PICO_HDMI_MODE;                 /* the mode running */

static volatile bool hdmi_wanted = false, hdmi_started = false, hdmi_ok = false;
static volatile bool hdmi_game = false;                 /* lines from frame_buf, else the canvas */
static int out_words = 400, out_lines = 480;            /* the mode's line: words (2 pixels), lines */

/* The game picture: pic_words words from word pic_pad of each line. */
static const int HDMI_MAX_PX = 800, HDMI_MAX_LINES = 600;
static const uint16_t NO_ROW = 0xFFFF;
static const uint16_t ROW_BLEND = 0x8000;               /* row_map: the mean of this row and the next */
static const uint16_t COL_BLEND = 0x100;                /* col_map: the mean of this column and the next */
static int pic_words = 0, pic_pad = 0;
static uint16_t col_map[HDMI_MAX_PX];                   /* output pixel -> source column (| COL_BLEND) */
static uint16_t row_map[HDMI_MAX_LINES];                /* output line -> source row (| ROW_BLEND), NO_ROW = black */

/* Scale and Width (the game list's rows, as the Quad / Duo 5200 / Duo; kept
 * in the settings, pico_config.cpp; serial keys z / v in a game):
 *   Scale  Drop   - each output pixel / line from the source one nearest
 *                   its centre (at 5:3 some rows are 2 lines, some 1: a
 *                   scrolling picture's lines change thickness as they go)
 *          Sharp  - lines that straddle two rows show their mean; columns
 *                   as Drop (crisp across, steady lines when scrolling)
 *          Smooth - the same for columns too (default)
 *   Width  372 (the true shape at 480 lines, 5:3 both ways), 448 (each
 *          column twice, 1.2x wide), 560 (2.5x), 672 (3x) - about 2x the Quad's 186 / 224 /
 *          268 / 320 - each also "crop": the middle 240 of the 288 rows,
 *          each exactly twice (24 cut off top and bottom: 3 tile rows of
 *          score / lives each), 20 % taller. Other HDMI heights: in
 *          proportion (lines / 480).
 * A "mean" is a 50/50 blend (at 5:3 each straddling line / column is 1/3 -
 * 2/3, so it is the nearer). Made in the line interrupt: each source row once
 * per frame, scaled across into one of two row buffers; each line a copy of
 * one, or the mean of two. */
extern "C" { volatile int g_scale_mode = SCALE_SMOOTH; volatile int g_stretch = 2; }   /* (HDMI default: Smooth 448) */
extern "C" void pico_config_save_stretch(int idx);
extern "C" void pico_config_save_scale(int mode);
static const int HDMI_WIDTHS[4] = { 372, 448, 560, 672 };   /* (536 / 640 at first: no direct path, up to 87 % of core 0) */
static int pic_mode = -1, pic_step = -1;                /* what the maps were built for */

#pragma GCC push_options
/* no-tree-loop-distribute-patterns: the fill / copy loops must stay loops — GCC
 * makes them memset / memcpy calls otherwise, which live in flash (the line
 * interrupt must not touch flash). */
#pragma GCC optimize("O2", "no-tree-loop-distribute-patterns")

/* Two frame_buf pixels (byte-swapped RGB565) -> one output word, the first
 * in the low half: REV16 swaps the bytes of both halves at once. */
static inline __attribute__((always_inline)) uint32_t hdmi_px2(uint32_t a, uint32_t b) {
  uint32_t v = a | (b << 16), r;
  __asm__("rev16 %0, %1" : "=r"(r) : "r"(v));
  return r;
}

static inline __attribute__((always_inline)) void hdmi_fill(uint32_t *d, int n, uint32_t v) {
  for (int i = 0; i < n; i++) d[i] = v;
}

/* Diagnosis: the line interrupt's time and calls (the stats line, once a second). */
static volatile uint32_t hdmi_irq_us = 0, hdmi_irq_lines = 0;
#ifdef PICO_DUO_XL
static volatile uint32_t hdmi_irq_max = 0;   /* the longest line callback since the last stats line (us) */
#endif
/* core 0's render time per frame (galagino.cpp update_screen), for the same line */
volatile uint32_t g_hdmi_render_us = 0, g_hdmi_render_n = 0;
/* (Duo XL diagnosis, why a render is slow: the parts of g_hdmi_render_us over
 * the same frames - the line interrupt's time in it and Xevious's layers (xevious_render_row); each line interrupt's time also
 * counted into hdmi_irq_total, never cleared) */
volatile uint32_t g_rp_irq = 0, g_rp_bg = 0, g_rp_spr = 0, g_rp_fg = 0;
static volatile uint32_t hdmi_irq_total = 0;
uint32_t video_hdmi_irq_total(void) { return hdmi_irq_total; }

/* One output line (the driver's interrupt, core 1). */
static inline __attribute__((always_inline)) void hdmi_line_body(uint32_t active_line, uint32_t *dst);
#ifdef PICO_DUO_XL
static volatile bool xl_hdmi_pins_on = true;   /* HDMI's pins to the HSTX (xl_hdmi_pins, the LCD part) */
#endif
static void __not_in_flash_func(hdmi_line)(uint32_t v_scanline, uint32_t active_line, uint32_t *dst) {
  (void)v_scanline;
#ifdef PICO_DUO_XL
  {
    static uint32_t last = 0, frame_at = 0, period = 0;
    const uint32_t now = timer_hw->timerawl;
    if (active_line == 0) {                   /* a frame's first picture line: its length */
      if (frame_at) {
        const uint32_t p = now - frame_at;
        if (period && (p > period + XL_ODD_US || p + XL_ODD_US < period)) {
          xl_odd_n++;
          xl_odd_us = p;
          xl_odd_prev = period;
          xl_odd_ms = now / 1000;
          xl_odd_row = (uint32_t)cur_row;
          xl_odd_lcd = lcd_y_now();
          xl_odd_emu = g_emu_busy != 0;
        }
        period = p;
      }
      frame_at = now;
    }
    if (active_line != 0 && last) {
      const uint32_t gap = now - last;
      if (gap > xl_gap_max) xl_gap_max = gap;
      if (gap > XL_GAP_US) {
        xl_gap_n++;
        xl_gap_us = gap;
        xl_gap_line = active_line;
        xl_gap_row = (uint32_t)cur_row;
        xl_gap_ms = now / 1000;
        xl_gap_lcd = lcd_y_now();
        xl_gap_emu = g_emu_busy != 0;
      }
    }
    last = now;
    const uint32_t st = hstx_fifo_hw->stat;
    if ((st & HSTX_FIFO_STAT_LEVEL_BITS) < xl_fifo_min) xl_fifo_min = st & HSTX_FIFO_STAT_LEVEL_BITS;
    if (st & HSTX_FIFO_STAT_EMPTY_BITS) xl_fifo_empty++;
  }
  /* HDMI off in a game (Game screen LCD): nobody sees the line - no making
   * it (34 % of core 0, bench 2026-12-13: the LCD had no time left in Xevious) */
  if (!xl_hdmi_pins_on && hdmi_game) return;
#endif
  const uint32_t t0 = timer_hw->timerawl;
  hdmi_line_body(active_line, dst);
  const uint32_t dt = timer_hw->timerawl - t0;
  hdmi_irq_us += dt;
  hdmi_irq_total += dt;
  hdmi_irq_lines++;
#ifdef PICO_DUO_XL
  if (dt > hdmi_irq_max) hdmi_irq_max = dt;
#endif
}

/* The game rows, made once each into line_cache (and copied out for a row
 * shown twice). The line interrupt shares core 1 with the emulator: on the
 * board the first version (column map for every word, black sides written
 * on every line) took 16 us a line, 46 % of core 1, and the emulator ran at
 * 48 fps (2026-11-11). Now:
 *   - the black sides are written once per driver line buffer (it cycles
 *     through a few fixed ones), not on every line (border_buf);
 *   - 480 lines (5:3, the default): each 6 source pixels are exactly 5 output
 *     words — (s0 s0) (s1 s1) (s2 s3) (s3 s4) (s4 s5) — made from 3 word
 *     loads, no column map; 576 lines (2x): each source pixel twice;
 *   - rows shown twice: copied 8 words at a time.
 * Other heights: the column map, as before.
 * (Since: the Scale / Width rows above. The row cache is two rows (a line
 * may be the mean of two); the direct paths are by width: 372 at 480 lines
 * (5:3: Drop (s0 s0) (s1 s2) (s2 s3) (s3 s4) (s5 s5) by the pixel centres,
 * Smooth (s0 m01) (s1 m12) (s2 s3) (m34 s4) (m45 s5)) and 448 (each pixel
 * twice); other widths the column map. And the interrupt is on core 0 now.) */
static int pic_fast = 0;   /* 1: 372 Drop / Sharp, 3: 372 Smooth, 2: 448, 4 / 5: 560 (Smooth 5), 6: 672, 0: col_map */
static uint32_t *border_buf[4];                         /* line buffers whose sides are black (game) */
static int border_n = 0;
static bool border_game = false;                        /* border_buf is for the game picture */
/* The overlay box (Show FPS: fps and CPU, and the Scale / Width; the Scale /
 * Width alone for 3 s after a change and at game start): OV_W x OV_H pixels
 * drawn by core 0 (hdmi_overlay_draw, TFT_eSprite) into the back one of two
 * buffers, then swapped in; shown 2 x 2 at word OV_X, line OV_Y. Over the
 * picture where it reaches it (the widest widths), else in the side band. */
static const int OV_W = 80, OV_H = 42, OV_X = 4, OV_Y = 8;   /* (13 characters: "720x576 50 Hz") */
static uint16_t ov_buf[2][OV_W * OV_H];                 /* RGB565 (not byte-swapped) */
static const uint16_t * volatile ov_front = ov_buf[0];
static volatile bool ov_show = false, ov_clear = false;
static uint32_t row_buf[2][HDMI_MAX_PX / 2];            /* two source rows, scaled across */
static int row_buf_r[2] = { -1, -1 };

static inline __attribute__((always_inline)) uint32_t hdmi_rev16(uint32_t v) {
  uint32_t r;
  __asm__("rev16 %0, %1" : "=r"(r) : "r"(v));
  return r;
}

/* The mean of two RGB565 pixel pairs (each field's lowest bit dropped first,
 * so nothing carries into the next field or pixel). */
static inline __attribute__((always_inline)) uint32_t hdmi_mean(uint32_t a, uint32_t b) {
  return ((a & 0xF7DEF7DEu) >> 1) + ((b & 0xF7DEF7DEu) >> 1);
}

static inline __attribute__((always_inline)) void hdmi_copy(uint32_t *d, const uint32_t *s, int n) {
  for (; n >= 8; n -= 8, d += 8, s += 8) {
    const uint32_t a = s[0], b = s[1], c = s[2], e = s[3], f = s[4], g = s[5], h = s[6], i = s[7];
    d[0] = a; d[1] = b; d[2] = c; d[3] = e; d[4] = f; d[5] = g; d[6] = h; d[7] = i;
  }
  for (; n > 0; n--) *d++ = *s++;
}

/* Source row r, scaled across, into o (pic_words words). */
static inline __attribute__((always_inline)) void hdmi_make_row(int r, uint32_t *o) {
  const uint16_t *s = frame_buf + r * GAME_W;
  if (pic_fast == 1 || pic_fast == 3) {
    const uint32_t *w = (const uint32_t *)s;            /* 2 pixels a word (rows start word-aligned) */
    const bool smooth = pic_fast == 3;
    for (int g = 0; g < GAME_W / 6; g++, w += 3, o += 5) {
      const uint32_t a = hdmi_rev16(w[0]), b = hdmi_rev16(w[1]), c = hdmi_rev16(w[2]);   /* s0|s1, s2|s3, s4|s5 */
      const uint32_t s0 = a & 0xFFFFu, s1 = a >> 16, s2 = b & 0xFFFFu, s3 = b >> 16, s4 = c & 0xFFFFu, s5 = c >> 16;
      if (smooth) {
        const uint32_t m01 = hdmi_mean(s0, s1), m12 = hdmi_mean(s1, s2);
        const uint32_t m34 = hdmi_mean(s3, s4), m45 = hdmi_mean(s4, s5);
        o[0] = s0 | (m01 << 16);
        o[1] = s1 | (m12 << 16);
        o[2] = b;
        o[3] = m34 | (s4 << 16);
        o[4] = m45 | (s5 << 16);
      } else {
        o[0] = s0 | (s0 << 16);
        o[1] = s1 | (s2 << 16);
        o[2] = b;
        o[3] = s3 | (s4 << 16);
        o[4] = s5 | (s5 << 16);
      }
    }
    *o = hdmi_rev16(w[0]);                              /* the last 2 of 224: s222 s223 */
  } else if (pic_fast == 2) {
    const uint32_t *w = (const uint32_t *)s;            /* 2 pixels a load (rows start word-aligned) */
    for (int x = 0; x < GAME_W; x += 2, w++, o += 2) {
      const uint32_t a = hdmi_rev16(w[0]);              /* s0|s1 */
      o[0] = (a & 0xFFFFu) | (a << 16);
      o[1] = (a >> 16) | (a & 0xFFFF0000u);
    }
  } else if (pic_fast == 4 || pic_fast == 5) {
    /* 560 = 2.5x: each 2 source pixels -> 5: s0 s0 X s1 s1, X = s0 (Drop /
     * Sharp; its centre is on the boundary) or their mean (Smooth) */
    const uint32_t *w = (const uint32_t *)s;
    const bool smooth = pic_fast == 5;
    for (int g = 0; g < GAME_W / 4; g++, w += 2, o += 5) {
      const uint32_t a = hdmi_rev16(w[0]), b = hdmi_rev16(w[1]);   /* s0|s1, s2|s3 */
      const uint32_t s0 = a & 0xFFFFu, s1 = a >> 16, s2 = b & 0xFFFFu, s3 = b >> 16;
      const uint32_t x01 = smooth ? hdmi_mean(s0, s1) : s0, x23 = smooth ? hdmi_mean(s2, s3) : s2;
      o[0] = s0 | (s0 << 16);
      o[1] = x01 | (s1 << 16);
      o[2] = s1 | (s2 << 16);
      o[3] = s2 | (x23 << 16);
      o[4] = s3 | (s3 << 16);
    }
  } else if (pic_fast == 7 || pic_fast == 8) {
    /* 336 = 1.5x: each 4 source pixels -> 6: Drop / Sharp s0 s1 s1 s2 s3 s3
     * (by the pixel centres), Smooth s0 m01 s1 s2 m23 s3 */
    const uint32_t *w = (const uint32_t *)s;
    const bool smooth = pic_fast == 8;
    for (int g = 0; g < GAME_W / 4; g++, w += 2, o += 3) {
      const uint32_t a = hdmi_rev16(w[0]), b = hdmi_rev16(w[1]);   /* s0|s1, s2|s3 */
      const uint32_t s0 = a & 0xFFFFu, s1 = a >> 16, s2 = b & 0xFFFFu, s3 = b >> 16;
      if (smooth) {
        o[0] = s0 | (hdmi_mean(s0, s1) << 16);
        o[1] = s1 | (s2 << 16);
        o[2] = hdmi_mean(s2, s3) | (s3 << 16);
      } else {
        o[0] = a;
        o[1] = s1 | (s2 << 16);
        o[2] = s3 | (s3 << 16);
      }
    }
  } else if (pic_fast == 9) {
    /* 224 = 1x (720x400's zoomed-out step): the game's own pixels, 2 a word */
    const uint32_t *w = (const uint32_t *)s;
    for (int x = 0; x < GAME_W / 2; x++) o[x] = hdmi_rev16(w[x]);
  } else if (pic_fast == 6) {
    /* 672 = 3x: each source pixel three times */
    const uint32_t *w = (const uint32_t *)s;
    for (int g = 0; g < GAME_W / 2; g++, w++, o += 3) {
      const uint32_t a = hdmi_rev16(w[0]), s0 = a & 0xFFFFu, s1 = a >> 16;
      o[0] = s0 | (s0 << 16);
      o[1] = a;
      o[2] = s1 | (s1 << 16);
    }
  } else {
    const uint16_t *cm = col_map;
    for (int w = 0; w < pic_words; w++, cm += 2) {
      uint32_t px[2];
      for (int k = 0; k < 2; k++) {
        const uint32_t m = cm[k], c = m & 0xFF;
        uint32_t v = hdmi_rev16(s[c]) & 0xFFFFu;
        if (m & COL_BLEND) v = hdmi_mean(v, hdmi_rev16(s[c + 1]) & 0xFFFFu);
        px[k] = v;
      }
      o[w] = px[0] | (px[1] << 16);
    }
  }
}

/* Row r scaled across, from the two-row cache (keep: a row not to evict). */
static inline __attribute__((always_inline)) const uint32_t *hdmi_row(int r, int keep) {
  if (row_buf_r[0] == r) return row_buf[0];
  if (row_buf_r[1] == r) return row_buf[1];
  const int k = (row_buf_r[0] == keep) ? 1 : (row_buf_r[1] == keep) ? 0
              : (row_buf_r[0] < row_buf_r[1] ? 0 : 1);
  hdmi_make_row(r, row_buf[k]);
  row_buf_r[k] = r;
  return row_buf[k];
}

static inline __attribute__((always_inline)) void hdmi_line_body(uint32_t active_line, uint32_t *dst) {
  const int words = out_words;
  if (!hdmi_game) {
    border_game = false;
    /* the canvas, each pixel twice across, each row twice down, centred */
    const uint8_t *c = canvas8;
    const int pad = (words - CANVAS_W) / 2;
    const int r = ((int)active_line - (out_lines - 2 * CANVAS_H) / 2) >> 1;
    if (!c || r < 0 || r >= CANVAS_H || pad < 0) { hdmi_fill(dst, words, 0); return; }
    hdmi_fill(dst, pad, 0);
    hdmi_fill(dst + pad + CANVAS_W, words - pad - CANVAS_W, 0);
    const uint8_t *s = c + r * CANVAS_W;
    uint32_t *d = dst + pad;
    for (int x = 0; x < CANVAS_W; x++) d[x] = hdmi_pal[s[x]];
    return;
  }
  if (!border_game) { border_game = true; border_n = 0; }   /* the canvas used other sides */
  if (ov_clear) { ov_clear = false; border_n = 0; }         /* the box went: sides black again */
  if (active_line == 0) row_buf_r[0] = row_buf_r[1] = -1;   /* a new frame: frame_buf may have changed */
  const int rm = active_line < (uint32_t)out_lines ? row_map[active_line] : NO_ROW;
  if (rm == NO_ROW) {
    hdmi_fill(dst, words, 0);                           /* (sides black too: border_buf stays right) */
    return;
  }
  const int n = pic_words, pad = pic_pad;
  bool sides = false;
  for (int i = 0; i < border_n; i++) if (border_buf[i] == dst) { sides = true; break; }
  if (!sides) {
    hdmi_fill(dst, pad, 0);
    hdmi_fill(dst + pad + n, words - pad - n, 0);
    if (border_n < 4) border_buf[border_n++] = dst;
  }
  const int r = rm & 0x7FFF;
  const uint32_t *a = hdmi_row(r, -1);
  uint32_t *d = dst + pad;
  if (rm & ROW_BLEND) {
    const uint32_t *b = hdmi_row(r + 1, r);
    int w = 0;                                        /* 4 words a pass (fewer loop steps) */
    for (; w + 4 <= n; w += 4) {
      const uint32_t a0 = a[w], a1 = a[w + 1], a2 = a[w + 2], a3 = a[w + 3];
      const uint32_t b0 = b[w], b1 = b[w + 1], b2 = b[w + 2], b3 = b[w + 3];
      d[w] = hdmi_mean(a0, b0); d[w + 1] = hdmi_mean(a1, b1);
      d[w + 2] = hdmi_mean(a2, b2); d[w + 3] = hdmi_mean(a3, b3);
    }
    for (; w < n; w++) d[w] = hdmi_mean(a[w], b[w]);
  } else {
    hdmi_copy(d, a, n);
  }
  /* the overlay box (FPS / Scale / Width), top left, each pixel 2 x 2; on
   * the other lines its columns are made black where they are side band
   * (a driver line buffer may still hold the box from an earlier line) */
  if (ov_show) {
    const int ol = (int)active_line - OV_Y;
    if (ol >= 0 && ol < 2 * OV_H) {
      const uint16_t *s = ov_front + (ol >> 1) * OV_W;
      uint32_t *o = dst + OV_X;
      for (int x = 0; x < OV_W; x++) { const uint32_t p = s[x]; o[x] = p | (p << 16); }
    } else if (OV_X < pad) {
      hdmi_fill(dst + OV_X, (OV_X + OV_W < pad ? OV_W : pad - OV_X), 0);
    }
  }
}

#pragma GCC pop_options

/* One axis's map: out output pixels / lines from n source ones starting at
 * first, each from the source one under its centre (Drop), or the mean of
 * two where it straddles them with at least a quarter in each (blend). */
static void hdmi_axis(uint16_t *map, int out, int n, int first, int src_len, bool blend, uint16_t flag) {
  for (int i = 0; i < out; i++) {
    const int start = i * n, end = start + n;           /* in 1/out source pixels */
    const int a = start / out, bound = (a + 1) * out;
    int v = (2 * start + n) / (2 * out);                /* under the centre */
    bool mix = false;
    if (blend && end > bound) {                         /* straddles a and a + 1 */
      const int in_a = bound - start, in_b = end - bound;
      if (4 * in_a >= n && 4 * in_b >= n) { v = a; mix = true; }
    }
    v += first;
    if (v >= src_len) v = src_len - 1;
    if (mix && v + 1 >= src_len) mix = false;
    map[i] = (uint16_t)(v | (mix ? flag : 0));
  }
}

/* Width step -> output pixels for the mode running: the 480-line width in
 * proportion to its lines, snapped to a width with a direct path (372, 448,
 * 560, 672) when one is within 10 % and fits, else even and at most the
 * line (the column map). 720x576: 448 / 560 / 672 / 672; 640x480: 372 /
 * 448 / 560 / 560; 720x400: 310 / 372 / 448 / 560 (since: 336 / 372 / 448 / 560,
 * zoomed out 224 / 336 / 372 / 448 - all with a direct path).
 * (Since: odd steps are "zoomed out", not cropped - the user found the crop
 * (the middle 240 rows, 20 % taller) zoomed the wrong way: the whole game,
 * smaller, at an exact height - hdmi_size.) */
static const int HDMI_FAST[6] = { 224, 336, 372, 448, 560, 672 };   /* widths with a direct path */
static int hdmi_snap(int px, int max) {
  int best = -1;
  if (px >= max) {                                      /* doesn't fit: the widest direct one that does */
    for (int i = 0; i < 6; i++) if (HDMI_FAST[i] <= max) best = HDMI_FAST[i];
    if (best > 0) return best;
    px = max;
  }
  for (int i = 0; i < 6; i++)
    /* (within 15 %: was 10 - 720x400's zoomed-out 298 then had no direct path) */
    if (HDMI_FAST[i] <= max && 20 * abs(HDMI_FAST[i] - px) <= 3 * px && (best < 0 || abs(HDMI_FAST[i] - px) < abs(best - px)))
      best = HDMI_FAST[i];
  return best > 0 ? best : (px & ~1);
}

/* Width step -> the picture's size in the mode running. Even steps: full
 * height, widths 372 / 448 / 560 / 672 at 480 lines (in proportion
 * elsewhere). Odd steps ("zoomed out"): the whole game smaller, at the
 * largest exact height below full - a multiple of 144 (1.5x = 432 at 480
 * and 576 lines, 2x = 576 at 600, 1x = 288 at 400) - and widths 336 (the
 * true shape: 1.5x both ways at 432) / 448 / 560 / 672 in proportion;
 * black all round. */
static void hdmi_size(int step, int *px_out, int *lines_out) {
  static const int OUT_W[4] = { 336, 448, 560, 672 };   /* at 432 lines */
  const int full = out_lines < HDMI_MAX_LINES ? out_lines : HDMI_MAX_LINES;
  const int max = 2 * out_words < HDMI_MAX_PX ? 2 * out_words : HDMI_MAX_PX;
  int lines = full, px;
  if (step & 1) {
    lines = 0;
    for (int h = 288; h < full; h += 144) lines = h;
    if (lines == 0) lines = full;
    px = OUT_W[(step >> 1) & 3] * lines / 432;
  } else {
    px = HDMI_WIDTHS[(step >> 1) & 3] * lines / 480;
  }
  *px_out = hdmi_snap(px, max);
  *lines_out = lines;
}
static int hdmi_width(int step) { int px, l; hdmi_size(step, &px, &l); return px; }
static int hdmi_height(int step) { int px, l; hdmi_size(step, &px, &l); return l; }

/* The game picture's maps for the mode just started: full height, square
 * pixels (224 x 288 scaled the same both ways), centred across.
 * (Since: for the Scale / Width settings; core 0, in the vertical blank -
 * Video::write's first strip of a frame - or before the game picture. And
 * the zoomed-out steps: fewer lines, centred down too.) */
static void hdmi_geometry(void) {
  const int mode = g_scale_mode, step = (g_stretch >= 0 && g_stretch < 8) ? g_stretch : 0;
  const int lines = out_lines < HDMI_MAX_LINES ? out_lines : HDMI_MAX_LINES;
  int px, pic_lines;
  hdmi_size(step, &px, &pic_lines);
  const int top = (lines - pic_lines) / 2;
  hdmi_axis(col_map, px, GAME_W, 0, GAME_W, mode == SCALE_SMOOTH, COL_BLEND);
  for (int l = 0; l < HDMI_MAX_LINES; l++) row_map[l] = NO_ROW;
  hdmi_axis(row_map + top, pic_lines, GAME_H, 0, GAME_H, mode != SCALE_DROP, ROW_BLEND);
  pic_words = px / 2;
  pic_pad = (out_words - pic_words) / 2;
  /* the direct paths (hdmi_make_row): 372 = 5:3, 448 = 2x, 560 = 2.5x,
   * 672 = 3x, 336 = 1.5x across */
  pic_fast = px == 372 ? (mode == SCALE_SMOOTH ? 3 : 1) : px == 2 * GAME_W ? 2
           : px == 560 ? (mode == SCALE_SMOOTH ? 5 : 4) : px == 672 ? 6
           : px == 336 ? (mode == SCALE_SMOOTH ? 8 : 7) : px == GAME_W ? 9 : 0;
  pic_mode = mode;
  pic_step = step;
  border_n = 0;                                         /* the sides moved */
  row_buf_r[0] = row_buf_r[1] = -1;
}

static void hdmi_pal_332(void) {
  for (int i = 0; i < 256; i++) {
    uint32_t r = (i >> 5) & 7, g = (i >> 2) & 7, b = i & 3;
    uint32_t c = ((r * 31 / 7) << 11) | ((g * 63 / 7) << 5) | (b * 31 / 3);
    hdmi_pal[i] = c | (c << 16);
  }
}

#ifdef A8_HDMI_AUDIO
/* ---- sound over HDMI ------------------------------------------------------
 * As Pico2Atari8's a8_display.cpp: the driver sends 16-bit stereo in data
 * islands in the blanking (its dvhstx_audio.cpp and pico_hdmi's packet code,
 * compiled at the end of this file and in pico_freertos_stubs.c), from a
 * queue of encoded packets (36 KB, in RAM). pico_audio.cpp puts the game's
 * samples into its HDMI ring instead of I2S (Sound row / serial key o); the
 * feed here takes them, resamples them to 48000 Hz (= exactly 2 x Galagino's
 * 24000; Donkey Kong's 11765 interpolated) and keeps the queue
 * HDMI_AUDIO_TARGET packets deep. On core 0 - the HDMI core here (Pico2Atari8:
 * core 1, its HDMI core) - from the frame wait and between the render strips. The output
 * always starts with sound (hdmi_start). */
extern "C" {
#include "drivers/dvhstx/audio_config.h"
#include "pico_hdmi/hstx_packet.h"
#include "pico_hdmi/hstx_data_island_queue.h"
}
#include "pico_audio.h"
static const uint32_t HDMI_AUDIO_RATE = 48000;
static const uint32_t HDMI_AUDIO_TARGET = 200;          /* packets queued (4 frames each): 16.7 ms */
static volatile bool hdmi_audio_on = false;
static int hdmi_audio_frame = 0;                        /* the packets' frame counter (channel status) */
static int16_t ha_prev = 0, ha_cur = 0;                 /* the two input samples around the output one */
static uint32_t ha_pos = 0;                             /* its place between them, 16.16 */

/* Core 0: top the queue up from the HDMI ring. */
#ifdef PICO_DUO_XL
/* Diagnosis (the HDMI sound's silence packets, ~500 a second on the bench
 * 2026-12-12 with the ring well filled): the longest wait between two feeds,
 * the lowest queue level a feed found, feeds the ring was short for. */
static uint32_t ha_last_call = 0, ha_gap_max = 0, ha_level_min = 0xFFFF, ha_short = 0;
#endif
static void __no_inline_not_in_flash_func(hdmi_audio_feed)(void) {
  if (!hdmi_audio_on) return;
#ifdef PICO_DUO_XL
  {
    const uint32_t now = time_us_32();
    if (ha_last_call && now - ha_last_call > ha_gap_max) ha_gap_max = now - ha_last_call;
    ha_last_call = now;
    const uint32_t lvl = hstx_di_queue_get_level();
    if (lvl < ha_level_min) ha_level_min = lvl;
  }
#endif
#if defined(PICO_DUO_XL) && XL_HDMI_SILENT_AUDIO
  /* -DXL_HDMI_SILENT_AUDIO=1, a split test (blank-outs with HDMI sound, none
   * without it - bench 2026-12-13): the data islands, the ACR and the
   * InfoFrames as ever, but no game samples queued - every audio packet the
   * driver's own silent one. Blanks here: the islands / their timing; none:
   * the sample packets we make. */
  return;
#endif
  const int rate = pico_audio_hdmi_rate();
  if (rate <= 0) return;
  const uint32_t step = (uint32_t)(((uint64_t)rate << 16) / HDMI_AUDIO_RATE);
  const bool in_hsync = hstx_di_queue_get_hsync_active();
  while (hstx_di_queue_get_level() < HDMI_AUDIO_TARGET) {
    /* the input samples 4 output ones need: all there, or wait for them */
    const uint32_t need = (ha_pos + 4 * step) >> 16;
    if (pico_audio_hdmi_avail() < need) {               /* nothing due: the driver sends silence */
#ifdef PICO_DUO_XL
      ha_short++;
#endif
      return;
    }
    audio_sample_t f[4];
    for (int k = 0; k < 4; k++) {
      while (ha_pos >= 0x10000u) {
        int16_t s;
        pico_audio_hdmi_take(&s, 1);
        ha_prev = ha_cur;
        ha_cur = s;
        ha_pos -= 0x10000u;
      }
      const int32_t v = ha_prev + (((int32_t)ha_cur - ha_prev) * (int32_t)ha_pos >> 16);
      f[k].left = f[k].right = (int16_t)v;
      ha_pos += step;
    }
    hstx_packet_t packet;
    const int next = hstx_packet_set_audio_samples_cs_rate(&packet, f, 4, hdmi_audio_frame, HDMI_AUDIO_RATE);
    hstx_data_island_t island;
    hstx_encode_data_island(&island, &packet, false, in_hsync);
    if (!hstx_di_queue_push(&island)) return;          /* (below the target: has room) */
    hdmi_audio_frame = next;
  }
}

/* The game list (pico_input.cpp buttons_get): the feed, as the frame wait does in a game. */
extern "C" void video_hdmi_audio_poll(void) { hdmi_audio_feed(); }

/* pico_audio.cpp: is the HDMI output carrying sound (before it starts: it
 * will). */
bool a8_display_hdmi_audio(void) { return hdmi_started ? hdmi_audio_on : true; }
uint32_t a8_display_hdmi_audio_gaps(void) { return hstx_di_queue_silence_count; }
#else
static inline void hdmi_audio_feed(void) {}
#endif

/* Starts the output (Video::begin, core 0). The driver's interrupt runs on
 * the core that starts it: core 0, the renderer's, since the USB host moved
 * to core 1 next to the emulator (Pico2Atari8's split). (Was video_core1_poll,
 * called by setup1 on core 1: the line interrupt took 46 %, then 15 %, of the
 * emulator's core.) */
static void hdmi_start(int m) {
  /* the Fruit Jam's HSTX pins (its variant): CK+ 13, D0+ 15, D1+ 17, D2+ 19 */
  static const pimoroni::DVHSTXPinout pins = { PIN_CKP, { PIN_D0P, PIN_D1P, PIN_D2P } };
  if (m < 0 || m >= HDMI_NMODES) m = (PICO_HDMI_MODE >= 0 && PICO_HDMI_MODE < HDMI_NMODES) ? PICO_HDMI_MODE : 5;
  if (hdmi_started) hdmi.reset();                       /* a mode change (Screen row) */
  hdmi_vmode = m;
  hdmi.set_scanline_callback(hdmi_line);
#ifdef A8_HDMI_AUDIO
  /* Always with sound (data islands; silent while the sound goes to the
   * codec): switching the sound to HDMI then restarts nothing (Pico2Atari8:
   * restarting DVI <-> HDMI lost the picture on a display). A mode with no
   * room for it: picture only. */
#if defined(PICO_DUO_XL) && XL_HDMI_NO_AUDIO
  /* -DXL_HDMI_NO_AUDIO=1, a split test (HDMI losing sync in games, bench
   * 2026-12-11): picture only - no data islands (DVI) - as for a mode with
   * no room for sound, below. */
  hdmi_ok = false;
  hdmi_audio_on = false;
  if (true) {
    Serial.printf("[video] HDMI sound off (XL_HDMI_NO_AUDIO): picture only\n");
#else
  hdmi.enable_audio(HDMI_AUDIO_RATE);
  hdmi_audio_frame = 0;
  hdmi_ok = hdmi.init(HDMI_MODES[m].w, HDMI_MODES[m].h, pimoroni::DVHSTX::MODE_RGB565, false, pins);
  hdmi_audio_on = hdmi_ok;
  if (!hdmi_ok) {
    Serial.printf("[video] HDMI sound doesn't fit %s: picture only\n", HDMI_MODES[m].name);
#endif
    hdmi.enable_audio(0);
    hdmi_ok = hdmi.init(HDMI_MODES[m].w, HDMI_MODES[m].h, pimoroni::DVHSTX::MODE_RGB565, false, pins);
  }
#else
  hdmi_ok = hdmi.init(HDMI_MODES[m].w, HDMI_MODES[m].h, pimoroni::DVHSTX::MODE_RGB565, false, pins);
#endif
  if (hdmi_ok) {
    out_words = hdmi.get_width() / 2;
    out_lines = hdmi.get_height();
#ifdef PICO_DUO_XL
    xl_timing_to_ram();
#endif
  }
  hdmi_geometry();
  __dmb();
  hdmi_started = true;
}

/* Core 0, Video::begin: the canvas, then the output. */
static void hdmi_begin(void) {
  canvas.setColorDepth(8);
  canvas8 = canvas.attach((uint8_t *)frame_buf, CANVAS_W, CANVAS_H);   /* (no heap: frame_buf's start) */
  canvas.set_screen_size(CANVAS_W, CANVAS_H);   /* fillScreen(): all of it */
  canvas.fillSprite(TFT_BLACK);
  hdmi_pal_332();
  __dmb();
  hdmi_wanted = true;
  {
    /* Button 3 (GPIO 5, low when pressed; an input with pull-up by now)
     * held at power-on: the default mode, for a display that doesn't take
     * the saved one (as Pico2Atari8; button 1 is BOOT). */
#ifdef PICO_DUO_XL
    /* (the Duo XL: Red, the expander's bit 0 - GPIO 5 is its SD card's) */
    if (pico_input_xl_held(0) && g_hdmi_mode >= 0 && g_hdmi_mode != video_hdmi_mode_default()) {
#else
    if (digitalRead(5) == LOW && g_hdmi_mode >= 0 && g_hdmi_mode != video_hdmi_mode_default()) {
#endif
      Serial.println("[video] button 3 held: the default screen mode");
      g_hdmi_mode = -1;
      pico_config_save_hdmi_mode(-1);
    }
  }
  hdmi_start(g_hdmi_mode);
  const int m = hdmi_vmode;
  char funcs[9];
  for (int i = 0; i < 8; i++) funcs[i] = (char)('0' + (gpio_get_function(12 + i) & 0x1F) % 10);
  funcs[8] = 0;
  Serial.printf("[video] HDMI %s %s (%d x %d lines; game %d x %d at word %d), sys %lu MHz, "
                "clk_hstx %lu Hz, HSTX csr %08lx, GPIO 12-19 functions %s (0 = HSTX)\n",
                HDMI_MODES[m].name, !hdmi_started ? "NOT STARTED (core 1)" : hdmi_ok ? "running" : "FAILED",
                out_words * 2, out_lines, pic_words * 2, out_lines, pic_pad,
                (unsigned long)(clock_get_hz(clk_sys) / 1000000),
                (unsigned long)clock_get_hz(clk_hstx), (unsigned long)hstx_ctrl_hw->csr, funcs);
}

/* Core 0, the game's first strip: the output goes black (canvas8 = null),
 * the canvas lets go of frame_buf once the line interrupt is off it (two
 * frames), frame_buf is cleared and the lines come from it. */
static uint32_t ov_until = 0;                           /* the overlay box: Scale / Width shown alone until */

static void hdmi_game_start(void) {
#ifdef PICO_DUO_XL
  xl_lcd_to_game();                                   /* the LCD lets go of the canvas first */
#endif
  canvas8 = nullptr;
  __dmb();
  const uint32_t f0 = hdmi.get_frame_count();
  for (uint32_t t0 = millis(); hdmi.get_frame_count() - f0 < 2 && millis() - t0 < 100; ) delay(1);
  canvas.detach();
  memset(frame_buf, 0, sizeof(frame_buf));
  __dmb();
  hdmi_game = true;
  ov_until = millis() + 3000;                         /* the Scale / Width shown at the start */
  Serial.printf("[video] HDMI: game picture (heap free %d)\n", rp2040.getFreeHeap());
#ifdef PICO_DUO_XL
  xl_dbg("[xl] HDMI: game picture, heap %d\n", rp2040.getFreeHeap());
#endif
}

/* Core 0, galagino.cpp update_screen: wait for the next HDMI frame. The
 * driver counts a frame where its vertical blank starts (and sends an event,
 * __sev, then), so the frame rendered after this is in frame_buf before the
 * beam gets to it. 50 ms at most (no output: don't hang the game). */
/* (Since: returns the HDMI frames gone by since the last call - 1 when the
 * render kept up, more when it didn't; video_hdmi_emu_frames gives the game
 * that many frames, so it keeps its speed when a frame isn't drawn.) */
int video_hdmi_wait_vblank(void) {
  static uint32_t last = 0;
  const uint32_t t0 = time_us_32();
  uint32_t f;
#ifdef PICO_DUO_XL
  xl_wait_extras();                             /* the once-a-second numbers: here, after update_screen */
  if (hdmi_game) xl_tv_watch();                 /* Game screen Auto: HDMI unplugged / plugged in */
#endif
#ifdef PICO_DUO_XL
  /* The LCD's work stops XL_LCD_GUARD_US + its longest step before the next
   * frame is due (bench 2026-12-12: unguarded, a band made at the end of the
   * wait started the render 22 lines late - core 0 rewrote the top of
   * frame_buf while HDMI already showed it: tearing near the top). */
  static uint32_t frame_at = 0, frame_us = 16667;
#endif
  while ((f = hdmi.get_frame_count()) == last && time_us_32() - t0 < 50000) {
    hdmi_audio_feed();                          /* (HDMI sound: keep its queue topped up meanwhile) */
#ifdef PICO_DUO_XL
    if (hdmi_game && time_us_32() - frame_at + lcd_step_max + XL_LCD_GUARD_US < frame_us) {
      lcd_worked = false;                       /* the LCD's frame in this idle time (lcd_step) */
      const uint32_t s0 = time_us_32();
      lcd_step();
      if (lcd_worked) {
        const uint32_t d = time_us_32() - s0;
        if (d > lcd_step_max && d < 4000) lcd_step_max = d;   /* (4 ms+: interrupted - not the step's own) */
        continue;                               /* (more to make: no sleep) */
      }
    }
#endif
    __wfe();
  }
  const uint32_t gone = last ? f - last : 1;
  last = f;
#ifdef PICO_DUO_XL
  {
    const uint32_t now = time_us_32(), d = now - frame_at;
    if (gone == 1 && d > 12000 && d < 22000) frame_us = d;   /* (the mode's frame time, as measured) */
    frame_at = now;
  }
  lcd_render_busy = true;                        /* the render starts: the LCD's timer waits (xl_lcd_tick) */
  xl_lcd_render_start();                         /* the LCD's frame with this render */
#endif
  return gone > 4 ? 4 : (int)gone;               /* (a long stall: not a burst of frames) */
}

/* galagino.cpp update_screen, once per HDMI frame: how many 60 Hz game frames
 * to run for it - 1 at 60 Hz; at 50 Hz now and then 2, at 70 Hz now and then
 * 0 - so the game keeps its speed in every mode (a frame is shown twice, or
 * one isn't shown). */
/* galagino.cpp update_screen: tile row row (8 lines) of frame_buf to render
 * straight into once the game picture is up (else null: the strip buffer, and
 * Video::write copies it) - saves 36 strip copies a frame on core 0. */
unsigned short *video_hdmi_strip(int row) {
  return (hdmi_game && row >= 0 && row < GAME_H / 8) ? &frame_buf[row * 8 * GAME_W] : nullptr;
}

/* (Since: for `vblanks` HDMI frames - more than 1 when the render ran over
 * a frame, Xevious's test screens: the game was paced by the renders and ran
 * slow; now a frame isn't shown, the game keeps its speed.) */
int video_hdmi_emu_frames(int vblanks) {
  static uint32_t acc = 0;
  const uint32_t hz = HDMI_MODES[hdmi_vmode].hz;
  acc += 60u * (uint32_t)(vblanks > 0 ? vblanks : 1);
  const int n = (int)(acc / hz);
  acc -= (uint32_t)n * hz;
  return n;
}

/* ---- the Screen row (pico_menu.cpp, core 0, before a game) --------------- */
extern "C" int video_hdmi_modes(void) { return HDMI_NMODES; }
extern "C" int video_hdmi_mode(void) { return hdmi_vmode; }
extern "C" int video_hdmi_mode_default(void) {
  return (PICO_HDMI_MODE >= 0 && PICO_HDMI_MODE < HDMI_NMODES) ? PICO_HDMI_MODE : 5;
}
extern "C" const char *video_hdmi_mode_name(int m) {
  return m >= 0 && m < HDMI_NMODES ? HDMI_MODES[m].name : "?";
}
/* Switch the output (the menus' canvas stays); false if it didn't start. */
extern "C" bool video_hdmi_set_mode(int m) {
  hdmi_start(m);
  Serial.printf("[video] HDMI mode %s: %s (%d x %d)\n", HDMI_MODES[hdmi_vmode].name,
                hdmi_ok ? "running" : "FAILED", out_words * 2, out_lines);
  return hdmi_ok;
}
/* The Width row's label: the pixels of width step for the mode running. */
extern "C" int video_hdmi_width(int step) { return hdmi_width(step); }
extern "C" int video_hdmi_height(int step) { return hdmi_height(step); }   /* (zoomed-out steps: below full) */

/* ---- the overlay box and the Scale / Width changes (core 0) -------------- */
extern "C" volatile int g_show_fps;                     /* pico_config.cpp: the Show FPS row */
static TFT_eSprite ov_spr(&tft);                        /* 16-bit, OV_W x OV_H (heap, 5.5 KB) */
static float ov_fps = 0, ov_load = 0;
/* (bench 2026-12-13: the box showed the game's fps only - also the new
 * pictures on HDMI a second (a render that runs over shows a frame twice)
 * and, on the Duo XL with the LCD on, the LCD's frames: "G60 H60 L55") */
static float ov_scr = 0;
static int ov_lfps = -1;                           /* the LCD's frames/s, -1: not shown */
static bool ov_have_fps = false;
static uint32_t cfg_save_at = 0;                        /* save Scale / Width then (0: nothing to) */
static const char *const SCALE_NAMES[3] = { "Smooth", "Sharp", "Drop" };

/* Serial keys m / k (pico_input.cpp): m = the next screen mode - in the game
 * list the Screen row's FIRE (pico_menu.cpp takes it); in a game at once, for
 * 10 s, kept with k (saved), else back to the one before. */
static volatile bool mode_key = false, keep_key = false;
static int trial_old = -1;                              /* in a game: the mode before the trial */
static uint32_t trial_until = 0;                        /* the trial's end (0: none) */
static int trial_left_shown = -1;
extern "C" void video_hdmi_mode_key(void) { mode_key = true; }
extern "C" void video_hdmi_keep_key(void) { keep_key = true; }
extern "C" bool video_hdmi_take_mode_key(void) {        /* the game list */
  const bool k = mode_key;
  mode_key = false;
  keep_key = false;
  return k;
}

/* Draw the box into the back buffer and swap it in. */
static void hdmi_overlay_draw(void) {
  if (!ov_spr.getPointer()) {
    ov_spr.setColorDepth(16);
    if (!ov_spr.createSprite(OV_W, OV_H)) return;
  }
  ov_spr.fillSprite(TFT_BLACK);
  ov_spr.setTextSize(1);
  int y = 2;
  if (g_show_fps && ov_have_fps) {
    ov_spr.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    ov_spr.setCursor(2, y);
    if (ov_lfps >= 0) ov_spr.printf("G%.0f H%.0f L%d", ov_fps, ov_scr, ov_lfps);
    else              ov_spr.printf("G%.0f H%.0f", ov_fps, ov_scr);
    y += 10;
    ov_spr.setTextColor(ov_load < 80.0f ? TFT_GREEN : ov_load < 95.0f ? TFT_YELLOW : TFT_RED, TFT_BLACK);
    ov_spr.setCursor(2, y); ov_spr.printf("CPU %3.0f%%", ov_load); y += 10;
  }
  const int step = pic_step < 0 ? 0 : pic_step;
#ifdef PICO_DUO_XL
  if (xl_gs_toast_until && (int32_t)(xl_gs_toast_until - millis()) > 0) {   /* Yellow: the Game screen */
    static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
    const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
    ov_spr.setTextColor(TFT_YELLOW, TFT_BLACK);
    ov_spr.setCursor(2, y); ov_spr.print(GS[gs]);                     /* (no "Screen:": cut off, bench 2026-12-13) */
    const uint16_t *src = (const uint16_t *)ov_spr.getPointer();
    uint16_t *back = (ov_front == ov_buf[0]) ? ov_buf[1] : ov_buf[0];
    for (int i = 0; i < OV_W * OV_H; i++) back[i] = __builtin_bswap16(src[i]);
    __dmb();
    ov_front = back;
    return;
  }
#endif
  if (trial_until) {                                    /* a screen mode on trial (key m) */
    const int left = (int)((int32_t)(trial_until - millis()) + 999) / 1000;
    ov_spr.setTextColor(TFT_YELLOW, TFT_BLACK);
    ov_spr.setCursor(2, y); ov_spr.print(HDMI_MODES[hdmi_vmode].name); y += 10;
    ov_spr.setCursor(2, y); ov_spr.printf("k: keep %2d s", left > 0 ? left : 0);
    trial_left_shown = left;
  } else {
  ov_spr.setTextColor(TFT_CYAN, TFT_BLACK);
  ov_spr.setCursor(2, y); ov_spr.print(SCALE_NAMES[(pic_mode >= 0 && pic_mode < 3) ? pic_mode : 0]); y += 10;
  if (step & 1) { ov_spr.setCursor(2, y); ov_spr.printf("%dx%d", hdmi_width(step), hdmi_height(step)); }   /* zoomed out */
  else           { ov_spr.setCursor(2, y); ov_spr.printf("%d", hdmi_width(step)); }
  }
  const uint16_t *src = (const uint16_t *)ov_spr.getPointer();   /* byte-swapped (the sprite's) */
  uint16_t *back = (ov_front == ov_buf[0]) ? ov_buf[1] : ov_buf[0];
  for (int i = 0; i < OV_W * OV_H; i++) back[i] = __builtin_bswap16(src[i]);
  __dmb();
  ov_front = back;
}

/* Once a second (fps_stats_tick): the numbers, if Show FPS is on. */
static void hdmi_overlay_fps(float scr_fps, float emu_fps, float load) {
  ov_scr = scr_fps;
  ov_fps = emu_fps;
  ov_load = load;
  ov_have_fps = true;
#ifdef PICO_DUO_XL
  /* the LCD's own frames shown in the last second (in Both / LCD fewer than
   * the game's when it can't keep up) */
  uint32_t lfps;
  {
    static uint32_t lf_last = 0, lf_at = 0;
    const uint32_t lf = xl_lcd_frames_now(), lt = millis();
    lfps = (lf_at && lt != lf_at) ? (lf - lf_last) * 1000u / (lt - lf_at) : 0;
    lf_last = lf;
    lf_at = lt;
    ov_lfps = (hdmi_game && xl_lcd_game_on) ? (int)lfps : -1;
  }
#endif
  if (ov_show && g_show_fps) hdmi_overlay_draw();
#ifdef PICO_DUO_XL
  {
    static bool was_on = false;
    if (g_show_fps) {
      /* One sprite, made once and kept (2026-12-13): it was made and deleted
       * every second - the Arduino core's calloc / free run with interrupts
       * off on the core (malloc-lock.cpp), calloc zeroing the buffer so: up
       * to 66 us with HDMI's DMA interrupt held up, past the ~40 us its ring
       * has with sound (two transfers a line), and dvhstx restarted the
       * stream - the TV's blank-outs, once a second at most, caught by the
       * interrupt probe (xl_dma2_wrap) at interrupts() from __wrap_calloc /
       * deleteSprite and at drawChar here. */
      static TFT_eSprite s(&tft);
      static bool made = false;
      if (!made) {
        s.setColorDepth(16);
        made = s.createSprite(LCD_OV_W, LCD_OV_H) != nullptr;
      }
      if (made) {
        s.fillSprite(TFT_BLACK);
        s.setTextFont(1);
        s.setTextSize(1);
        s.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        s.setCursor(0, 0);  s.printf("%.0f", emu_fps);
        s.setTextColor(lfps >= 30 ? TFT_LIGHTGREY : TFT_YELLOW, TFT_BLACK);
        s.setCursor(0, 10); s.printf("L%lu", (unsigned long)lfps);
        s.setTextColor(load < 80.0f ? TFT_GREEN : load < 95.0f ? TFT_YELLOW : TFT_RED, TFT_BLACK);
        s.setCursor(0, 20); s.printf("%.0f%%", load);
        memcpy(lcd_ov_px, s.getPointer(), sizeof(lcd_ov_px));   /* (the sprite's: byte-swapped already) */
        lcd_ov_have = true;
        lcd_ov_dirty = true;
      }
    } else if (was_on) {
      lcd_ov_dirty = true;                  /* black again */
    }
    was_on = g_show_fps;
  }
#endif
}

/* Each frame's first strip (Video::write, in the vertical blank): a changed
 * Scale / Width (game list rows, serial keys z / v) gets new maps and is shown
 * for 3 s, and saved 3 s after the last change - a flash write power-cycles
 * the USB ports, so not on every key; then the box on or off. */
static void hdmi_frame_start(void) {
  const uint32_t now = millis();
  if (g_scale_mode != pic_mode || g_stretch != pic_step) {
    hdmi_geometry();
    ov_until = now + 3000;
    cfg_save_at = now + 3000;
    if (ov_show) hdmi_overlay_draw();
  }
  if (cfg_save_at && (int32_t)(now - cfg_save_at) >= 0) {
    cfg_save_at = 0;
    pico_config_save_scale(g_scale_mode);       /* no-op if unchanged */
    pico_config_save_stretch(g_stretch);
  }
  /* screen mode keys (m / k): the next mode now, on trial for 10 s */
  if (mode_key) {
    mode_key = false;
    if (!trial_until) trial_old = hdmi_vmode;
    video_hdmi_set_mode((hdmi_vmode + 1) % HDMI_NMODES);
    trial_until = now + 10000;
    if (!trial_until) trial_until = 1;
    ov_until = trial_until;
    keep_key = false;
    if (ov_show) hdmi_overlay_draw();
  }
  if (trial_until) {
    const int left = (int)((int32_t)(trial_until - now) + 999) / 1000;
    if (keep_key) {
      keep_key = false;
      trial_until = 0;
      pico_config_save_hdmi_mode(hdmi_vmode);
      Serial.printf("[video] screen mode %s kept\n", HDMI_MODES[hdmi_vmode].name);
      ov_until = now + 3000;
      if (ov_show) hdmi_overlay_draw();
    } else if (left <= 0) {
      trial_until = 0;
      video_hdmi_set_mode(trial_old);
      ov_until = now + 3000;
      if (ov_show) hdmi_overlay_draw();
    } else if (left != trial_left_shown && ov_show) {
      hdmi_overlay_draw();                      /* the countdown */
    }
  } else {
    keep_key = false;
  }
  const bool want = g_show_fps || (ov_until && (int32_t)(ov_until - now) > 0);
  if (!want) ov_until = 0;
  if (want && !ov_show) {
    hdmi_overlay_draw();
    ov_show = true;
  } else if (!want && ov_show) {
    ov_show = false;
    ov_clear = true;                            /* the line interrupt makes the sides black again */
  }
}
#endif  /* PICO_HDMI */

#ifdef PICO_TINY_SCREEN
/* 160x80 panel (Duo Ultimate test, PICO_DUO): the whole 224x288 frame is
 * box-filtered — each output pixel is the average of the ~2.8x2.8 source
 * pixels it covers — down to 80x103 in portrait (the 80x160 way up) or 62x80
 * in landscape, centred. Pixels stay byte-swapped RGB565 like frame_buf.
 * ~3 ms per frame on core 0; the push is tiny (16 KB at most). */
static const int TINY_PW = 80, TINY_PH = 103;   /* portrait */
static const int TINY_LW = 62, TINY_LH = 80;    /* landscape */
/* Landscape widths (menu Width row / MENU tap in a game): 62 = the true
 * shape (224x288 into 80 rows); 75 = exactly 3 source columns per output,
 * 1.2x wide; 112 = exactly 2, 1.8x wide. Even divisions keep thin vertical
 * lines steady (124 — 1.8 columns each, 2x wide — was tried and dropped);
 * 160 = the full panel, 2.6x wide, uneven (1.4 columns each). Each width
 * also has a "crop" step: scaled to 96 rows (exactly 3 source rows each) and
 * the middle 80 shown, 8 cut off top and bottom (3 tile rows of score / lives
 * each) — 20% taller. Steps: 62, 62 crop, 75, 75 crop, 112, ..., 160 crop. */
static const int TINY_STEPS = 8;
static const int TINY_WIDTHS[TINY_STEPS]  = { 62, 62, 75, 75, 112, 112, 160, 160 };
static const int TINY_VHEIGHT[TINY_STEPS] = { 80, 96, 80, 96,  80,  96,  80,  96 };   /* scaled height before the crop */
static const int TINY_MAXW = 160;
static uint16_t tiny_buf[TINY_MAXW * TINY_PH];
static int tiny_w, tiny_h, tiny_x, tiny_y;
static int tiny_vh, tiny_vy0;                   /* scaled height, first of its rows shown */
/* Landscape width index into TINY_WIDTHS, resampled straight to that many
 * columns (real detail, not doubled pixels). Set by the menu or a MENU tap in
 * a game (pico_input.cpp); the next frame re-centres, clears the borders and
 * saves it (pico_config.cpp). */
extern "C" { volatile int g_stretch = 0; }
extern "C" void pico_config_save_stretch(int idx);
static int tiny_stretch = 0;                    /* what the geometry was built for */

/* Scale row in the menu (both orientations here), kept in the settings
 * (pico_config.cpp). Each output pixel averages a window of source pixels:
 *   Smooth: all the ~2.8x2.8 (3.6x3.6 landscape) pixels it covers (default)
 *   Sharp:  only the 2x2 at its centre — crisper, still no dropped detail
 *           at the 2-3 px scale of most lines
 *   Drop:   the one pixel at its centre (nearest neighbour) */
#if !(defined(PICO_GALAGINO_LANDSCAPE_AREA) && defined(PICO_GALAGINO_LANDSCAPE_HSCALE))
extern "C" { volatile int g_scale_mode = SCALE_SMOOTH; }
#endif
static uint8_t tiny_cs[TINY_MAXW], tiny_cn[TINY_MAXW]; /* per output column: first source column, count */
static uint16_t tiny_rs[TINY_PH];                    /* per output row: first source row */
static uint8_t tiny_rn[TINY_PH];                     /*   and count */
static int tiny_mode = -1;                           /* mode the windows were built for */

static void tiny_window(int i, int n, int len, int mode, int &s, int &c) {
  const int a = i * len / n, b = (i + 1) * len / n;   /* the pixels it covers */
  if (mode == SCALE_DROP)       { s = (a + b) / 2; c = 1; }
  else if (mode == SCALE_SHARP) { s = (a + b - 1) / 2; c = 2; if (s + 2 > len) s = len - 2; }
  else                          { s = a; c = b - a; }
}

static void tiny_build(int mode) {
  int s, c;
  for (int i = 0; i < tiny_w; i++) { tiny_window(i, tiny_w, GAME_W, mode, s, c); tiny_cs[i] = s; tiny_cn[i] = c; }
  for (int i = 0; i < tiny_h; i++) { tiny_window(tiny_vy0 + i, tiny_vh, GAME_H, mode, s, c); tiny_rs[i] = s; tiny_rn[i] = c; }
  tiny_mode = mode;
}

static void tiny_setup(int w, int h, int panel_w, int panel_h, int vh = 0) {
  tiny_w = w; tiny_h = h;
  tiny_vh = vh > h ? vh : h;                         /* > h: crop to the middle h rows */
  tiny_vy0 = (tiny_vh - h) / 2;
  tiny_x = (panel_w - w) / 2;
  tiny_y = (panel_h - h) / 2;
  tiny_mode = -1;                                    /* windows built on the first frame */
}

static void downscale_tiny(const uint16_t *src, uint16_t *dst) {
  if (g_scale_mode != tiny_mode) tiny_build(g_scale_mode);
  uint16_t sr[TINY_MAXW], sg[TINY_MAXW], sb[TINY_MAXW];
  for (int oy = 0; oy < tiny_h; oy++) {
    const int y0 = tiny_rs[oy], y1 = y0 + tiny_rn[oy];
    memset(sr, 0, sizeof(sr)); memset(sg, 0, sizeof(sg)); memset(sb, 0, sizeof(sb));
    for (int sy = y0; sy < y1; sy++) {
      const uint16_t *row = src + (size_t)sy * GAME_W;
      for (int ox = 0; ox < tiny_w; ox++) {
        unsigned r = 0, g = 0, b = 0;
        for (int sx = tiny_cs[ox]; sx < tiny_cs[ox] + tiny_cn[ox]; sx++) {
          uint16_t v = __builtin_bswap16(row[sx]);
          r += v >> 11; g += (v >> 5) & 0x3F; b += v & 0x1F;
        }
        sr[ox] += r; sg[ox] += g; sb[ox] += b;
      }
    }
    uint16_t *out = dst + (size_t)oy * tiny_w;
    for (int ox = 0; ox < tiny_w; ox++) {
      const unsigned n = (unsigned)(y1 - y0) * tiny_cn[ox];
      const unsigned r = (sr[ox] + n / 2) / n, g = (sg[ox] + n / 2) / n, b = (sb[ox] + n / 2) / n;
      out[ox] = __builtin_bswap16((uint16_t)((r << 11) | (g << 5) | b));
    }
  }
}
#endif

#if defined(PICO_GALAGINO_LANDSCAPE) || defined(PICO_DUO_XL)   /* (Duo XL: its LCD's scaler) */
/* 6:5 vertical downscale — 6 source rows → 5 destination rows.
 *
 * Two modes selected by PICO_GALAGINO_LANDSCAPE_NEAREST:
 *   - Bilinear (default): fixed-point 8-bit weights, blends 2 rows per output.
 *     ~5 ms/frame at 200 MHz — quality: smooth, slightly blurry.
 *   - Nearest-neighbour (define =1): pick 5 of every 6 rows (memcpy only).
 *     ~0.5 ms/frame — quality: sharp but slight jitter on horizontal lines.
 *
 * Framebuffer stores byte-swapped RGB565 (setSwapBytes(false) + palette
 * pre-swap). Bilinear blend bswaps into RGB565 order, blends R+B and G
 * separately using non-overlapping bit fields, then bswaps back. */

#pragma GCC push_options
#pragma GCC optimize("O3")

static const uint16_t VERT_W0[5] = { 256, 205, 154, 102,  51 };
static const uint16_t VERT_W1[5] = {   0,  51, 102, 154, 205 };

#ifdef PICO_GALAGINO_LANDSCAPE_NEAREST
/* Row copy — with or without horizontal 6:5 drop. */
#ifdef PICO_GALAGINO_LANDSCAPE_HSCALE
/* Drop-1-of-6 horizontally: for a group of 6 src pixels write 5 dst,
 * skipping src[3]. 224 → 186 output columns (37 full groups + 1 tail). */
static inline void copy_row565(const uint16_t *src, uint16_t *dst, int /*width*/) {
    for (int g = 0; g < 37; g++) {
        const uint16_t *s = src + g * 6;
        uint16_t *d = dst + g * 5;
        d[0] = s[0];
        d[1] = s[1];
        d[2] = s[2];
        d[3] = s[4];   /* skip s[3] */
        d[4] = s[5];
    }
    dst[185] = src[222];   /* tail: 1 extra pixel from the 2 leftover src cols */
}
#else
static inline void copy_row565(const uint16_t *src, uint16_t *dst, int width) {
    memcpy(dst, src, (size_t)width * 2);
}
#endif
#else
static inline void blend_rows565(const uint16_t *s0, const uint16_t *s1,
                                 uint16_t *dst, int width,
                                 uint16_t w0, uint16_t w1) {
    if (w0 == 256) {
        memcpy(dst, s0, (size_t)width * 2);
        return;
    }
    for (int x = 0; x < width; x++) {
        uint32_t p0 = (uint32_t)__builtin_bswap16(s0[x]);
        uint32_t p1 = (uint32_t)__builtin_bswap16(s1[x]);
        uint32_t rb0 = p0 & 0xF81F;
        uint32_t rb1 = p1 & 0xF81F;
        uint32_t g0  = p0 & 0x07E0;
        uint32_t g1  = p1 & 0x07E0;
        uint32_t rb  = ((rb0 * w0 + rb1 * w1) >> 8) & 0xF81F;
        uint32_t g   = ((g0  * w0 + g1  * w1) >> 8) & 0x07E0;
        dst[x] = __builtin_bswap16((uint16_t)(rb | g));
    }
}
#endif

#ifdef LANDSCAPE_WIDE
static const uint32_t SPREAD_M   = 0x07E0F81Fu;
static const uint32_t SPREAD_RND = 8u | (8u << 11) | (8u << 21);   /* +0.5 per field */

static inline uint32_t spread565(uint16_t p) {     /* byte-swapped 565 -> spread */
    uint32_t v = __builtin_bswap16(p);
    return (v | (v << 16)) & SPREAD_M;
}
static inline uint16_t pack565(uint32_t s) {       /* spread -> byte-swapped 565 */
    s &= SPREAD_M;
    return __builtin_bswap16((uint16_t)(s | (s >> 16)));
}
static inline uint32_t mix16(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb) {
    return (a * wa + b * wb + SPREAD_RND) >> 4;
}

#endif

#ifdef LANDSCAPE_WIDE
/* Landscape scale, picked in the menu (Scale row), default Smooth, and the
 * landscape Width (Width row / MENU tap in a game). Both ride in the handoff
 * flags (pico_config.cpp). */
#ifndef PICO_HDMI   /* (Duo XL: HDMI's, above - one Scale / Width for both outputs) */
extern "C" { volatile int g_scale_mode = SCALE_SMOOTH; volatile int g_stretch = 0; }
#endif
extern "C" void pico_config_save_stretch(int idx);

/* Width steps: 186 = the true shape (6:5 both ways); 224 = one screen column
 * per game column (1.2x wide); 268 (1.44x); 320 = the full panel (1.72x).
 * Each also has a "crop" step: rows 1:1 instead of 6:5, the middle 240 of the
 * 288 shown (24 cut off top and bottom, 3 tile rows of score / lives each),
 * 20% taller. 224 crop is the game's own pixels, unscaled. */
static const int WIDE_STEPS = 8;
static const int WIDE_WIDTHS[WIDE_STEPS] = { 186, 186, 224, 224, 268, 268, 320, 320 };
static const int WIDE_MAXW = 320;
#ifdef PICO_DUO_XL
static const int WIDE_BAND = 12;                             /* (Duo XL: 20 bands of 320 x 12, 15 KB - no PSRAM) */
#else
static const int WIDE_BAND = LANDSCAPE_H / 6;                /* 40 rows per DMA band */
#endif

/* Separable 2-tap filter: output i = w0 x source[a] + w1 x source[a+1], in
 * 16ths. Output i covers source [i*num/den, (i+1)*num/den) (num/den = source
 * pixels per output, <= 1.2, so at most two source pixels):
 *   Smooth: weights = how much of each it covers (area average; for 6:5 the
 *           5+1, 4+2, 3+3, 2+4, 1+5 sixths as 13+3, 11+5, 8+8, 5+11, 3+13)
 *   Sharp:  a minor weight of a third or less snaps to the major pixel, so
 *           most lines are exact copies and only true in-betweens blend
 *   Drop:   the major pixel only (nearest; for 6:5 = skip every 6th)
 * Pixels are "spread" into one 32-bit word, G in the top half and R|B in the
 * bottom (0x07E0F81F), so one multiply weights all three channels: with
 * weights summing to 16 no field reaches the next, and >> 4 divides them all. */
struct Tap { uint16_t a; uint8_t w0, w1; };
static Tap wide_cols[WIDE_MAXW], wide_rows[LANDSCAPE_H];
static int wide_w = 186, wide_built_mode = -1, wide_built_step = -1;
static bool wide_cols_identity = false;                     /* 224: column i = source i */
/* (Faster LCD scaling, bench 2026-12-13: ~75 cycles a pixel, the Duo XL's LCD
 * got 8 frames/s in Both. wide_ca: each column's source, wide_cols_pure: no
 * column blends (Drop, or Sharp at some widths), wide_cols_65: 186's 6:5) */
static uint8_t wide_ca[WIDE_MAXW];
static bool wide_cols_pure = false, wide_cols_65 = false;
#ifndef PICO_DUO_XL   /* (Duo XL: lcd_bands, no static RAM) */
static uint16_t wide_band[2][WIDE_BAND * WIDE_MAXW];         /* DMA double buffer */
#endif

static void build_taps(Tap *t, int n, int num, int den, int ofs, int src_len, int mode) {
  for (int i = 0; i < n; i++) {
    const int start = i * num, end = start + num;            /* in 1/den source pixels */
    const int a = start / den;
    int cov = (a + 1) * den; if (cov > end) cov = end; cov -= start;
    int w0 = (16 * cov + num / 2) / num, w1 = 16 - w0;
    if (mode == SCALE_DROP)       { if (w1 > w0) { w0 = 16; w1 = 0; t[i].a = ofs + a + 1; } else { w0 = 16; w1 = 0; t[i].a = ofs + a; } }
    else if (mode == SCALE_SHARP && (w0 <= 5 || w1 <= 5)) {
      t[i].a = ofs + (w1 > w0 ? a + 1 : a); w0 = 16; w1 = 0;
    } else t[i].a = ofs + a;
    if (w1 && t[i].a + 1 >= src_len) { w0 = 16; w1 = 0; }    /* never past the last pixel */
    t[i].w0 = (uint8_t)w0; t[i].w1 = (uint8_t)w1;
  }
}

static void wide_build(int mode, int step) {
  wide_w = WIDE_WIDTHS[step];
  if (wide_w == 186) build_taps(wide_cols, wide_w, 6, 5, 0, GAME_W, mode);   /* exact 6:5 groups */
  else               build_taps(wide_cols, wide_w, GAME_W, wide_w, 0, GAME_W, mode);
  if (step & 1) build_taps(wide_rows, LANDSCAPE_H, 1, 1, (GAME_H - LANDSCAPE_H) / 2, GAME_H, mode);  /* crop */
  else          build_taps(wide_rows, LANDSCAPE_H, 6, 5, 0, GAME_H, mode);
  wide_cols_identity = (wide_w == GAME_W);
  wide_cols_pure = true;
  for (int i = 0; i < wide_w; i++) {
    wide_ca[i] = (uint8_t)wide_cols[i].a;
    if (wide_cols[i].w1) wide_cols_pure = false;
  }
  /* 186 (6:5): the taps repeat every 5 outputs, 6 sources on (wide_scale_rows) */
  wide_cols_65 = (wide_w == 186);
  for (int k = 0; k < 5; k++)
    if (wide_cols[k].a != k || wide_cols[k + 5].a != 6 + k ||
        wide_cols[k + 5].w0 != wide_cols[k].w0) wide_cols_65 = false;
  wide_built_mode = mode; wide_built_step = step;
}

/* Source rows spread once each: a two-row cache (rows come in rising order). */
static uint32_t wide_sp[2][GAME_W];
static int wide_sp_row[2] = { -1, -1 };
static const uint32_t *PICO_HOT_RAM(spread_row)(const uint16_t *src, int r, int keep) {
  if (wide_sp_row[0] == r) return wide_sp[0];
  if (wide_sp_row[1] == r) return wide_sp[1];
  int k = (wide_sp_row[0] == keep) ? 1 : (wide_sp_row[1] == keep) ? 0
        : (wide_sp_row[0] < wide_sp_row[1] ? 0 : 1);
  const uint16_t *s = src + (size_t)r * GAME_W;
  for (int x = 0; x < GAME_W; x++) wide_sp[k][x] = spread565(s[x]);
  wide_sp_row[k] = r;
  return wide_sp[k];
}

/* wide65 begin - 186 (6:5), one output row in one pass (bench 2026-12-13:
 * Smooth took 431 us a 12-row band against Sharp's 118, the LCD 30 frames/s
 * in Time Pilot). The same output, bit for bit (test/wide65_test.c): equal
 * pixels mix to themselves (weights sum to 16, the +8 rounding never carries),
 * so those are copied - most of a game picture is flat (sky, ground, black) -
 * and a flat group of 6 sources, same in both rows, gives 5 copies of it.
 * s1: the second source row, nullptr for a pure row. */
static inline __attribute__((always_inline)) uint32_t v65(const uint16_t *s0, const uint16_t *s1, int x, uint32_t yw0, uint32_t yw1) {
  const uint16_t p = s0[x];
  if (!s1 || p == s1[x]) return spread565(p);
  return mix16(spread565(p), spread565(s1[x]), yw0, yw1) & SPREAD_M;
}
static inline __attribute__((always_inline)) uint16_t h65(uint32_t q0, uint32_t q1, uint32_t a, uint32_t b) {
  return q0 == q1 ? pack565(q0) : pack565(mix16(q0, q1, a, b));
}
static void PICO_HOT_RAM(wide_row_65)(const uint16_t *s0, const uint16_t *s1, uint32_t yw0, uint32_t yw1,
                                      uint16_t *out, const Tap *cols, int w) {
  const uint32_t a0 = cols[0].w0, b0 = cols[0].w1, a1 = cols[1].w0, b1 = cols[1].w1,
                 a2 = cols[2].w0, b2 = cols[2].w1, a3 = cols[3].w0, b3 = cols[3].w1,
                 a4 = cols[4].w0, b4 = cols[4].w1;
  uint16_t *o = out;
  int g = 0;
  for (; g + 6 < GAME_W; g += 6, o += 5) {
    const uint32_t *r0 = (const uint32_t *)(s0 + g);         /* (rows and groups: 4-byte aligned) */
    const uint32_t A = r0[0];
    if (A == r0[1] && A == r0[2] && (A >> 16) == (A & 0xFFFFu)) {
      const uint32_t *r1 = s1 ? (const uint32_t *)(s1 + g) : r0;
      if (r1[0] == A && r1[1] == A && r1[2] == A) {
        const uint16_t p = (uint16_t)A;
        o[0] = p; o[1] = p; o[2] = p; o[3] = p; o[4] = p;
        continue;
      }
    }
    const uint32_t q0 = v65(s0, s1, g, yw0, yw1), q1 = v65(s0, s1, g + 1, yw0, yw1),
                   q2 = v65(s0, s1, g + 2, yw0, yw1), q3 = v65(s0, s1, g + 3, yw0, yw1),
                   q4 = v65(s0, s1, g + 4, yw0, yw1), q5 = v65(s0, s1, g + 5, yw0, yw1);
    o[0] = h65(q0, q1, a0, b0);
    o[1] = h65(q1, q2, a1, b1);
    o[2] = h65(q2, q3, a2, b2);
    o[3] = h65(q3, q4, a3, b3);
    o[4] = h65(q4, q5, a4, b4);
  }
  for (int ox = (int)(o - out); ox < w; ox++) {              /* the tail */
    const Tap tx = cols[ox];
    const uint32_t q = v65(s0, s1, tx.a, yw0, yw1);
    out[ox] = tx.w1 ? h65(q, v65(s0, s1, tx.a + 1, yw0, yw1), tx.w0, tx.w1) : pack565(q);
  }
}
/* wide65 end */

static void PICO_HOT_RAM(wide_scale_rows)(const uint16_t *src, uint16_t *dst, int oy0, int oy1) {
  static uint32_t vrow[GAME_W];
  for (int oy = oy0; oy < oy1; oy++) {
    const Tap ty = wide_rows[oy];
    uint16_t *out = dst + (size_t)(oy - oy0) * wide_w;
    if (!ty.w1 && wide_cols_identity) {                       /* a pure row at 224: copy */
      memcpy(out, src + (size_t)ty.a * GAME_W, GAME_W * 2);
      continue;
    }
    /* the fast ways (the original below them, for the rest) */
    if (!ty.w1 && wide_cols_pure) {                          /* a pure row, pure columns: pick */
      const uint16_t *s = src + (size_t)ty.a * GAME_W;
      for (int ox = 0; ox < wide_w; ox++) out[ox] = s[wide_ca[ox]];
      continue;
    }
    if (wide_cols_pure) {                                    /* a blended row, pure columns */
      const uint16_t *s0 = src + (size_t)ty.a * GAME_W, *s1 = s0 + GAME_W;
      for (int ox = 0; ox < wide_w; ox++) {
        const int a = wide_ca[ox];
        out[ox] = pack565(mix16(spread565(s0[a]), spread565(s1[a]), ty.w0, ty.w1));
      }
      continue;
    }
    if (wide_cols_65) {                                      /* 186: 5 outputs from each 6 */
#ifndef WIDE65_OLD
      const uint16_t *s0 = src + (size_t)ty.a * GAME_W;
      wide_row_65(s0, ty.w1 ? s0 + GAME_W : nullptr, ty.w0, ty.w1, out, wide_cols, wide_w);
      continue;
#endif
      const uint32_t *v;
      if (ty.w1) {
        const uint16_t *s0 = src + (size_t)ty.a * GAME_W, *s1 = s0 + GAME_W;
        for (int x = 0; x < GAME_W; x++) vrow[x] = mix16(spread565(s0[x]), spread565(s1[x]), ty.w0, ty.w1) & SPREAD_M;
      } else {
        const uint16_t *s0 = src + (size_t)ty.a * GAME_W;
        for (int x = 0; x < GAME_W; x++) vrow[x] = spread565(s0[x]);
      }
      v = vrow;
      const uint32_t a0 = wide_cols[0].w0, b0 = wide_cols[0].w1, a1 = wide_cols[1].w0, b1 = wide_cols[1].w1,
                     a2 = wide_cols[2].w0, b2 = wide_cols[2].w1, a3 = wide_cols[3].w0, b3 = wide_cols[3].w1,
                     a4 = wide_cols[4].w0, b4 = wide_cols[4].w1;
      uint16_t *o = out;
      int g = 0;
      for (; g + 6 < GAME_W; g += 6, o += 5) {
        const uint32_t *q = v + g;
        o[0] = pack565(mix16(q[0], q[1], a0, b0));
        o[1] = pack565(mix16(q[1], q[2], a1, b1));
        o[2] = pack565(mix16(q[2], q[3], a2, b2));
        o[3] = pack565(mix16(q[3], q[4], a3, b3));
        o[4] = pack565(mix16(q[4], q[5], a4, b4));
      }
      for (int ox = (int)(o - out); ox < wide_w; ox++) {     /* the tail */
        const Tap tx = wide_cols[ox];
        out[ox] = tx.w1 ? pack565(mix16(v[tx.a], v[tx.a + 1], tx.w0, tx.w1)) : pack565(v[tx.a]);
      }
      continue;
    }
    const uint32_t *v = spread_row(src, ty.a, -1);
    if (ty.w1) {
      const uint32_t *v1 = spread_row(src, ty.a + 1, ty.a);
      v = spread_row(src, ty.a, ty.a + 1);
      for (int x = 0; x < GAME_W; x++) vrow[x] = mix16(v[x], v1[x], ty.w0, ty.w1) & SPREAD_M;
      v = vrow;
    }
    for (int ox = 0; ox < wide_w; ox++) {
      const Tap tx = wide_cols[ox];
      out[ox] = tx.w1 ? pack565(mix16(v[tx.a], v[tx.a + 1], tx.w0, tx.w1)) : pack565(v[tx.a]);
    }
  }
}
#endif  /* LANDSCAPE_WIDE */


#ifndef LANDSCAPE_WIDE
static void downscale_288_to_240(const uint16_t *src, uint16_t *dst) {
    /* 48 blocks × 6 src rows → 5 dst rows = 288 → 240 exactly. */
    for (int j = 0; j < LANDSCAPE_H; j += 5) {
        int base = (j / 5) * 6;
        const uint16_t *r0 = src + (size_t)(base + 0) * GAME_W;
        const uint16_t *r1 = src + (size_t)(base + 1) * GAME_W;
        const uint16_t *r2 = src + (size_t)(base + 2) * GAME_W;
        const uint16_t *r3 = src + (size_t)(base + 3) * GAME_W;
        const uint16_t *r4 = src + (size_t)(base + 4) * GAME_W;
#ifdef PICO_GALAGINO_LANDSCAPE_NEAREST
        /* Nearest-neighbour: for a 6:5 mapping the closest sources for
         * dst rows 0..4 in a block are src rows 0, 1, 2, 4, 5 (skip 3). */
        const uint16_t *r5 = src + (size_t)(base + 5) * GAME_W;
        copy_row565(r0, dst + (size_t)(j + 0) * LANDSCAPE_W, GAME_W);
        copy_row565(r1, dst + (size_t)(j + 1) * LANDSCAPE_W, GAME_W);
        copy_row565(r2, dst + (size_t)(j + 2) * LANDSCAPE_W, GAME_W);
        copy_row565(r4, dst + (size_t)(j + 3) * LANDSCAPE_W, GAME_W);
        copy_row565(r5, dst + (size_t)(j + 4) * LANDSCAPE_W, GAME_W);
#else
        const uint16_t *r5 = src + (size_t)(base + 5) * GAME_W;
        blend_rows565(r0, r1, dst + (size_t)(j + 0) * GAME_W, GAME_W, VERT_W0[0], VERT_W1[0]);
        blend_rows565(r1, r2, dst + (size_t)(j + 1) * GAME_W, GAME_W, VERT_W0[1], VERT_W1[1]);
        blend_rows565(r2, r3, dst + (size_t)(j + 2) * GAME_W, GAME_W, VERT_W0[2], VERT_W1[2]);
        blend_rows565(r3, r4, dst + (size_t)(j + 3) * GAME_W, GAME_W, VERT_W0[3], VERT_W1[3]);
        blend_rows565(r4, r5, dst + (size_t)(j + 4) * GAME_W, GAME_W, VERT_W0[4], VERT_W1[4]);
#endif
    }
}
#endif  /* !LANDSCAPE_WIDE */

#pragma GCC pop_options
#endif  /* PICO_GALAGINO_LANDSCAPE || PICO_DUO_XL */

#ifdef PICO_DUO_XL
/* ---- the Duo Ultimate XL PCB's LCD, beside HDMI ---------------------------
 * The board has the Fruit Jam's HDMI and a 240x320 ST7789V on SPI1, and shows
 * both: the menus' canvas and the game picture on the LCD as on HDMI
 * (GameAdapterRGBPico mirrors its canvas the same way).
 *
 * Timing: the HDMI line interrupt (dvhstx's DMA_IRQ_2, core 0, the highest
 * priority, from RAM) must never wait, so nothing here runs at its level or
 * blocks it. The LCD is fed from a 500 us repeating timer on core 0 (a lower
 * priority: the line interrupt preempts it) in 12-row bands of 320 pixels
 * through TFT_eSPI's DMA: each tick, if the band before has gone out, the
 * next one (made at the tick before, into the other of two band buffers) is
 * started and the one after it made meanwhile. A whole frame takes ~12 ms;
 * the CPU's part is only the making (the canvas: a palette lookup; the game:
 * the landscape scaler, ~0.3 ms a band at 320 wide).
 *   - The menus (game list, Loading, errors, ROM drive mode): the 320 x 240
 *     RGB332 canvas, the LCD's own size, every 40 ms - any screen, even one
 *     that never polls the buttons (a long load).
 *   - In a game: each 2nd finished frame (Video::write's last strip,
 *     XL_LCD_FRAME_DIV, 30 fps) is sent from frame_buf, scaled to 240 rows with
 *     the Quad / Duo 5200's Scale (Smooth / Sharp / Drop) and Width (186, 224,
 *     268, 320: the Width row's step / 2 - the odd "zoomed out" HDMI steps are
 *     the same width here), black at the sides. It starts within 0.5 ms of the
 *     render and stays ahead of the next one (which starts at the next HDMI
 *     vertical blank and takes ~5 ms), so no tear.
 * The panel: CS tied to GND, so SPI1 stays in mode 3 from power-on (SCK held
 * high by a constructor, SPI1 set to mode 3 before its pins are attached,
 * tft_espi_keep_spi_mode.py for every write); no reset pin (tft.init() sends a
 * software reset); a second init at 1.2 s (the USB-A ports' start-up dip can
 * reset the panel during the first, GameAdapterRGBPico main.cpp); the
 * backlight is always on. SPI at 120 MHz = clk_peri 240 / 2.
 * (Since, after the first bench test, 2026-12-11 - HDMI tearing and clicks in
 * games, the LCD dead after a launch:
 *   - the timer is on an alarm pool of its own at the LOWEST priority: the
 *     I2S DMA interrupt, the menu sound's 4 ms timer and USB all preempt it
 *     (it was on the default pool, at their level);
 *   - no game band is made while core 0 renders a frame (from the HDMI
 *     vertical blank to Video::write's last strip): the render has the core
 *     to itself and stays ahead of the beam; the LCD frame is made in the gap
 *     after it. Game frames go out at the picture's width only (186 = 58 % of
 *     the bytes of 320), a full-width one after a width change or a panel
 *     init clears the sides;
 *   - the canvas goes out only when it changed (a sum of it every 40 ms);
 *   - after a software restart the constructor completes the stray bit the
 *     start-up's SCK edge put into the panel, and every reboot waits for the
 *     LCD to be idle first (video_xl_quiesce) - see xl_hold_lcd_clock.)
 * TODO: the overlay box (Show FPS, Scale / Width) is on HDMI only.
 * TODO: Portrait (the panel turned) is not offered: one landscape picture. */
#include "hardware/structs/qmi.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "hardware/uart.h"
#include "hardware/irq.h"
#include "pico/time.h"
#include <stdarg.h>

/* Flash (QMI) clock: the HDMI driver's clock setup (dvhstx's preinit, a
 * constructor at priority 101) sets clk_sys / 2 = 120 MHz - the flash chip's
 * limit: on the rev-1 board both cores crashed at random every few minutes
 * (GameAdapterRGBPico, bring-up 2026-12-11). XL_QMI_CLKDIV 3 = 80 MHz, set
 * right after it, while only core 0 runs (from the adapter's xlSetFlashClock).
 * Flash writes keep it: pico_flash_erase_program (pico_config.cpp) puts back
 * the timing it found. */
#ifndef XL_QMI_CLKDIV
#define XL_QMI_CLKDIV 3
#endif
static void __no_inline_not_in_flash_func(xl_set_flash_clock)(void) {
  uint32_t irq = save_and_disable_interrupts();
  /* the flash deselected first (as dvhstx's set_qmi_timing does) */
  while ((ioqspi_hw->io[1].status & IO_QSPI_GPIO_QSPI_SS_STATUS_OUTTOPAD_BITS) !=
         IO_QSPI_GPIO_QSPI_SS_STATUS_OUTTOPAD_BITS) {}
  qmi_hw->m[0].timing = (qmi_hw->m[0].timing & ~QMI_M0_TIMING_CLKDIV_BITS) |
                        ((uint32_t)XL_QMI_CLKDIV << QMI_M0_TIMING_CLKDIV_LSB);
  (void)*(volatile uint32_t *)0x14000000;   /* a read through XIP applies it */
  restore_interrupts(irq);
}
__attribute__((constructor(110))) static void xl_flash_clock_init(void) { xl_set_flash_clock(); }

/* The LCD clock driven high from the very start (before anything switches
 * power or noise around): left floating until the LCD starts, a spike counted
 * as a clock edge for the CS-less panel - white screen (the adapter's
 * xlHoldLcdClock). From here on SCK is never floating nor low outside a write.
 * After a software restart (always, for this image: rom_chain_image keeps the
 * watchdog's reset reason) the panel was not reset - its reset is on RUN - but
 * the GPIOs were: SCK dropped low (pull-down) and the line here raises it =
 * one rising edge, one stray bit (mode 3 samples on the rising edge). With CS
 * tied low nothing re-aligns the panel's bit counter: the LCD stayed on the
 * adapter's last screen in the arcade, and white after the return (bench
 * 2026-12-11). Seven more clocks complete that byte, MOSI and DC low = a NOP
 * command - exactly as the adapter's xlHoldLcdClock (its a9df6c0). A power-up
 * resets the panel with the chip, and it ignores the edge then: no clocks. */
__attribute__((constructor)) static void xl_hold_lcd_clock(void) {
  gpio_init(TFT_SCLK);
  gpio_put(TFT_SCLK, 1);
  gpio_set_dir(TFT_SCLK, GPIO_OUT);
  if (watchdog_caused_reboot()) {
    gpio_init(TFT_MOSI); gpio_put(TFT_MOSI, 0); gpio_set_dir(TFT_MOSI, GPIO_OUT);
    gpio_init(TFT_DC);   gpio_put(TFT_DC, 0);   gpio_set_dir(TFT_DC, GPIO_OUT);
    for (int i = 0; i < 7; i++) {
      gpio_put(TFT_SCLK, 0); busy_wait_us_32(1);
      gpio_put(TFT_SCLK, 1); busy_wait_us_32(1);
    }
  }
}

/* ---- the debug UART (XL_DEBUG_UART) ---------------------------------------
 * UART0 TX on GPIO 32, 115200 8N1 (COM14 on the bench, as the adapter's and
 * Pico2Atari8's): the start-up steps, once a second the HDMI / LCD / game
 * numbers, every 5 s the sound ring's, and a hard fault's registers. */
#if XL_DEBUG_UART
static bool xl_uart_up = false;
static uint32_t xl_uart_peri = 0;
static void xl_uart_puts_raw(const char *s) {   /* waits for each character: start-up, a fault */
  for (; *s; s++) {
    if (*s == '\n') uart_putc_raw(uart0, '\r');
    uart_putc_raw(uart0, *s);
  }
}
/* Otherwise through a ring, sent by the UART's interrupt (lowest priority):
 * waiting for each character, a 150-character stats line held core 0 for
 * 13 ms at 115200 - the render and the HDMI sound's feed with it (bench
 * 2026-12-12: the debug image's HDMI sound jittered). Core 0 only (all its
 * callers are). A full ring drops the rest of a line. */
static char xl_tx_ring[4096];
static volatile uint32_t xl_tx_head = 0, xl_tx_tail = 0;
static volatile bool xl_tx_irq_on = false;
static void xl_uart_irq(void) {
  while (uart_is_writable(uart0) && xl_tx_tail != xl_tx_head) {
    uart_putc_raw(uart0, xl_tx_ring[xl_tx_tail % sizeof xl_tx_ring]);
    xl_tx_tail++;
  }
  if (xl_tx_tail == xl_tx_head) uart_set_irqs_enabled(uart0, false, false);   /* (sent: quiet) */
}
static void xl_tx_put(char c) {
  if (xl_tx_head - xl_tx_tail >= sizeof xl_tx_ring) return;
  xl_tx_ring[xl_tx_head % sizeof xl_tx_ring] = c;
  xl_tx_head++;
}
static void xl_uart_puts(const char *s) {
  if (!xl_tx_irq_on) { xl_uart_puts_raw(s); return; }
  for (; *s; s++) {
    if (*s == '\n') xl_tx_put('\r');
    xl_tx_put(*s);
  }
  const uint32_t irq = save_and_disable_interrupts();
  xl_uart_irq();                                   /* fill the FIFO now */
  if (xl_tx_tail != xl_tx_head) uart_set_irqs_enabled(uart0, false, true);   /* the rest as it empties */
  restore_interrupts(irq);
}
/* Before a reboot (video_xl_quiesce): what is still in the ring, out. */
static void xl_uart_flush(void) {
  for (uint32_t t0 = time_us_32(); xl_tx_tail != xl_tx_head && time_us_32() - t0 < 200000; ) tight_loop_contents();
  uart_tx_wait_blocking(uart0);
}
#endif
extern "C" void xl_dbg_begin(void) {
#if XL_DEBUG_UART
  uart_init(uart0, 115200);
  gpio_set_function(XL_DBG_TX_PIN, GPIO_FUNC_UART);
  xl_uart_peri = clock_get_hz(clk_peri);
  xl_uart_up = true;
  irq_set_exclusive_handler(UART0_IRQ, xl_uart_irq);
  irq_set_priority(UART0_IRQ, PICO_LOWEST_IRQ_PRIORITY);
  irq_set_enabled(UART0_IRQ, true);
  xl_tx_irq_on = true;
  xl_uart_puts("\n");
  xl_dbg("[xl] Pico2Arcade (Duo XL) start at %lu ms, %s, sys %lu MHz, peri %lu MHz\n",
         (unsigned long)millis(), watchdog_caused_reboot() ? "software restart" : "power-up",
         (unsigned long)(clock_get_hz(clk_sys) / 1000000), (unsigned long)(xl_uart_peri / 1000000));
#endif
}
extern "C" void xl_dbg(const char *fmt, ...) {
#if XL_DEBUG_UART
  if (!xl_uart_up) return;
  if (clock_get_hz(clk_peri) != xl_uart_peri) {   /* xl_lcd_begin moved clk_peri 120 -> 240 MHz */
    xl_uart_flush();
    uart_set_baudrate(uart0, 115200);
    xl_uart_peri = clock_get_hz(clk_peri);
  }
  char line[320];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  xl_uart_puts(line);
#else
  (void)fmt;
#endif
}
#if XL_DEBUG_UART
/* A hard fault: where, on the UART (as the adapter's xlHardFaultC). */
extern "C" void xl_hard_fault_c(uint32_t *sp, uint32_t exc_ret) {
  char b[160];
  snprintf(b, sizeof b, "\n[FAULT] core %lu  pc %08lx  lr %08lx  xpsr %08lx  cfsr %08lx  exc_return %08lx\n",
           (unsigned long)get_core_num(), (unsigned long)sp[6], (unsigned long)sp[5],
           (unsigned long)sp[7], (unsigned long)*(volatile uint32_t *)0xE000ED28, (unsigned long)exc_ret);
  xl_uart_puts_raw(b);
  snprintf(b, sizeof b, "[FAULT] sp %08lx  bfar %08lx  mmfar %08lx\n", (unsigned long)(uintptr_t)sp,
           (unsigned long)*(volatile uint32_t *)0xE000ED38, (unsigned long)*(volatile uint32_t *)0xE000ED34);
  xl_uart_puts_raw(b);
  uart_tx_wait_blocking(uart0);
  for (;;) {}
}
extern "C" __attribute__((naked)) void isr_hardfault(void) {
  __asm volatile(
    "mov r1, lr      \n"
    "tst lr, #4      \n"
    "ite eq          \n"
    "mrseq r0, msp   \n"
    "mrsne r0, psp   \n"
    "b xl_hard_fault_c \n");
}
#endif

extern SPIClassRP2040 spi;                  /* TFT_eSPI's SPI1 object (TFT_eSPI_RP2040.c) */
#ifndef XL_TFT_ROTATION
#define XL_TFT_ROTATION 3                   /* landscape, as the adapter's (1 showed upside down on the XL PCB, 2026-12-13) */
#endif
#ifndef XL_LCD_FRAME_DIV
#define XL_LCD_FRAME_DIV 1                  /* a game frame to the LCD every HDMI frame (was 2; since the LCD
                                             * follows the render - bench 2026-12-13: LCD alone 60 frames/s,
                                             * Both 52-55: its 60 MHz SPI needs 12 ms for a frame) */
#endif
#ifndef XL_LCD_AGAIN_MS
#define XL_LCD_AGAIN_MS 1200                /* the second LCD init, after the USB-A start-up */
#endif
static const int LCD_W = 320, LCD_H = 240, LCD_BAND = WIDE_BAND;
static const uint32_t LCD_MENU_MS = 40;     /* the canvas: looked at every 40 ms (25 fps) */
static bool lcd_up = false, lcd_again = false;
static uint16_t lcd_pal[256];               /* RGB332 -> RGB565, byte-swapped as frame_buf */
static alarm_pool_t *lcd_pool = nullptr;    /* the timer's own pool, lowest priority */
static repeating_timer_t lcd_timer;
static volatile int lcd_y = -1;             /* the next band to make (-1: no frame going) */
static bool lcd_y_now(void) { return lcd_y >= 0; }
static int lcd_next_y = -1;                 /* the band made and waiting for the DMA (-1: none) */
static int lcd_buf = 0;                     /* lcd_bands[lcd_buf]: that band's buffer */
static bool lcd_src_game = false;           /* the frame going: the game (else the canvas) */
static int lcd_x = 0, lcd_w = LCD_W;        /* the frame going: its columns */
static int lcd_game_w = -1;                 /* the game width the LCD's sides were cleared for (-1: not) */
static volatile bool lcd_game_due = false;  /* Video::write: a finished game frame to send */
static volatile bool lcd_menu = true;       /* the canvas is up */
static volatile bool lcd_menu_off = false;  /* the menus on HDMI only: the canvas not sent (video_xl_service) */
static volatile bool lcd_hold = false;      /* core 0's thread is using the panel */
static volatile bool lcd_canvas_force = true;   /* send the canvas even if unchanged */
static uint32_t lcd_menu_at = 0, lcd_canvas_sum = 0;
static int lcd_band_w[2] = { -1, -1 };      /* the picture width each band buffer's black sides are for */
static volatile uint32_t lcd_frames = 0, lcd_skipped = 0;
static uint32_t xl_lcd_frames_now(void) { return lcd_frames; }
/* The two band buffers (320 x 12 each, 15 KB): no static RAM - with no PSRAM
 * the heap is short when a game loads (Xevious's zip and scratch). In the
 * menus: the part of frame_buf past the canvas (the canvas takes its first
 * 75 KB of 126); at game start (after the load): the heap. */
static uint16_t *lcd_bands[2] = { nullptr, nullptr };
static const size_t LCD_BAND_PX = (size_t)LCD_BAND * 320;
static_assert(CANVAS_W * CANVAS_H / 2 + 2 * LCD_BAND * 320 <= GAME_W * GAME_H, "the LCD bands fit in frame_buf past the canvas");

static void lcd_pal_332(void) {
  for (int i = 0; i < 256; i++) {
    uint32_t r = (i >> 5) & 7, g = (i >> 2) & 7, b = i & 3;
    uint32_t c = ((r * 31 / 7) << 11) | ((g * 63 / 7) << 5) | (b * 31 / 3);
    lcd_pal[i] = __builtin_bswap16((uint16_t)c);
  }
}

/* A sum of the canvas (to send it only when it changed): ~0.1 ms. */
static uint32_t PICO_HOT_RAM(lcd_canvas_hash)(const uint8_t *c) {
  const uint32_t *w = (const uint32_t *)c;
  uint32_t h = 0;
  for (int i = 0; i < CANVAS_W * CANVAS_H / 4; i++) h = (h << 1 | h >> 31) + w[i];
  return h;
}

/* Band y0 (LCD_BAND rows) into buf: the canvas (RGB332, 320 wide = the LCD). */
static void PICO_HOT_RAM(lcd_make_canvas)(uint16_t *buf, int y0, const uint8_t *c, int k) {
  const uint8_t *s = c + y0 * LCD_W;
  for (int i = 0; i < LCD_BAND * LCD_W; i++) buf[i] = lcd_pal[s[i]];
  lcd_band_w[k] = -1;                       /* its sides are canvas now */
}

/* ... or the game: rows y0.. of the scaled picture - lcd_w wide (the picture
 * only), or 320 with black sides (lcd_w = LCD_W, clearing them). */
static const int LCD_OV_X = 1, LCD_OV_Y = 2;     /* the LCD's FPS box (lcd_ov_px), top left */
static int lcd_push_x[2], lcd_push_w[2];        /* where each band buffer goes (lcd_step) */
static void PICO_HOT_RAM(lcd_make_game)(uint16_t *buf, int y0, int k) {
  const int w = wide_w;
  int x = 0;
  /* The bands at the FPS box's rows: the whole width, the box in the left
   * bar (bench 2026-12-13: sent on its own - pushImage, then DMA - each box
   * landed below the last, a column of them down the bar, never updated) */
  if (lcd_w != LCD_W && y0 < LCD_OV_Y + LCD_OV_H) {
    x = (LCD_W - w) / 2;
    for (int r = 0; r < LCD_BAND; r++) {
      uint16_t *d = buf + r * LCD_W;
      for (int i = 0; i < x; i++) d[i] = 0;
      for (int i = x + w; i < LCD_W; i++) d[i] = 0;
      wide_scale_rows(frame_buf, d + x, y0 + r, y0 + r + 1);
    }
    lcd_band_w[k] = -1;
    lcd_push_x[k] = 0;
    lcd_push_w[k] = LCD_W;
    if (g_show_fps && lcd_ov_have && x >= LCD_OV_X + LCD_OV_W)
      for (int r = 0; r < LCD_BAND; r++) {
        const int oy = y0 + r - LCD_OV_Y;
        if (oy < 0 || oy >= LCD_OV_H) continue;
        memcpy(buf + r * LCD_W + LCD_OV_X, lcd_ov_px + oy * LCD_OV_W, LCD_OV_W * sizeof(uint16_t));
      }
    return;
  }
  lcd_push_x[k] = lcd_x;
  lcd_push_w[k] = lcd_w;
  if (lcd_w == LCD_W) {
    x = (LCD_W - w) / 2;
    /* the sides black in every band (bench 2026-12-13: cleared only when
     * the width changed, the FPS box copied into the top bands stayed in
     * the two band buffers' sides - a stale box every 24 rows down the bar,
     * in every game) */
    for (int r = 0; r < LCD_BAND; r++) {
      uint16_t *d = buf + r * LCD_W;
      for (int i = 0; i < x; i++) d[i] = 0;
      for (int i = x + w; i < LCD_W; i++) d[i] = 0;
    }
    lcd_band_w[k] = w;
  } else {
    lcd_band_w[k] = -1;                     /* (rows packed at w: no sides) */
  }
  for (int r = 0; r < LCD_BAND; r++)
    wide_scale_rows(frame_buf, buf + r * lcd_w + x, y0 + r, y0 + r + 1);
  /* Show FPS on the LCD: the small box (lcd_ov_px) into the band when the
   * band is the panel's whole width (no side bar wide enough for it - else
   * lcd_step puts it in the left bar). (Bench 2026-12-13: HDMI's box, Scale /
   * Width too, copied in here, was cut off, and stayed in the bar after the
   * first frame - the later bands don't cover the bars.) */
  if (g_show_fps && lcd_ov_have && lcd_w == LCD_W && y0 < LCD_OV_Y + LCD_OV_H) {
    for (int r = 0; r < LCD_BAND; r++) {
      const int oy = y0 + r - LCD_OV_Y;
      if (oy < 0 || oy >= LCD_OV_H) continue;
      memcpy(buf + r * lcd_w + LCD_OV_X, lcd_ov_px + oy * LCD_OV_W, LCD_OV_W * sizeof(uint16_t));
    }
  }
}

/* (diagnosis: a game band's making time - max and sum over the 10 s line) */
static uint32_t lcd_mk_max = 0, lcd_mk_sum = 0, lcd_mk_n = 0;
static void PICO_HOT_RAM(lcd_make)(int k, int y0) {
  lcd_worked = true;
  if (lcd_src_game) {
    const uint32_t t0 = time_us_32();
    lcd_make_game(lcd_bands[k], y0, k);
    const uint32_t d = time_us_32() - t0;
    if (d > lcd_mk_max) lcd_mk_max = d;
    lcd_mk_sum += d;
    lcd_mk_n++;
  }
  else              lcd_make_canvas(lcd_bands[k], y0, canvas8, k);
}

/* The timer (core 0, every 500 us, the lowest priority). */
/* One step of the LCD's frame: start one, make a band, send one. In the
 * menus from the 500 us timer; in a game from core 0's wait for the HDMI
 * vertical blank (video_hdmi_wait_vblank) - the idle time after
 * update_screen. (Since, bench 2026-12-12: in a game the timer made the
 * frame's ~20 bands back to back right after the render, ~6 ms in which its
 * interrupt left core 0's thread almost no time: update_screen told the
 * emulator to start its next frame that much later, it then ran into the
 * next render every second frame (the LCD's), and the render drew Galaga's
 * video memory while core 1 changed it - the tearing the Fruit Jam, with no
 * LCD, doesn't show.) */
static bool PICO_HOT_RAM(lcd_step)(void) {
  if (!lcd_up || !lcd_bands[0]) return true;
  const bool busy = tft.DMA_Enabled && tft.dmaBusy();
  if (lcd_y < 0) {                          /* no frame going: start one? */
    if (busy || lcd_hold) return true;
    if (lcd_game_due && hdmi_game) {
      lcd_game_due = false;
      lcd_src_game = true;
      /* Both (HDMI on too): the LCD picks the nearest pixels, whatever the
       * Scale - bench 2026-12-13: a smooth band took 682 us to make against
       * 595 us to send, and the LCD only has the ~5 ms after the render:
       * 10 frames/s. LCD alone: the Scale as set. */
      const int mode = (xl_hdmi_pins_on && xl_lcd_game_on) ? SCALE_DROP : g_scale_mode;
      const int step = g_stretch & 6;                        /* (even steps: 186 / 224 / 268 / 320) */
      if (mode != wide_built_mode || step != wide_built_step) wide_build(mode, step);
      wide_sp_row[0] = wide_sp_row[1] = -1;                  /* a new frame */
      if (wide_w != lcd_game_w) { lcd_x = 0; lcd_w = LCD_W; lcd_game_w = wide_w; }   /* sides cleared once */
      else                      { lcd_x = (LCD_W - wide_w) / 2; lcd_w = wide_w; }
    } else if (lcd_menu && !lcd_menu_off && canvas8 && millis() - lcd_menu_at >= LCD_MENU_MS) {
      lcd_menu_at = millis();
      const uint32_t h = lcd_canvas_hash(canvas8);
      if (h == lcd_canvas_sum && !lcd_canvas_force) return true;   /* unchanged */
      lcd_canvas_sum = h;
      lcd_canvas_force = false;
      lcd_src_game = false;
      lcd_x = 0;
      lcd_w = LCD_W;
    } else {
      return true;
    }
    tft.startWrite();
    lcd_y = 0;
    lcd_next_y = -1;
  }
  /* the source went (game start / a thread wants the panel): drop the frame */
  if (lcd_hold || (lcd_src_game ? !hdmi_game : (!lcd_menu || lcd_menu_off || !canvas8))) {
    if (busy) return true;
    tft.endWrite();
    lcd_y = -1;
    lcd_next_y = -1;
    lcd_canvas_force = true;
    lcd_game_w = -1;
    return true;
  }
  /* (no game band made while core 0 renders: frame_buf is changing, and the
   * render must have the core - a band already made still goes out) */
  /* a game band once the rows it reads are drawn (lcd_rows_ready) */
  auto may_make = [](int y) -> bool {
    if (!lcd_src_game || y >= LCD_H) return true;
    const int last = (y + LCD_BAND - 1 < LCD_H) ? y + LCD_BAND - 1 : LCD_H - 1;
    const Tap t = wide_rows[last];
    return t.a + (t.w1 ? 2 : 1) <= lcd_rows_ready;
  };
  if (may_make(lcd_y) && lcd_next_y < 0 && lcd_y < LCD_H) {   /* nothing made yet: make the next band */
    lcd_make(lcd_buf, lcd_y);
    lcd_next_y = lcd_y;
    lcd_y += LCD_BAND;
  }
  if (busy) return true;                    /* the band before is still going out */
  if (lcd_next_y >= 0) {
    const int px = lcd_src_game ? lcd_push_x[lcd_buf] : lcd_x, pw = lcd_src_game ? lcd_push_w[lcd_buf] : lcd_w;
    if (tft.DMA_Enabled) tft.pushImageDMA(px, lcd_next_y, pw, LCD_BAND, lcd_bands[lcd_buf]);
    else                 tft.pushImage(px, lcd_next_y, pw, LCD_BAND, lcd_bands[lcd_buf]);
    lcd_buf ^= 1;
    lcd_next_y = -1;
    if (lcd_y < LCD_H && may_make(lcd_y)) { /* the one after, while that one goes out */
      lcd_make(lcd_buf, lcd_y);
      lcd_next_y = lcd_y;
      lcd_y += LCD_BAND;
    }
    return true;
  }
  if (lcd_y < LCD_H) return true;           /* (waiting for the render to end) */
  tft.endWrite();                           /* all of it sent */
  lcd_y = -1;
  lcd_frames++;
  return true;
}
static bool PICO_HOT_RAM(xl_lcd_tick)(repeating_timer_t *) {
  if (!hdmi_game) lcd_step();               /* (a game: video_hdmi_wait_vblank) */
  return true;
}

/* Core 0's thread: wait until the timer has let go of the panel (lcd_hold or
 * the source gone makes it drop its frame at the next tick). */
static void lcd_wait_idle(void) {
  for (uint32_t t0 = millis(); lcd_y >= 0 && millis() - t0 < 100; ) tight_loop_contents();
}

/* tft.init(), the adapter's way (its xlLcdStart): SCK is already an output,
 * high (xl_hold_lcd_clock) - no gpio_init, which would let it drop for a
 * moment (a stray edge); SPI1 set to mode 3 at the LCD's speed before
 * tft.init()'s spi.begin() attaches the pins. */
static void lcd_init_panel(void) {
  gpio_put(TFT_SCLK, 1);
  gpio_set_dir(TFT_SCLK, GPIO_OUT);
  spi.beginTransaction(SPISettings(SPI_FREQUENCY, MSBFIRST, TFT_SPI_MODE));
  spi.endTransaction();
  tft.init();
#ifdef XL_LCD_DRIVE_MA
  /* (A test with a slower SPI_FREQUENCY: the LCD's pins - SCK 10, MOSI 27,
   * D/C 3 - at the weakest drive, slow edges: less coupled into HDMI.) */
  for (int pin : { TFT_SCLK, TFT_MOSI, TFT_DC }) {
    gpio_set_drive_strength(pin, XL_LCD_DRIVE_MA >= 8 ? GPIO_DRIVE_STRENGTH_8MA : XL_LCD_DRIVE_MA >= 4 ? GPIO_DRIVE_STRENGTH_4MA
                                                                                                     : GPIO_DRIVE_STRENGTH_2MA);
    gpio_set_slew_rate(pin, GPIO_SLEW_RATE_SLOW);
  }
#endif
  tft.setRotation(XL_TFT_ROTATION);
  tft.setSwapBytes(false);                  /* frame_buf / the bands are byte-swapped already */
  tft.fillScreen(TFT_BLACK);                /* the panel's RAM is random after power-up */
  lcd_band_w[0] = lcd_band_w[1] = -1;
  lcd_game_w = -1;                          /* the sides black again: a full-width game frame first */
  lcd_canvas_force = true;
}

/* Video::begin (core 0), after HDMI has started. */
static void xl_lcd_begin(void) {
  /* clk_peri = clk_sys (240 MHz since the HDMI driver's preinit, which left
   * clk_peri at PLL_USB / 4 = 120): SPI 120 MHz = clk_peri / 2 */
  const uint32_t sys_hz = clock_get_hz(clk_sys);
  clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS, sys_hz, sys_hz);
  lcd_init_panel();
  const bool dma = tft.initDMA();
  lcd_pal_332();
  lcd_bands[0] = frame_buf + CANVAS_W * CANVAS_H / 2;    /* past the canvas (RGB332: 2 pixels a frame_buf word) */
  lcd_bands[1] = lcd_bands[0] + LCD_BAND_PX;
  lcd_again = millis() >= XL_LCD_AGAIN_MS;  /* started after the USB-A start-up: once is enough */
  lcd_menu_at = millis() - LCD_MENU_MS;
  lcd_up = true;
  /* The timer on an alarm pool of its own (a free hardware alarm), its
   * interrupt at the lowest priority: below the HDMI line interrupt, the I2S
   * DMA interrupt, the menu sound's timer (the default pool) and USB. */
  lcd_pool = alarm_pool_create_with_unused_hardware_alarm(2);
  bool timer = false;
  if (lcd_pool) {
    irq_set_priority(hardware_alarm_get_irq_num(alarm_pool_hardware_alarm_num(lcd_pool)),
                     PICO_LOWEST_IRQ_PRIORITY);
    timer = alarm_pool_add_repeating_timer_us(lcd_pool, -500, xl_lcd_tick, nullptr, &lcd_timer);
  }
  Serial.printf("[video] LCD ST7789 on SPI1 at %lu Hz (clk_peri %lu Hz), DMA %s, timer %s, at %lu ms\n",
                (unsigned long)spi_get_baudrate(spi1), (unsigned long)clock_get_hz(clk_peri),
                dma ? "on" : "FAILED (blocking bands)", timer ? "on" : "FAILED",
                (unsigned long)millis());
  xl_dbg("[xl] %5lu ms  LCD at %lu Hz, DMA %s, timer %s (alarm %d)\n", (unsigned long)millis(),
         (unsigned long)spi_get_baudrate(spi1), dma ? "on" : "FAILED", timer ? "on" : "FAILED",
         lcd_pool ? (int)alarm_pool_hardware_alarm_num(lcd_pool) : -1);
  xl_dbg("[xl] %5lu ms  PSRAM %lu KB%s\n", (unsigned long)millis(), (unsigned long)(rp2040.getPSRAMSize() / 1024),
         rp2040.getPSRAMSize() ? "" : " (none: zips read in place from flash)");
  Serial.printf("[video] PSRAM %lu KB\n", (unsigned long)(rp2040.getPSRAMSize() / 1024));
}

static void xl_lcd_hdmi_note(const char *title = "Playing on HDMI", bool yellow = true);
static bool xl_menu_screen_redo = true;     /* the menus' screens set again (the LCD's init again: 120 MHz, blank) */
/* Core 0's polls (pico_input.cpp: buttons_get, pico_input_poll): the second
 * LCD init once 1.2 s have gone by; and in the menus the once-a-second numbers
 * (in a game: fps_stats_tick). */
extern "C" void video_xl_service(void) {
  if (!lcd_up) return;
  if (!hdmi_game) {
    /* the game list: Game screen LCD = no HDMI here either (the row's change
     * at once); the LCD shows the list in every setting - HDMI only, with no
     * TV, would leave no screen to change it back on */
    /* (2026-12-13: the menus as the game, the Game screen row - Auto: a TV =
     * HDMI only, none = the LCD only; HDMI: HDMI only while a TV answers,
     * else the LCD too (a screen to change it back on); Both: the LCD at
     * XL_LCD_BOTH_HZ. Before, both screens in every setting but LCD, the LCD
     * at 120 MHz beside HDMI - the TV lost the picture in the menus more
     * often than in games (bench: garbled lines and lost sync at 120 MHz).
     * The TV probed once a second, as in a game.) */
    const uint32_t now = millis();
    {
      static uint32_t probe_at = 0;
      static bool tv = false, first = true;
      static bool was_lcd = true, was_both = false;
      static int was_gs = -1;
      static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
      const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
      if (gs <= 1 && (first || now - probe_at >= 1000)) { probe_at = now; tv = pico_input_xl_tv_present(); }
      const bool hdmi = gs == 1 || gs == 3 || (gs == 0 && tv);
      const bool lcd = gs >= 2 || !tv;
      const bool both = hdmi && lcd;
      xl_hdmi_pins(hdmi);
      if (xl_menu_screen_redo || lcd != was_lcd || both != was_both || (!lcd && gs != was_gs)) {   /* (the note names the row's setting) */
        xl_menu_screen_redo = false;
        lcd_hold = true;                     /* (the panel idle: no canvas frame going) */
        lcd_wait_idle();
        if (tft.DMA_Enabled) tft.dmaWait();
        spi_set_baudrate(spi1, both ? XL_LCD_BOTH_HZ : SPI_FREQUENCY);
        lcd_menu_off = !lcd;
        if (!lcd) xl_lcd_hdmi_note("Menu on HDMI", false);
        lcd_canvas_force = true;
        lcd_menu_at = now - LCD_MENU_MS;     /* (on again: the canvas at once) */
        lcd_hold = false;
        if (!first || !lcd || both) {
          Serial.printf("[video] menu: Game screen %s%s: %s, SPI1 %lu Hz\n", GS[gs],
                        gs <= 1 ? (tv ? " (TV found)" : " (no TV)") : "",
                        !lcd ? "HDMI only" : hdmi ? "both" : "LCD only", (unsigned long)spi_get_baudrate(spi1));
          xl_dbg("[xl] %6lu ms  menu: Game screen %s%s: %s\n", (unsigned long)now, GS[gs],
                 gs <= 1 ? (tv ? " (TV found)" : " (no TV)") : "", !lcd ? "HDMI only" : hdmi ? "both" : "LCD only");
        }
      }
      first = false;
      was_lcd = lcd;
      was_both = both;
      was_gs = gs;
    }
    static uint32_t last = 0, last_fr = 0, last_lcd = 0;
    if (now - last >= 1000) {
      const uint32_t fr = hdmi.get_frame_count(), us = hdmi_irq_us;
      hdmi_irq_us = 0;
      hdmi_irq_lines = 0;
      const uint32_t mx = hdmi_irq_max;
      hdmi_irq_max = 0;
      /* (into a buffer on the stack, then out: Print::printf takes a line
       * past 63 characters from the heap - new / delete, the Arduino core's
       * malloc / free with interrupts off, HDMI's DMA interrupt held up:
       * the stream restarts with sound on, 2026-12-13) */
      /* (and no heap figure here any more: rp2040.getFreeHeap() is mallinfo(),
       * which walks the heap with interrupts off too - twice a second) */
      char ml[160];
      snprintf(ml, sizeof ml, "[video] menu: HDMI %lu frames, line IRQ %lu.%lu%% (longest %lu us), LCD %lu frames\n",
               (unsigned long)(fr - last_fr), (unsigned long)(us / 10000), (unsigned long)(us / 1000 % 10),
               (unsigned long)mx, (unsigned long)(lcd_frames - last_lcd));
      Serial.print(ml);
      xl_dbg("[xl] %6lu ms  menu: HDMI %lu frames/s, line IRQ %lu us/s (longest %lu us), LCD %lu frames\n",
             (unsigned long)now, (unsigned long)(fr - last_fr), (unsigned long)us, (unsigned long)mx,
             (unsigned long)(lcd_frames - last_lcd));
      last = now;
      last_fr = fr;
      last_lcd = lcd_frames;
    }
#if XL_DEBUG_UART
    xl_hdmi_watch();                         /* (the restarts and late interrupts in the menus too) */
#endif
  }
  if (lcd_again || millis() < XL_LCD_AGAIN_MS) return;
  lcd_again = true;
  lcd_hold = true;
  lcd_wait_idle();
  if (tft.DMA_Enabled) tft.dmaWait();
  lcd_init_panel();
  lcd_menu_at = millis() - LCD_MENU_MS;     /* the canvas again at once */
  xl_menu_screen_redo = true;               /* (its rate and the HDMI note again: the next poll) */
  lcd_hold = false;
  Serial.printf("[video] LCD init again at %lu ms\n", (unsigned long)millis());
  xl_dbg("[xl] %5lu ms  LCD init again\n", (unsigned long)millis());
}

/* Before any reboot (pico_handoff.cpp): the LCD idle - no band going out, the
 * SPI's FIFO empty, the last bit clocked - then 10 us. A reset in the middle
 * of a byte leaves the CS-less panel misaligned by an unknown number of bits
 * (the next image's start-up only completes the one it adds itself). */
extern "C" void video_xl_quiesce(void) {
  if (!lcd_up) return;
  lcd_hold = true;
  if (lcd_pool) cancel_repeating_timer(&lcd_timer);   /* (no new band from here) */
  if (tft.DMA_Enabled) tft.dmaWait();
  for (uint32_t t0 = time_us_32(); spi_is_busy(spi1) && time_us_32() - t0 < 2000; ) tight_loop_contents();
  busy_wait_us_32(10);
#if XL_DEBUG_UART
  xl_uart_flush();                          /* (the log's last lines before the restart) */
#endif
}

/* The LCD while the game is on HDMI only. */
static void xl_lcd_hdmi_note(const char *title, bool yellow) {
  static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
  const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
  char line[40];
  snprintf(line, sizeof(line), "Game screen: %s", GS[gs]);
  tft.startWrite();
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.setTextFont(4);
  tft.setTextSize(1);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(title, tft.width() / 2, tft.height() / 2 - 20);
  tft.setTextFont(2);
  tft.drawString(line, tft.width() / 2, tft.height() / 2 + 14);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  if (yellow) tft.drawString("Yellow: change", tft.width() / 2, tft.height() / 2 + 34);   /* (the menus: the row) */
  tft.setTextDatum(TL_DATUM);
  tft.endWrite();
}

/* In a game, every frame (video_hdmi_wait_vblank, core 0 - the expander's
 * I2C is core 0's too): Yellow steps the Game screen setting (Auto -> HDMI
 * -> LCD -> Both, saved with the rest by pico_config_flush), shown in the
 * overlay box for 2 s; with Auto the TV is probed once a second (a NACK
 * costs ~0.1 ms) - plugged in = HDMI only, unplugged = the LCD. A change
 * waits for the LCD's frame going out. */
static const char *const XL_GS_NAMES[4] = { "Auto", "HDMI", "LCD", "Both" };
/* HDMI's pins (GPIO 12-19) to the HSTX or off (high-Z): LCD only (or Auto
 * with no TV) = no HDMI signal at all, so the LCD's 120 MHz SPI garbles no
 * picture on a TV still connected (bench 2026-12-13). The HSTX, its DMA and
 * the line interrupt keep running: the game is paced by its frames
 * (video_hdmi_wait_vblank) and renders into its frame buffer. */
static void xl_hdmi_pins_reset(void) { xl_hdmi_pins_on = true; }
static void xl_hdmi_pins(bool on) {
  if (on == xl_hdmi_pins_on) return;
  xl_hdmi_pins_on = on;
  for (int i = 12; i <= 19; i++) gpio_set_function(i, on ? GPIO_FUNC_HSTX : GPIO_FUNC_NULL);
}
/* pico_input.cpp, a MENU tap in a game: the next Width (2026-12-13, as the
 * Quad's tap). LCD only: the LCD's next of 186 / 224 / 268 / 320 (it takes
 * the even steps: g_stretch & 6); HDMI or Both: the next of HDMI's 8 (the
 * LCD, in Both, every 2nd). Applied and saved by hdmi_frame_start. */
extern "C" void video_xl_width_tap(void) {
  const int s = (g_stretch >= 0 && g_stretch < 8) ? g_stretch : 0;
  g_stretch = xl_hdmi_pins_on ? (s + 1) % 8 : ((s & 6) + 2) % 8;
}
static void xl_game_screen_apply(void) {
  const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
  lcd_step_max = 0;                          /* (measured again: the steps' cost changes with the mode) */
  const bool hdmi_only = gs == 1 || (gs == 0 && xl_tv_seen);
  xl_hdmi_pins(gs != 2 && !(gs == 0 && !xl_tv_seen));
  if (hdmi_only) {
    xl_lcd_game_on = false;
    lcd_game_due = false;
    spi_set_baudrate(spi1, XL_LCD_BOTH_HZ);
    xl_lcd_hdmi_note();
  } else {
    spi_set_baudrate(spi1, gs == 3 ? XL_LCD_BOTH_HZ : SPI_FREQUENCY);
    lcd_band_w[0] = lcd_band_w[1] = -1;      /* (the sides black again: the note goes) */
    lcd_game_w = -1;
    xl_lcd_game_on = true;
  }
  Serial.printf("[video] Game screen %s%s: %s, SPI1 %lu Hz\n", XL_GS_NAMES[gs],
                gs == 0 ? (xl_tv_seen ? " (TV found)" : " (no TV)") : "",
                hdmi_only ? "HDMI only" : "LCD on", (unsigned long)spi_get_baudrate(spi1));
  xl_dbg("[xl] %6lu ms  Game screen %s%s: %s\n", (unsigned long)millis(), XL_GS_NAMES[gs],
         gs == 0 ? (xl_tv_seen ? " (TV found)" : " (no TV)") : "", hdmi_only ? "HDMI only" : "LCD on");
}
/* xl_wait_extras, every frame: a late line interrupt seen (hdmi_line) - a
 * line at once, with what was going on then; and every 10 s the longest gap
 * and the HSTX FIFO's lowest level (xl_hdmi_watch_10s, the 10 s line). */
extern "C" uint32_t pico_input_usb_info(void);   /* pico_input.cpp */
extern "C" volatile unsigned g_hs_saves;     /* pico_hiscore.cpp */
static void xl_hdmi_watch(void) {
  {
    /* the USB pads: a line when one comes or goes, or a high score is saved
     * (a flash write: the Duo XL can't power-cycle pads that slept through it) */
    static uint32_t was = 0xFFFFFFFF, saves = 0xFFFFFFFF;
    const uint32_t u = pico_input_usb_info() & 0x0F;
    if (u != was || g_hs_saves != saves) {
      xl_dbg("[xl] %6lu ms  USB: host %s, pad 1 %s, pad 2 %s, keyboard %s; high scores saved %u\n",
             (unsigned long)millis(), (u & 8) ? "up" : "not started", (u & 1) ? "on" : "-",
             (u & 2) ? "on" : "-", (u & 4) ? "on" : "-", g_hs_saves);
      was = u;
      saves = g_hs_saves;
    }
  }
  {
    static uint32_t odd_seen = 0;
    static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
    const uint32_t n = xl_odd_n;
    if (n != odd_seen) {
      odd_seen = n;
      const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
      xl_dbg("[xl] %6lu ms  HDMI: a frame of %lu us after one of %lu - a stream restart? (%lu so far); render row %lu, "
             "LCD frame %s, emulator %s, %s; TV check %ld ms before (%lu us)\n",
             (unsigned long)xl_odd_ms, (unsigned long)xl_odd_us, (unsigned long)xl_odd_prev, (unsigned long)n,
             (unsigned long)xl_odd_row, xl_odd_lcd ? "going" : "idle", xl_odd_emu ? "busy" : "idle",
             hdmi_game ? GS[gs] : "menu", xl_probe_ms ? (long)(xl_odd_ms - xl_probe_ms) : -1L, (unsigned long)xl_probe_us);
#if XL_DEBUG_UART
      /* the late driver interrupts before it (the last 16, oldest first) */
      static uint32_t late_shown = 0;
      const uint32_t ln = xl_irq_late_n;
      uint32_t from = ln > 16 ? ln - 16 : 0;
      if (from < late_shown) from = late_shown;
      for (uint32_t i = from; i < ln; i++) {
        const XlLate e = xl_late_ring[i & 15];
        xl_dbg("[xl] %6lu ms    late HDMI interrupt #%lu: %lu us after the one before, %lu transfers done waiting - "
               "core 0 at %08lx (lr %08lx)\n", (unsigned long)e.ms, (unsigned long)(i + 1), (unsigned long)e.us,
               (unsigned long)e.pend, (unsigned long)e.pc, (unsigned long)e.lr);
      }
      late_shown = ln;
#endif
    }
  }
  static uint32_t seen = 0;
  const uint32_t n = xl_gap_n;
  if (n == seen) return;
  seen = n;
  static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
  const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
  const uint32_t ms = xl_gap_ms;
  xl_dbg("[xl] %6lu ms  HDMI: line interrupt %lu us late-gap before line %lu (%lu so far); render row %lu, "
         "LCD frame %s, emulator %s, %s; TV check %ld ms before (%lu us)\n",
         (unsigned long)ms, (unsigned long)xl_gap_us, (unsigned long)xl_gap_line, (unsigned long)n,
         (unsigned long)xl_gap_row, xl_gap_lcd ? "going" : "idle", xl_gap_emu ? "busy" : "idle",
         hdmi_game ? GS[gs] : "menu", xl_probe_ms ? (long)(ms - xl_probe_ms) : -1L, (unsigned long)xl_probe_us);
}
static void xl_tv_watch(void) {
  static uint32_t at = 0;
  static bool yellow_was = true;            /* (held into the game: not a press) */
  static bool pending = false;
  if (!lcd_up || !lcd_bands[0]) return;
  const uint32_t now = millis();
  const bool yellow = pico_input_xl_held(3);
  if (yellow && !yellow_was) {
    g_xl_game_screen = (g_xl_game_screen + 1) % 4;
    pending = true;
    at = 0;                                 /* (Auto: probe the TV now) */
    xl_gs_toast_until = (now + 2000) | 1;
    ov_until = xl_gs_toast_until;
    if (ov_show) hdmi_overlay_draw();
  }
  yellow_was = yellow;
  if (g_xl_game_screen == 0 && now - at >= 1000) {
    at = now;
    const uint32_t p0 = time_us_32();
    const bool tv = pico_input_xl_tv_present();
    xl_probe_us = time_us_32() - p0;
    xl_probe_ms = p0 / 1000;
    if (tv != xl_tv_seen) { xl_tv_seen = tv; pending = true; }
  }
  /* an LCD frame going out: sent to its end first (the render is over: all
   * its rows are drawn) - bench 2026-12-13: waiting for a moment with none
   * left Yellow seemingly dead, the LCD at 60 frames/s always had one going */
  if (pending && lcd_y >= 0)
    for (uint32_t t0 = time_us_32(); lcd_y >= 0 && time_us_32() - t0 < 30000; ) lcd_step();
  if (pending && lcd_y < 0) {
    pending = false;
    xl_game_screen_apply();
  }
}

/* hdmi_game_start (core 0's thread): the canvas is about to go - the LCD
 * keeps its last menu picture until the first game frame. */
static void xl_lcd_to_game(void) {
  lcd_menu = false;
  lcd_wait_idle();
  /* the band buffers leave frame_buf (the game's now): the heap, freed by the load */
  uint16_t *b = (uint16_t *)malloc(2 * LCD_BAND_PX * sizeof(uint16_t));
  lcd_bands[0] = b;
  lcd_bands[1] = b ? b + LCD_BAND_PX : nullptr;
  lcd_band_w[0] = lcd_band_w[1] = -1;
  lcd_game_w = -1;
  if (!b) Serial.println("[video] LCD: no 15 KB for its band buffers - the game on HDMI only");
  /* the Game screen row (g_xl_game_screen, above) */
  {
    static const char *const GS[4] = { "Auto", "HDMI", "LCD", "Both" };
    const int gs = (g_xl_game_screen >= 0 && g_xl_game_screen <= 3) ? g_xl_game_screen : 0;
    const bool tv = gs == 0 ? pico_input_xl_tv_present() : false;
    const bool hdmi_only = gs == 1 || (gs == 0 && tv);
    xl_lcd_game_on = b && !hdmi_only;
    xl_tv_seen = tv;
    xl_hdmi_pins(!b || !(gs == 2 || (gs == 0 && !tv)));   /* (no LCD buffers: HDMI stays) */
    if (lcd_up) spi_set_baudrate(spi1, (gs == 3 || hdmi_only) ? XL_LCD_BOTH_HZ : SPI_FREQUENCY);   /* (the menus may have left 60 MHz) */
    lcd_menu_off = false;
    if (lcd_up && hdmi_only) xl_lcd_hdmi_note();   /* (the panel idle: lcd_wait_idle above) */
    Serial.printf("[video] Game screen %s%s: %s, SPI1 %lu Hz\n", GS[gs],
                  gs == 0 ? (tv ? " (TV found)" : " (no TV)") : "",
                  xl_lcd_game_on ? "LCD on" : "HDMI only", (unsigned long)spi_get_baudrate(spi1));
    xl_dbg("[xl] %6lu ms  Game screen %s%s: %s, SPI1 %lu Hz\n", (unsigned long)millis(), GS[gs],
           gs == 0 ? (tv ? " (TV found)" : " (no TV)") : "",
           xl_lcd_game_on ? "LCD on" : "HDMI only", (unsigned long)spi_get_baudrate(spi1));
  }
  xl_dbg("[xl] %6lu ms  game start, LCD buffers %s, heap %d\n", (unsigned long)millis(),
         b ? "on the heap" : "NONE (HDMI only)", rp2040.getFreeHeap());
}

/* Video::write, a finished game frame (core 0): the render is over; every
 * XL_LCD_FRAME_DIV-th frame to the LCD, if the one before has gone out (else
 * skipped). */
/* (Now the Game screen row, xl_lcd_game_on; first a test, -DXL_LCD_IN_GAME=0: the LCD keeps its last menu picture in a
 * game - HDMI lost sync and showed garbled lines only in games, with the
 * firmware's timing clean (bench 2026-12-12); in a game the LCD's SPI runs
 * at 120 MHz all the time, its clock on GPIO 10 next to the HSTX pins 12-19.) */
static void xl_lcd_frame_done(void) {
  lcd_render_busy = false;
  lcd_rows_ready = GAME_H;
  /* (the LCD's frame now starts with the render: xl_lcd_render_start) */
}
/* video_hdmi_wait_vblank, the render about to start: none of its rows drawn;
 * an LCD frame with it every XL_LCD_FRAME_DIV-th (else, the last still
 * going, skipped) */
static void xl_lcd_render_start(void) {
  static uint32_t n = 0;
  lcd_rows_ready = 0;
  if (!hdmi_game || !xl_lcd_game_on) return;
  if (++n % XL_LCD_FRAME_DIV) return;
  if (lcd_y < 0 && !lcd_game_due) lcd_game_due = true;
  else lcd_skipped++;
}
#endif  /* PICO_DUO_XL */

Video::Video() {}

#ifdef PICO_TINY_SCREEN
/* The menu and ROM drive screens draw through this same object: on the ST7735
 * the panel offsets (colstart/rowstart) depend on the tab type that only
 * init() records, so a second, un-init'd TFT_eSPI drew a few pixels off. */
TFT_eSPI &video_tft(void) { return tft; }
#endif

#ifdef PICO_HDMI
/* HDMI (Fruit Jam): no panel — TFT_eSPI is never started, so its build-flag
 * pins (Fruit Jam button 3, the ESP32's UART) are never touched. */
void Video::begin(void) {
  hdmi_begin();
#ifdef PICO_DUO_XL
  xl_lcd_begin();     /* the LCD too (after HDMI: its DMA channels are claimed first) */
#endif
  cur_row = 0;
}
#else
void Video::begin(void) {
  /* Re-tie clk_peri to clk_sys. When platformio's board_build.f_cpu
   * overrides sys clock, the framework leaves clk_peri on the USB PLL
   * (~48 MHz) which caps SPI to ~24 MHz. Explicitly point clk_peri back
   * at clk_sys so SPI dividers see the full 200 MHz. */
  {
    uint32_t sys_hz = clock_get_hz(clk_sys);
    clock_configure(clk_peri,
                    0,
                    CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
                    sys_hz,
                    sys_hz);
  }

  Serial.println("[video] tft.init()");
  tft.init();
#ifdef PICO_GALAGINO_LANDSCAPE
  /* Latch the mode + centering offset ONCE at boot — Video::write can
   * then hot-path both branches with no volatile reads and no per-frame
   * TFT_eSPI api calls. */
  is_landscape_locked = g_landscape_mode ? 1 : 0;
  if (is_landscape_locked) {
    tft.setRotation(PICO_ROT_LANDSCAPE);   /* landscape 320x240, 270° CW */
    push_x_off = (320 - LANDSCAPE_W) / 2;
#ifdef LANDSCAPE_WIDE
    if (g_stretch < 0 || g_stretch >= WIDE_STEPS) g_stretch = 0;
    push_x_off = (320 - WIDE_WIDTHS[g_stretch]) / 2;
#endif
    Serial.printf("[video] landscape mode ON (image %dx%d at x=%d)\n",
                  LANDSCAPE_W, LANDSCAPE_H, push_x_off);
  } else {
    tft.setRotation(PICO_ROT_PORTRAIT);   /* portrait 240x320 */
    Serial.println("[video] portrait mode");
  }
#ifdef PICO_TINY_SCREEN
  tiny_stretch = g_stretch;
  if (is_landscape_locked) tiny_setup(TINY_WIDTHS[tiny_stretch], TINY_LH, tft.width(), tft.height(),
                                      TINY_VHEIGHT[tiny_stretch]);
  else                     tiny_setup(TINY_PW, TINY_PH, tft.width(), tft.height());
  push_x_off = tiny_x;
  Serial.printf("[video] tiny screen: image %dx%d at (%d,%d)\n", tiny_w, tiny_h, tiny_x, tiny_y);
#endif
#else
  tft.setRotation(0);
#endif
  tft.setSwapBytes(false);
  tft.fillScreen(TFT_BLACK);


  if (!tft.initDMA()) {
    Serial.println("[video] initDMA FAILED — falling back to blocking pushImage");
  } else {
    Serial.println("[video] DMA ready — double-buffered async push enabled");
  }

  cur_row = 0;
  Serial.printf("[video] ready %dx%d game area at (%d,%d)\n",
                GAME_W, GAME_H, TFT_X_OFFSET, TFT_Y_OFFSET);
}
#endif  /* !PICO_HDMI */

/* The finished frame is sent in bands with the audio topped up between
 * them. Sent in one go, a portrait frame blocks core 0 for ~10 ms at
 * 100 MHz SPI but ~21 ms at 50 MHz (ILI9341 build) — as long as the audio
 * queued ahead, so the PWM output ran dry every few frames. PWMAudio then
 * plays an unscaled "silence" level (full duty), so each underrun was a
 * click, even muted. */
extern void snd_transmit();
static const int PUSH_BANDS = 6;

static void push_banded(int x, int y, int w, int h, uint16_t *buf) {
  int band = (h + PUSH_BANDS - 1) / PUSH_BANDS;
  for (int y0 = 0; y0 < h; y0 += band) {
    int n = (h - y0 < band) ? h - y0 : band;
    tft.pushImage(x, y + y0, w, n, buf + (size_t)y0 * w);
    snd_transmit();
  }
}

#if defined(LANDSCAPE_WIDE) && !defined(PICO_DUO_XL)   /* (Duo XL: xl_lcd_tick) */
/* Landscape: scale a band (40 rows) into one of two band buffers, start its
 * DMA push, and scale the next band into the other while it goes out — the
 * push no longer adds to the scaling time (pushImageDMA waits for the band
 * before, so a buffer is free again two bands later). Audio topped up between
 * bands as before. Without DMA: the same bands, pushed blocking. A changed
 * Scale or Width rebuilds the taps; a changed width re-centres, clears the
 * old borders and is saved. */
static void push_landscape_wide(void) {
  const int mode = g_scale_mode, step = g_stretch;
  if (mode != wide_built_mode || step != wide_built_step) {
    const int oldw = wide_w;
    wide_build(mode, step);
    wide_sp_row[0] = wide_sp_row[1] = -1;
    if (wide_w != oldw || push_x_off != (320 - wide_w) / 2) {
      push_x_off = (320 - wide_w) / 2;
      tft.fillScreen(TFT_BLACK);
    }
    pico_config_save_stretch(step);           /* no-op if unchanged */
  }
  wide_sp_row[0] = wide_sp_row[1] = -1;       /* a new frame */
  const bool dma = tft.DMA_Enabled;
  if (dma) tft.startWrite();
  for (int b = 0, y0 = 0; y0 < LANDSCAPE_H; b ^= 1, y0 += WIDE_BAND) {
    wide_scale_rows(frame_buf, wide_band[b], y0, y0 + WIDE_BAND);
    if (dma) tft.pushImageDMA(push_x_off, y0, wide_w, WIDE_BAND, wide_band[b]);   /* waits for the band before */
    else     tft.pushImage(push_x_off, y0, wide_w, WIDE_BAND, wide_band[b]);
    snd_transmit();
  }
  if (dma) { tft.dmaWait(); tft.endWrite(); }
}

/* ---- Streaming (Quad / Duo 5200, landscape, 2026-12-13) --------------------
 * As the Duo XL's LCD: every game frame drawn whole at 60 Hz (galagino.cpp
 * update_screen, video_lcd_stream_begin) and each band scaled and sent by DMA
 * as soon as the rows it needs are drawn (Video::write) - the panel's send
 * runs during the render instead of after it, where render + send didn't fit
 * one 16.7 ms frame and the screen ran at 30 (two halves from two emulated
 * frames). Frames that run late too often (a heavy game, Smooth at 320):
 * streaming off for the game, back to the half rate (video_lcd_stream_late).
 * (Later the same day: instead of the half rate, the whole frame streamed
 * every 2nd 60 Hz frame (video_lcd_stream_div 2) - Xevious took 25.7 ms of
 * core 0 a frame on the Quad; at the half rate each picture was two halves
 * from two emulated frames, wavy as it scrolls; now one frame, its snapshot.) */
#define LCD_STREAM 1
static bool lw_stream_ok = true, lw_streaming = false;
static int lw_y0 = -1, lw_b = 0;
static uint32_t lw_late = 0, lw_frames = 0, lw_core0_max = 0, lw_late_s = 0;
/* the FPS box's last line: the rate (60 / 30) and core 0's longest frame in
 * the last second - no USB needed */
static uint32_t lw_core0_last = 0;
extern "C" bool video_lcd_stream_on(void) { return is_landscape_locked && tft.DMA_Enabled; }
/* 1: a picture every 60 Hz frame; 2: every 2nd (too slow for 1: video_lcd_stream_late) */
extern "C" int video_lcd_stream_div(void) { return lw_stream_ok ? 1 : 2; }
extern "C" void video_lcd_stream_begin(void) { lw_streaming = true; }
/* galagino.cpp, after each streamed frame: core 0's time for it (render,
 * scaling, waits for the panel) and whether it ran past its 16.7 ms */
extern "C" void video_lcd_stream_late(uint32_t core0_us, bool late) {
  if (core0_us > lw_core0_max) lw_core0_max = core0_us;
  if (late) { lw_late++; lw_late_s++; }
  if (++lw_frames < 120) return;
  if (lw_late > 30 && lw_stream_ok) {
    lw_stream_ok = false;
    Serial.printf("[video] LCD streaming off for this game: %lu of 120 frames late (core 0 %lu us at most) - every 2nd frame\n",
                  (unsigned long)lw_late, (unsigned long)lw_core0_max);
  }
  lw_late = 0;
  lw_frames = 0;
}
static void PICO_HOT_RAM(lw_pump)(int rows_done) {
  while (lw_y0 >= 0 && lw_y0 < LANDSCAPE_H) {
    const Tap t = wide_rows[lw_y0 + WIDE_BAND - 1];          /* the band's last row: its sources drawn? */
    if (rows_done < GAME_H && (int)t.a + (t.w1 ? 1 : 0) >= rows_done) return;
    wide_scale_rows(frame_buf, wide_band[lw_b], lw_y0, lw_y0 + WIDE_BAND);
    tft.pushImageDMA(push_x_off, lw_y0, wide_w, WIDE_BAND, wide_band[lw_b]);   /* waits for the band before */
    lw_b ^= 1;
    lw_y0 += WIDE_BAND;
  }
}
static void lw_frame_begin(void) {
  const int mode = g_scale_mode, step = g_stretch;
  if (mode != wide_built_mode || step != wide_built_step) {   /* (as push_landscape_wide) */
    const int oldw = wide_w;
    wide_build(mode, step);
    if (wide_w != oldw || push_x_off != (320 - wide_w) / 2) {
      push_x_off = (320 - wide_w) / 2;
      tft.fillScreen(TFT_BLACK);
    }
    pico_config_save_stretch(step);           /* no-op if unchanged */
  }
  wide_sp_row[0] = wide_sp_row[1] = -1;       /* a new frame */
  tft.startWrite();
  lw_y0 = 0;
}
static void lw_frame_end(void) {
  lw_pump(GAME_H);                            /* the last bands */
  tft.dmaWait();
  tft.endWrite();                             /* (the FPS box next: the panel free) */
  lw_y0 = -1;
}
#endif

void Video::write(uint16_t *colors, uint32_t len) {
  int rows = (int)(len / GAME_W);
  if (rows <= 0) return;

  if (cur_row + rows > GAME_H) rows = GAME_H - cur_row;
#ifdef PICO_HDMI
  if (!hdmi_game) hdmi_game_start();                  /* the game's first strip: frame_buf is its now */
  if (cur_row == 0) hdmi_frame_start();               /* Scale / Width, the overlay box */
  hdmi_audio_feed();                                  /* HDMI sound: between the render strips too */
#endif
#ifdef PICO_HDMI
  if (colors != &frame_buf[cur_row * GAME_W])        /* (rendered in place: video_hdmi_strip) */
#endif
  memcpy(&frame_buf[cur_row * GAME_W], colors, (size_t)rows * GAME_W * 2);

  cur_row += rows;
#ifdef LCD_STREAM
  if (lw_streaming && cur_row < GAME_H) {     /* the bands whose rows are drawn */
    if (lw_y0 < 0) lw_frame_begin();
    lw_pump(cur_row);
  }
#endif
#ifdef PICO_DUO_XL
  /* the LCD follows the render: rows drawn so far, then its next band(s) */
  if (hdmi_game && xl_lcd_game_on && cur_row < GAME_H) {
    lcd_rows_ready = cur_row;
    lcd_step();
  }
#endif
  if (cur_row >= GAME_H) {
#if defined(PICO_HDMI)
    /* nothing to push: the HDMI lines are read from frame_buf as they go out */
#ifdef PICO_DUO_XL
    xl_lcd_frame_done();                              /* the LCD: from the timer, every 2nd frame */
#endif
#elif defined(PICO_TINY_SCREEN)
    if (is_landscape_locked && g_stretch != tiny_stretch) {   /* Width changed (menu / MENU tap) */
      tiny_stretch = g_stretch;
      tiny_setup(TINY_WIDTHS[tiny_stretch], TINY_LH, tft.width(), tft.height(), TINY_VHEIGHT[tiny_stretch]);
      push_x_off = tiny_x;
      tft.fillScreen(TFT_BLACK);
      pico_config_save_stretch(tiny_stretch);     /* no-op if the menu already saved it */
    }
    downscale_tiny(frame_buf, tiny_buf);
    push_banded(tiny_x, tiny_y, tiny_w, tiny_h, tiny_buf);
#elif defined(PICO_GALAGINO_LANDSCAPE)
    if (is_landscape_locked) {
#ifdef LANDSCAPE_WIDE
#ifdef LCD_STREAM
      if (lw_streaming) {
        if (lw_y0 < 0) lw_frame_begin();
        lw_frame_end();
        lw_streaming = false;
      } else
#endif
      push_landscape_wide();
#else
      downscale_288_to_240(frame_buf, scaled_buf);
      push_banded(push_x_off, 0, LANDSCAPE_W, LANDSCAPE_H, scaled_buf);
#endif
    } else {
      push_banded(TFT_X_OFFSET, TFT_Y_OFFSET, GAME_W, GAME_H, frame_buf);
    }
#else
    push_banded(TFT_X_OFFSET, TFT_Y_OFFSET, GAME_W, GAME_H, frame_buf);
#endif
    cur_row = 0;
#ifdef PICO_DUO_XL
    xl_stats_video = this;                    /* (the numbers from video_hdmi_wait_vblank: not before
                                               * update_screen has started the emulator's next frame) */
#else
    fps_stats_tick();
#endif
  }
}

/* ---- FPS / CPU stats ------------------------------------------------------
 * Once a second: screen FPS (frames pushed here), emulation FPS and the
 * average CPU-emulation time per frame (published by emulation.c on core 1),
 * printed to serial and — when enabled in the menu (g_show_fps) — drawn in
 * the black border beside/below the game image so it never covers it. */
extern "C" volatile int g_show_fps;
extern "C" volatile unsigned long g_emu_frames;
extern "C" volatile unsigned long g_emu_us_sum;
extern "C" volatile unsigned g_hs_saves;     /* pico_hiscore.cpp diagnostics */
extern "C" volatile char g_hs_state;

static const float FRAME_BUDGET_MS = 1000.0f / 60.0f;

static void draw_fps_overlay(float scr_fps, float emu_fps, float emu_ms) {
  float load = emu_ms / FRAME_BUDGET_MS * 100.0f;
  uint16_t col = (load < 80.0f) ? TFT_GREEN : (load < 95.0f) ? TFT_YELLOW : TFT_RED;
  tft.setTextSize(1);
#ifdef PICO_TINY_SCREEN
  if (!is_landscape_locked) {
    /* Portrait 80x160: two short lines in the strip above the image. */
    tft.fillRect(0, 0, tiny_w, tiny_y - 1, TFT_BLACK);
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.setCursor(0, 2);   tft.printf("S%2.0f E%2.0f", scr_fps, emu_fps);
    tft.setTextColor(col, TFT_BLACK);
    tft.setCursor(0, 12);  tft.printf("CPU %3.0f%%", load);
    return;
  }
  if (tiny_x < 18) return;      /* full width: no border to draw in (serial only) */
  {
    /* Landscape: a 24-49 px border — three numbers, 3 chars each. */
    tft.fillRect(0, 0, tiny_x, 36, TFT_BLACK);
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.setCursor(0, 2);   tft.printf("%2.0f", scr_fps);
    tft.setCursor(0, 12);  tft.printf("%2.0f", emu_fps);
    tft.setTextColor(col, TFT_BLACK);
    tft.setCursor(0, 22);  tft.printf("%3.0f", load);
    return;
  }
#endif
#ifdef PICO_GALAGINO_LANDSCAPE
  if (is_landscape_locked) {
    /* Left border: push_x_off px wide (67 px with the 186 px image). */
    int x = 2, w = push_x_off - 3;
#ifdef LANDSCAPE_WIDE
    if (push_x_off < 20) return;             /* 320: no border (serial only) */
    if (push_x_off < 60) {                   /* 224 / 268: three numbers, 3 chars each */
      tft.fillRect(0, 0, push_x_off, 36, TFT_BLACK);
      tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      tft.setCursor(0, 2);   tft.printf("%2.0f", scr_fps);
      tft.setCursor(0, 12);  tft.printf("%2.0f", emu_fps);
      tft.setTextColor(col, TFT_BLACK);
      tft.setCursor(0, 22);  tft.printf("%3.0f", load);
      return;
    }
#endif
    tft.fillRect(0, 0, w + 2, 80, TFT_BLACK);
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.setCursor(x, 2);   tft.printf("SCR %4.1f", scr_fps);
    tft.setCursor(x, 12);  tft.printf("EMU %4.1f", emu_fps);
    tft.setTextColor(col, TFT_BLACK);
    tft.setCursor(x, 26);  tft.printf("CPU");
    tft.setCursor(x, 36);  tft.printf("%5.1fms", emu_ms);
    tft.setCursor(x, 46);  tft.printf("%4.0f%%", load);
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.setCursor(x, 60);  tft.printf("HS %c %u", g_hs_state, g_hs_saves);
#ifdef LCD_STREAM
    tft.setCursor(x, 70);                    /* core 0's frame (of 16.7 ms): streaming / turned off */
    /* (the rate, then core 0's longest frame in ms: of 16.7 at 60, 33.3 at 30) */
    if (tft.DMA_Enabled) tft.printf("%s%5.1f", lw_stream_ok ? "60" : "30", lw_core0_last / 1000.0f);
#endif
    return;
  }
#endif
  /* Portrait: 16 px strip below the 288-row image. */
  int y = TFT_Y_OFFSET + GAME_H + 4;
  tft.fillRect(0, y - 2, 240, 12, TFT_BLACK);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.setCursor(4, y);
  tft.printf("SCR %4.1f EMU %4.1f ", scr_fps, emu_fps);
  tft.setTextColor(col, TFT_BLACK);
  tft.printf("CPU %4.1fms %3.0f%%", emu_ms, load);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.printf(" %c%u", g_hs_state, g_hs_saves);   /* high scores: state + saves */
}

void Video::fps_stats_tick(void) {
  static uint32_t frames = 0, last_ms = 0, last_frames = 0;
  static unsigned long last_emu_frames = 0, last_emu_us = 0;
  static int shown = 0;
  frames++;
  uint32_t now = millis();
  if (last_ms == 0) { last_ms = now; return; }
  uint32_t dt = now - last_ms;
  if (dt < 1000) return;

  unsigned long ef = g_emu_frames, eus = g_emu_us_sum;
  unsigned long d_ef = ef - last_emu_frames, d_eus = eus - last_emu_us;
  float scr_fps = (frames - last_frames) * 1000.0f / dt;
  float emu_fps = d_ef * 1000.0f / dt;
  float emu_ms  = d_ef ? (d_eus / 1000.0f) / d_ef : 0.0f;
  last_ms = now; last_frames = frames;
  last_emu_frames = ef; last_emu_us = eus;

#ifdef PICO_DUO_XL
  /* The Duo XL: the numbers gathered for 10 s, then printed at once (Serial
   * and the debug UART) - printing every second held core 0 up (bench
   * 2026-12-12: a 21 ms stall once a second). Per second: the counters
   * below are read and cleared as before; over the 10 s: sums, the worst and
   * the best. */
  {
    static uint32_t secs = 0, last_hdmi_frames = 0, last_lcd = 0, last_skip = 0;
    static uint32_t a_scr_min, a_emu_max, a_render_max, a_hf_min, a_hf_max, a_cb_max, a_lcd, a_skip,
                    a_ov, a_n, a_busy, a_late, a_irq_max, a_xip_max;
#ifdef A8_HDMI_AUDIO
    static uint32_t a_gap, a_qlow, a_short;
#endif
    if (secs == 0) {
      a_scr_min = 0xFFFF; a_emu_max = 0; a_render_max = 0; a_hf_min = 0xFFFF; a_hf_max = 0; a_cb_max = 0;
      a_lcd = a_skip = a_ov = a_n = a_busy = a_late = a_irq_max = a_xip_max = 0;
#ifdef A8_HDMI_AUDIO
      a_gap = 0; a_qlow = 0xFFFF; a_short = 0;
#endif
    }
    const uint32_t acc = xip_ctrl_hw->ctr_acc, hit = xip_ctrl_hw->ctr_hit;
    xip_ctrl_hw->ctr_acc = 0;
    xip_ctrl_hw->ctr_hit = 0;
    const uint32_t us = hdmi_irq_us, fr = hdmi.get_frame_count();
    hdmi_irq_us = 0;
    hdmi_irq_lines = 0;
    const uint32_t rn = g_hdmi_render_n ? g_hdmi_render_n : 1;
    const uint32_t render_us = g_hdmi_render_n ? g_hdmi_render_us / g_hdmi_render_n : 0;
    const uint32_t rp[4] = { g_rp_irq / rn, g_rp_bg / rn, g_rp_spr / rn, g_rp_fg / rn };
    g_rp_irq = g_rp_bg = g_rp_spr = g_rp_fg = 0;
    g_hdmi_render_us = g_hdmi_render_n = 0;
    static uint32_t a_rp[4];
    if (secs == 0) for (int i = 0; i < 4; i++) a_rp[i] = 0;
    for (int i = 0; i < 4; i++) if (rp[i] > a_rp[i]) a_rp[i] = rp[i];
    const uint32_t hf = fr - last_hdmi_frames;
    last_hdmi_frames = fr;
    const uint32_t mx = hdmi_irq_max;
    hdmi_irq_max = 0;
    const uint32_t scr10 = (uint32_t)(scr_fps * 10.0f), emu_us = (uint32_t)(emu_ms * 1000.0f);
    if (scr10 < a_scr_min) a_scr_min = scr10;
    if (emu_us > a_emu_max) a_emu_max = emu_us;
    if (render_us > a_render_max) a_render_max = render_us;
    if (hf < a_hf_min) a_hf_min = hf;
    if (hf > a_hf_max) a_hf_max = hf;
    if (mx > a_cb_max) a_cb_max = mx;
    if (us > a_irq_max) a_irq_max = us;
    if (acc - hit > a_xip_max) a_xip_max = acc - hit;
    a_lcd += lcd_frames - last_lcd;  last_lcd = lcd_frames;
    a_skip += lcd_skipped - last_skip;  last_skip = lcd_skipped;
    a_ov += xl_render_overlap;  a_n += xl_render_n;
    if (xl_render_late_max > a_late) a_late = xl_render_late_max;
    if (g_emu_busy_max > a_busy) a_busy = g_emu_busy_max;
    xl_render_overlap = xl_render_n = xl_render_late_max = 0;
    g_emu_busy_max = 0;
#ifdef A8_HDMI_AUDIO
    if (ha_gap_max > a_gap) a_gap = ha_gap_max;
    if (ha_level_min < a_qlow) a_qlow = ha_level_min;
    a_short += ha_short;
    ha_gap_max = 0; ha_level_min = 0xFFFF; ha_short = 0;
#endif
    if (++secs >= 10) {
      secs = 0;
      char l1[320], l2[320];
      snprintf(l1, sizeof l1, "[xl] %6lu ms  10 s: screen %lu.%lu fps at worst, emu %lu us/frame at most, render %lu us/frame at most, "
               "HDMI %lu-%lu frames/s, line IRQ %lu us/s at most (longest %lu us), LCD %lu frames (+%lu skipped), XIP miss %luk/s at most\n",
               (unsigned long)now, (unsigned long)(a_scr_min / 10), (unsigned long)(a_scr_min % 10), (unsigned long)a_emu_max,
               (unsigned long)a_render_max, (unsigned long)a_hf_min, (unsigned long)a_hf_max, (unsigned long)a_irq_max,
               (unsigned long)a_cb_max, (unsigned long)a_lcd, (unsigned long)a_skip, (unsigned long)(a_xip_max / 1000));
#ifdef A8_HDMI_AUDIO
      snprintf(l2, sizeof l2, "[xl] %6lu ms  10 s: overlap %lu of %lu renders, core 1 busy %lu us at most, render start line %lu at most; "
               "HDMI sound feed: longest wait %lu us, queue low %lu, %lu short; last print %lu us; LCD step %lu us at most, SPI1 %lu Hz\n",
               (unsigned long)now, (unsigned long)a_ov, (unsigned long)a_n, (unsigned long)a_busy, (unsigned long)a_late,
               (unsigned long)a_gap, (unsigned long)a_qlow, (unsigned long)a_short, (unsigned long)xl_stats_us,
               (unsigned long)lcd_step_max, (unsigned long)spi_get_baudrate(spi1));
#else
      snprintf(l2, sizeof l2, "[xl] %6lu ms  10 s: overlap %lu of %lu renders, core 1 busy %lu us at most, render start line %lu at most; last print %lu us\n",
               (unsigned long)now, (unsigned long)a_ov, (unsigned long)a_n, (unsigned long)a_busy, (unsigned long)a_late,
               (unsigned long)xl_stats_us);
#endif
      char l3[300];
      /* an LCD band: made (CPU) vs sent (its pixels x 16 bits / SPI1) */
      const uint32_t spi_hz = spi_get_baudrate(spi1);
      const uint32_t send_us = spi_hz ? (uint32_t)((uint64_t)LCD_BAND * wide_w * 16 * 1000000ull / spi_hz) : 0;
      snprintf(l3, sizeof l3, "[xl] %6lu ms  10 s: render parts, us/frame at most: line IRQ in it %lu; "
               "Xevious ground %lu, sprites %lu, text %lu; LCD band (%d x %d): made in %lu us (at most %lu), sent in %lu us\n",
               (unsigned long)now, (unsigned long)a_rp[0], (unsigned long)a_rp[1], (unsigned long)a_rp[2],
               (unsigned long)a_rp[3], wide_w, LCD_BAND, (unsigned long)(lcd_mk_n ? lcd_mk_sum / lcd_mk_n : 0),
               (unsigned long)lcd_mk_max, (unsigned long)send_us);
      lcd_mk_max = lcd_mk_sum = lcd_mk_n = 0;
      char l4[320];
      snprintf(l4, sizeof l4, "[xl] %6lu ms  10 s: HDMI line interrupts: longest gap %lu us, %lu late (> %d us) so far; "
               "%lu odd frames (restarts?) so far; HSTX FIFO lowest %lu, empty seen %lu times; USB buttons now %02lx\n",
               (unsigned long)now, (unsigned long)xl_gap_max, (unsigned long)xl_gap_n, XL_GAP_US, (unsigned long)xl_odd_n,
               (unsigned long)xl_fifo_min, (unsigned long)xl_fifo_empty,
               (unsigned long)(pico_input_usb_info() >> 8) & 0xFF);
#if XL_DEBUG_UART
      xl_dbg("[xl] %6lu ms  10 s: the driver's DMA interrupt: gap %lu us at most, %lu late (> %d us) so far, "
             "%lu transfers done waiting at most\n", (unsigned long)now, (unsigned long)xl_irq_gap_max,
             (unsigned long)xl_irq_late_n, XL_IRQ_LATE_US, (unsigned long)xl_irq_pend_max);
      xl_irq_gap_max = 0;
      xl_irq_pend_max = 0;
#endif
      xl_gap_max = 0;
      xl_fifo_min = 0xFF;
      xl_fifo_empty = 0;
      Serial.print(l1);
      Serial.print(l2);
      Serial.print(l3);
      Serial.print(l4);
      xl_dbg("%s", l1);
      xl_dbg("%s", l2);
      xl_dbg("%s", l3);
      xl_dbg("%s", l4);
    }
  }
#else
  Serial.printf("[video] screen %.1f fps  emu %.1f fps  cpu %.2f ms/frame (%.0f%%)\n",
                scr_fps, emu_fps, emu_ms, emu_ms / FRAME_BUDGET_MS * 100.0f);
#ifdef LCD_STREAM
  if (is_landscape_locked && tft.DMA_Enabled) {
    Serial.printf("[video] LCD streaming, %d Hz: core 0 %lu us a frame at most (of %lu), %lu late\n",
                  lw_stream_ok ? 60 : 30, (unsigned long)lw_core0_max,
                  lw_stream_ok ? 16667ul : 33333ul, (unsigned long)lw_late_s);
    lw_core0_last = lw_core0_max;
    lw_core0_max = 0;
    lw_late_s = 0;
  }
#endif
#ifdef PICO_HDMI
  {
    /* XIP cache (shared by both cores) over the last second: accesses and
     * hits (the counters clear on write). Diagnosis of the emulator's speed. */
    const uint32_t acc = xip_ctrl_hw->ctr_acc, hit = xip_ctrl_hw->ctr_hit;
    xip_ctrl_hw->ctr_acc = 0;
    xip_ctrl_hw->ctr_hit = 0;
    Serial.printf("[video] XIP %lu k accesses/s, %lu k misses/s (%.1f%% hit), sys %lu MHz\n",
                  (unsigned long)(acc / 1000), (unsigned long)((acc - hit) / 1000),
                  acc ? 100.0 * hit / acc : 0.0, (unsigned long)(clock_get_hz(clk_sys) / 1000000));
    /* the line interrupt on core 0 (at first core 1): its time, lines and output
     * frames this second (60 frames = no stream restarts), and core 0's render
     * time per frame (galagino.cpp update_screen) */
    static uint32_t last_hdmi_frames = 0;
    const uint32_t us = hdmi_irq_us, lines = hdmi_irq_lines, fr = hdmi.get_frame_count();
    hdmi_irq_us = 0;
    hdmi_irq_lines = 0;
    Serial.printf("[video] HDMI line IRQ %lu us/s (%.1f%% of core 0), %lu lines, %lu frames, render %lu us/frame\n",
                  (unsigned long)us, us / 10000.0, (unsigned long)lines,
                  (unsigned long)(fr - last_hdmi_frames),
                  (unsigned long)(g_hdmi_render_n ? g_hdmi_render_us / g_hdmi_render_n : 0));
#ifdef PICO_DUO_XL
    const uint32_t render_us = g_hdmi_render_n ? g_hdmi_render_us / g_hdmi_render_n : 0;
#endif
    g_hdmi_render_us = g_hdmi_render_n = 0;
#ifdef PICO_DUO_XL
    const uint32_t hdmi_frames_s = fr - last_hdmi_frames;
#endif
    last_hdmi_frames = fr;
#ifdef PICO_DUO_XL
    static uint32_t last_lcd = 0, last_skip = 0;
    const uint32_t mx = hdmi_irq_max;
    hdmi_irq_max = 0;
    Serial.printf("[video] LCD %lu frames, %lu skipped (the one before still going out); longest line callback %lu us\n",
                  (unsigned long)(lcd_frames - last_lcd), (unsigned long)(lcd_skipped - last_skip), (unsigned long)mx);
    /* (the debug UART: the same in one line - under 60 HDMI frames = stream restarts) */
    {
      const uint32_t ov = xl_render_overlap, n = xl_render_n, late = xl_render_late_max, busy = g_emu_busy_max;
      xl_render_overlap = xl_render_n = xl_render_late_max = 0;
      g_emu_busy_max = 0;
      Serial.printf("[video] tearing: %lu of %lu renders began with core 1 still emulating; core 1 busy %lu us at most; "
                    "render began at output line %lu at the latest\n",
                    (unsigned long)ov, (unsigned long)n, (unsigned long)busy, (unsigned long)late);
#ifdef A8_HDMI_AUDIO
      Serial.printf("[video] HDMI sound feed: longest wait %lu us, queue low %lu of %lu packets, %lu feeds short of samples\n",
                    (unsigned long)ha_gap_max, (unsigned long)ha_level_min, (unsigned long)HDMI_AUDIO_TARGET, (unsigned long)ha_short);
      xl_dbg("[xl] %6lu ms  HDMI sound feed: longest wait %lu us, queue low %lu, %lu short; the last numbers took %lu us\n",
             (unsigned long)now, (unsigned long)ha_gap_max, (unsigned long)ha_level_min, (unsigned long)ha_short,
             (unsigned long)xl_stats_us);
      ha_gap_max = 0; ha_level_min = 0xFFFF; ha_short = 0;
#endif
      xl_dbg("[xl] %6lu ms  game: emu %.2f ms/frame, render %lu us/frame; overlap %lu of %lu, core 1 busy max %lu us, render start line max %lu\n",
             (unsigned long)now, emu_ms, (unsigned long)render_us, (unsigned long)ov, (unsigned long)n,
             (unsigned long)busy, (unsigned long)late);
    }
    xl_dbg("[xl] %6lu ms  game: screen %.1f emu %.1f fps, HDMI %lu frames, line IRQ %lu us/s (longest %lu), LCD %lu (+%lu skipped), XIP miss %luk/s\n",
           (unsigned long)now, scr_fps, emu_fps, (unsigned long)hdmi_frames_s, (unsigned long)us,
           (unsigned long)mx, (unsigned long)(lcd_frames - last_lcd), (unsigned long)(lcd_skipped - last_skip),
           (unsigned long)((acc - hit) / 1000));
    last_lcd = lcd_frames;
    last_skip = lcd_skipped;
#endif
  }
#endif
#endif  /* PICO_DUO_XL */
#ifdef PICO_HDMI
  (void)shown;                 /* (HDMI: the overlay box, hdmi_overlay_fps) */
  hdmi_overlay_fps(scr_fps, emu_fps, emu_ms / FRAME_BUDGET_MS * 100.0f);
  if (0) {
#else
  if (g_show_fps) {
#endif
    draw_fps_overlay(scr_fps, emu_fps, emu_ms);
    shown = 1;
  } else if (shown) {
    /* Turned off: clear what we drew. */
#ifdef PICO_GALAGINO_LANDSCAPE
    if (is_landscape_locked) { if (push_x_off > 1) tft.fillRect(0, 0, push_x_off - 1, 70, TFT_BLACK); }
    else
#endif
#ifdef PICO_TINY_SCREEN
    tft.fillRect(0, 0, tiny_w, tiny_y - 1, TFT_BLACK);
    if (0)
#endif
    tft.fillRect(0, TFT_Y_OFFSET + GAME_H + 2, 240, 12, TFT_BLACK);
    shown = 0;
  }
}

#ifdef PICO_HDMI
/* The driver's code, compiled here (last: its file-level names stay out of
 * the code above), as in Pico2Atari8's a8_display.cpp. platformio.ini fetches
 * Adafruit-DVI-HSTX but keeps it out of the build — USE_TINYUSB links every
 * object of a library whole, and the library's Arduino wrapper needs Adafruit
 * GFX — so only Pimoroni's dvhstx driver is built: not its HDMI audio
 * (dvhstx_audio.cpp), as nothing enables it yet. The text-mode font isn't
 * used here, but init() refers to it. (In this file, not one of its own: in
 * Pico2Atari8 even an empty extra object file reordered the linker's veneers
 * in the other builds.) */
#include "drivers/dvhstx/dvhstx.cpp"
/* 800x600 @ 60 Hz by the VESA book: the driver's has a front porch of 44
 * (lines of 1060 pixels, not 1056); Pico2Atari8's first display showed 7 thin
 * vertical bars with it, a second one shows 40 clean (2026-11-11). The
 * driver's table entry is renamed out of the way and this one takes its
 * name. */
#define dvi_timing_800x600p_60hz dvi_timing_800x600p_60hz_driver
/* 800x480: the driver's is `cvt 800 480 60` at a 29.52 MHz pixel clock - 992 x
 * 500 per frame = 59.52 Hz, and the game, paced by the HDMI frames, ran at
 * 59.5 fps (2026-11-12). The same blanking at 29.76 MHz (bit clock 297.6
 * MHz: HSTX 148.8 MHz, PLL_SYS 1488 MHz / 10 - exact, under HSTX's 150) =
 * 60.00 Hz. Renamed out of the way as the 800x600 one. */
#define dvi_timing_800x480p_60hz dvi_timing_800x480p_60hz_driver
#include "drivers/dvhstx/dvi.cpp"
#undef dvi_timing_800x600p_60hz
#undef dvi_timing_800x480p_60hz
const struct dvi_timing dvi_timing_800x480p_60hz = {
    .h_sync_polarity = false,
    .h_front_porch   = 24,
    .h_sync_width    = 72,
    .h_back_porch    = 96,
    .h_active_pixels = 800,

    .v_sync_polarity = true,
    .v_front_porch   = 3,
    .v_sync_width    = 10,
    .v_back_porch    = 7,
    .v_active_lines  = 480,

    .bit_clk_khz     = 297600
};
const struct dvi_timing dvi_timing_800x600p_60hz = {
    .h_sync_polarity = false,
    .h_front_porch   = 40,
    .h_sync_width    = 128,
    .h_back_porch    = 88,
    .h_active_pixels = 800,

    .v_sync_polarity = false,
    .v_front_porch   = 1,
    .v_sync_width    = 4,
    .v_back_porch    = 23,
    .v_active_lines  = 600,

    .bit_clk_khz     = 400000
};
#include "drivers/dvhstx/font_cp437.c"
#ifdef A8_HDMI_AUDIO
#undef NUM_CHANS                         /* dvhstx.cpp's 3; the audio code's is 4 */
#include "drivers/dvhstx/dvhstx_audio.cpp"
#endif
#endif  /* PICO_HDMI */
