/* MDVMM core - xHCI (USB 3) host controller driver for USB keyboards
 *
 * Takes each xHCI controller from the firmware (legacy support handoff),
 * resets it and sets up the command ring, one event ring and the device
 * context array. Every device on a root port or behind a hub is
 * addressed; up to two HID boot interfaces of each (keyboard, mouse) are
 * configured and get a ring of interrupt IN transfers. Reports go to
 * usbkbd.c and mouse.c.
 *
 * Hubs (low, full and high speed; a USB 3 hub is used through its USB 2
 * half) get such a ring for their status change endpoint. Devices may
 * come and go: a root port's change is an event, a hub's a report.
 *
 * Sticks and disks (mass storage, "bulk only" transport, SCSI commands)
 * that are there at the start become BIOS hard disks, after the machine's
 * own; one that is pulled leaves a drive that fails.
 *
 * No interrupts: the event ring is polled on every timer tick and from
 * INT 16h; a device that is plugged in is set up there too, which stops
 * the machine for a few tenths of a second. All rings and contexts are
 * pool pages (below 4GB).
 */
#include "core.h"

#define MAX_HC       4
#define MAX_KBD      16                 /* HID interfaces and hubs, all devices */
#define MAX_SLOTS    32
#define MAX_DEV      32
#define MAX_TIER     5                  /* hubs behind hubs: the route string's length */
#define NBUF         8                  /* queued report transfers */
#define MAX_IF       2                  /* HID interfaces used per device */
#define MAX_MSC      4                  /* sticks and disks */

/* capability registers */
#define CAP_LENGTH   0x00
#define CAP_HCS1     0x04
#define CAP_HCS2     0x08
#define CAP_HCC1     0x10
#define CAP_DBOFF    0x14
#define CAP_RTSOFF   0x18
/* operational registers */
#define OP_USBCMD    0x00
#define OP_USBSTS    0x04
#define OP_CRCR      0x18
#define OP_DCBAAP    0x30
#define OP_CONFIG    0x38
#define OP_PORTSC(p) (0x400 + ((p) - 1) * 0x10)

#define CMD_RS       0x1
#define CMD_HCRST    0x2
#define STS_HCH      0x1
#define STS_CNR      0x800

#define PORT_CCS     (1u << 0)
#define PORT_PED     (1u << 1)
#define PORT_PR      (1u << 4)
#define PORT_PP      (1u << 9)
#define PORT_CSC     (1u << 17)
#define PORT_PRC     (1u << 21)
#define PORT_CHANGES (0x7fu << 17)
#define PORT_KEEP    (PORT_PP | 3u << 14 | 7u << 25)   /* safe to write back */

/* TRB types */
#define TRB_NORMAL   1
#define TRB_SETUP    2
#define TRB_DATA     3
#define TRB_STATUS   4
#define TRB_LINK     6
#define TRB_ENABLE_SLOT  9
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS      11
#define TRB_CONFIG_EP    12
#define TRB_EVALUATE     13
#define TRB_RESET_EP     14
#define TRB_STOP_EP      15
#define TRB_SET_DEQ      16
#define EV_TRANSFER  32
#define EV_COMMAND   33
#define EV_PORT      34

#define CC_SUCCESS   1
#define CC_SHORT     13
#define CC_STALL     6

struct ring {
  uint32_t phys;
  uint32_t idx, cycle;
};

struct dev {                            /* a device with a slot */
  struct hc *hc;
  int slot;                             /* 0: entry not in use */
  int parent;                           /* its hub in devs[], -1: a root port */
  uint32_t port;                        /* the port there */
  uint32_t root, route;                 /* root port and route string */
  uint32_t speed;                       /* 1 full, 2 low, 3 high, 4 super */
  uint32_t tt;                          /* slot context: the hub that translates, its port */
  int tier;                             /* hubs above it */
  uint32_t hub_ports, ttt;              /* a hub: ports, think time */
  int changed;                          /* a hub reported a change */
  struct ring ep0;
  uint32_t out;                         /* device context page */
};

enum { KBD, MOUSE, HUB };

struct kbd {                            /* an interrupt endpoint: HID boot interface, hub */
  struct hc *hc;
  struct dev *dev;
  int slot, dci;
  int kind, ifnum;
  int halted, errors;                   /* stopped by an error; errors in a row */
  struct ring ring;
  uint32_t bufs;                        /* page: NBUF reports, 64 bytes apart */
  uint32_t next;                        /* buffer of the next completion */
};

struct hc {
  volatile uint8_t *cap, *op, *rt;
  volatile uint32_t *db;
  uint32_t csz;                         /* context size: 32 or 64 */
  uint32_t ports, slots;
  uint32_t dcbaa;
  uint32_t in, buf;                     /* pages: input context, control data */
  struct ring cmd;
  uint32_t ev_phys, ev_idx, ev_cycle;
  int port_change;                      /* a root port reported a change */
  /* last command completion / control transfer event */
  int cmd_done, cmd_cc, cmd_slot;
  int xfer_done, xfer_cc, xfer_slot;
  uint32_t xfer_trb;                    /* the status stage */
  uint32_t xfer_left;
  /* a stick's transfer that is waited for */
  int bulk_done, bulk_cc, bulk_slot, bulk_dci;
  uint32_t bulk_trb, bulk_left;
};

struct msc {                            /* mass storage, bulk only, SCSI commands */
  struct dev *dev;                      /* 0: pulled */
  int ifnum, epin, epout;               /* endpoint addresses */
  struct ring rin, rout;
  uint32_t page;                        /* command and status blocks */
  uint32_t tag;
  struct disk disk;
};

static struct hc hcs[MAX_HC];
static struct kbd kbds[MAX_KBD];
static struct dev devs[MAX_DEV];
static struct msc mscs[MAX_MSC];
static int nhc, nkbd, nmsc;
static int booting = 1;                 /* disks found now become BIOS drives */

static uint32_t r32(volatile uint8_t *base, int r)
{
  return *(volatile uint32_t *)(base + r);
}

static void w32(volatile uint8_t *base, int r, uint32_t v)
{
  *(volatile uint32_t *)(base + r) = v;
}

static void w64(volatile uint8_t *base, int r, uint32_t v)
{
  w32(base, r, v);
  w32(base, r + 4, 0);
}

static int wait32(volatile uint8_t *base, int r, uint32_t mask, uint32_t val, uint32_t ms)
{
  uint32_t i;
  for (i = 0; i < ms * 1000; i++)
  {
    if ((r32(base, r) & mask) == val)
      return 1;
    udelay(1);
  }
  return 0;
}

/* ---------------------------------------------------------------- */
/* rings: one page, 255 TRBs and a link TRB back to the start       */

static int ring_init(struct ring *r)
{
  uint32_t *t;

  if (!(r->phys = page_alloc()))
    return 0;
  t = pool_ptr(r->phys);
  t[255 * 4] = r->phys;
  t[255 * 4 + 3] = TRB_LINK << 10 | 2;  /* toggle cycle */
  r->idx = 0;
  r->cycle = 1;
  return 1;
}

/* returns the TRB's address */
static uint32_t ring_push(struct ring *r, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3)
{
  uint32_t *t = (uint32_t *)pool_ptr(r->phys) + r->idx * 4, at = r->phys + r->idx * 16;

  t[0] = d0;
  t[1] = d1;
  t[2] = d2;
  __asm__ volatile("" ::: "memory");
  t[3] = (d3 & ~1u) | r->cycle;         /* hand it to the controller last */
  if (++r->idx == 255)
  {
    uint32_t *link = (uint32_t *)pool_ptr(r->phys) + 255 * 4;
    link[3] = (link[3] & ~1u) | r->cycle;
    r->cycle ^= 1;
    r->idx = 0;
  }
  return at;
}

/* ---------------------------------------------------------------- */
/* events                                                           */

static void kbd_queue(struct kbd *k, uint32_t buf)
{
  ring_push(&k->ring, buf, 0, 8, TRB_NORMAL << 10 | 1 << 5 | 1 << 2);   /* IOC ISP */
}

static void kbd_complete(struct kbd *k, uint32_t cc)
{
  uint32_t buf = k->bufs + (k->next % NBUF) * 64;

  if (cc != CC_SUCCESS && cc != CC_SHORT)
  {
    k->halted = 1;                      /* the endpoint stands: xhci_poll starts it again */
    k->errors++;
    return;
  }
  k->errors = 0;
  if (k->kind == HUB)
    k->dev->changed = 1;
  else
  {
    const uint8_t *r = pool_ptr(buf);
    if (k->kind == MOUSE)
      mouse_input(r[0] & 7, (int8_t)r[1], (int8_t)r[2]);
    else
      usbkbd_report(r);
  }
  kbd_queue(k, buf);                    /* give the buffer back */
  k->next++;
  k->hc->db[k->slot] = (uint32_t)k->dci;
}

/* handle every pending event; returns the number handled */
static int events(struct hc *h)
{
  int n = 0;

  for (;;)
  {
    uint32_t *e = (uint32_t *)pool_ptr(h->ev_phys) + h->ev_idx * 4;
    uint32_t type, cc, slot, ep;
    int i;

    if ((e[3] & 1) != h->ev_cycle)
      break;
    type = (e[3] >> 10) & 0x3f;
    cc = e[2] >> 24;
    slot = e[3] >> 24;
    ep = (e[3] >> 16) & 0x1f;
    if (type == EV_COMMAND)
    {
      h->cmd_done = 1;
      h->cmd_cc = (int)cc;
      h->cmd_slot = (int)slot;
    }
    else if (type == EV_PORT)
      h->port_change = 1;
    else if (type == EV_TRANSFER)
    {
      for (i = 0; i < nkbd; i++)
        if (kbds[i].hc == h && kbds[i].slot == (int)slot && kbds[i].dci == (int)ep)
          break;
      if (i < nkbd)
      {
        if (!kbds[i].halted)
          kbd_complete(&kbds[i], cc);
      }
      else if ((int)slot == h->bulk_slot && (int)ep == h->bulk_dci &&
               (e[0] == h->bulk_trb || (cc != CC_SUCCESS && cc != CC_SHORT)))
      {
        h->bulk_done = 1;
        h->bulk_cc = (int)cc;
        h->bulk_left = e[2] & 0xffffff;
      }
      /* a control transfer ends with its status stage, or with an error
         (a short data stage may report itself before that) */
      else if (ep == 1 && (int)slot == h->xfer_slot &&
               (e[0] == h->xfer_trb || (cc != CC_SUCCESS && cc != CC_SHORT)))
      {
        h->xfer_done = 1;
        h->xfer_cc = (int)cc;
        h->xfer_left = e[2] & 0xffffff;
      }
    }
    if (++h->ev_idx == 256)
    {
      h->ev_idx = 0;
      h->ev_cycle ^= 1;
    }
    w64(h->rt, 0x38, (h->ev_phys + h->ev_idx * 16) | 8);   /* ERDP, clear EHB */
    n++;
  }
  return n;
}

static int command(struct hc *h, uint32_t d0, uint32_t d3)
{
  uint32_t i;

  h->cmd_done = 0;
  ring_push(&h->cmd, d0, 0, 0, d3);
  h->db[0] = 0;
  for (i = 0; i < 500000 && !h->cmd_done; i++)   /* 500 ms */
  {
    events(h);
    if (!h->cmd_done)
      udelay(1);
  }
  return h->cmd_done ? h->cmd_cc : -1;
}

/* an endpoint that stopped at an error goes on behind what was queued */
static int ep_restart(struct dev *d, int dci, struct ring *r)
{
  uint32_t id = (uint32_t)dci << 16 | (uint32_t)d->slot << 24;

  command(d->hc, 0, TRB_RESET_EP << 10 | id);
  return command(d->hc, (r->phys + r->idx * 16) | r->cycle, TRB_SET_DEQ << 10 | id) == CC_SUCCESS;
}

/* control transfer on EP0 of a device; data (if any) in the page hc->buf */
static int control(struct dev *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                   uint16_t len)
{
  struct hc *h = d->hc;
  int in = (type & 0x80) != 0;
  uint32_t i, trt = len ? (in ? 3 : 2) : 0;

  h->xfer_done = 0;
  h->xfer_slot = d->slot;
  h->xfer_trb = 0;
  ring_push(&d->ep0, (uint32_t)type | (uint32_t)req << 8 | (uint32_t)value << 16,
            (uint32_t)index | (uint32_t)len << 16, 8, TRB_SETUP << 10 | 1 << 6 | trt << 16);
  if (len)
    ring_push(&d->ep0, h->buf, 0, len, TRB_DATA << 10 | (in ? 1u << 16 : 0));
  h->xfer_trb = ring_push(&d->ep0, 0, 0, 0, TRB_STATUS << 10 | 1 << 5 | (len && in ? 0 : 1u << 16));
  h->db[d->slot] = 1;
  for (i = 0; i < 500000 && !h->xfer_done; i++)
  {
    events(h);
    if (!h->xfer_done)
      udelay(1);
  }
  h->xfer_slot = 0;
  if (!h->xfer_done)
    return -1;
  if (h->xfer_cc == CC_SUCCESS || h->xfer_cc == CC_SHORT)
    return 0;
  ep_restart(d, 1, &d->ep0);            /* a stall: the next transfer must not wait for nothing */
  return h->xfer_cc;
}

/* ---------------------------------------------------------------- */
/* mass storage: sticks and disks ("bulk only" transport, SCSI)     */

/* move `len` bytes; at[] has the address of every 4K of them. 0, or the
   completion code (CC_STALL: the device refuses), or -1: no answer */
static int bulk(struct msc *m, int in, const uint32_t *at, uint32_t len, uint32_t *left)
{
  struct dev *d = m->dev;
  struct hc *h = d->hc;
  struct ring *r = in ? &m->rin : &m->rout;
  int dci = ((in ? m->epin : m->epout) & 0xf) * 2 + (in ? 1 : 0);
  uint32_t off, i, id = (uint32_t)dci << 16 | (uint32_t)d->slot << 24;

  h->bulk_done = 0;
  h->bulk_slot = d->slot;
  h->bulk_dci = dci;
  h->bulk_trb = 0;
  /* a transfer each: on the wire they are one, all but the last full */
  for (off = 0; off < len; off += 4096)
  {
    uint32_t n = len - off < 4096 ? len - off : 4096, last = off + n >= len;
    uint32_t trb = ring_push(r, at[off / 4096], 0, n, TRB_NORMAL << 10 | (last ? 1 << 5 | 1 << 2 : 0));
    if (last)
      h->bulk_trb = trb;
  }
  h->db[d->slot] = (uint32_t)dci;
  for (i = 0; i < 10000000 && !h->bulk_done; i++)       /* ten seconds */
  {
    events(h);
    if (!h->bulk_done)
      udelay(1);
  }
  h->bulk_slot = 0;
  if (!h->bulk_done)
  {
    command(h, 0, TRB_STOP_EP << 10 | id);
    command(h, (r->phys + r->idx * 16) | r->cycle, TRB_SET_DEQ << 10 | id);
    return -1;
  }
  if (h->bulk_cc == CC_SUCCESS || h->bulk_cc == CC_SHORT)
  {
    if (left)
      *left = h->bulk_left;
    return 0;
  }
  ep_restart(d, dci, r);                /* the endpoint stands */
  if (h->bulk_cc == CC_STALL)           /* and the device's: both start anew */
    control(d, 0x02, 1, 0, (uint16_t)(in ? m->epin : m->epout), 0);
  return h->bulk_cc;
}

/* one SCSI command with its data; 0, 1: the device says it failed,
   -1: it did not get through */
static int scsi(struct msc *m, const uint8_t *cb, int cblen, int in, const uint32_t *at, uint32_t len)
{
  uint8_t *p = pool_ptr(m->page), *csw = p + 64;
  uint32_t one, tag = ++m->tag;
  int r, i;

  if (!m->dev)
    return -1;
  memset(p, 0, 31);
  p[0] = 'U'; p[1] = 'S'; p[2] = 'B'; p[3] = 'C';
  p[4] = (uint8_t)tag; p[5] = (uint8_t)(tag >> 8); p[6] = (uint8_t)(tag >> 16); p[7] = (uint8_t)(tag >> 24);
  p[8] = (uint8_t)len; p[9] = (uint8_t)(len >> 8); p[10] = (uint8_t)(len >> 16); p[11] = (uint8_t)(len >> 24);
  p[12] = in ? 0x80 : 0;
  p[14] = (uint8_t)cblen;
  memcpy(p + 15, cb, (size_t)cblen);
  one = m->page;
  if (bulk(m, 0, &one, 31, 0))
    goto reset;
  if (len && (r = bulk(m, in, at, len, 0)) != 0 && r != CC_STALL)
    goto reset;
  one = m->page + 64;
  for (i = 0; i < 2; i++)               /* the status; once more after a refusal */
  {
    memset(csw, 0, 13);
    if ((r = bulk(m, 1, &one, 13, 0)) == 0)
      break;
    if (r != CC_STALL)
      goto reset;
  }
  if (r || csw[0] != 'U' || csw[1] != 'S' || csw[2] != 'B' || csw[3] != 'S' ||
      csw[4] != (uint8_t)tag || csw[5] != (uint8_t)(tag >> 8) || csw[12] > 1)
    goto reset;
  return csw[12];

reset:
  if (m->dev)                           /* "bulk only mass storage reset" */
    control(m->dev, 0x21, 0xff, 0, (uint16_t)m->ifnum, 0);
  return -1;
}

static int msc_sense(struct msc *m)
{
  static const uint8_t cb[6] = { 0x03, 0, 0, 0, 18, 0 };
  uint32_t at = m->page + 128;

  return scsi(m, cb, 6, 1, &at, 18);
}

static int msc_rw(struct disk *k, uint64_t lba, uint32_t n, const uint32_t *pages, int write)
{
  struct msc *m = k->drv;
  uint8_t cb[10] = { 0 };
  int r, try;

  if (!n || n > DISK_MAX_SECTORS || lba + n > k->sectors)
    return 0x04;
  if (!m->dev)
    return 0x80;                        /* pulled */
  cb[0] = write ? 0x2a : 0x28;
  cb[2] = (uint8_t)(lba >> 24); cb[3] = (uint8_t)(lba >> 16); cb[4] = (uint8_t)(lba >> 8); cb[5] = (uint8_t)lba;
  cb[7] = (uint8_t)(n >> 8); cb[8] = (uint8_t)n;
  for (try = 0; try < 3; try++)
  {
    if ((r = scsi(m, cb, 10, !write, pages, n * 512)) == 0)
      return 0;
    if (r > 0)
      msc_sense(m);                     /* why; and it is forgotten */
  }
  kprintf("xhci: %s: %s of %u sectors at %u failed\n", k->model, write ? "write" : "read", n, (uint32_t)lba);
  return write ? 0x03 : 0x10;
}

static int msc_flush(struct disk *k)
{
  static const uint8_t cb[10] = { 0x35 };

  scsi(k->drv, cb, 10, 0, 0, 0);        /* a stick without a cache refuses: as well */
  return 0;
}

/* what the device is, and how large; 1 if it is a disk DOS can use */
static int msc_start(struct msc *m)
{
  static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 }, ready[6] = { 0 }, capacity[10] = { 0x25 };
  uint8_t *b = (uint8_t *)pool_ptr(m->page) + 128;
  uint32_t at = m->page + 128, last, size;
  int i;

  if (scsi(m, inquiry, 6, 1, &at, 36))
    return 0;
  for (i = 0; i < 24; i++)
    m->disk.model[i] = (char)(b[8 + i] >= 32 && b[8 + i] < 127 ? b[8 + i] : ' ');
  for (i = 24; i > 0 && m->disk.model[i - 1] == ' '; i--)
    ;
  m->disk.model[i] = 0;
  if (b[0] & 0x1f)
    return 0;                           /* a CD drive, a card reader's odd end */
  for (i = 0; i < 50 && scsi(m, ready, 6, 0, 0, 0); i++)   /* a stick takes its time; a reader may be empty */
  {
    if (!m->dev || msc_sense(m) < 0)
      return 0;
    udelay(100000);
  }
  if (i == 50 || scsi(m, capacity, 10, 1, &at, 8))
    return 0;
  last = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
  size = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
  if (size != 512 || !last || last == 0xffffffffu)
  {
    kprintf("xhci: %s: blocks of %u bytes, or too large: not used\n", m->disk.model, size);
    return 0;
  }
  m->disk.sectors = (uint64_t)last + 1;
  m->disk.drv = m;
  m->disk.rw = msc_rw;
  m->disk.flush = msc_flush;
  return 1;
}

/* the sticks and disks found at the start become BIOS drives (after the
   machine's own disks) */
void xhci_disks(void)
{
  int i;

  for (i = 0; i < nmsc; i++)
    if (mscs[i].dev && mscs[i].disk.sectors)
      disk_register(&mscs[i].disk);
  booting = 0;
}

/* ---------------------------------------------------------------- */
/* devices                                                          */

static void hub_scan(struct dev *d, int settle);

static uint32_t *ctx(uint32_t page, struct hc *h, int n)
{
  return (uint32_t *)((uint8_t *)pool_ptr(page) + n * h->csz);
}

/* xHCI interval (2^n x 125 us) from bInterval */
static uint32_t ep_interval(uint32_t speed, uint8_t binterval)
{
  uint32_t n = 3, frames = binterval ? binterval : 1;

  if (speed >= 3)                       /* high/super speed: 2^(b-1) */
    return binterval >= 1 && binterval <= 16 ? binterval - 1u : 3;
  while (n < 10 && (1u << (n + 1)) <= frames * 8)
    n++;
  return n;                             /* full/low speed: frames */
}

/* "3", or "3.1.2" for port 2 of the hub at port 1 of the hub at root port 3 */
static const char *where(const struct dev *d)
{
  static char s[20];
  uint32_t v = d->root;
  int n = 0, t;

  for (t = -1; t < d->tier; v = (d->route >> (4 * ++t)) & 15)
  {
    if (t >= 0)
      s[n++] = '.';
    if (v >= 100)
      s[n++] = (char)('0' + v / 100 % 10);
    if (v >= 10)
      s[n++] = (char)('0' + v / 10 % 10);
    s[n++] = (char)('0' + v % 10);
  }
  s[n] = 0;
  return s;
}

static void slot_ctx(const struct dev *d, uint32_t *c, int entries)
{
  c[0] = d->route | d->speed << 20 | (d->hub_ports ? 1u << 26 : 0) | (uint32_t)entries << 27;
  c[1] = d->root << 16 | d->hub_ports << 24;
  c[2] = d->tt | (d->hub_ports && d->speed == 3 ? d->ttt << 16 : 0);
}

static void ep0_ctx(const struct dev *d, uint32_t *c, uint32_t mps)
{
  c[1] = 3u << 1 | 4u << 3 | mps << 16; /* CErr 3, control */
  c[2] = (d->ep0.phys + d->ep0.idx * 16) | d->ep0.cycle;
  c[4] = 8;
}

/* a device is gone (or of no use): its slot, its endpoints, and what was
   behind it if it was a hub */
static void remove_device(struct dev *d)
{
  struct hc *h = d->hc;
  static const uint8_t none[8];
  int i, j;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].slot && devs[i].hc == h && devs[i].parent == (int)(d - devs))
      remove_device(&devs[i]);
  for (i = j = 0; i < nkbd; i++)
  {
    if (kbds[i].dev != d)
    {
      kbds[j++] = kbds[i];
      continue;
    }
    if (kbds[i].kind == KBD)            /* no key stays down */
      usbkbd_report(none);
    else if (kbds[i].kind == MOUSE)
      mouse_input(0, 0, 0);
    page_free(kbds[i].ring.phys);
    page_free(kbds[i].bufs);
  }
  nkbd = j;
  for (i = 0; i < nmsc; i++)            /* a disk: its drive stays, and fails */
    if (mscs[i].dev == d)
    {
      kprintf("xhci: %s: pulled\n", mscs[i].disk.model);
      mscs[i].dev = 0;
      page_free(mscs[i].rin.phys);
      page_free(mscs[i].rout.phys);
    }
  command(h, 0, TRB_DISABLE_SLOT << 10 | (uint32_t)d->slot << 24);
  ((uint32_t *)pool_ptr(h->dcbaa))[d->slot * 2] = 0;
  if (d->out)
    page_free(d->out);
  if (d->ep0.phys)
    page_free(d->ep0.phys);
  d->slot = 0;
}

static struct dev *child(struct hc *h, int parent, uint32_t port)
{
  int i;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].slot && devs[i].hc == h && devs[i].parent == parent && devs[i].port == port)
      return &devs[i];
  return 0;
}

/* a device waits at the default address on `port` of the hub devs[parent]
   (-1: on a root port): give it a slot and an address and look at it */
static void new_device(struct hc *h, int parent, uint32_t port, uint32_t speed)
{
  struct dev *d = 0, *p = parent >= 0 ? &devs[parent] : 0;
  struct { int ifnum, kind, ep, mps, interval; } ifs[MAX_IF];
  uint8_t *b = pool_ptr(h->buf);
  uint32_t *c, mps, cfgval, settle = 0;
  struct kbd *k;
  int slot, cc, off, total, nif = 0, cur = -1, i, n, maxdci = 1, hub = 0;
  int ms_if = -1, ms_in = 0, ms_out = 0, ms_mps = 0;

  for (i = 0; i < MAX_DEV && !d; i++)
    if (!devs[i].slot)
      d = &devs[i];
  if (!d)
    return;
  cc = command(h, 0, TRB_ENABLE_SLOT << 10);
  slot = h->cmd_slot;
  if (cc != CC_SUCCESS || slot <= 0 || slot > (int)h->slots)
    return;
  memset(d, 0, sizeof(*d));
  d->hc = h;
  d->slot = slot;
  d->parent = parent;
  d->port = d->root = port;
  d->speed = speed;
  if (p)
  {
    d->root = p->root;
    d->tier = p->tier + 1;
    d->route = p->route | (port > 15 ? 15 : port) << (4 * p->tier);
    if (speed < 3)                      /* low/full speed below a high speed hub */
      d->tt = p->speed == 3 ? (uint32_t)p->slot | port << 8 : p->tt;
  }
  if (!(d->out = page_alloc()) || !ring_init(&d->ep0))
    goto drop;
  ((uint32_t *)pool_ptr(h->dcbaa))[slot * 2] = d->out;

  /* address the device: slot context and EP0 */
  mps = speed >= 4 ? 512 : speed == 3 ? 64 : 8;
  memset(pool_ptr(h->in), 0, 4096);
  ctx(h->in, h, 0)[1] = 3;              /* add slot, EP0 */
  slot_ctx(d, ctx(h->in, h, 1), 1);
  ep0_ctx(d, ctx(h->in, h, 2), mps);
  if ((cc = command(h, h->in, TRB_ADDRESS << 10 | (uint32_t)slot << 24)) != CC_SUCCESS)
  {
    kprintf("xhci: port %s: address device failed (%d)\n", where(d), cc);
    goto drop;
  }

  /* device descriptor: max packet size of EP0 */
  if (control(d, 0x80, 6, 0x0100, 0, 8))
  {
    kprintf("xhci: port %s: no answer from the device\n", where(d));
    goto drop;
  }
  if (speed < 4 && b[7] && b[7] != mps)
  {
    mps = b[7];
    memset(pool_ptr(h->in), 0, 4096);
    ctx(h->in, h, 0)[1] = 2;            /* evaluate EP0 */
    ep0_ctx(d, ctx(h->in, h, 2), mps);
    command(h, h->in, TRB_EVALUATE << 10 | (uint32_t)slot << 24);
  }

  /* configuration descriptor: HID boot interfaces (keyboard, mouse), hub */
  if (control(d, 0x80, 6, 0x0200, 0, 9))
    goto drop;
  total = b[2] | b[3] << 8;
  if (total > 4096)
    total = 4096;
  if (control(d, 0x80, 6, 0x0200, 0, (uint16_t)total))
    goto drop;
  cfgval = b[5];
  for (off = 0; off + 2 <= total && b[off] >= 2; off += b[off])
  {
    if (b[off + 1] == 4 && off + 9 <= total)            /* interface */
    {
      cur = -1;
      if (b[off + 5] == 9 && !hub)
      {
        hub = 1;
        cur = 0;                        /* nothing else of a hub is of use */
        nif = 1;
        ifs[cur].kind = HUB;
        ifs[cur].ep = 0;
      }
      else if (!hub && nif < MAX_IF && b[off + 5] == 3 && b[off + 6] == 1 &&
               (b[off + 7] == 1 || b[off + 7] == 2))
      {
        cur = nif++;
        ifs[cur].ifnum = b[off + 2];
        ifs[cur].kind = b[off + 7] == 2 ? MOUSE : KBD;
        ifs[cur].ep = 0;
      }
      else if (ms_if < 0 && b[off + 5] == 8 && b[off + 6] == 6 && b[off + 7] == 0x50 && !b[off + 3])
      {
        ms_if = b[off + 2];             /* mass storage, SCSI, bulk only */
        cur = -2;
      }
    }
    else if (b[off + 1] == 5 && off + 7 <= total && cur == -2 && (b[off + 3] & 3) == 2)   /* bulk */
    {
      if ((b[off + 2] & 0x80) && !ms_in)
        ms_in = b[off + 2];
      else if (!(b[off + 2] & 0x80) && !ms_out)
        ms_out = b[off + 2];
      ms_mps = (b[off + 4] | b[off + 5] << 8) & 0x7ff;
    }
    else if (b[off + 1] == 5 && off + 7 <= total && cur >= 0 && !ifs[cur].ep &&
             (b[off + 2] & 0x80) && (b[off + 3] & 3) == 3)       /* interrupt IN */
    {
      ifs[cur].ep = b[off + 2];
      ifs[cur].mps = (b[off + 4] | b[off + 5] << 8) & 0x7ff;
      ifs[cur].interval = b[off + 6];
    }
  }
  for (i = n = 0; i < nif; i++)         /* keep those with an endpoint */
    if (ifs[i].ep)
      ifs[n++] = ifs[i];
  nif = n;
  /* a device of no use keeps its slot: so it is known, and left alone */
  if (hub && (speed >= 4 || d->tier >= MAX_TIER))
  {
    kprintf("xhci: port %s: %s\n", where(d), speed >= 4 ?
            "USB 3 hub, used through its USB 2 half" : "hub too far down, ignored");
    return;
  }
  if (!nif && !hub && ms_if >= 0 && ms_in && ms_out && ms_mps)
  {
    struct msc *m = 0;
    int din = (ms_in & 0xf) * 2 + 1, dout = (ms_out & 0xf) * 2;

    for (i = 0; i < nmsc && !m; i++)    /* a place: a new one, or a pulled disk's at the start */
      if (!mscs[i].dev && booting)
        m = &mscs[i];
    if (!m && nmsc < MAX_MSC && booting)
      m = &mscs[nmsc++];
    if (!m)
    {
      kprintf("xhci: port %s: a disk; it becomes a drive at the next start\n", where(d));
      return;
    }
    if (control(d, 0x00, 9, (uint16_t)cfgval, 0, 0))
      goto drop;
    memset(m, 0, sizeof(*m));
    if (!ring_init(&m->rin))
      goto drop;
    if (!ring_init(&m->rout))
    {
      page_free(m->rin.phys);
      goto drop;
    }
    if (!m->page && !(m->page = page_alloc()))
    {
      page_free(m->rin.phys);
      page_free(m->rout.phys);
      goto drop;
    }
    m->ifnum = ms_if;
    m->epin = ms_in;
    m->epout = ms_out;
    memset(pool_ptr(h->in), 0, 4096);
    ctx(h->in, h, 0)[1] = 1u | 1u << din | 1u << dout;
    c = ctx(h->in, h, din + 1);
    c[1] = 3u << 1 | 6u << 3 | (uint32_t)ms_mps << 16;   /* CErr 3, bulk IN */
    c[2] = m->rin.phys | 1;
    c[4] = 3072;
    c = ctx(h->in, h, dout + 1);
    c[1] = 3u << 1 | 2u << 3 | (uint32_t)ms_mps << 16;   /* bulk OUT */
    c[2] = m->rout.phys | 1;
    c[4] = 3072;
    slot_ctx(d, ctx(h->in, h, 1), din > dout ? din : dout);
    m->dev = d;
    if ((cc = command(h, h->in, TRB_CONFIG_EP << 10 | (uint32_t)slot << 24)) != CC_SUCCESS)
    {
      kprintf("xhci: port %s: configure endpoint failed (%d)\n", where(d), cc);
      goto drop;                        /* (frees the rings: the disk is its device's) */
    }
    if (!msc_start(m))
    {
      kprintf("xhci: port %s: mass storage, not a disk that can be used (%s)\n", where(d), m->disk.model);
      goto drop;
    }
    kprintf("xhci: port %s: disk %s, %u MB (speed %u, slot %d)\n", where(d), m->disk.model,
            (uint32_t)(m->disk.sectors >> 11), speed, slot);
    return;
  }
  if (!nif || nkbd + nif > MAX_KBD)
  {
    kprintf("xhci: port %s: no keyboard or mouse, ignored\n", where(d));
    return;
  }

  if (control(d, 0x00, 9, (uint16_t)cfgval, 0, 0))      /* SET_CONFIGURATION */
    goto drop;
  if (hub)
  {
    if (control(d, 0xa0, 6, 0x2900, 0, 8) || !b[2])     /* hub descriptor */
      goto drop;
    d->hub_ports = b[2] > 15 ? 15 : b[2];
    d->ttt = (b[3] >> 5) & 3;
    settle = b[5] * 2u + 100;           /* power on to power good */
  }
  memset(pool_ptr(h->in), 0, 4096);
  ctx(h->in, h, 0)[1] = 1;
  for (i = 0; i < nif; i++)
  {
    if (ifs[i].kind != HUB)             /* boot protocol, report on change only */
    {
      control(d, 0x21, 0x0b, 0, (uint16_t)ifs[i].ifnum, 0);
      control(d, 0x21, 0x0a, 0, (uint16_t)ifs[i].ifnum, 0);
    }
    k = &kbds[nkbd];
    memset(k, 0, sizeof(*k));
    k->hc = h;
    k->dev = d;
    k->slot = slot;
    k->kind = ifs[i].kind;
    k->ifnum = ifs[i].ifnum;
    if (k->kind == KBD)
      usbkbd_new();
    k->dci = (ifs[i].ep & 0xf) * 2 + 1;
    if (!ring_init(&k->ring))
      goto drop;
    if (!(k->bufs = page_alloc()))
    {
      page_free(k->ring.phys);
      goto drop;
    }
    nkbd++;
    if (k->dci > maxdci)
      maxdci = k->dci;
    ctx(h->in, h, 0)[1] |= 1u << k->dci;
    c = ctx(h->in, h, k->dci + 1);
    c[0] = ep_interval(speed, (uint8_t)ifs[i].interval) << 16;
    c[1] = 3u << 1 | 7u << 3 | (uint32_t)ifs[i].mps << 16;   /* CErr 3, interrupt IN */
    c[2] = k->ring.phys | 1;
    c[4] = 8 | (uint32_t)ifs[i].mps << 16;
  }
  slot_ctx(d, ctx(h->in, h, 1), maxdci);
  if ((cc = command(h, h->in, TRB_CONFIG_EP << 10 | (uint32_t)slot << 24)) != CC_SUCCESS)
  {
    kprintf("xhci: port %s: configure endpoint failed (%d)\n", where(d), cc);
    goto drop;
  }
  for (i = 0; i < nkbd; i++)
  {
    k = &kbds[i];
    if (k->dev != d)
      continue;
    for (off = 0; off < NBUF; off++)
      kbd_queue(k, k->bufs + off * 64);
    h->db[slot] = (uint32_t)k->dci;
    if (hub)
      kprintf("xhci: port %s: hub, %u ports (speed %u, slot %d)\n", where(d), d->hub_ports,
              speed, slot);
    else
      kprintf("xhci: port %s: %s (speed %u, slot %d)\n", where(d),
              k->kind == MOUSE ? "mouse" : "keyboard", speed, slot);
  }
  if (hub)
  {
    for (i = 1; i <= (int)d->hub_ports; i++)
      control(d, 0x23, 3, 8, (uint16_t)i, 0);           /* PORT_POWER */
    udelay(settle * 1000);
    hub_scan(d, 0);
  }
  return;

drop:
  remove_device(d);
}

/* ---------------------------------------------------------------- */
/* ports                                                            */

/* something is connected to a hub's port: reset it, see what it is */
static void hub_port(struct dev *d, uint32_t port)
{
  uint8_t *b = pool_ptr(d->hc->buf);
  uint32_t st = 0;
  int i;

  if (control(d, 0x23, 3, 4, (uint16_t)port, 0))        /* PORT_RESET */
    return;
  for (i = 0; i < 50; i++)
  {
    udelay(10000);
    if (control(d, 0xa3, 0, 0, (uint16_t)port, 4))
      return;
    st = b[0] | b[1] << 8;
    if (!(st & 0x10) && (b[2] & 0x10))
      break;
  }
  control(d, 0x23, 1, 20, (uint16_t)port, 0);           /* clear C_PORT_RESET */
  if (!(st & 1) || !(st & 2))
    return;                             /* gone, or not enabled */
  udelay(20000);                        /* reset recovery */
  new_device(d->hc, (int)(d - devs), port, st & 0x200 ? 2 : st & 0x400 ? 3 : 1);
}

/* look at every port of a hub: devices that went, devices that came */
static void hub_scan(struct dev *d, int settle)
{
  uint8_t *b = pool_ptr(d->hc->buf);
  uint32_t port, st, ch;
  struct dev *c;
  int i;

  for (port = 1; port <= d->hub_ports; port++)
  {
    if (control(d, 0xa3, 0, 0, (uint16_t)port, 4))      /* GET_STATUS */
      continue;
    st = b[0] | b[1] << 8;
    ch = b[2] | b[3] << 8;
    for (i = 0; i < 5; i++)             /* clear C_PORT_CONNECTION .. C_PORT_RESET */
      if (ch & 1u << i)
        control(d, 0x23, 1, (uint16_t)(16 + i), (uint16_t)port, 0);
    c = child(d->hc, (int)(d - devs), port);
    if (c && ((ch & 1) || !(st & 1)))
    {
      kprintf("xhci: port %s: device removed\n", where(c));
      remove_device(c);
      c = 0;
    }
    if (!(st & 1) || c)
      continue;
    if (settle)
    {
      udelay(100000);                   /* the plug's contacts */
      if (control(d, 0xa3, 0, 0, (uint16_t)port, 4) || !(b[0] & 1))
        continue;
      if (b[2] & 1)
        control(d, 0x23, 1, 16, (uint16_t)port, 0);
    }
    hub_port(d, port);
  }
}

static void root_port(struct hc *h, uint32_t port, int settle)
{
  uint32_t ps;

  if (settle)
    udelay(100000);
  ps = r32(h->op, OP_PORTSC(port));
  w32(h->op, OP_PORTSC(port), (ps & PORT_KEEP) | (ps & PORT_CHANGES));
  if (!(ps & PORT_CCS))
    return;
  if (!(ps & PORT_PED))                 /* USB 2 ports need a reset */
  {
    w32(h->op, OP_PORTSC(port), (ps & PORT_KEEP) | PORT_PR);
    if (!wait32(h->op, OP_PORTSC(port), PORT_PRC, PORT_PRC, 500))
      return;
    ps = r32(h->op, OP_PORTSC(port));
    w32(h->op, OP_PORTSC(port), (ps & PORT_KEEP) | (ps & PORT_CHANGES));
    udelay(20000);                      /* reset recovery */
    ps = r32(h->op, OP_PORTSC(port));
    if (!(ps & PORT_PED))
      return;
  }
  new_device(h, -1, port, (ps >> 10) & 0xf);
}

/* the root ports: devices that went, devices that came */
static void root_scan(struct hc *h)
{
  uint32_t port, ps;
  struct dev *c;

  for (port = 1; port <= h->ports; port++)
  {
    ps = r32(h->op, OP_PORTSC(port));
    if (ps == 0xffffffffu)
      return;                           /* the controller is gone */
    if (ps & PORT_CHANGES)
      w32(h->op, OP_PORTSC(port), (ps & PORT_KEEP) | (ps & PORT_CHANGES));
    c = child(h, -1, port);
    if (c && ((ps & PORT_CSC) || !(ps & PORT_CCS)))
    {
      kprintf("xhci: port %s: device removed\n", where(c));
      remove_device(c);
      c = 0;
    }
    if ((ps & PORT_CCS) && (ps & PORT_CSC) && !c)
      root_port(h, port, 1);
  }
}

/* timer tick, INT 16h: reports; ports that changed; endpoints that stopped */
/* the keyboards' lights: SET_REPORT (output) */
int xhci_leds(uint8_t leds)
{
  int i, n = 0, cc;

  for (i = 0; i < nkbd; i++)
    if (kbds[i].kind == KBD)
    {
      *(uint8_t *)pool_ptr(kbds[i].hc->buf) = leds;
      if ((cc = control(kbds[i].dev, 0x21, 9, 0x0200, (uint16_t)kbds[i].ifnum, 1)) != 0)
        kprintf("xhci: port %s: the keyboard's lights are not set (%d)\n", where(kbds[i].dev), cc);
      n++;
    }
  return n;
}

void xhci_poll(void)
{
  static int busy;
  static uint32_t calls;
  int i;

  if (busy)
    return;
  busy = 1;
  calls++;
  for (i = 0; i < nhc; i++)
  {
    struct hc *h = &hcs[i];
    events(h);
    if (h->port_change || !(calls & 63))
    {
      h->port_change = 0;
      root_scan(h);
    }
  }
  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].slot && devs[i].changed)
    {
      devs[i].changed = 0;
      hub_scan(&devs[i], 1);
    }
  for (i = 0; i < nkbd; i++)
  {
    struct kbd *k = &kbds[i];
    int n;

    if (!k->halted)
      continue;
    if (k->errors > 3)                  /* it will not: until the device is plugged in again */
    {
      if (k->errors == 4)
        kprintf("xhci: port %s: endpoint %d fails, given up\n", where(k->dev), k->dci);
      k->errors = 5;
      continue;
    }
    if (!ep_restart(k->dev, k->dci, &k->ring))
    {
      k->errors++;
      continue;
    }
    k->halted = 0;
    k->next = 0;
    for (n = 0; n < NBUF; n++)
      kbd_queue(k, k->bufs + n * 64);
    k->hc->db[k->slot] = (uint32_t)k->dci;
  }
  busy = 0;
}

/* ---------------------------------------------------------------- */
/* controller                                                       */

static void handoff(volatile uint8_t *cap)
{
  uint32_t off = (r32(cap, CAP_HCC1) >> 16) * 4;
  int guard;

  for (guard = 0; off && guard < 32; guard++)
  {
    uint32_t v = r32(cap, (int)off);
    if ((v & 0xff) == 1)                /* USB legacy support */
    {
      w32(cap, (int)off, v | 1u << 24); /* OS owned */
      if (!wait32(cap, (int)off, 1u << 16, 0, 1000))
        kprintf("xhci: firmware does not release the controller\n");
      v = r32(cap, (int)off + 4);       /* no SMIs, clear their status */
      w32(cap, (int)off + 4, (v & ~0xe01fu) | 0xe0000000u);
      return;
    }
    if (!((v >> 8) & 0xff))
      return;
    off += ((v >> 8) & 0xff) * 4;
  }
}

/* Intel chipsets with an EHCI controller beside the xHCI one (7, 8 and 9
   series, 2012-2015) start with the shared ports at the EHCI controller,
   where a keyboard sits behind a hub this monitor has no driver for. The
   ports the firmware allows are switched to this controller. */
static void intel_ports(int bus, int dev, int fn)
{
  uint32_t id = pci_read32(bus, dev, fn, 0), usb3, usb2;

  if (id != 0x1e318086 && id != 0x8c318086 && id != 0x9c318086 &&
      id != 0x8cb18086 && id != 0x9cb18086)
    return;
  usb3 = pci_read32(bus, dev, fn, 0xdc);                /* USB3PRM: ports that may */
  pci_write32(bus, dev, fn, 0xd8, usb3);                /* USB3_PSSEN: SuperSpeed on */
  usb2 = pci_read32(bus, dev, fn, 0xd4);                /* XUSB2PRM */
  pci_write32(bus, dev, fn, 0xd0, usb2);                /* XUSB2PR: USB 2 ports here */
  kprintf("xhci: Intel chipset: ports switched from EHCI to xHCI (%x of %x)\n",
          pci_read32(bus, dev, fn, 0xd0), usb2);
}

static void found(int bus, int dev, int fn)
{
  uint64_t bar = pci_bar(bus, dev, fn, 0x10);
  volatile uint8_t *cap;
  struct hc *h;
  uint32_t hcs1, hcs2, need, sp, i, *erst, *dcbaa;

  if (!bar || nhc == MAX_HC)
    return;
  pci_enable(bus, dev, fn);
  if (!(cap = mmio_map(bar, 0x1000)))
    return;
  hcs1 = r32(cap, CAP_HCS1);
  need = r32(cap, CAP_DBOFF) + 4 * 256;
  if (r32(cap, CAP_RTSOFF) + 0x40 > need)
    need = r32(cap, CAP_RTSOFF) + 0x40;
  if ((r32(cap, CAP_LENGTH) & 0xff) + OP_PORTSC((hcs1 >> 24) + 1) > need)
    need = (r32(cap, CAP_LENGTH) & 0xff) + OP_PORTSC((hcs1 >> 24) + 1);
  if (need > 0x1000 && !(cap = mmio_map(bar, need)))
    return;

  h = &hcs[nhc];
  memset(h, 0, sizeof(*h));
  h->cap = cap;
  h->op = cap + (r32(cap, CAP_LENGTH) & 0xff);
  h->rt = cap + (r32(cap, CAP_RTSOFF) & ~0x1fu);
  h->db = (volatile uint32_t *)(cap + (r32(cap, CAP_DBOFF) & ~3u));
  h->csz = r32(cap, CAP_HCC1) & 4 ? 64 : 32;
  h->ports = hcs1 >> 24;
  h->slots = (hcs1 & 0xff) < MAX_SLOTS ? hcs1 & 0xff : MAX_SLOTS;
  kprintf("xhci: controller %02x:%02x.%x, version %x, %u ports\n", bus, dev, fn,
          r32(cap, CAP_LENGTH) >> 16, h->ports);

  handoff(cap);
  intel_ports(bus, dev, fn);
  w32(h->op, OP_USBCMD, r32(h->op, OP_USBCMD) & ~CMD_RS);
  if (!wait32(h->op, OP_USBSTS, STS_HCH, STS_HCH, 100))
    return;
  w32(h->op, OP_USBCMD, CMD_HCRST);
  if (!wait32(h->op, OP_USBCMD, CMD_HCRST, 0, 1000) ||
      !wait32(h->op, OP_USBSTS, STS_CNR, 0, 1000))
  {
    kprintf("xhci: reset failed\n");
    return;
  }
  w32(h->op, OP_CONFIG, h->slots);

  /* device context array (+ scratchpad buffers), command and event ring */
  if (!(h->dcbaa = page_alloc()) || !ring_init(&h->cmd) || !(h->ev_phys = page_alloc()) ||
      !(h->in = page_alloc()) || !(h->buf = page_alloc()))
    return;
  dcbaa = pool_ptr(h->dcbaa);
  hcs2 = r32(cap, CAP_HCS2);
  sp = (hcs2 >> 27 & 0x1f) | (hcs2 >> 21 & 0x1f) << 5;
  if (sp)
  {
    uint32_t arr = page_alloc(), *a;
    if (!arr || sp > 512)
      return;
    a = pool_ptr(arr);
    for (i = 0; i < sp; i++)
      if (!(a[i * 2] = page_alloc()))
        return;
    dcbaa[0] = arr;
  }
  w64(h->op, OP_DCBAAP, h->dcbaa);
  w64(h->op, OP_CRCR, h->cmd.phys | 1);
  h->ev_cycle = 1;
  erst = (uint32_t *)pool_ptr(h->dcbaa) + 512;      /* upper half of that page */
  erst[0] = h->ev_phys;
  erst[1] = 0;
  erst[2] = 256;
  w32(h->rt, 0x28, 1);                  /* ERSTSZ */
  w64(h->rt, 0x38, h->ev_phys);         /* ERDP */
  w64(h->rt, 0x30, h->dcbaa + 2048);    /* ERSTBA */
  w32(h->op, OP_USBCMD, CMD_RS);
  if (!wait32(h->op, OP_USBSTS, STS_HCH, 0, 100))
    return;
  nhc++;

  /* power the ports, let connections settle, then set up the devices */
  for (i = 1; i <= h->ports; i++)
  {
    uint32_t ps = r32(h->op, OP_PORTSC(i));
    if (!(ps & PORT_PP))
      w32(h->op, OP_PORTSC(i), (ps & PORT_KEEP) | PORT_PP);
  }
  udelay(200000);
  for (i = 1; i <= h->ports; i++)
    root_port(h, i, 0);
  events(h);
  h->port_change = 0;
}

void xhci_init(void)
{
  pci_scan(0x0c0330, found);            /* serial bus, USB, xHCI */
}
