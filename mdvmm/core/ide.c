/* MDVMM core - hard disks on IDE controllers (UEFI boots)
 *
 * Parallel ATA, and SATA controllers the firmware's setup has in "IDE" or
 * "legacy" mode, which is what many boards of 2008-2013 come with: no
 * AHCI registers then, the disks answer at the old task file ports
 * (1F0h/3F6h and 170h/376h, or where the controller's base registers
 * say). Polled, the sectors moved through the data port one by one (PIO):
 * slow next to AHCI, but the same on every controller there is.
 */
#include "core.h"

#define MAX_DISKS   4

#define R_DATA      0
#define R_ERROR     1
#define R_COUNT     2
#define R_LBA0      3
#define R_LBA1      4
#define R_LBA2      5
#define R_DEVICE    6
#define R_STATUS    7
#define R_COMMAND   7

#define ST_ERR      0x01
#define ST_DRQ      0x08
#define ST_DF       0x20
#define ST_BSY      0x80

#define CTL_NIEN    0x02                /* no interrupts */
#define CTL_SRST    0x04

struct idedisk {
  struct disk disk;
  uint16_t io, ctl;
  int dev;                              /* 0 master, 1 slave */
  int lba48;
};

static struct idedisk disks[MAX_DISKS];
static int ndisks;

static void pause400(uint16_t ctl)
{
  inb(ctl); inb(ctl); inb(ctl); inb(ctl);
}

/* wait until the disk is not busy (and, with `drq`, wants or has data);
   0, or an INT 13h error code */
static int wait_ready(struct idedisk *k, int drq, uint32_t ms)
{
  uint32_t i;
  uint8_t st = 0;

  pause400(k->ctl);
  for (i = 0; i < ms * 100; i++)
  {
    st = inb(k->ctl);
    if (!(st & ST_BSY))
    {
      if (st & (ST_ERR | ST_DF))
        return 0x20;                    /* controller failure */
      if (!drq || (st & ST_DRQ))
        return 0;
    }
    udelay(10);
  }
  return 0x80;                          /* timeout */
}

static int start(struct idedisk *k, uint8_t cmd, uint64_t lba, uint32_t n, int ext)
{
  int err;

  outb(k->io + R_DEVICE, (uint8_t)(0xe0 | k->dev << 4 | (ext ? 0 : (lba >> 24) & 0x0f)));
  if ((err = wait_ready(k, 0, 5000)) != 0 && err != 0x20)
    return err;
  if (ext)
  {
    outb(k->io + R_COUNT, (uint8_t)(n >> 8));
    outb(k->io + R_LBA0, (uint8_t)(lba >> 24));
    outb(k->io + R_LBA1, (uint8_t)(lba >> 32));
    outb(k->io + R_LBA2, (uint8_t)(lba >> 40));
  }
  outb(k->io + R_COUNT, (uint8_t)n);
  outb(k->io + R_LBA0, (uint8_t)lba);
  outb(k->io + R_LBA1, (uint8_t)(lba >> 8));
  outb(k->io + R_LBA2, (uint8_t)(lba >> 16));
  outb(k->io + R_COMMAND, cmd);
  return 0;
}

static int ide_rw(struct disk *d, uint64_t lba, uint32_t n, const uint32_t *pages, int write)
{
  struct idedisk *k = d->drv;
  int ext = k->lba48 && lba + n > 0x0fffffffu, err;
  uint32_t i;

  if (!n || n > DISK_MAX_SECTORS || lba + n > d->sectors)
    return 0x04;
  if ((err = start(k, ext ? (write ? 0x34 : 0x24) : (write ? 0x30 : 0x20), lba, n, ext)) != 0)
    return err;
  for (i = 0; i < n; i++)
  {
    uint16_t *p = (uint16_t *)((uint8_t *)pool_ptr(pages[i / 8]) + (i % 8) * 512);
    uint32_t words = 256;

    if ((err = wait_ready(k, 1, 10000)) != 0)
    {
      kprintf("ide: %s: sector %u of %u at %u: %s, status %02x error %02x\n", d->model, i, n,
              (uint32_t)lba, write ? "write" : "read", inb(k->io + R_STATUS), inb(k->io + R_ERROR));
      return err == 0x80 ? 0x80 : write ? 0x03 : 0x10;
    }
    inb(k->io + R_STATUS);
    if (write)
      __asm__ volatile("rep outsw" : "+S"(p), "+c"(words) : "d"(k->io) : "memory");
    else
      __asm__ volatile("rep insw" : "+D"(p), "+c"(words) : "d"(k->io) : "memory");
  }
  if ((err = wait_ready(k, 0, 10000)) != 0)
    return err == 0x80 ? 0x80 : write ? 0x03 : 0x10;
  inb(k->io + R_STATUS);
  return 0;
}

static int ide_flush(struct disk *d)
{
  struct idedisk *k = d->drv;
  int err;

  if ((err = start(k, k->lba48 ? 0xea : 0xe7, 0, 0, 0)) != 0)
    return err;
  err = wait_ready(k, 0, 30000);
  inb(k->io + R_STATUS);
  return err == 0x20 ? 0 : err;         /* a disk without the command has no cache to write */
}

static void copy_model(char *dst, const uint16_t *id)
{
  int i;

  for (i = 0; i < 20; i++)
  {
    dst[i * 2] = (char)(id[27 + i] >> 8);
    dst[i * 2 + 1] = (char)id[27 + i];
  }
  for (i = 40; i > 0 && (dst[i - 1] == ' ' || !dst[i - 1]); i--)
    ;
  dst[i] = 0;
}

static void probe(uint16_t io, uint16_t ctl, int dev, const char *name)
{
  struct idedisk *k = &disks[ndisks];
  static uint16_t id[256];
  uint16_t *p = id;
  uint32_t words = 256;
  uint8_t st;

  if (ndisks == MAX_DISKS)
    return;
  memset(k, 0, sizeof(*k));
  k->io = io;
  k->ctl = ctl;
  k->dev = dev;
  outb(io + R_DEVICE, (uint8_t)(0xa0 | dev << 4));
  pause400(ctl);
  if (wait_ready(k, 0, 2000) == 0x80)
    return;
  outb(io + R_COUNT, 0);
  outb(io + R_LBA0, 0);
  outb(io + R_LBA1, 0);
  outb(io + R_LBA2, 0);
  outb(io + R_COMMAND, 0xec);           /* IDENTIFY DEVICE */
  pause400(ctl);
  st = inb(ctl);
  if (!st || st == 0xff)
    return;                             /* nobody there */
  if (wait_ready(k, 1, 5000))
    return;                             /* a CD drive (it refuses), or nothing */
  inb(io + R_STATUS);
  __asm__ volatile("rep insw" : "+D"(p), "+c"(words) : "d"(io) : "memory");
  if ((id[0] & 0x8000) || !(id[49] & 0x0200))
    return;                             /* not a disk, or one without LBA */
  k->disk.drv = k;
  k->disk.rw = ide_rw;
  k->disk.flush = ide_flush;
  copy_model(k->disk.model, id);
  k->lba48 = (id[83] & 0x0400) != 0;
  k->disk.sectors = (uint32_t)id[60] | (uint32_t)id[61] << 16;
  if (k->lba48)
  {
    uint64_t all = (uint64_t)id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 |
                   (uint64_t)id[103] << 48;
    if (all > k->disk.sectors)
      k->disk.sectors = all;
  }
  if (!k->disk.sectors)
    return;
  kprintf("ide: %s: %s, %u MB%s\n", name, k->disk.model, (uint32_t)(k->disk.sectors >> 11),
          k->lba48 ? ", LBA48" : "");
  ndisks++;
  disk_register(&k->disk);
}

static void channel(uint16_t io, uint16_t ctl, int second)
{
  static const char *const names[4] = { "primary master", "primary slave", "secondary master",
                                        "secondary slave" };
  uint32_t i;

  if (!io || !ctl || inb(io + R_STATUS) == 0xff)
    return;                             /* no channel there */
  outb(ctl, CTL_SRST | CTL_NIEN);       /* reset both disks; no interrupts */
  udelay(100);
  outb(ctl, CTL_NIEN);
  udelay(5000);
  for (i = 0; i < 500000 && (inb(ctl) & ST_BSY); i++)   /* a disk may take its time */
    udelay(10);
  probe(io, ctl, 0, names[second * 2]);
  probe(io, ctl, 1, names[second * 2 + 1]);
  outb(io + R_DEVICE, 0xa0);
}

static void found(int bus, int dev, int fn)
{
  uint32_t cls = pci_read32(bus, dev, fn, 0x08), bar[4];
  int progif = (int)(cls >> 8 & 0xff), i;

  pci_write32(bus, dev, fn, 0x04, (pci_read32(bus, dev, fn, 0x04) & 0xffff) | 0x0401);   /* ports on, no INTx */
  for (i = 0; i < 4; i++)
    bar[i] = pci_read32(bus, dev, fn, 0x10 + i * 4);
  kprintf("ide: controller %02x:%02x.%x, programming interface %02x\n", bus, dev, fn, progif);
  if ((progif & 1) && (bar[0] & 1) && (bar[1] & 1))     /* native mode: where the registers say */
    channel((uint16_t)(bar[0] & ~3u), (uint16_t)((bar[1] & ~3u) + 2), 0);
  else
    channel(0x1f0, 0x3f6, 0);
  if ((progif & 4) && (bar[2] & 1) && (bar[3] & 1))
    channel((uint16_t)(bar[2] & ~3u), (uint16_t)((bar[3] & ~3u) + 2), 1);
  else
    channel(0x170, 0x376, 1);
}

void ide_init(void)
{
  pci_scan_mask(0x010100, 0xffff00, found);     /* mass storage, IDE, any programming interface */
}
