/* The VESA modes of 256 colours, as DOS programs of the 1990s use them
   (tests/compat): mode 101h, 640x480. Built for real mode, which writes
   through the 64 KB window at A000:0 and moves it (INT 10h AX=4F05h and
   the far call of the mode information, in turns), and for DOS/4GW, which
   maps all of video memory at its physical address (DPMI 0800h) and looks
   at the same bytes through the window. The upper half of the screen
   becomes red (colour 1, set through the DAC ports), the lower half green
   (colour 2: INT 10h AX=4F09h, or AX=1010h on a card without it);
   "VGA: showing v16" (v32) on the debug port tells the test to take its
   picture.

   With mode numbers (hexadecimal) as arguments it is those modes in turn,
   each with less ado: the mode information against what the mode is
   known to be, the two halves in red and green - with two or three bytes
   a pixel by the masks of the mode information - written line by line
   (through the window, or in one piece under DOS/4GW), and the picture
   ("VGA: showing v112-16"). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>
#include <dos.h>
#include <i86.h>

#define MODE  0x101
#define WIDTH 640u
#define LINES 480u
#define HALF  ((unsigned long)WIDTH * LINES / 2)

static int ok = 1;
static unsigned vbe_bx, vbe_cx;         /* BX, CX of the last call */

static void say(const char *s)
{
  for (; *s; s++)
    outp(0xe9, *s);
}

static void check(int good, const char *what)
{
  if (!good)
  {
    ok = 0;
    say("VESA: failed: ");
    say(what);
    say("\r\n");
  }
}

#ifdef __386__
#define INT86 int386
#define RW(r) r.w
#define WINDOW ((unsigned char *)0xA0000)

/* real mode registers of DPMI 0300h */
#pragma pack(push, 1)
struct rmregs {
  unsigned long edi, esi, ebp, zero, ebx, edx, ecx, eax;
  unsigned short flags, es, ds, fs, gs, ip, cs, sp, ss;
};
#pragma pack(pop)

static unsigned char *vbe_table;         /* ES:DI of the last call */
static unsigned char pm_code[1024];     /* the protected mode interface, copied */

/* its functions: called in this program's own code segment */
static void pm_window(void *fn, unsigned bank);
#pragma aux pm_window = "xor ebx, ebx" "call eax" parm [eax] [edx] modify [ebx];
static void pm_start(void *fn, unsigned low, unsigned high);
#pragma aux pm_start = "xor ebx, ebx" "call eax" parm [eax] [ecx] [edx] modify [ebx];
static void pm_palette(void *fn, void *table, unsigned first, unsigned count);
#pragma aux pm_palette = "xor ebx, ebx" "call eax" parm [eax] [edi] [edx] [ecx] modify [ebx];

static unsigned short dos_seg;          /* 512 bytes of DOS memory */
static unsigned char *block;

static void dos_buffer(void)
{
  union REGS r;

  memset(&r, 0, sizeof(r));
  r.w.ax = 0x0100;
  r.w.bx = 32;
  int386(0x31, &r, &r);
  check(!r.x.cflag, "DOS memory");
  dos_seg = r.w.ax;
  block = (unsigned char *)((unsigned long)dos_seg << 4);
}

/* INT 10h in real mode, ES:DI = the DOS buffer */
static unsigned vbe(unsigned ax, unsigned bx, unsigned cx, unsigned *dx)
{
  struct rmregs rm;
  union REGS r;
  struct SREGS s;

  memset(&rm, 0, sizeof(rm));
  rm.eax = ax;
  rm.ebx = bx;
  rm.ecx = cx;
  rm.edx = dx ? *dx : 0;
  rm.es = dos_seg;
  memset(&r, 0, sizeof(r));
  segread(&s);
  r.w.ax = 0x0300;
  r.w.bx = 0x10;
  s.es = s.ds;
  r.x.edi = (unsigned long)&rm;
  int386x(0x31, &r, &r, &s);
  if (dx)
    *dx = (unsigned)rm.edx & 0xffff;
  vbe_bx = (unsigned)rm.ebx & 0xffff;
  vbe_cx = (unsigned)rm.ecx & 0xffff;
  vbe_table = (unsigned char *)(((unsigned long)rm.es << 4) + (rm.edi & 0xffff));
  return (unsigned)rm.eax & 0xffff;
}

static unsigned char *map(unsigned long phys, unsigned long size)
{
  union REGS r;

  memset(&r, 0, sizeof(r));
  r.w.ax = 0x0800;
  r.w.bx = (unsigned short)(phys >> 16);
  r.w.cx = (unsigned short)phys;
  r.w.si = (unsigned short)(size >> 16);
  r.w.di = (unsigned short)size;
  int386(0x31, &r, &r);
  if (r.x.cflag)
    return 0;
  return (unsigned char *)((unsigned long)r.w.bx << 16 | r.w.cx);
}
#else
#define INT86 int86
#define RW(r) r.x
#define WINDOW ((unsigned char far *)MK_FP(0xA000, 0))

static unsigned char block[512];

static unsigned vbe(unsigned ax, unsigned bx, unsigned cx, unsigned *dx)
{
  union REGS r;
  struct SREGS s;

  memset(&r, 0, sizeof(r));
  segread(&s);
  r.x.ax = ax;
  r.x.bx = bx;
  r.x.cx = cx;
  r.x.dx = dx ? *dx : 0;
  s.es = FP_SEG((void far *)block);
  r.x.di = FP_OFF((void far *)block);
  int86x(0x10, &r, &r, &s);
  if (dx)
    *dx = r.x.dx;
  vbe_bx = r.x.bx;
  vbe_cx = r.x.cx;
  return r.x.ax;
}

/* the window function of the mode information: a far call, BX = 0, DX = bank */
#pragma aux winfn_regs parm [bx] [dx] modify [ax bx cx dx];
typedef void far winfn_t(unsigned, unsigned);
#pragma aux (winfn_regs) winfn_t;
static winfn_t *winfunc;
#endif

static unsigned long ticks(void)
{
  union REGS r;

  memset(&r, 0, sizeof(r));
  r.h.ah = 0;
  INT86(0x1a, &r, &r);
  return ((unsigned long)RW(r).cx << 16) | RW(r).dx;
}

static void bank(unsigned n)
{
  unsigned dx = n;

#ifndef __386__
  if (n & 1)
  {
    winfunc(0, n);
    return;
  }
#endif
  check(vbe(0x4f05, 0, 0, &dx) == 0x004f, "set the bank");
}

/* what the VESA modes are: 15 bits a pixel are five each of 16 */
static const struct known { unsigned mode, w, h, bits; } known[] = {
  { 0x100, 640, 400, 8 }, { 0x101, 640, 480, 8 }, { 0x103, 800, 600, 8 }, { 0x105, 1024, 768, 8 },
  { 0x110, 640, 480, 15 }, { 0x111, 640, 480, 16 }, { 0x112, 640, 480, 24 },
  { 0x113, 800, 600, 15 }, { 0x114, 800, 600, 16 }, { 0x115, 800, 600, 24 },
  { 0x116, 1024, 768, 15 }, { 0x117, 1024, 768, 16 }, { 0x118, 1024, 768, 24 } };

static unsigned char line_red[1024 * 4], line_green[1024 * 4];

/* a colour as a pixel of the mode: by the masks of its information */
static unsigned long pixel(unsigned r, unsigned g, unsigned b)
{
  return (unsigned long)(r >> (8 - block[0x1f])) << block[0x20] |
         (unsigned long)(g >> (8 - block[0x21])) << block[0x22] |
         (unsigned long)(b >> (8 - block[0x23])) << block[0x24];
}

static int one_mode(unsigned m)
{
  union REGS r;
  const struct known *k = 0;
  unsigned long t, lfb, off, red_px, green_px;
  unsigned i, y, px, line, got, was = ok;
  char tag[40];
#ifdef __386__
  unsigned char *screen;
#else
  unsigned cur = 0xffff;
#endif

  ok = 1;
  for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
    if (known[i].mode == m)
      k = &known[i];
  memset(block, 0, 256);
  if (!k || vbe(0x4f01, 0, m, 0) != 0x004f || !(*(unsigned short *)block & 1))
  {
    printf("vesa: %u bit, mode %Xh: not there\n", (unsigned)(sizeof(int) * 8), m);
    ok = was;
    return 0;
  }
  px = (block[0x19] + 7u) / 8;
  line = *(unsigned short *)(block + 0x10);
  lfb = *(unsigned long *)(block + 0x28);
  check(*(unsigned short *)(block + 0x12) == k->w && *(unsigned short *)(block + 0x14) == k->h, "the mode's size");
  check(block[0x19] == k->bits || (k->bits == 15 && block[0x19] == 16), "bits a pixel");
  check(block[0x1b] == (k->bits == 8 ? 4 : 6), "packed pixels or direct colour");
  check(line >= k->w * px && line <= sizeof(line_red), "the length of a line");
  if (k->bits > 8)
    check(block[0x1f] == (k->bits == 24 ? 8 : 5) && block[0x21] == (k->bits == 24 ? 8 : k->bits == 16 ? 6 : 5) &&
          block[0x23] == (k->bits == 24 ? 8 : 5), "bits of red, green, blue");
  red_px = k->bits == 8 ? 1 : pixel(255, 0, 0);
  green_px = k->bits == 8 ? 2 : pixel(0, 255, 0);
  for (i = 0; i < k->w; i++)
  {
    memcpy(line_red + i * px, &red_px, px);
    memcpy(line_green + i * px, &green_px, px);
  }

#ifdef __386__
  check(vbe(0x4f02, m | 0x4000, 0, 0) == 0x004f, "set the mode");
#else
  winfunc = *(winfn_t **)(block + 0x0c);
  check(winfunc != 0, "window function");
  check(vbe(0x4f02, m, 0, 0) == 0x004f, "set the mode");
#endif
  check(vbe(0x4f03, 0, 0, 0) == 0x004f, "the mode that is set");
  got = vbe_bx & 0x1ff;
  check(got == m, "the mode that is set is this one");
  if (k->bits == 8)
  {
    outp(0x3c8, 1);                     /* colours 1 and 2: red and green */
    outp(0x3c9, 63);
    outp(0x3c9, 0);
    outp(0x3c9, 0);
    outp(0x3c9, 0);
    outp(0x3c9, 63);
    outp(0x3c9, 0);
  }
#ifdef __386__
  screen = map(lfb, (unsigned long)line * k->h);
  check(screen != 0, "DPMI 0800h");
  for (y = 0; screen && y < k->h; y++)
    memcpy(screen + (unsigned long)y * line, y < k->h / 2 ? line_red : line_green, k->w * px);
  check(screen && !memcmp(screen + (unsigned long)(k->h - 1) * line, line_green, k->w * px) &&
        !memcmp(screen, line_red, k->w * px), "video memory reads back");
#else
  for (y = 0; y < k->h; y++)
  {
    unsigned char *src = y < k->h / 2 ? line_red : line_green;
    unsigned left = k->w * px;

    off = (unsigned long)y * line;
    while (left)                        /* a line may go on in the next bank */
    {
      unsigned at = (unsigned)(off & 0xffffu), n = at && left > 0u - at ? 0u - at : left;
      if ((unsigned)(off >> 16) != cur)
        bank(cur = (unsigned)(off >> 16));
      _fmemcpy(WINDOW + at, src, n);
      src += n;
      off += n;
      left -= n;
    }
  }
  bank(0);
  check(!_fmemcmp(WINDOW, line_red, k->w * px), "the first line reads back");
  (void)lfb;
#endif

  sprintf(tag, "VGA: showing v%x-%u\r\n", m, (unsigned)(sizeof(int) * 8));
  say(tag);
  for (t = ticks(); ticks() - t < 55;)  /* three seconds */
    ;
  memset(&r, 0, sizeof(r));
  RW(r).ax = 0x0003;
  INT86(0x10, &r, &r);
  printf("vesa: %u bit, mode %Xh, %ux%u, %u bits a pixel: %s\n", (unsigned)(sizeof(int) * 8), got, k->w, k->h,
         k->bits, ok ? "all ok" : "FAILED");
  i = ok;
  ok = was && ok;
  return !i;
}

int main(int argc, char **argv)
{
  union REGS r;
  unsigned long t, i, lfb;
  unsigned dx, n, listed = 0, mode, attrs, red, green, blue, vesa_pal, pm = 0;
#ifdef __386__
  unsigned short *list;
  unsigned char *screen;

  dos_buffer();
#else
  unsigned short far *list;
#endif

  if (argc > 1)
  {
    int bad = 0;
    for (n = 1; n < (unsigned)argc; n++)
      bad |= one_mode((unsigned)strtoul(argv[n], 0, 16));
    return bad;
  }

  /* the card and its modes */
  memcpy(block, "VBE2", 4);
  check(vbe(0x4f00, 0, 0, 0) == 0x004f && !memcmp(block, "VESA", 4), "controller information");
#ifdef __386__
  list = (unsigned short *)(((unsigned long)*(unsigned short *)(block + 16) << 4) + *(unsigned short *)(block + 14));
#else
  list = (unsigned short far *)MK_FP(*(unsigned short *)(block + 16), *(unsigned short *)(block + 14));
#endif
  for (n = 0; n < 64 && list[n] != 0xffff; n++)
    if (list[n] == MODE)
      listed = 1;
  check(listed, "mode 101h in the list");

  memset(block, 0, 256);
  check(vbe(0x4f01, 0, MODE, 0) == 0x004f, "mode information");
  attrs = *(unsigned short *)block;
  check((attrs & 0x99) == 0x99, "attributes: graphics, colour, linear");
  check(*(unsigned short *)(block + 0x12) == WIDTH && *(unsigned short *)(block + 0x14) == LINES &&
        block[0x19] == 8 && block[0x1b] == 4, "640x480, 8 bits, packed");
  check(*(unsigned short *)(block + 4) == 64 && *(unsigned short *)(block + 8) == 0xa000 &&
        *(unsigned short *)(block + 0x10) == WIDTH, "window: 64 KB at A000h, 640 bytes a line");
  lfb = *(unsigned long *)(block + 0x28);
  check(lfb != 0, "physical address");
#ifndef __386__
  winfunc = *(winfn_t **)(block + 0x0c);
  check(winfunc != 0, "window function");
#endif

#ifdef __386__
  /* all of video memory in one piece; then the mode once more with the
     window (and what is in video memory kept): the same bytes there */
  check(vbe(0x4f02, MODE | 0x4000, 0, 0) == 0x004f, "set the mode, in one piece");
  screen = map(lfb, 0x100000);
  check(screen != 0, "DPMI 0800h");
  if (screen)
  {
    memset(screen, 1, HALF);
    memset(screen + HALF, 2, HALF);
    screen[3 * 65536ul + 5] = 7;
    check(screen[0] == 1 && screen[2 * HALF - 1] == 2, "video memory reads back");
  }
  check(vbe(0x4f02, MODE | 0x8000, 0, 0) == 0x004f, "set the mode, with the window");
#else
  check(vbe(0x4f02, MODE, 0, 0) == 0x004f, "set the mode");
#endif
  check(vbe(0x4f03, 0, 0, 0) == 0x004f && (vbe_bx & 0x1ff) == MODE, "the mode that is set");
  mode = vbe_bx & 0x1ff;

  outp(0x3c8, 1);                       /* colour 1: red, through the DAC */
  outp(0x3c9, 63);
  outp(0x3c9, 0);
  outp(0x3c9, 0);
  block[0] = 0;                         /* colour 2: green, through the VESA BIOS: blue, green, red */
  block[1] = 63;
  block[2] = 0;
  block[3] = 0;
  dx = 2;
  vesa_pal = vbe(0x4f09, 0, 1, &dx) == 0x004f;
  if (!vesa_pal)                        /* a card without that function: the VGA BIOS */
  {
    memset(&r, 0, sizeof(r));
    RW(r).ax = 0x1010;
    RW(r).bx = 2;
    r.h.ch = 63;
    INT86(0x10, &r, &r);
  }

#ifdef __386__
  bank(0);
  check(WINDOW[0] == 1 && WINDOW[65535u] == 1, "bank 0 in the window");
  bank(3);
  check(WINDOW[5] == 7 && WINDOW[6] == 2, "bank 3 in the window");
  WINDOW[5] = 2;
  check(screen && screen[3 * 65536ul + 5] == 2, "a byte written through the window");
  bank(0);
#else
  /* bank after bank through the window */
  for (i = 0; i < 2 * HALF; i += 0x8000u)
  {
    if (!(i & 0xffffu))
      bank((unsigned)(i >> 16));
    _fmemset(WINDOW + (unsigned)(i & 0xffffu), i < HALF ? 1 : 2, 0x8000u);
  }
  /* HALF is not a multiple of 32 KB: the piece of the lower half before it */
  bank((unsigned)(HALF >> 16));
  _fmemset(WINDOW + (unsigned)(HALF & 0xffffu), 2, 0x8000u - (unsigned)(HALF & 0x7fffu));
  bank(0);
  check(WINDOW[0] == 1, "bank 0 reads back");
  bank(4);
  check(WINDOW[100] == 2, "bank 4 reads back");
  bank(1);
  check(WINDOW[100] == 1, "bank 1 reads back");
#endif
  /* the length of a line; the first line shown: the second, the first again */
  check(vbe(0x4f06, 1, 0, 0) == 0x004f && vbe_bx == WIDTH && vbe_cx == WIDTH, "the length of a line");
  dx = 1;
  check(vbe(0x4f07, 0, 0, &dx) == 0x004f, "set the first line shown");
  dx = 99;
  check(vbe(0x4f07, 1, 0, &dx) == 0x004f && dx == 1 && vbe_cx == 0, "the first line shown");
  dx = 0;
  check(vbe(0x4f07, 0, 0, &dx) == 0x004f, "the first line shown: the top again");

#ifdef __386__
  /* the protected mode interface, where there is one: the window, the
     start and a colour (3: blue) by calls into a copy of its code */
  if (vbe(0x4f0a, 0, 0, 0) == 0x004f && vbe_cx >= 8 && vbe_cx <= sizeof(pm_code))
  {
    static unsigned char blue[4] = { 63, 0, 0, 0 };
    unsigned short *offs = (unsigned short *)pm_code;

    pm = 1;
    memcpy(pm_code, vbe_table, vbe_cx);
    pm_window(pm_code + offs[0], 3);
    dx = 0;
    check(vbe(0x4f05, 0x0100, 0, &dx) == 0x004f && dx == 3 && WINDOW[5] == 2 && WINDOW[4] == 2, "pm: the window");
    pm_window(pm_code + offs[0], 0);
    check(WINDOW[0] == 1, "pm: the window back");
    pm_start(pm_code + offs[1], WIDTH * 2 / 4, 0);
    dx = 99;
    check(vbe(0x4f07, 1, 0, &dx) == 0x004f && dx == 2 && vbe_cx == 0, "pm: the first line shown");
    pm_start(pm_code + offs[1], 0, 0);
    dx = 99;
    check(vbe(0x4f07, 1, 0, &dx) == 0x004f && dx == 0, "pm: the top again");
    pm_palette(pm_code + offs[2], blue, 3, 1);
    outp(0x3c7, 3);
    red = inp(0x3c9);
    green = inp(0x3c9);
    blue[1] = (unsigned char)inp(0x3c9);
    check(red == 0 && green == 0 && blue[1] == 63, "pm: a colour");
  }
#endif

  dx = 0;
  check(vbe(0x4f05, 0x0100, 0, &dx) == 0x004f && dx == 1 - (sizeof(int) == 4), "the bank that is set");
  dx = 0x7fff;
  check(vbe(0x4f05, 0, 0, &dx) != 0x004f, "a bank that is not there");

  outp(0x3c7, 1);                       /* the palette reads back */
  red = inp(0x3c9);
  green = inp(0x3c9);
  blue = inp(0x3c9);
  check(red == 63 && green == 0 && blue == 0, "colour 1 from the DAC");
  if (vesa_pal)
  {
    memset(block, 0xff, 8);
    dx = 1;
    check(vbe(0x4f09, 1, 2, &dx) == 0x004f && block[2] == 63 && block[1] == 0 && block[5] == 63 && block[6] == 0,
          "colours 1 and 2 from the VESA BIOS");
  }

  say(sizeof(int) == 4 ? "VGA: showing v32\r\n" : "VGA: showing v16\r\n");
  for (t = ticks(); ticks() - t < 55;)  /* three seconds */
    ;
  memset(&r, 0, sizeof(r));
  RW(r).ax = 0x0003;
  INT86(0x10, &r, &r);
  if (sizeof(int) == 4)
    printf("vesa: protected mode interface: %s\n", pm ? "used" : "not there");
  printf("vesa: %u bit, mode %Xh, %ux%u, colour 1 %u/%u/%u, colour 2 by the %s BIOS: %s\n",
         (unsigned)(sizeof(int) * 8), mode, WIDTH, LINES, red, green, blue, vesa_pal ? "VESA" : "VGA",
         ok && mode == MODE ? "all ok" : "FAILED");
  return !(ok && mode == MODE);
}
