/* Pico2Arcade: RdZ80/WrZ80 and the per-game memory handlers are called
 * for nearly every emulated memory access; compile this file for speed
 * (the project default is -Os). */
#pragma GCC optimize("O2")

/*
 * emulation.c
 *
 */

/*
 * TODO: 
 * Don't use reset to return to menu in order to suppress noise when returning from master attract game
 * 
 */

#include <stdio.h>    // for printf
#include <string.h>   // for memcpy

#include "z80_core.h"
#include "pico.h"     // __not_in_flash_func
#include "pico_board.h"   // PICO_HOT_RAM (Fruit Jam: in RAM)
#include "config.h"

#define CPU_EMULATION
#include "emulation.h"

#ifdef ENABLE_DKONG
#include "i8048.h"
/* dkong_rom2.h replaced by runtime pointer (dkong_runtime.cpp).
 * Extern declared in i8048.h. */
#endif

extern void StepZ80(Z80 *R);
extern void digdug_StepZ80(Z80 *R);
Z80 cpu[3];    // up to three z80 supported

// Emulation stats for the FPS overlay (video.cpp): frames emulated and the
// summed CPU-emulation time of those frames, written by core 1.
volatile unsigned long g_emu_frames = 0;
volatile unsigned long g_emu_us_sum = 0;
/* Diagnosis (the Duo XL's tearing, video.cpp video_xl_render_start): core 1
 * is between the vblank notification and its wait for the next one - the
 * emulated frame, then (galagino.cpp emulation_task) the high scores and the
 * USB host - and the longest such stretch (us). */
volatile unsigned long g_emu_busy = 0, g_emu_busy_t0 = 0, g_emu_busy_max = 0;

unsigned char *memory;

char game_started = 0;
char current_cpu = 0;
char irq_enable[3] = { 0,0,0 };

#if defined(ENABLE_GALAGA) || defined(ENABLE_DIGDUG) || defined(ENABLE_1942)
char sub_cpu_reset = 1;
#endif

#ifdef ENABLE_GALAGA
// special variables for galaga
unsigned char credit = 0;
char credit_mode = 0;
int namco_cnt = 0;
int namco_busy = 0;
unsigned char cs_ctrl = 0;
int nmi_cnt = 0;
int coincredMode = 0;   
unsigned char starcontrol = 0;
#endif

#ifdef ENABLE_PACMAN
// special variables for pacman
unsigned char irq_ptr = 0;
#endif

#ifdef ENABLE_DKONG
// special variables for dkong
unsigned char colortable_select = 0;

// the audio cpu is a mb8884 which in turn is 8048/49 compatible
struct i8048_state_S cpu_8048;

// sound effects register between 8048 and z80
unsigned char dkong_sfx_index = 0x00;
unsigned char dkong_gfx_bank = 0;     // DK Jr. tile bank
unsigned char dkongjr_flip = 0;       // DK Jr. flip screen
#endif

#ifdef ENABLE_FROGGER
unsigned char frogger_snd_irq_state = 0;
unsigned char frogger_snd_command;
unsigned char frogger_snd_ay_port;
unsigned long frogger_snd_icnt;
#endif

#ifdef ENABLE_INVADERS
unsigned char invaders_snd[2] = { 0, 0 };   /* OUT 3 / OUT 5 sound latches */
#endif

#ifdef ENABLE_SCOBRA
unsigned char scobra_background = 0, scobra_stars_on = 0;
#endif

#ifdef ENABLE_XEVIOUS
unsigned short xevious_scroll[4];     /* bg x, fg x, bg y, fg y */
unsigned char xevious_boom = 0;       /* 54xx explosion request for the audio side */
#endif

#ifdef ENABLE_TIMEPLT
unsigned char timeplt_video_enable = 0;
unsigned char timeplt_mux_bank0[0x100], timeplt_mux_bank1[0x100];   /* first sprite set of a frame */
/* Both sprite sets of the last finished frame (timeplt.h), double-buffered */
unsigned char timeplt_show[2][4][0x100];
volatile unsigned char timeplt_show_idx = 0;
#endif

#ifdef ENABLE_DIGDUG
unsigned char namco_command = 0;
unsigned char namco_mode = 0;
unsigned char namco_nmi_counter = 0;
unsigned char namco_credit = 0x00;
extern unsigned char digdug_video_latch;
#define NAMCO_NMI_DELAY  30  // 10 results in errors
#endif

#ifndef SINGLE_MACHINE

// if galaga is installed, then use it as default in menu
#ifdef ENABLE_GALAGA
signed char menu_sel = MCH_GALAGA;
#else
// otherwise just use the first game
signed char menu_sel = 1;
#endif

#ifdef MASTER_ATTRACT_MENU_TIMEOUT
// menu timeout for master attract mode which randomly start games
unsigned long master_attract_timeout = 0;
#endif

#endif

#if defined(ENABLE_PACMAN) || defined(ENABLE_GALAGA) || defined(ENABLE_FROGGER) || defined(ENABLE_DIGDUG) || defined(ENABLE_1942) || defined(ENABLE_SCOBRA) || defined(ENABLE_POOYAN) || defined(ENABLE_TIMEPLT) || defined(ENABLE_XEVIOUS)
// mirror of sounds registers
unsigned char soundregs[32] = {
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
};
#endif

void PatchZ80(Z80 *R) {}

#ifdef ENABLE_DIGDUG
void namco_write_dd(unsigned short Addr, unsigned char Value) {      
  if(Addr & 0x100) {
    namco_command = Value;    
    if(Value == 0xa1) namco_mode = 1;
    if((Value == 0xc1) || (Value == 0xe1)) namco_mode = 0;

    // any command other than 0x10 triggers an NMI to the main CPU after ~50us
    if(Value != 0x10) namco_nmi_counter = NAMCO_NMI_DELAY;
    else              namco_nmi_counter = 0;
  }
}

unsigned char namco_read_dd(unsigned short Addr) {
  if(Addr & 0x100)
    return namco_command;
  else {
    unsigned char keymask = buttons_get();

    static unsigned char keymask_d[] = { 0x00, 0x00, 0x00};
    keymask_d[2] = keymask_d[1];
    keymask_d[1] = keymask_d[0];
    keymask_d[0] = keymask;

    // rising edge, prolonged for two calls
    unsigned char keymask_p = (keymask ^ keymask_d[2]) & keymask;
    
    if((keymask_d[0] & BUTTON_COIN) && !(keymask_d[1] & BUTTON_COIN) && (namco_credit < 99))
      namco_credit++;

    // this decrease of credit actually triggers the game start
    if((keymask_d[0] & BUTTON_START) && !(keymask_d[1] & BUTTON_START) && (namco_credit > 0))
      namco_credit--;
    
    if(namco_command == 0x71) {
      if(namco_mode) {
      	if((Addr & 15) == 0) {
	        unsigned char retval = 0x00;
	        if(keymask & BUTTON_COIN)   retval |= 0x01;
	        if(keymask & BUTTON_START)  retval |= 0x10;
	        return ~retval;
	      } else if((Addr & 15) == 1) {
	        unsigned char retval = 0x00;
	        if(keymask & BUTTON_UP)        retval |= 0x01;
	        if(keymask & BUTTON_DOWN)      retval |= 0x04;
	        if(keymask & BUTTON_LEFT)      retval |= 0x08;
	        if(keymask & BUTTON_RIGHT)     retval |= 0x02;
	        if(keymask_d[1] & BUTTON_FIRE) retval |= 0x20;
	        if(keymask_p & BUTTON_FIRE)    retval |= 0x10;
	        return ~retval;
	      } else if((Addr & 15) == 2) 
	        return ~0b00000000;
      } else {
	      if((Addr & 15) == 0) {
	        return 16*(namco_credit/10) + namco_credit % 10;
	      } else if((Addr & 15) == 1) {
	        unsigned char retval = 0x00;
	        // first player controls
	        if(keymask & BUTTON_FIRE)       retval |= 0x20;
	        if(keymask_p & BUTTON_FIRE)     retval |= 0x10;
          
	        if(keymask & BUTTON_UP)	        retval |= 0x0f;
	        else if(keymask & BUTTON_RIGHT) retval |= 0x0d;
	        else if(keymask & BUTTON_DOWN)  retval |= 0x0b;
	        else if(keymask & BUTTON_LEFT)  retval |= 0x09;
	        else	                          retval |= 0x07;   // nothing
	  
      	  return ~retval;
	      } else if((Addr & 15) == 2) 
	        return 0xf8;  // f8 -> no second player control
      }
      
    } else if(namco_command == 0xd2) {
      
      if((Addr & 15) == 0)
      	// DSW0
	      return ~DIGDUG_DIP_A;
      else if((Addr & 15) == 1)
	      // DSW1
        return (unsigned char)~DIGDUG_DIP_B;
      
    } else if(namco_command == 0xb1) {
      // {8{~(ADR<=2)}};
      if((Addr & 15) <= 2) return 0x00;      
      return 0xff;
    } else if(namco_command == 0x08) {
      return 0xff;      
    } else if(namco_command == 0xc1)
      return 0xff;      
  }
  return 0xff;
}
#endif

// one inst at 3Mhz ~ 500k inst/sec = 500000/60 inst per frame
#define INST_PER_FRAME 300000/60/4

#ifdef ENABLE_PACMAN
#include "pacman.h"
#endif

#ifdef ENABLE_GALAGA
#include "galaga.h"
#endif

#ifdef ENABLE_DKONG
#include "dkong.h"
#endif

#ifdef ENABLE_FROGGER
#include "frogger.h"
#endif

#ifdef ENABLE_DIGDUG
#include "digdug.h"
#endif

#ifdef ENABLE_1942
#include "1942.h"
#endif

#ifdef ENABLE_INVADERS
#include "invaders.h"
#endif

#ifdef ENABLE_SCOBRA
#include "scobra.h"
#endif

#ifdef ENABLE_POOYAN
#include "pooyan.h"
#endif

#ifdef ENABLE_TIMEPLT
#include "timeplt.h"
#endif

#ifdef ENABLE_XEVIOUS
#include "xevious.h"
#endif


void PICO_HOT_RAM(OutZ80)(unsigned short Port, unsigned char Value) {
#ifdef ENABLE_PACMAN
  if(MACHINE_IS_PACMAN) {
    pacman_OutZ80(Port, Value);
    return;
  }
#endif

#ifdef ENABLE_FROGGER
  if(MACHINE_IS_FROGGER) {
    frogger_OutZ80(Port, Value);
    return;
  }
#endif

#ifdef ENABLE_INVADERS
  if(MACHINE_IS_INVADERS) {
    invaders_OutZ80(Port, Value);
    return;
  }
#endif

#ifdef ENABLE_SCOBRA
  if(MACHINE_IS_SCOBRA) {
    scobra_OutZ80(Port, Value);
    return;
  }
#endif
}
  
unsigned char PICO_HOT_RAM(InZ80)(unsigned short Port) {
#ifdef ENABLE_FROGGER
  if(MACHINE_IS_FROGGER)
    return frogger_InZ80(Port);
#endif

#ifdef ENABLE_INVADERS
  if(MACHINE_IS_INVADERS)
    return invaders_InZ80(Port);
#endif

#ifdef ENABLE_SCOBRA
  if(MACHINE_IS_SCOBRA)
    return scobra_InZ80(Port);
#endif

 return 0; 
}

// Memory write -- write the Value to memory location Addr.
// RAM-resident (like the CPU cores): every emulated memory access lands
// here, and from flash each call is a veneer + possible XIP cache miss.
void __not_in_flash_func(WrZ80)(unsigned short Addr, unsigned char Value) {
#if 0
  // jump table
  const void (*wrz80[])(unsigned short, unsigned char) = {
     0,
#ifdef ENABLE_PACMAN
     pacman_WrZ80,
#endif
#ifdef ENABLE_GALAGA
     galaga_WrZ80,
#endif
#ifdef ENABLE_DKONG
     dkong_WrZ80,
#endif
#ifdef ENABLE_FROGGER
     frogger_WrZ80,
#endif
#ifdef ENABLE_DIGDUG
     digdug_WrZ80,
#endif
#ifdef ENABLE_1942
     _1942_WrZ80,
#endif   						    
    };

  (*(wrz80[machine]))(Addr, Value);
  
#else
  // digdug is very timing critical and gets a special
  // treatment
#ifdef ENABLE_DIGDUG
  if(MACHINE_IS_DIGDUG) {
    digdug_WrZ80(Addr, Value);
    return;
  } 
#endif

#ifndef SINGLE_MACHINE
  switch(machine) {
#endif

#ifdef ENABLE_PACMAN
#ifndef SINGLE_MACHINE
    case MCH_PACMAN:
#ifdef ENABLE_MSPACMAN
    case MCH_MSPACMAN:
#endif
#endif
      pacman_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_GALAGA
#ifndef SINGLE_MACHINE
    case MCH_GALAGA:
#endif
      galaga_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_DKONG
#ifndef SINGLE_MACHINE
    case MCH_DKONG:
#endif
      dkong_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_FROGGER
#ifndef SINGLE_MACHINE
    case MCH_FROGGER:
#endif
      frogger_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif

#ifdef ENABLE_DIGDUG
#ifndef SINGLE_MACHINE
    case MCH_DIGDUG:
#endif
      digdug_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_1942
#ifndef SINGLE_MACHINE
    case MCH_1942:
#endif
      _1942_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
      break;
#endif

#ifdef ENABLE_INVADERS
    case MCH_INVADERS:
      invaders_WrZ80(Addr, Value);
      return;
#endif

#ifdef ENABLE_SCOBRA
    case MCH_SCOBRA:
      scobra_WrZ80(Addr, Value);
      return;
#endif
#ifdef ENABLE_POOYAN
    case MCH_POOYAN:
      pooyan_WrZ80(Addr, Value);
      return;
#endif
#ifdef ENABLE_TIMEPLT
    case MCH_TIMEPLT:
      timeplt_WrZ80(Addr, Value);
      return;
#endif
#ifdef ENABLE_XEVIOUS
    case MCH_XEVIOUS:
      xevious_WrZ80(Addr, Value);
      return;
#endif
#ifdef ENABLE_SCRAMBLE
    case MCH_SCRAMBLE:
      scramble_WrZ80(Addr, Value);
      return;
#endif
#ifdef ENABLE_DKONGJR
    case MCH_DKONGJR:
      dkongjr_WrZ80(Addr, Value);
      return;
#endif
#ifndef SINGLE_MACHINE
  }
#endif
#endif
}

unsigned char __not_in_flash_func(RdZ80)(unsigned short Addr) {
#if 0
  // jump table
  const unsigned char (*rdz80[])(unsigned short) = {
     0,
#ifdef ENABLE_PACMAN
     pacman_RdZ80,
#endif
#ifdef ENABLE_GALAGA
     galaga_RdZ80,
#endif
#ifdef ENABLE_DKONG
     dkong_RdZ80,
#endif
#ifdef ENABLE_FROGGER
     frogger_RdZ80,
#endif
#ifdef ENABLE_DIGDUG
     digdug_RdZ80,
#endif
#ifdef ENABLE_1942
     _1942_RdZ80,
#endif                   
    };
  return (*(rdz80[machine]))(Addr);
  
#else

  // fast treatment for Digdug as it's quite
  // performance sensitive
#ifdef ENABLE_DIGDUG
  if(MACHINE_IS_DIGDUG) return digdug_RdZ80(Addr);
#endif

#ifndef SINGLE_MACHINE
  switch(machine) {
#endif   

#ifdef ENABLE_PACMAN
#ifndef SINGLE_MACHINE
    case MCH_PACMAN:
#ifdef ENABLE_MSPACMAN
    case MCH_MSPACMAN:
#endif
#endif
      return pacman_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_GALAGA
#ifndef SINGLE_MACHINE
    case MCH_GALAGA:
#endif    
      return galaga_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_DKONG
#ifndef SINGLE_MACHINE
    case MCH_DKONG:
#endif
      return dkong_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_FROGGER
#ifndef SINGLE_MACHINE
    case MCH_FROGGER:
#endif
      return frogger_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_DIGDUG
#ifndef SINGLE_MACHINE
    case MCH_DIGDUG:
#endif
      return digdug_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif
      
#ifdef ENABLE_1942
#ifndef SINGLE_MACHINE
    case MCH_1942:
#endif
      return _1942_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
      break;
#endif

#ifdef ENABLE_INVADERS
    case MCH_INVADERS:
      return invaders_RdZ80(Addr);
#endif

#ifdef ENABLE_SCOBRA
    case MCH_SCOBRA:
      return scobra_RdZ80(Addr);
#endif
#ifdef ENABLE_POOYAN
    case MCH_POOYAN:
      return pooyan_RdZ80(Addr);
#endif
#ifdef ENABLE_TIMEPLT
    case MCH_TIMEPLT:
      return timeplt_RdZ80(Addr);
#endif
#ifdef ENABLE_XEVIOUS
    case MCH_XEVIOUS:
      return xevious_RdZ80(Addr);
#endif
#ifdef ENABLE_SCRAMBLE
    case MCH_SCRAMBLE:
      return scramble_RdZ80(Addr);
#endif
#ifdef ENABLE_DKONGJR
    case MCH_DKONGJR:
      return dkongjr_RdZ80(Addr);
#endif
#ifndef SINGLE_MACHINE
  }
  return 0xff;
#endif
#endif
}

#ifndef SINGLE_MACHINE
extern void hw_reset(void);

// return to main menu
void emulation_reset(void) {
#if 1
  hw_reset();
#else
  // return to menu
  machine = MCH_MENU;

  // reset all CPUs
  for(current_cpu=0;current_cpu<3;current_cpu++)
    ResetZ80(&cpu[current_cpu]);

#ifdef ENABLE_DKONG
  i8048_reset(&cpu_8048);
#endif      
#endif
}
#endif

#ifdef ENABLE_DKONG
static unsigned char dkong_audio_assembly_buffer[64];
unsigned char dkong_audio_transfer_buffer[DKONG_AUDIO_QUEUE_LEN][64];
unsigned char dkong_audio_rptr = 0, dkong_audio_wptr = 0;

void i8048_port_write(struct i8048_state_S *state, unsigned char port, unsigned char pos) {
  if(port == 0)
    return;
  
  else if(port == 1) {
    static int bptr = 0;
    
    dkong_audio_assembly_buffer[bptr++] = pos;
    
    // buffer now full?
    if(bptr == 64) {
      bptr = 0;

      // It must never happen that we get here with no free transfer buffers
      // available. This would mean that the buffers were full and the
      // 8048 emulation was still running. It should be stoppped as long as the
      // buffers are full.
      if(((dkong_audio_wptr + 1)&DKONG_AUDIO_QUEUE_MASK) == dkong_audio_rptr) {
	// overflow
      } else {
        // copy data into transfer buffer
        memcpy(dkong_audio_transfer_buffer[dkong_audio_wptr], dkong_audio_assembly_buffer, 64);
        dkong_audio_wptr = (dkong_audio_wptr + 1)&DKONG_AUDIO_QUEUE_MASK;
      }
    }
  } else if(port == 2)
    state->p2_state = pos;
}

unsigned char i8048_port_read(struct i8048_state_S *state, unsigned char port) {
  if(port == 2) return state->p2_state;
  return 0;
}

void i8048_xdm_write(struct i8048_state_S *state, unsigned char addr, unsigned char data) { }

unsigned char i8048_xdm_read(struct i8048_state_S *state, unsigned char addr) {
  // inverted Z80 MUS register (not inverted on DK Jr.)
  if(state->p2_state & 0x40) {
#ifdef ENABLE_DKONGJR
    if(machine == MCH_DKONGJR) return dkong_sfx_index;
#endif
    return dkong_sfx_index ^ 0x0f;
  }
  
  return dkong_rom_cpu2[2048 + addr + 256 * (state->p2_state & 7)];
}

// this is inlined in emulation.h
//unsigned char i8048_rom_read(struct i8048_state_S *state, unsigned short addr) {
//  return dkong_rom_cpu2[addr];
//}
#endif


#ifdef ENABLE_1942
#define RAMSIZE   (8192 + 1024 + 128)
#elif defined(ENABLE_XEVIOUS)
#define RAMSIZE   (16384)     /* Xevious: 8 RAM windows of 2 KB */
#else
#define RAMSIZE   (8192)
#endif

void prepare_emulation(void) {
  memory = malloc(RAMSIZE);
  memset(memory, 0, RAMSIZE);

#if defined(MASTER_ATTRACT_MENU_TIMEOUT) && !defined(SINGLE_MACHINE)
  master_attract_timeout = millis();
#endif

  // reset all three z80's although we might not use them all
  for(current_cpu=0;current_cpu<3;current_cpu++)
    ResetZ80(&cpu[current_cpu]);

#ifdef ENABLE_DKONG
  i8048_reset(&cpu_8048);
#endif       
}

void PICO_HOT_RAM(emulate_frame)(void) {
  unsigned long sof = micros();
  current_cpu = 0;

#ifndef SINGLE_MACHINE
  if(machine == MCH_MENU) {
    static unsigned char last_mask = 0;
    // get a mask of currently pressed keys
    unsigned char keymask = buttons_get();     

    // any key will cancel the master attract mode and
    // the machine stays in the menu forever once the
    // user has touched it
    if(keymask)
      master_attract_timeout = 0;
	    
    if((keymask & BUTTON_UP) &&
	    !(last_mask & BUTTON_UP)) menu_sel--;
    if((keymask & BUTTON_DOWN) &&
	    !(last_mask & BUTTON_DOWN)) menu_sel++;

    if(((keymask & BUTTON_FIRE) &&
  	  !(last_mask & BUTTON_FIRE)) ||
	    ((keymask & BUTTON_START) &&
	    !(last_mask & BUTTON_START))) {
	    machine = menu_sel;

#if defined(ENABLE_DKONG)
      // dkong uses a different sample rate,
      // so reconfigure audio if dkong is requested
      audio_dkong_bitrate(machine == MCH_DKONG);
#endif
    }

    if(MACHINES <= 3) {
      if(menu_sel < 1)         menu_sel = 1;
      if(menu_sel > MACHINES)  menu_sel = MACHINES;
    } else {
      if(menu_sel < 1)         menu_sel = MACHINES;
      if(menu_sel > MACHINES)  menu_sel = 1;
    }
      
    last_mask = keymask;

#ifdef MASTER_ATTRACT_MENU_TIMEOUT
    // check for master attract timeout
    if(master_attract_timeout && 
      (millis() - master_attract_timeout > MASTER_ATTRACT_MENU_TIMEOUT)) {
      master_attract_timeout = millis();  // new timeout for running game

      // randomly select a machine
      machine = 1 + ((unsigned long)esp_random()) % MACHINES;
      printf("MASTER ATTRACT to machine %d!!!\n", machine);
      
#ifdef ENABLE_DKONG
      // dkong uses a different sample rate, so reconfigure audio if
      // kong is requested
      audio_dkong_bitrate(machine == MCH_DKONG);
#endif
    }
#endif
  } 
  else
#endif  

#ifdef ENABLE_PACMAN
PACMAN_BEGIN
  pacman_run_frame();
PACMAN_END
#endif  

#ifdef ENABLE_GALAGA
GALAGA_BEGIN
  galaga_run_frame();
GALAGA_END 
#endif  

#ifdef ENABLE_DKONG
DKONG_BEGIN
  dkong_run_frame();
DKONG_END
#endif

#ifdef ENABLE_FROGGER
FROGGER_BEGIN
  frogger_run_frame();
FROGGER_END
#endif
  
#ifdef ENABLE_DIGDUG
DIGDUG_BEGIN
  digdug_run_frame();
DIGDUG_END 
#endif  

#ifdef ENABLE_1942
_1942_BEGIN
  _1942_run_frame();
_1942_END 
#endif  

#ifdef ENABLE_INVADERS
INVADERS_BEGIN
  invaders_run_frame();
INVADERS_END
#endif

#ifdef ENABLE_SCOBRA
SCOBRA_BEGIN
  scobra_run_frame();
SCOBRA_END
#endif

#ifdef ENABLE_POOYAN
POOYAN_BEGIN
  pooyan_run_frame();
POOYAN_END
#endif

#ifdef ENABLE_TIMEPLT
TIMEPLT_BEGIN
  timeplt_run_frame();
TIMEPLT_END
#endif

#ifdef ENABLE_XEVIOUS
XEVIOUS_BEGIN
  xevious_run_frame();
XEVIOUS_END
#endif

  sof = micros() - sof;
  g_emu_frames++;
  g_emu_us_sum += sof;
#ifdef Z80_BENCH
  { extern void bench_frame(unsigned long emu_us); bench_frame(sof); }
#endif

  // It may happen that the emulation runs too slow. It will then miss the
  // vblank notification and in turn will miss a frame and significantly
  // slow down. This risk is only given with Galaga as the emulation of
  // all three CPUs takes nearly 13ms. The 60hz vblank rate is in turn 
  // 16.6 ms.

  // Wait for signal from video task to emulate a 60Hz frame rate. Don't do
  // this unless the game has actually started to speed up the boot process
  // a little bit.
  if(game_started
  #ifndef SINGLE_MACHINE
    || (machine == MCH_MENU)
  #endif
    ) {
    { unsigned long d = micros() - g_emu_busy_t0; if (g_emu_busy && d > g_emu_busy_max) g_emu_busy_max = d; }
    g_emu_busy = 0;
    ulTaskNotifyTake(1, 0xffffffffUL);
    g_emu_busy_t0 = micros();
    g_emu_busy = 1;
  } else
    // give a millisecond delay to make the watchdog happy
    vTaskDelay(1);

#ifdef MASTER_ATTRACT_GAME_TIMEOUT
  if((machine != MCH_MENU) && master_attract_timeout && (millis() - master_attract_timeout > MASTER_ATTRACT_GAME_TIMEOUT)) {
    printf("MASTER ATTRACT game timeout, return to menu\n");
    master_attract_timeout = millis();
    emulation_reset();
  }
#endif  
}
