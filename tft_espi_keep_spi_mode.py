# PlatformIO extra script (pre:) — Duo XL PCB.
# (Copied unchanged from GameAdapterRGBPico scripts/; Pico2Arcade [env:duo_xl].)
#
# TFT_eSPI (2.5.43) on the RP2040/RP2350 ends every write with
# SET_BUS_READ_MODE, which puts the SPI port back in mode 0 (clock idles low);
# the next write switches to TFT_SPI_MODE again. In mode 3 that lifts the clock
# before every command: one stray rising edge each time. The XL PCB's ST7789V
# has CS tied to GND, so nothing re-aligns its bit counter and the screen stays
# white (bring-up 2026-12-10, tools/xl_pcb_test test 3). The LCD has no MISO, so
# nothing is ever read: make SET_BUS_READ_MODE keep TFT_SPI_MODE.
#
# The macros are defined unconditionally, so no build flag can change them:
# this patches this env's own copy in .pio/libdeps/<env>. Done from a build
# middleware on TFT_eSPI.cpp, i.e. after lib_deps are installed, so a fresh
# checkout is patched before the first compile too. Idempotent.
import os

Import("env")

OLD = "#define SET_BUS_READ_MODE  spi_set_format(SPI_X,  8, (spi_cpol_t)0, (spi_cpha_t)0, SPI_MSB_FIRST)"
NEW = ("#define SET_BUS_READ_MODE  spi_set_format(SPI_X,  8, (spi_cpol_t)(TFT_SPI_MODE >> 1), "
       "(spi_cpha_t)(TFT_SPI_MODE & 0x1), SPI_MSB_FIRST)  // patched: scripts/tft_espi_keep_spi_mode.py")
_done = set()

def _patch(node):
    lib_dir = os.path.dirname(node.srcnode().get_abspath())
    hdr = os.path.join(lib_dir, "Processors", "TFT_eSPI_RP2040.h")
    if hdr in _done or not os.path.isfile(hdr):
        return node
    _done.add(hdr)
    with open(hdr, encoding="utf-8") as f:
        s = f.read()
    if OLD in s:
        with open(hdr, "w", encoding="utf-8", newline="") as f:
            f.write(s.replace(OLD, NEW))
        print("tft_espi_keep_spi_mode: patched " + hdr)
    elif NEW not in s:
        print("tft_espi_keep_spi_mode: WARNING SET_BUS_READ_MODE not found in " + hdr +
              " (TFT_eSPI changed?) - the XL PCB LCD may stay white")
    return node

env.AddBuildMiddleware(_patch, "*TFT_eSPI.cpp")
