/* MDVMM core - switching the machine off (UEFI boots)
 *
 * No BIOS, no APM: the machine is switched off as ACPI has it. The fixed
 * description table names the power management control registers, and
 * the sleep type for "off" is the _S5 package in the DSDT or an SSDT. No
 * AML is run: the package is looked for as bytes, which every firmware so
 * far allows. Machines without the registers ("hardware reduced") name a
 * sleep control register instead.
 *
 * The virtual BIOS offers this as APM (INT 15h AX=5307h), which is what
 * DOS programs know.
 */
#include "core.h"

struct sdt {
  char sig[4];
  uint32_t length;
  uint8_t rest[28];
} __attribute__((packed));

/* a table, mapped whole (0: none, or above 4GB) */
static const uint8_t *table(uint64_t phys)
{
  const struct sdt *h;
  uint32_t len;

  if (!phys || phys >> 32 || !(h = mmio_map(phys, sizeof(*h))))
    return 0;
  len = h->length;
  if (len < sizeof(*h) || len > 0x400000)
    return 0;
  return mmio_map(phys, len);
}

static uint32_t rd32(const uint8_t *p)
{
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p)
{
  return rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

/* an integer of a package: its length in bytes, 0 if it is none */
static int aml_int(const uint8_t *p, const uint8_t *end, uint32_t *v)
{
  if (p >= end)
    return 0;
  if (*p == 0x00 || *p == 0x01)         /* ZeroOp, OneOp */
    return *v = *p, 1;
  if (*p == 0x0a && p + 1 < end)        /* BytePrefix */
    return *v = p[1], 2;
  if (*p == 0x0b && p + 2 < end)        /* WordPrefix */
    return *v = p[1], 3;
  if (*p == 0x0c && p + 4 < end)        /* DWordPrefix */
    return *v = p[1], 5;
  return 0;
}

/* Name (_S5, Package () { a, b, ... }) in a table: 1 if found */
static int find_s5(const uint8_t *t, uint32_t *a, uint32_t *b)
{
  uint32_t len = rd32(t + 4), i;
  const uint8_t *end = t + len;

  for (i = 36; i + 8 < len; i++)
  {
    const uint8_t *p = t + i;
    int n;

    if (p[0] != '_' || p[1] != 'S' || p[2] != '5' || p[3] != '_' || p[4] != 0x12)
      continue;
    if (t[i - 1] != 0x08 && !(t[i - 1] == '\\' && t[i - 2] == 0x08))
      continue;                         /* not a Name */
    p += 5;
    p += 1 + (*p >> 6);                 /* PkgLength */
    p++;                                /* NumElements */
    if (!(n = aml_int(p, end, a)))
      continue;
    if (!aml_int(p + n, end, b))
      *b = *a;
    return 1;
  }
  return 0;
}

static const uint8_t *fadt;             /* the fixed description table */
static uint32_t flen, typa, typb;       /* its length; the sleep type for "off" */
static int have_s5;
static uint16_t pm1_sts;                /* the status register with the power button's bit */

/* find the tables, once; 1 if the fixed description table is there */
static int tables(void)
{
  static int looked;
  const uint8_t *rsdp, *root, *t;
  uint32_t n, i, step;

  if (looked)
    return fadt != 0;
  looked = 1;
  if (!boot.rsdp || !(rsdp = mmio_map(boot.rsdp, 36)) || memcmp(rsdp, "RSD PTR ", 8))
  {
    kprintf("acpi: no tables\n");
    return 0;
  }
  if (rsdp[15] >= 2 && rd64(rsdp + 24) && !(rd64(rsdp + 24) >> 32) && (root = table(rd64(rsdp + 24))))
    step = 8;                           /* XSDT */
  else if ((root = table(rd32(rsdp + 16))))
    step = 4;
  else
  {
    kprintf("acpi: no root table\n");
    return 0;
  }
  n = (rd32(root + 4) - 36) / step;
  for (i = 0; i < n && i < 64; i++)
  {
    uint64_t at = step == 8 ? rd64(root + 36 + i * 8) : rd32(root + 36 + i * 4);
    const uint8_t *h = mmio_map(at >> 32 ? 0 : at, 8);

    if (!at || at >> 32 || !h)
      continue;
    if (!memcmp(h, "FACP", 4))
      fadt = table(at);
    else if (!memcmp(h, "SSDT", 4) && !have_s5 && (t = table(at)))
      have_s5 = find_s5(t, &typa, &typb);
  }
  if (!fadt)
  {
    kprintf("acpi: no fixed description table\n");
    return 0;
  }
  flen = rd32(fadt + 4);
  t = table(flen >= 148 && rd64(fadt + 140) && !(rd64(fadt + 140) >> 32) ? rd64(fadt + 140) : rd32(fadt + 40));
  if (t && find_s5(t, &typa, &typb))    /* the DSDT's word counts */
    have_s5 = 1;
  return 1;
}

/* switch the machine off; returns if that cannot be done */
void acpi_poweroff(void)
{
  const uint8_t *t;
  uint32_t pm1a, pm1b;
  int ms;

  if (!tables())
    return;
  if (!have_s5)
  {
    kprintf("acpi: no _S5 package: the sleep type for \"off\" is not known\n");
    return;
  }
  pm1a = rd32(fadt + 64);
  pm1b = rd32(fadt + 68);
  kprintf("acpi: switching off (sleep type %u/%u, control registers %x %x)\n", typa, typb, pm1a, pm1b);
  __asm__ volatile("cli");

  if (flen >= 268 && (rd32(fadt + 112) & (1u << 20)) && rd64(fadt + 248))
  {
    /* hardware reduced: the sleep control register */
    uint64_t at = rd64(fadt + 248);
    uint8_t v = (uint8_t)((typa & 7) << 2 | 0x20);

    if (fadt[244] == 1)
      outb((uint16_t)at, v);
    else if (fadt[244] == 0 && (t = mmio_map(at, 1)) != 0)
      *(volatile uint8_t *)t = v;
  }
  else if (pm1a)
  {
    /* ACPI mode, if the firmware left the machine in the other */
    if (!(inw((uint16_t)pm1a) & 1) && rd32(fadt + 48) && fadt[52])
    {
      outb((uint16_t)rd32(fadt + 48), fadt[52]);
      for (ms = 0; ms < 3000 && !(inw((uint16_t)pm1a) & 1); ms++)
        udelay(1000);
    }
    outw((uint16_t)pm1a, (uint16_t)((inw((uint16_t)pm1a) & ~0x3c00u) | (typa & 7) << 10 | 0x2000));
    if (pm1b)
      outw((uint16_t)pm1b, (uint16_t)((inw((uint16_t)pm1b) & ~0x3c00u) | (typb & 7) << 10 | 0x2000));
  }
  udelay(2000000);
  kprintf("acpi: the machine is still on\n");
}

/* restart the machine through the reset register, where the tables name
   one; returns if there is none or it does nothing */
void acpi_reset(void)
{
  volatile uint8_t *m;
  uint64_t at;

  if (!tables() || flen < 129 || !(rd32(fadt + 112) & (1u << 10)) || !(at = rd64(fadt + 120)))
    return;
  if (fadt[116] == 1)                   /* a port */
    outb((uint16_t)at, fadt[128]);
  else if (fadt[116] == 0 && (m = mmio_map(at, 1)) != 0)
    *m = fadt[128];
  else
    return;
  udelay(100000);
}

/* The power button, where it is the fixed one (a bit of the first status
   register): nobody else listens to it here, so a press would do nothing
   short of the four seconds that cut the power. */
void acpi_init(void)
{
  if (!tables() || (rd32(fadt + 112) & (1u << 4)) || !rd32(fadt + 56) || fadt[88] < 4)
    return;                             /* no tables, or the button is not of that kind */
  pm1_sts = (uint16_t)rd32(fadt + 56);
  outw(pm1_sts, 0x0100);                /* a press from before does not count */
  /* its event enabled, and no other: some machines (and QEMU) do not set
     the status bit otherwise. The interrupt that comes with it is not
     waited for; it ends when the tick clears the bit. */
  outw((uint16_t)(pm1_sts + fadt[88] / 2), 0x0100);
  kprintf("acpi: the power button switches the machine off (status register %x)\n", pm1_sts);
}

/* timer tick: 1 if the power button was pressed */
int acpi_button(void)
{
  if (!pm1_sts || !(inw(pm1_sts) & 0x0100))
    return 0;
  outw(pm1_sts, 0x0100);
  return 1;
}
