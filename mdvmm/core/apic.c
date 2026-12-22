/* MDVMM core - interrupt routing after a UEFI boot
 *
 * DOS wants the PC/AT arrangement: the 8254 timer on IRQ0 of the 8259
 * PICs, their INTR line going to the CPU. UEFI firmware does not have to
 * leave the machine that way:
 *  - the local APIC must pass the PIC's INTR through (LINT0 = ExtINT,
 *    "virtual wire" mode) and should not raise interrupts of its own
 *  - an I/O APIC with enabled entries would deliver the same IRQs a
 *    second time, on vectors nobody handles
 *  - an HPET in "legacy replacement" mode takes IRQ0 away from the 8254
 * apic_setup() puts all that right and logs what it found; timer_selftest()
 * then checks that a timer tick really arrives, so a machine where it does
 * not shows a message instead of a silent hang.
 *
 * Newer machines stop the 8254's clock when they start without a BIOS
 * ("8254 clock gating"): no ticks at all. There the HPET's first timer
 * takes its place - in legacy replacement mode it is wired to IRQ0 of the
 * PIC - and V86 programs that set the 8254's rate or read its counter
 * (ports 40h and 43h) get an 8254 made of it. Protected mode programs
 * reach the ports themselves, and so a dead 8254: their ticks keep
 * whatever rate was set last.
 */
#include "core.h"

#define LAPIC_ID      0x020
#define LAPIC_VER     0x030
#define LAPIC_TPR     0x080
#define LAPIC_SVR     0x0f0
#define LAPIC_LVT_CMCI  0x2f0
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_THERM 0x330
#define LAPIC_LVT_PERF  0x340
#define LAPIC_LINT0   0x350
#define LAPIC_LINT1   0x360
#define LAPIC_LVT_ERR 0x370
#define LVT_MASKED    0x10000u

static volatile uint32_t *hpet;
static uint32_t hpet_fs;                /* femtoseconds a count; 0: no HPET */
static int hpet_ticks;                  /* it stands in for the 8254 */

static volatile uint32_t *lapic;

static uint64_t rdmsr(uint32_t msr)
{
  uint32_t lo, hi;
  __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return (uint64_t)hi << 32 | lo;
}

static uint32_t lr(uint32_t reg)
{
  return lapic[reg / 4];
}

static void lw(uint32_t reg, uint32_t v)
{
  lapic[reg / 4] = v;
}

void apic_setup(void)
{
  uint32_t a, b, c, d;
  uint64_t base;
  volatile uint32_t *io;

  __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
  (void)a; (void)b; (void)c;
  if (!(d & (1u << 9)))
    kprintf("apic: no local APIC\n");
  else
  {
    base = rdmsr(0x1b);
    if (!(base & 0x800))
      kprintf("apic: local APIC disabled (base %08x): the PIC drives the CPU directly\n",
              (uint32_t)base);
    else if (base & 0x400)
      kprintf("apic: x2APIC mode, left alone\n");
    else if ((lapic = mmio_map(base & 0xfffff000ull, 0x1000)))
    {
      uint32_t maxlvt = (lr(LAPIC_VER) >> 16) & 0xff;
      kprintf("apic: local APIC at %08x: SVR %x LINT0 %x LINT1 %x timer %x TPR %x\n",
              (uint32_t)(base & 0xfffff000u), lr(LAPIC_SVR), lr(LAPIC_LINT0), lr(LAPIC_LINT1),
              lr(LAPIC_LVT_TIMER), lr(LAPIC_TPR));
      lw(LAPIC_LVT_TIMER, LVT_MASKED);
      lw(LAPIC_LVT_ERR, LVT_MASKED);
      if (maxlvt >= 4)
        lw(LAPIC_LVT_PERF, LVT_MASKED);
      if (maxlvt >= 5)
        lw(LAPIC_LVT_THERM, LVT_MASKED);
      if (maxlvt >= 6)
        lw(LAPIC_LVT_CMCI, LVT_MASKED);
      lw(LAPIC_TPR, 0);
      lw(LAPIC_LINT0, 0x700);           /* ExtINT: the 8259's INTR */
      lw(LAPIC_LINT1, 0x400);           /* NMI */
      lw(LAPIC_SVR, 0x1ff);             /* enabled, spurious vector FFh */
      kprintf("apic: virtual wire mode set (LINT0 = ExtINT)\n");
    }
  }

  /* I/O APIC (FEC00000h on PC chipsets): mask every entry */
  io = mmio_map(0xfec00000ull, 0x1000);
  if (io)
  {
    uint32_t ver, n, i, live = 0;
    io[0] = 1;
    ver = io[4];
    n = ((ver >> 16) & 0xff) + 1;
    if (ver != 0xffffffffu && ver != 0 && n <= 240)
    {
      for (i = 0; i < n; i++)
      {
        uint32_t lo;
        io[0] = 0x10 + i * 2;
        lo = io[4];
        if (!(lo & LVT_MASKED))
        {
          live++;
          io[0] = 0x10 + i * 2;
          io[4] = lo | LVT_MASKED;
        }
      }
      kprintf("apic: I/O APIC with %u entries, %u were enabled (now masked)\n", n, live);
    }
    else
      kprintf("apic: no I/O APIC at FEC00000\n");
  }

  /* HPET (FED00000h): the 8254 must own IRQ0 */
  hpet = mmio_map(0xfed00000ull, 0x1000);
  if (hpet)
  {
    uint32_t cap = hpet[0], cfg;
    if (cap != 0xffffffffu && cap != 0 && (cap >> 16) != 0xffff)
    {
      cfg = hpet[0x10 / 4];
      if (cfg & 2)
      {
        hpet[0x10 / 4] = cfg & ~2u;
        kprintf("hpet: legacy replacement mode was on (config %x): turned off\n", cfg);
      }
      else
        kprintf("hpet: present, config %x (the 8254 has IRQ0)\n", cfg);
      hpet_fs = hpet[4 / 4];
      if (hpet_fs < 100000 || hpet_fs > 100000000)      /* 10 MHz and more, by its rules */
      {
        kprintf("hpet: a count of %u fs: not used\n", hpet_fs);
        hpet_fs = 0;
      }
    }
    else
      kprintf("hpet: none at FED00000\n");
  }
}

/* ---------------------------------------------------------------- */
/* the HPET in place of an 8254 that does not tick                  */

#define HPET_CFG      (0x010 / 4)
#define HPET_COUNT    (0x0f0 / 4)
#define HPET_T0_CFG   (0x100 / 4)
#define HPET_T0_CMP   (0x108 / 4)
#define HPET_T1_CFG   (0x120 / 4)
#define PIT_FS        838095345u        /* a cycle of 1193182 Hz, in femtoseconds */

static struct {
  uint32_t reload;                      /* 1..65536 */
  uint32_t counts;                      /* the same, in counts of the HPET */
  uint8_t access, wr_hi, rd_hi;         /* low byte, high byte or both; which is next */
  uint8_t lo;
  int latched;
  uint16_t latch;
} pit;

/* n / d, for a quotient that fits */
static uint32_t div64(uint64_t n, uint32_t d)
{
  uint32_t q, r;

  if ((uint32_t)(n >> 32) >= d)
    return 0xffffffffu;
  __asm__("divl %4" : "=a"(q), "=d"(r) : "a"((uint32_t)n), "d"((uint32_t)(n >> 32)), "rm"(d));
  (void)r;
  return q;
}

/* the first timer: an interrupt every `reload` cycles of the 8254 */
static void hpet_rate(uint32_t reload)
{
  pit.reload = reload;
  pit.counts = div64((uint64_t)reload * PIT_FS, hpet_fs);
  if (pit.counts < 16)
    pit.counts = 16;
  hpet[HPET_CFG] &= ~3u;                /* stands */
  hpet[HPET_COUNT] = 0;
  hpet[HPET_COUNT + 1] = 0;
  hpet[HPET_T1_CFG] &= ~4u;             /* the second would be IRQ8 */
  /* interrupt on, periodic, the next write sets the period, 32 bits */
  hpet[HPET_T0_CFG] = (hpet[HPET_T0_CFG] & ~0x4eu) | 0x14c;
  hpet[HPET_T0_CMP] = pit.counts;
  hpet[HPET_CFG] |= 3;                  /* runs, as the 8254 and the clock chip */
}

/* the counter of that 8254: down from the reload value in a period */
static uint16_t pit_now(void)
{
  uint32_t phase = hpet[HPET_COUNT] % pit.counts;

  return (uint16_t)(pit.reload - div64((uint64_t)phase * pit.reload, pit.counts));
}

/* V86 port access to 40h and 43h, while the HPET gives the ticks */
int pit_port_out(uint16_t port, uint8_t v)
{
  if (!hpet_ticks || (port != 0x40 && port != 0x43))
    return 0;
  if (port == 0x43)
  {
    if (v >> 6)
      return 0;                         /* not the first channel: the 8254's own */
    if (!(v & 0x30))
    {
      pit.latch = pit_now();
      pit.latched = 1;
      pit.rd_hi = 0;
    }
    else
    {
      pit.access = (v >> 4) & 3;
      pit.wr_hi = pit.rd_hi = 0;
      pit.latched = 0;
    }
    return 1;
  }
  if (pit.access == 3 && !pit.wr_hi)
  {
    pit.lo = v;
    pit.wr_hi = 1;
    return 1;
  }
  {
    uint32_t r = pit.access == 3 ? (uint32_t)v << 8 | pit.lo :
                 pit.access == 2 ? (uint32_t)v << 8 : v;
    pit.wr_hi = 0;
    hpet_rate(r ? r : 65536);
  }
  return 1;
}

int pit_port_in(uint16_t port, uint8_t *v)
{
  uint16_t c;

  if (!hpet_ticks || port != 0x40)
    return 0;
  c = pit.latched ? pit.latch : pit_now();
  if (pit.access == 1)
    *v = (uint8_t)c;
  else if (pit.access == 2)
    *v = (uint8_t)(c >> 8);
  else
  {
    *v = pit.rd_hi ? (uint8_t)(c >> 8) : (uint8_t)c;
    if (!pit.rd_hi)
    {
      pit.rd_hi = 1;
      return 1;                         /* a latched value stays for its high byte */
    }
    pit.rd_hi = 0;
  }
  pit.latched = 0;
  return 1;
}

/* time stamp counter ticks in a millisecond, by the HPET (0: no HPET) */
uint32_t hpet_tsc_per_ms(void)
{
  uint32_t cfg, c0, want, spin, lo, hi;
  uint64_t t0, t1;

  if (!hpet || !hpet_fs)
    return 0;
  cfg = hpet[HPET_CFG];
  if (!(cfg & 1))
    hpet[HPET_CFG] = cfg | 1;           /* it counts; nothing of it interrupts */
  want = div64(50000000000000ull, hpet_fs);             /* 50 ms */
  c0 = hpet[HPET_COUNT];
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  t0 = (uint64_t)hi << 32 | lo;
  for (spin = 0; spin < 100000000 && hpet[HPET_COUNT] - c0 < want; spin++)
    if (spin == 100000 && hpet[HPET_COUNT] == c0)
      break;                            /* it stands */
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  t1 = ((uint64_t)hi << 32 | lo) - t0;
  if (!(cfg & 1))
    hpet[HPET_CFG] = cfg;
  if (hpet[HPET_COUNT] - c0 < want && spin != 100000000)
    return 0;
  if (spin == 100000000 || t1 >> 32)
    return 0;
  return (uint32_t)t1 / 50;
}

/* does a timer tick reach the PIC, and then the CPU? */
void timer_selftest(void)
{
  uint8_t mask = inb(0x21);
  uint32_t spin;
  int pic, cpu = 0;

  pic = pit_wait(2);
  if (!pic && hpet && hpet_fs && (hpet[HPET_T0_CFG] & 0x10))
  {
    hpet_rate(65536);                   /* 18.2 a second */
    pit.access = 3;
    if ((pic = pit_wait(2)) != 0)
    {
      hpet_ticks = 1;
      io_trap(0x40, 1);
      io_trap(0x43, 1);
      kprintf("timer: the 8254 does not tick (its clock is stopped on newer machines): "
              "the HPET gives the timer ticks\n");
    }
    else
      hpet[HPET_CFG] &= ~3u;
  }
  if (!pic)
  {
    kprintf("timer: FAILED - the 8254 raises no IRQ0 at the PIC (IRR %02x, mask %02x)\n",
            (outb(0x20, 0x0a), inb(0x20)), mask);
    return;
  }
  /* now with interrupts on: the handler notes IRQ0 as pending */
  vm1.pending &= ~1u;
  outb(0x21, 0xfe);
  __asm__ volatile("sti");
  for (spin = 0; spin < 3000000 && !(vm1.pending & 1); spin++)
    inb(0x21);
  __asm__ volatile("cli");
  cpu = (vm1.pending & 1) != 0;
  if (cpu)
  {
    outb(0x20, 0x60);                   /* end of that interrupt */
    vm1.pending &= ~1u;
  }
  outb(0x21, mask);
  if (cpu)
    kprintf("timer: ok - the %s ticks and its interrupt reaches the CPU\n", hpet_ticks ? "HPET" : "8254");
  else
  {
    kprintf("timer: FAILED - IRQ0 is raised at the PIC but no interrupt reaches the CPU\n");
    if (lapic)
      kprintf("timer:   local APIC SVR %x LINT0 %x TPR %x ISR0 %x IRR0 %x\n", lr(LAPIC_SVR),
              lr(LAPIC_LINT0), lr(LAPIC_TPR), lr(0x100), lr(0x200));
  }
}
