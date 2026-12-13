/* digdug.h */

/* Runtime-loaded ROMs — see digdug_runtime.cpp. Pre-baked flash arrays
 * (digdug_rom1/2/3.h and the tile/sprite/cmap headers) have been removed;
 * digdug_StepZ80 (z80_zazu/zazu_z80.c) and OpZ80_INL in emulation.h both read via
 * these pointers. Not wrapped in extern "C" — emulation.h declares
 * digdug_rom_cpu* the same way, plain-C linkage in both TUs. */
extern unsigned char  *digdug_rom_cpu1;
extern unsigned char  *digdug_rom_cpu2;
extern unsigned char  *digdug_rom_cpu3;
extern unsigned char  *digdug_playfield;   /* dd1.10b - 4K, 4 playfield selections */
extern unsigned short (*dd1_9)[8];         /* char tiles - 128 tiles x 8 shorts */
extern unsigned short (*dd1_11)[8];        /* playfield tiles */
extern unsigned long  (*digdug_sprites)[256][16]; /* [4 flip variants][256 sprites][16 rows] */
extern unsigned short (*digdug_colormap_tiles)[4];
extern unsigned short (*digdug_colormap_sprites)[4];
extern unsigned short (*digdug_colormaps)[4];
extern signed char    (*digdug_wavetable)[32];

#ifdef CPU_EMULATION

static inline unsigned char digdug_RdZ80(unsigned short Addr) {
  static unsigned char *rom[3] = { 0, 0, 0 };
  static const unsigned int rom_mask[3] = { 0x3FFFu, 0x1FFFu, 0x0FFFu };
  if(!rom[0]) { rom[0] = digdug_rom_cpu1; rom[1] = digdug_rom_cpu2; rom[2] = digdug_rom_cpu3; }

  if(Addr < 16384)
    return rom[current_cpu][Addr & rom_mask[current_cpu]];

  /* video/sprite ram */
  if((Addr & 0xe000) == 0x8000)
    return memory[Addr - 0x8000];
  
  // 0x7100 namco_06xx_device, ctrl_r, ctrl_w
  if((Addr & 0xfe00) == 0x7000)
    return namco_read_dd(Addr & 0x1ff);
  
  //  if((Addr & 0xfff0) == 0xa000)
  //    return 0xff;
  
  if((Addr & 0xffc0) == 0xb800)
    return 0x00;

  return 0xff;
}
  
static inline void digdug_WrZ80(unsigned short Addr, unsigned char Value) {
  if((Addr & 0xe000) == 0x8000) {
    // 8000 - 83ff - tile ram
    // 8400 - 87ff - work
    // 8800 - 8bff - sprite ram
    // 9000 - 93ff - sprite ram
    // 9800 - 9bff - sprite ram
    
    // this is actually 2k + 1k + 1k gap + 1k + 1k gap + 1k + 1k gap
    
    // this comaprison really hurts performance wise. Try to
    // find some other trigger, like IO
    
    // writing 46 (U), first char of UP, to the top left corner
    // is an indication that the game has booted up      
    if(Addr == 0x8000 + 985 && (Value & 0x7f) == 46)
      game_started = 1;
    
    memory[Addr - 0x8000] = Value;
    return;
  }
  
  if((Addr & 0xffe0) == 0x6800) {
    soundregs[Addr - 0x6800] = Value & 0x0f;      
    return;
  }
  
  if((Addr & 0xfff8) == 0x6820) {
    if((Addr & 0x0c) == 0x00) {
      if((Addr & 3) < 3) {
      	irq_enable[Addr & 3] = Value & 1;
      } else {
	      sub_cpu_reset = !Value;
	
    	  if(sub_cpu_reset) {
	        // this also resets the 51xx
	        namco_command = 0x00;
	        namco_mode = 0;
	        namco_nmi_counter = 0;
	  
	        current_cpu = 1; ResetZ80(&cpu[1]);
	        current_cpu = 2; ResetZ80(&cpu[2]);
      	}
      }
    }
    return;
  }
  
  // if(Addr == 0x6830) return; // watchdog etc
  
  if((Addr & 0xfe00) == 0x7000) {
    namco_write_dd(Addr & 0x1ff, Value);
    return;
  }
  
  // control port
  if((Addr & 0xfff8) == 0xa000) {
    if(Value & 1) digdug_video_latch |=  (1<<(Addr & 7));
    else          digdug_video_latch &= ~(1<<(Addr & 7));
    return;
  }
  
  //if((Addr & 0xffc0) == 0xb800) return;
  //if(Addr == 0xb840) return;
  
  // digdug cpu #1 writes to 0xffff, 0000 and 0002 @ #1@0866/868/86c
  // if((current_cpu == 1) && ((Addr == 0xffff) || (Addr == 0) || (Addr == 2))) return;
}

static inline void digdug_run_frame(void) {
  for(char c=0;c<4;c++) {    
    for(int i=0;i<INST_PER_FRAME/4;i++) {
      current_cpu = 0; 
      StepZ80(cpu); digdug_StepZ80(cpu); digdug_StepZ80(cpu); digdug_StepZ80(cpu);
      if(!sub_cpu_reset) {
        // running both sub-cpus at full speed as well makes the setup instable :-(
        current_cpu = 1; 
        StepZ80(cpu+1); digdug_StepZ80(cpu+1); digdug_StepZ80(cpu+1); digdug_StepZ80(cpu+1);
        current_cpu = 2;
        StepZ80(cpu+2); digdug_StepZ80(cpu+2); digdug_StepZ80(cpu+2); digdug_StepZ80(cpu+2);
      }

      // nmi counter for cpu0
      if(namco_nmi_counter) {
        namco_nmi_counter--;
        if(!namco_nmi_counter) {
          current_cpu = 0;
          IntZ80(&cpu[0], INT_NMI);
          namco_nmi_counter = NAMCO_NMI_DELAY;
        }
      }
    }

    // run cpu2 nmi at ~line 64 and line 192
    if(!sub_cpu_reset && !irq_enable[2] && ((c == 1) || (c == 3))) {
      current_cpu = 2;
      IntZ80(&cpu[2], INT_NMI);
    }
  }
  
  if(irq_enable[0]) {
    current_cpu = 0;
    IntZ80(&cpu[0], INT_RST38);
  }

  if(!sub_cpu_reset && irq_enable[1]) {
    current_cpu = 1;
    IntZ80(&cpu[1], INT_RST38);
  }
}

#endif // CPU_EMULATION

#ifdef IO_EMULATION

#if !defined(SINGLE_MACHINE) && !defined(PICO_NO_UPSTREAM_MENU)
#include "digdug_logo.h"
#endif
/* digdug data tables (spritemap/tilemap/pftiles/cmap/playfield/wavetable
 * .h) replaced by the runtime extern pointers declared at top of file. */

#define USE_NAMCO_WAVETABLE

unsigned char digdug_video_latch = 0x00;

/* Pico2Arcade, HDMI: the characters (memory 0x000-0x3ff) and the video latch
 * as at the frame's start - the render draws from this copy while the
 * emulator already runs the next frame (galagino.cpp update_screen,
 * digdug_snapshot_frame). Dig Dug's render draws every pixel of two layers
 * (~14 ms on the Duo XL, bench 2026-12-12): rendered after the emulator's
 * frame, as the other games, the two no longer fit in one 16.7 ms frame and
 * the render drew memory the emulator was changing - tearing. */
static unsigned char digdug_vram[0x400];
static unsigned char digdug_latch_frame = 0;

static inline void digdug_prepare_frame(void) {
  // Do all the preparations to render a screen.
  memcpy(digdug_vram, memory, sizeof(digdug_vram));
  digdug_latch_frame = digdug_video_latch;
  
  /* preprocess sprites */
  active_sprites = 0;
  for(int idx=0;idx<64 && active_sprites<124;idx++) {
    unsigned char *sprite_base_ptr = memory + 2*idx;
    // check if sprite is visible
    if ((sprite_base_ptr[0x1b80 + 1] & 2) == 0) {
      struct sprite_S spr;     
      
      spr.code = sprite_base_ptr[0x0b80];
      spr.color = sprite_base_ptr[0x0b80 + 1] & 0x3f;
      spr.flags = sprite_base_ptr[0x1b80];
      
      // adjust sprite position on screen for upright screen
      spr.x = sprite_base_ptr[0x1380] - 16;
      spr.y = sprite_base_ptr[0x1380 + 1] - 40 + 1;
      if(spr.y < 16) spr.y += 256;

      if(sprite_base_ptr[0x0b80] & 0x80) {
      	spr.flags |= 0x0c;
      	spr.code = (spr.code & 0xc0) | ((spr.code & ~0xc0) << 2);
      }

      if((spr.y > -16) && (spr.y < 288) &&
      	 (spr.x > -16) && (spr.x < 224)) {      

      	// save sprite in list of active sprites
      	sprite[active_sprites] = spr;
	      // for horizontally doubled sprites, this one becomes the code + 2 part
	      if(spr.flags & 0x08) sprite[active_sprites].code += 2;	
	      active_sprites++;
      }
	
      // handle horizontally doubled sprites
      if((spr.flags & 0x08) &&
      	 (spr.y > -16) && (spr.y < 288) &&
	      ((spr.x+16) > -16) && ((spr.x+16) < 224)) {
	      // place a copy right to the current one
	      sprite[active_sprites] = spr;
	      sprite[active_sprites].x += 16;
	      active_sprites++;

      	// on hflip swap both halfs
	      if(spr.flags & 2) {
	        int tmp = sprite[active_sprites-1].code;
	        sprite[active_sprites-1].code = sprite[active_sprites-2].code;
	        sprite[active_sprites-2].code = tmp;
      	}
      }

      // handle vertically doubled sprites (these don't seem to happen
      // in galaga)
      if((spr.flags & 0x04) &&
      	 ((spr.y+16) > -16) && ((spr.y+16) < 288) &&
	        (spr.x > -16) && (spr.x < 224)) {      
	      // place a copy below the current one
	      sprite[active_sprites] = spr;
	      sprite[active_sprites].code += 3;
	      sprite[active_sprites].y += 16;
	      active_sprites++;
      }
	
      // handle in both directions doubled sprites
      if(((spr.flags & 0x0c) == 0x0c) &&
	      ((spr.y+16) > -16) && ((spr.y+16) < 288) &&
	      ((spr.x+16) > -16) && ((spr.x+16) < 224)) {
	      // place a copy right and below the current one
	      sprite[active_sprites] = spr;
	      sprite[active_sprites].code += 1;
	      sprite[active_sprites].x += 16;
	      sprite[active_sprites].y += 16;
	      active_sprites++;
	
	      // on hflip swap both bottom halfs
	      if(spr.flags & 2) {
	        int tmp = sprite[active_sprites-1].code;
	        sprite[active_sprites-1].code = sprite[active_sprites-2].code;
	        sprite[active_sprites-2].code = tmp;
      	}
      }
    }
  }
}

// digdug has two layers, a playfield and characters
static inline void digdug_blit_tile(short row, char col) {
  unsigned short addr = tileaddr[row][col];
  const unsigned char latch = digdug_latch_frame;   /* (the frame's: digdug_prepare_frame) */
    
  // the playfield rom contains four playfields.
  // 0: normal one
  // 1: cross pattern
  // 2: funny logo
  // 3: monocolor

  unsigned char chr = digdug_playfield[addr + (latch&3)*0x400];
  unsigned char color = chr >> 4;
  const unsigned short *tile = dd1_11[chr];   // playfield

  // colorprom contains 4*16 color groups
  const unsigned short *colors =
    digdug_colormap_tiles[(latch&0x30)+color];

  chr = digdug_vram[addr];
  // upper four bits point directly into the colormap
  const unsigned short *fgtile = dd1_9[chr & 0x7f];
  unsigned short fgcol = ((unsigned short*)digdug_colormaps)
    [((chr >> 4) & 0x0e) | ((chr >> 3) & 2)];

  // this mode is never used in digdug
  if(latch & 4)
    fgcol = ((unsigned short*)digdug_colormaps)[chr & 15];

  unsigned short *ptr = frame_buffer + 8*col;

  /* (Pico2Arcade: one store per pixel, the four colours in registers; a
   * row with no character pixels is the playfield's alone - upstream
   * stored each pixel up to twice and read the latch for every one) */
  if(latch & 8) {                   /* playfield off: the characters alone */
    for(char r=0;r<8;r++,ptr+=224) {
      unsigned short fg_pix = *fgtile++;
      for(char c=0;c<8 && fg_pix;c++,fg_pix>>=2)
        if(fg_pix & 3) ptr[c] = fgcol;
    }
    return;
  }
  const unsigned short c0 = colors[0], c1 = colors[1], c2 = colors[2], c3 = colors[3];
  const unsigned short pal[4] = { c0, c1, c2, c3 };
  // 8 pixel rows per tile
  for(char r=0;r<8;r++,ptr+=224) {
    unsigned short bg_pix = *tile++;
    unsigned short fg_pix = *fgtile++;
    if(!fg_pix) {
      for(char c=0;c<8;c++,bg_pix>>=2) ptr[c] = pal[bg_pix&3];
    } else {
      // 8 pixel columns per tile
      for(char c=0;c<8;c++,bg_pix>>=2,fg_pix>>=2)
        ptr[c] = (fg_pix & 3) ? fgcol : pal[bg_pix&3];
    }
  }
}

// render a single 16x16 sprite. This is called multiple times for
// double sized sprites. This renders onto a single 224 x 8 tile row
// thus will be called multiple times even for single sized sprites
static inline void digdug_blit_sprite(short row, unsigned char s) {
  const unsigned long *spr = digdug_sprites[sprite[s].flags & 3][sprite[s].code];
  const unsigned short *colors = digdug_colormap_sprites[sprite[s].color & 63];
  if(colors[0] != 0) return;   // not a valid colormap entry

  // create mask for sprites that clip left or right
  unsigned long mask = 0xffffffff;
  if(sprite[s].x < 0)      mask <<= -2*sprite[s].x;
  if(sprite[s].x > 224-16) mask >>= (2*(sprite[s].x-(224-16)));		

  short y_offset = sprite[s].y - 8*row;

  // check if there are less than 8 lines to be drawn in this row
  unsigned char lines2draw = 8;
  if(y_offset < -8) lines2draw = 16+y_offset;

  // check which sprite line to begin with
  unsigned short startline = 0;
  if(y_offset > 0) {
    startline = y_offset;
    lines2draw = 8 - y_offset;
  }

  // if we are not starting to draw with the first line, then
  // skip into the sprite image
  if(y_offset < 0)
    spr -= y_offset;  

  // calculate pixel lines to paint  
  unsigned short *ptr = frame_buffer + sprite[s].x + 224*startline;
  
  // 16 pixel rows per sprite
  for(char r=0;r<lines2draw;r++,ptr+=(224-16)) {
    unsigned long pix = *spr++ & mask;
    // 16 pixel columns per tile
    for(char c=0;c<16;c++,pix>>=2) {
      unsigned short col = colors[pix&3];
      if(col) *ptr = col;
      ptr++;
    }
  }
}

static inline void digdug_render_row(short row) {  
  // render 28 tile columns per row
  for(char col=0;col<28;col++)
    digdug_blit_tile(row, col);
  
  // render sprites
  for(unsigned char s=0;s<active_sprites;s++) {
    // check if sprite is visible on this row
    if((sprite[s].y < 8*(row+1)) && ((sprite[s].y+16) > 8*row))
      digdug_blit_sprite(row, s);
  }
}

#endif // IO_EMULATION
