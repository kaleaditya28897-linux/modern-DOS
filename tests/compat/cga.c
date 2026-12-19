/* The CGA graphics modes (tests/compat): 04h, 05h (320x200, four colours,
   two bits a pixel) and 06h (640x200, two colours) - 16 KB at B800:0, the
   even lines first, the odd ones at 2000h. Built for real mode and for
   DOS/4GW. Per mode named on the command line (hex):
     - modes 04h, 05h: INT 10h AH=0Bh sets a blue background and the
       colours green, red, brown; the upper third is filled with colour 1,
       the middle with 2, the rest with 3, but for the first 40 pixels of
       every line. Mode 06h: the upper half white.
     - a line of 100 pixels of colour 1 through INT 10h AH=0Ch, on an odd
       line below the first band
     - "Hi" through INT 10h AH=0Eh in the second text line
     - read back: the line's first byte in memory, INT 10h AH=0Dh
     - after the picture: the CGA's colour select register (3D9h), which a
       VGA does not have; the monitor's VGA of UEFI boots takes it, and
       palette register 1 shows that ("select 13")
   "VGA: showing c<mode>-<bits>" on the debug port tells the test to take
   its picture. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <i86.h>

#ifdef __386__
#define SCREEN ((volatile unsigned char *)0xB8000)
#define INT86 int386
#define RW(r) r.w
#else
#define SCREEN ((volatile unsigned char far *)MK_FP(0xB800, 0))
#define INT86 int86
#define RW(r) r.x
#endif

static void say(const char *s)
{
  for (; *s; s++)
    outp(0xe9, *s);
}

static unsigned long ticks(void)
{
  union REGS r;

  memset(&r, 0, sizeof(r));
  INT86(0x1a, &r, &r);
  return ((unsigned long)RW(r).cx << 16) | RW(r).dx;
}

static unsigned line_at(unsigned y)
{
  return (y & 1 ? 0x2000 : 0) + (y >> 1) * 80;
}

static int bios(unsigned ax, unsigned bx, unsigned cx, unsigned dx, int high_b)
{
  union REGS r;

  memset(&r, 0, sizeof(r));
  RW(r).ax = (unsigned short)ax;
  RW(r).bx = (unsigned short)bx;
  RW(r).cx = (unsigned short)cx;
  RW(r).dx = (unsigned short)dx;
  INT86(0x10, &r, &r);
  return high_b ? r.h.bh : r.h.al;
}

static int one(int mode)
{
  union REGS r;
  unsigned w, x, y, band, ly, i;
  unsigned long t;
  int ok = 1, got, cols, byte, pixel, other, top, select, want_byte, want_other;
  char line[40];

  if (mode != 4 && mode != 5)
    mode = 6;
  w = mode == 6 ? 640 : 320;
  bios((unsigned)mode, 0, 0, 0, 0);
  memset(&r, 0, sizeof(r));
  r.h.ah = 0x0f;
  INT86(0x10, &r, &r);
  got = r.h.al;
  cols = r.h.ah;
  if (mode != 6)
  {
    bios(0x0b00, 0x0100, 0, 0, 0);      /* green, red, brown */
    bios(0x0b00, 0x0001, 0, 0, 0);      /* on blue */
  }
  for (y = 0; y < 200; y++)
  {
    unsigned char v;
    if (mode == 6)
      v = (unsigned char)(y < 100 ? 0xff : 0);
    else
      v = (unsigned char)(y < 66 ? 0x55 : y < 132 ? 0xaa : 0xff);
    for (x = 10; x < 80; x++)
      SCREEN[line_at(y) + x] = v;
  }
  band = mode == 6 ? 100 : 66;
  ly = band + 35;                       /* odd */
  for (x = 0; x < 100; x++)
    bios(0x0c01, 0, w / 2 + x, ly, 0);
  bios(0x0200, 0, 0, 0x0101, 0);
  for (i = 0; i < 2; i++)
    bios(0x0e00 | (unsigned)"Hi"[i], mode == 6 ? 1 : 3, 0, 0, 0);

  byte = SCREEN[line_at(ly) + (mode == 6 ? w / 16 : w / 8)];
  top = SCREEN[79];
  pixel = bios(0x0d00, 0, w / 2 + 50, ly, 0);
  other = bios(0x0d00, 0, w - 20, 190, 0);
  want_byte = mode == 6 ? 0xff : 0x55;
  want_other = mode == 6 ? 0 : 3;
  if (got != mode || cols != (int)(w / 8) || byte != want_byte || pixel != 1 || other != want_other ||
      top != (mode == 6 ? 0xff : 0x55))
    ok = 0;

  sprintf(line, "VGA: showing c%02x-%u\r\n", mode, (unsigned)(sizeof(int) * 8));
  say(line);
  for (t = ticks(); ticks() - t < 55;)  /* three seconds */
    ;
  outp(0x3d9, 0x3b);
  select = bios(0x1007, 0x0001, 0, 0, 1);
  bios(0x0003, 0, 0, 0, 0);
  printf("cga: %u bit, mode %02Xh (%d columns), bytes %02X/%02X, pixels %d/%d, select %02X: %s\n",
         (unsigned)(sizeof(int) * 8), got, cols, byte, top, pixel, other, select, ok ? "all ok" : "FAILED");
  return ok;
}

int main(int argc, char **argv)
{
  int i, ok = 1;

  for (i = 1; i < argc; i++)
    ok &= one((int)strtol(argv[i], NULL, 16));
  return !ok;
}
