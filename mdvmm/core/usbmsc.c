/* MDVMM core - USB sticks and disks as BIOS hard disks
 *
 * Mass storage of the "bulk only" kind with SCSI commands, which is what
 * sticks, card readers and disk enclosures are. The host controller's
 * driver (xhci.c, ehci.c) finds the device and moves the bytes; here are
 * the command and status blocks around them, and the few SCSI commands a
 * disk needs: INQUIRY, TEST UNIT READY, REQUEST SENSE, READ CAPACITY,
 * READ(10), WRITE(10), SYNCHRONIZE CACHE. 512-byte blocks, up to 2 TB.
 */
#include "core.h"

/* one SCSI command with its data; 0, 1: the device says it failed,
   -1: it did not get through */
static int scsi(struct usbdisk *u, const uint8_t *cb, int cblen, int in, const uint32_t *at, uint32_t len)
{
  uint8_t *p = pool_ptr(u->page), *csw = p + 64;
  uint32_t one, tag = ++u->tag;
  int r = 0, i;

  if (u->gone)
    return -1;
  memset(p, 0, 31);
  p[0] = 'U'; p[1] = 'S'; p[2] = 'B'; p[3] = 'C';
  p[4] = (uint8_t)tag; p[5] = (uint8_t)(tag >> 8); p[6] = (uint8_t)(tag >> 16); p[7] = (uint8_t)(tag >> 24);
  p[8] = (uint8_t)len; p[9] = (uint8_t)(len >> 8); p[10] = (uint8_t)(len >> 16); p[11] = (uint8_t)(len >> 24);
  p[12] = in ? 0x80 : 0;
  p[14] = (uint8_t)cblen;
  memcpy(p + 15, cb, (size_t)cblen);
  one = u->page;
  if (u->bulk(u, 0, &one, 31))
    goto reset;
  if (len && u->bulk(u, in, at, len) < 0)   /* (refused: the status says more) */
    goto reset;
  one = u->page + 64;
  for (i = 0; i < 2; i++)               /* the status; once more after a refusal */
  {
    memset(csw, 0, 13);
    if ((r = u->bulk(u, 1, &one, 13)) <= 0)
      break;
  }
  if (r || csw[0] != 'U' || csw[1] != 'S' || csw[2] != 'B' || csw[3] != 'S' ||
      csw[4] != (uint8_t)tag || csw[5] != (uint8_t)(tag >> 8) || csw[12] > 1)
    goto reset;
  return csw[12];

reset:
  if (!u->gone)
    u->reset(u);                        /* "bulk only mass storage reset" */
  return -1;
}

static int sense(struct usbdisk *u)
{
  static const uint8_t cb[6] = { 0x03, 0, 0, 0, 18, 0 };
  uint32_t at = u->page + 128;

  return scsi(u, cb, 6, 1, &at, 18);
}

static int usbdisk_rw(struct disk *k, uint64_t lba, uint32_t n, const uint32_t *pages, int write)
{
  struct usbdisk *u = k->drv;
  uint8_t cb[10] = { 0 };
  int r, try;

  if (!n || n > DISK_MAX_SECTORS || lba + n > k->sectors)
    return 0x04;
  if (u->gone)
    return 0x80;                        /* pulled */
  cb[0] = write ? 0x2a : 0x28;
  cb[2] = (uint8_t)(lba >> 24); cb[3] = (uint8_t)(lba >> 16); cb[4] = (uint8_t)(lba >> 8); cb[5] = (uint8_t)lba;
  cb[7] = (uint8_t)(n >> 8); cb[8] = (uint8_t)n;
  for (try = 0; try < 3; try++)
  {
    if ((r = scsi(u, cb, 10, !write, pages, n * 512)) == 0)
      return 0;
    if (r > 0)
      sense(u);                         /* why; and it is forgotten */
  }
  kprintf("usb: %s: %s of %u sectors at %u failed\n", k->model, write ? "write" : "read", n, (uint32_t)lba);
  return write ? 0x03 : 0x10;
}

static int usbdisk_flush(struct disk *k)
{
  static const uint8_t cb[10] = { 0x35 };

  scsi(k->drv, cb, 10, 0, 0, 0);        /* a stick without a cache refuses: as well */
  return 0;
}

/* what the device is, and how large; 1 if it is a disk DOS can use.
   bulk, reset and drv are set. */
int usbdisk_start(struct usbdisk *u)
{
  static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 }, ready[6] = { 0 }, capacity[10] = { 0x25 };
  uint8_t *b;
  uint32_t at, last, size;
  int i;

  u->gone = 0;
  memset(&u->disk, 0, sizeof(u->disk));
  if (!u->page && !(u->page = page_alloc()))
    return 0;
  b = (uint8_t *)pool_ptr(u->page) + 128;
  at = u->page + 128;
  if (scsi(u, inquiry, 6, 1, &at, 36))
    return 0;
  for (i = 0; i < 24; i++)
    u->disk.model[i] = (char)(b[8 + i] >= 32 && b[8 + i] < 127 ? b[8 + i] : ' ');
  for (i = 24; i > 0 && u->disk.model[i - 1] == ' '; i--)
    ;
  u->disk.model[i] = 0;
  if (b[0] & 0x1f)
    return 0;                           /* a CD drive, a card reader's odd end */
  for (i = 0; i < 50 && scsi(u, ready, 6, 0, 0, 0); i++)   /* a stick takes its time; a reader may be empty */
  {
    if (u->gone || sense(u) < 0)
      return 0;
    udelay(100000);
  }
  if (i == 50 || scsi(u, capacity, 10, 1, &at, 8))
    return 0;
  last = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
  size = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
  if (size != 512 || !last || last == 0xffffffffu)
  {
    kprintf("usb: %s: blocks of %u bytes, or too large: not used\n", u->disk.model, size);
    return 0;
  }
  u->disk.sectors = (uint64_t)last + 1;
  u->disk.drv = u;
  u->disk.rw = usbdisk_rw;
  u->disk.flush = usbdisk_flush;
  return 1;
}
