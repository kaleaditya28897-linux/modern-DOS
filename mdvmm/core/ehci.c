/* MDVMM core - USB keyboards and mice on EHCI controllers
 *
 * The USB 2.0 host controller. One with UHCI companions is taken from the
 * firmware and left unconfigured: every port then belongs to a companion
 * and uhci.c serves it. One without companions (Intel's 5 and 6 series
 * chipsets, 2009-2011: each controller has a built-in high speed hub, the
 * machine's sockets are that hub's ports) is driven here: HID boot
 * keyboards and mice on its root ports (high speed devices only: nothing
 * else can be reached there) and behind hubs. Low and full speed devices
 * behind a high speed hub go through the hub's transaction translator,
 * which the controller does itself, told the hub's address and port.
 *
 * Schedules: the periodic one runs every frame a chain of queue heads, one
 * per HID or hub endpoint, each with a ring of transfers of which one is
 * always left inactive: there the controller waits. The asynchronous one
 * has the control queue head and runs only during a control transfer.
 * Polled, like uhci.c; a hub's ports are looked at when its status change
 * endpoint reports, the root ports every few seconds.
 */
#include "core.h"

#define MAX_HC      4
#define MAX_EP      16
#define MAX_DEV     24
#define NTD         8                   /* reports queued per endpoint */
#define RING        (NTD + 1)
#define MAX_DEPTH   5

/* operational registers */
#define USBCMD      0x00
#define USBSTS      0x04
#define USBINTR     0x08
#define CTRLDSSEG   0x10
#define PERIODIC    0x14
#define ASYNC       0x18
#define CONFIGFLAG  0x40
#define PORTSC(n)   (0x44 + (n) * 4)

#define CMD_RS      0x01u
#define CMD_RESET   0x02u
#define CMD_PSE     0x10u
#define CMD_ASE     0x20u
#define STS_HALTED  0x1000u
#define STS_ASS     0x8000u

#define PORT_CCS    0x0001u
#define PORT_CSC    0x0002u
#define PORT_PE     0x0004u
#define PORT_PEC    0x0008u
#define PORT_OCC    0x0020u
#define PORT_PR     0x0100u
#define PORT_PP     0x1000u
#define PORT_W1C    (PORT_CSC | PORT_PEC | PORT_OCC)

#define T_ACTIVE    0x80u
#define T_HALTED    0x40u
#define T_OUT       (0u << 8)
#define T_IN        (1u << 8)
#define T_SETUP     (2u << 8)
#define T_CERR3     (3u << 10)
#define T_DT        (1u << 31)
#define LINK_T      1u
#define LINK_QH     2u

enum { FULL, LOW, HIGH };
enum { KBD, MOUSE, HUB };

struct qtd {                            /* 64 bytes */
  volatile uint32_t next, alt, token, buf[5], bufhi[5];
  uint32_t pad[3];
};

struct qh {                             /* 96 bytes */
  volatile uint32_t link, chars, caps, cur;
  volatile uint32_t next, alt, token, buf[5], bufhi[5];
  uint32_t pad[7];
};

struct ehci {
  volatile uint8_t *op;
  uint32_t frames;                      /* frame list page */
  uint32_t page;                        /* queue heads, control transfers */
  int ports, index;
};

/* layout of ehci.page */
#define QH_ASYNC    0x000               /* head of the asynchronous list */
#define QH_CTRL     0x080
#define QH_PERIODIC 0x100               /* every frame starts here */
#define CTRL_TDS    0x180
#define CTRL_SETUP  0x400
#define CTRL_DATA   0x800
#define CTRL_MAXDATA 1024

/* layout of an endpoint's page */
#define EP_TDS      0x100
#define EP_BUF      0x800

struct edev {                           /* a device with an address */
  struct ehci *hc;
  int addr;                             /* 0: entry not in use */
  int parent, port;                     /* its hub's address (0: the controller) and port */
  int speed, mps, depth;
  int tthub, ttport;                    /* the high speed hub that translates for it, and its port */
  int hub_ports;
  int changed;
};

struct hidep {
  struct ehci *hc;
  int addr, ep, kind, mps, ifnum;
  uint32_t page;                        /* QH at 0, transfers at EP_TDS, buffers at EP_BUF */
  uint32_t token;
  int head, tail;                       /* the next to complete; the inactive one */
  int errors;
};

static struct ehci hcs[MAX_HC];
static struct hidep eps[MAX_EP];
static struct edev devs[MAX_DEV];
static int nhc, nep;

#define MAX_MSC     4

struct emsc {                           /* a stick or disk: two bulk endpoints */
  struct ehci *hc;
  int addr;                             /* 0: entry not in use */
  int ifnum, epin, epout;
  uint32_t page;                        /* queue heads at 0 (in) and 80h (out), transfers at 100h */
  struct usbdisk u;
};

static struct emsc mscs[MAX_MSC];
static int booting = 1;                 /* disks found now become BIOS drives */

#define REG(h, r)   (*(volatile uint32_t *)((h)->op + (r)))

static void mdelay(uint32_t ms)
{
  udelay(ms * 1000);
}

/* what a queue head says of its device */
static void qh_target(struct qh *q, const struct edev *d, int ep, int mps, int control)
{
  q->chars = (uint32_t)d->addr | (uint32_t)(ep & 0xf) << 8 | (uint32_t)d->speed << 12 |
             (control ? 1u << 14 : 0) |                 /* the transfers say the data toggle */
             (uint32_t)mps << 16 |
             (control && d->speed != HIGH ? 1u << 27 : 0);
  q->caps = 1u << 30 | (uint32_t)d->tthub << 16 | (uint32_t)d->ttport << 23;
  if (!control)                         /* microframe 0; split: completes in 2, 3, 4 */
    q->caps |= d->speed != HIGH ? 0x1c01 : 0x01;
}

/* ---------------------------------------------------------------- */
/* control transfers                                                */

static void async(struct ehci *h, int on)
{
  int i;

  if (on)
    REG(h, USBCMD) |= CMD_ASE;
  else
    REG(h, USBCMD) &= ~CMD_ASE;
  for (i = 0; i < 400 && ((REG(h, USBSTS) & STS_ASS) != 0) != (on != 0); i++)
    udelay(50);
}

/* one control transfer; returns the number of data bytes moved, -1 on
   failure */
static int control(const struct edev *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index,
                   uint16_t len, void *data)
{
  struct ehci *h = d->hc;
  uint8_t *page = pool_ptr(h->page);
  struct qh *q = (struct qh *)(page + QH_CTRL);
  struct qtd *td = (struct qtd *)(page + CTRL_TDS), *st;
  uint8_t *setup = page + CTRL_SETUP, *buf = page + CTRL_DATA;
  uint32_t base = h->page;
  int in = type & 0x80, n = 0, i, bad = 0, moved;

  if (len > CTRL_MAXDATA)
    return -1;
  setup[0] = type;
  setup[1] = req;
  setup[2] = (uint8_t)value;
  setup[3] = (uint8_t)(value >> 8);
  setup[4] = (uint8_t)index;
  setup[5] = (uint8_t)(index >> 8);
  setup[6] = (uint8_t)len;
  setup[7] = (uint8_t)(len >> 8);
  if (!in && len)
    memcpy(buf, data, len);

  memset(td, 0, 3 * sizeof(*td));
  td[n].token = T_ACTIVE | T_SETUP | T_CERR3 | 8u << 16;
  td[n].buf[0] = base + CTRL_SETUP;
  n++;
  if (len)
  {
    td[n].token = T_ACTIVE | (in ? T_IN : T_OUT) | T_CERR3 | (uint32_t)len << 16 | T_DT;
    td[n].buf[0] = base + CTRL_DATA;
    n++;
  }
  st = &td[n];                          /* status stage: the other direction, DATA1 */
  td[n].token = T_ACTIVE | (in && len ? T_OUT : T_IN) | T_CERR3 | T_DT;
  n++;
  for (i = 0; i < n; i++)
  {
    td[i].next = i + 1 < n ? base + CTRL_TDS + (uint32_t)(i + 1) * sizeof(*td) : LINK_T;
    td[i].alt = LINK_T;
  }
  if (len && in)                        /* less data than asked for: on to the status stage */
    td[1].alt = base + CTRL_TDS + 2 * sizeof(*td);

  qh_target(q, d, 0, d->mps, 1);
  q->cur = 0;
  q->alt = LINK_T;
  q->token = 0;
  q->next = base + CTRL_TDS;
  async(h, 1);
  for (i = 0; i < 10000; i++)           /* two seconds */
  {
    int k;

    for (k = 0; k < n; k++)
      if (td[k].token & T_HALTED)
        bad = 1;
    if (bad || (q->token & T_HALTED) || !(st->token & T_ACTIVE))
      break;
    udelay(200);
  }
  async(h, 0);
  q->next = LINK_T;
  q->token = 0;
  if (bad || i == 10000 || (st->token & (T_ACTIVE | T_HALTED)))
    return -1;
  moved = len ? (int)len - (int)((td[1].token >> 16) & 0x7fff) : 0;
  if (in && moved > 0)
    memcpy(data, buf, (size_t)moved);
  return moved;
}

/* ---------------------------------------------------------------- */
/* devices                                                          */

static struct qtd *ep_tds(struct hidep *e)
{
  return (struct qtd *)((uint8_t *)pool_ptr(e->page) + EP_TDS);
}

static void ep_arm(struct hidep *e, int i)
{
  struct qtd *td = ep_tds(e);

  td[i].buf[0] = e->page + EP_BUF + (uint32_t)i * 64;
  td[i].token = e->token;
}

/* all transfers anew: the controller is not at this queue head (it is
   new, or halted) */
static void ep_start(struct hidep *e)
{
  struct qh *q = pool_ptr(e->page);
  struct qtd *td = ep_tds(e);
  int i;

  for (i = 0; i < RING; i++)
  {
    td[i].token = 0;
    td[i].next = e->page + EP_TDS + (uint32_t)((i + 1) % RING) * sizeof(*td);
    td[i].alt = LINK_T;
  }
  for (i = 0; i < NTD; i++)
    ep_arm(e, i);
  e->head = 0;
  e->tail = NTD;
  q->cur = 0;
  q->alt = LINK_T;
  q->next = e->page + EP_TDS;
  q->token = 0;                         /* DATA0 */
}

static struct hidep *hid_endpoint(const struct edev *d, int ep, int mps, int kind)
{
  struct ehci *h = d->hc;
  struct hidep *e;
  struct qh *q, *start;

  if (nep == MAX_EP)
    return 0;
  e = &eps[nep];
  memset(e, 0, sizeof(*e));
  if (!(e->page = page_alloc()))
    return 0;
  if (mps > 64)
    mps = 64;
  if (mps < 3 && kind != HUB)
    mps = 3;
  if (mps < 1)
    mps = 1;
  memset(pool_ptr(e->page), 0, 4096);
  q = pool_ptr(e->page);
  e->hc = h;
  e->addr = d->addr;
  e->ep = ep;
  e->kind = kind;
  e->mps = mps;
  e->token = T_ACTIVE | T_IN | T_CERR3 | (uint32_t)mps << 16;
  qh_target(q, d, ep, mps, 0);
  ep_start(e);
  start = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_PERIODIC);
  q->link = start->link;
  start->link = e->page | LINK_QH;
  nep++;
  return e;
}

static void hub_scan(struct edev *d, int settle);
static struct edev *by_addr(struct ehci *h, int addr);

/* ---------------------------------------------------------------- */
/* sticks and disks                                                 */

#define MSC_TDS     0x100
#define MSC_MAXTD   8

static struct qh *msc_qh(struct emsc *m, int in)
{
  return (struct qh *)((uint8_t *)pool_ptr(m->page) + (in ? 0 : 0x80));
}

/* usbmsc.c's way to move bytes: each endpoint has its queue head in the
   asynchronous list (it keeps the data toggle), idle between transfers */
static int msc_bulk(struct usbdisk *u, int in, const uint32_t *at, uint32_t len)
{
  struct emsc *m = u->drv;
  struct ehci *h = m->hc;
  struct qh *q = msc_qh(m, in);
  struct qtd *td = (struct qtd *)((uint8_t *)pool_ptr(m->page) + MSC_TDS);
  struct edev *d = by_addr(h, m->addr);
  uint32_t off, tok = 0;
  int n = 0, i, k, done = 0, bad = 0;

  if (!m->addr || !d || len > MSC_MAXTD * 5 * 4096)
    return -1;
  for (off = 0; off < len; n++)         /* five pages a transfer */
  {
    uint32_t chunk = len - off < 5 * 4096 ? len - off : 5 * 4096;

    memset(&td[n], 0, sizeof(td[n]));
    for (k = 0; k * 4096u < chunk; k++)
      td[n].buf[k] = at[off / 4096 + (uint32_t)k];
    td[n].token = T_ACTIVE | (in ? T_IN : T_OUT) | T_CERR3 | chunk << 16;
    off += chunk;
    td[n].next = off < len ? m->page + MSC_TDS + (uint32_t)(n + 1) * sizeof(*td) : LINK_T;
    td[n].alt = LINK_T;
  }
  q->alt = LINK_T;
  q->next = m->page + MSC_TDS;
  async(h, 1);
  for (i = 0; i < 50000 && !done && !bad; i++)          /* ten seconds */
  {
    for (k = 0; k < n; k++)
    {
      tok = td[k].token;
      if (tok & T_HALTED)
        bad = 1;
      if ((tok & (T_HALTED | T_ACTIVE)) || ((tok >> 16) & 0x7fff))
        break;                          /* an error; not done yet; or less came than asked for */
    }
    if (k == n || (k < n && !(tok & (T_HALTED | T_ACTIVE))))
      done = 1;
    if (!done && !bad)
      udelay(200);
  }
  async(h, 0);
  q->next = LINK_T;
  if (bad && !(tok & 0x38))             /* a stall, no error of the wire: both ends start anew */
  {
    q->token = 0;
    control(d, 0x02, 1, 0, (uint16_t)(in ? m->epin : m->epout), 0, 0);
    return 1;
  }
  q->token &= T_DT;                     /* nothing active, the toggle stays */
  return done && !bad ? 0 : -1;
}

static void msc_reset(struct usbdisk *u)
{
  struct emsc *m = u->drv;
  struct edev *d = by_addr(m->hc, m->addr);

  if (m->addr && d)
    control(d, 0x21, 0xff, 0, (uint16_t)m->ifnum, 0, 0);
}

/* its queue heads out of the asynchronous list (which stands) */
static void msc_remove(struct emsc *m)
{
  struct ehci *h = m->hc;
  int in, i;

  for (in = 0; in < 2; in++)
  {
    uint32_t target = m->page + (in ? 0 : 0x80);
    struct qh *p = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_ASYNC);

    for (i = 0; i < 32; i++)
    {
      uint32_t next = p->link & ~0x1fu;
      if (next == target)
      {
        p->link = msc_qh(m, in)->link;
        break;
      }
      if (next == h->page + QH_ASYNC)
        break;
      p = pool_ptr(next);
    }
  }
  kprintf("ehci: %s: pulled\n", m->u.disk.model);
  m->u.gone = 1;
  m->addr = 0;
  page_free(m->page);
  m->page = 0;
}

static void msc_new(struct edev *d, const char *where, int ifnum, int epin, int epout, int mps)
{
  struct ehci *h = d->hc;
  struct qh *ctrl = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_CTRL);
  struct emsc *m = 0;
  int i, in;

  for (i = 0; i < MAX_MSC && !m; i++)
    if (!mscs[i].addr && !mscs[i].u.disk.sectors)       /* (a pulled disk keeps its place: its drive is there) */
      m = &mscs[i];
  if (!m || !booting)
  {
    kprintf("ehci: %s: a disk; it becomes a drive at the next start\n", where);
    return;
  }
  memset(m, 0, sizeof(*m));
  if (!(m->page = page_alloc()))
    return;
  memset(pool_ptr(m->page), 0, 4096);
  m->hc = h;
  m->addr = d->addr;
  m->ifnum = ifnum;
  m->epin = epin;
  m->epout = epout;
  for (in = 0; in < 2; in++)
  {
    struct qh *q = msc_qh(m, in);

    q->chars = (uint32_t)d->addr | (uint32_t)((in ? epin : epout) & 0xf) << 8 | (uint32_t)d->speed << 12 |
               (uint32_t)mps << 16;
    q->caps = 1u << 30 | (uint32_t)d->tthub << 16 | (uint32_t)d->ttport << 23;
    q->next = q->alt = LINK_T;
    q->link = ctrl->link;               /* (the list stands between transfers) */
    ctrl->link = (m->page + (in ? 0 : 0x80)) | LINK_QH;
  }
  m->u.drv = m;
  m->u.bulk = msc_bulk;
  m->u.reset = msc_reset;
  if (!usbdisk_start(&m->u))
  {
    kprintf("ehci: %s: mass storage, not a disk that can be used (%s)\n", where, m->u.disk.model);
    msc_remove(m);
    m->u.disk.sectors = 0;
    return;
  }
  kprintf("ehci: %s: disk %s, %u MB\n", where, m->u.disk.model, (uint32_t)(m->u.disk.sectors >> 11));
  disk_register(&m->u.disk);
}

static struct edev *find(struct ehci *h, int parent, int port)
{
  int i;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr && devs[i].hc == h && devs[i].parent == parent && devs[i].port == port)
      return &devs[i];
  return 0;
}

static struct edev *by_addr(struct ehci *h, int addr)
{
  int i;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr == addr && devs[i].hc == h)
      return &devs[i];
  return 0;
}

/* a device is gone: its endpoints leave the schedule; what was behind a
   hub goes with it */
static void remove_device(struct edev *d)
{
  struct ehci *h = d->hc;
  static const uint8_t none[8];
  int i, j, k;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr && devs[i].hc == h && devs[i].parent == d->addr)
      remove_device(&devs[i]);
  for (i = j = 0; i < nep; i++)
  {
    struct qh *q = pool_ptr(eps[i].page), *prev;

    if (eps[i].hc != h || eps[i].addr != d->addr)
    {
      eps[j++] = eps[i];
      continue;
    }
    prev = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_PERIODIC);
    for (k = 0; k < nep; k++)           /* the queue head that points to this one */
      if (eps[k].hc == h && ((struct qh *)pool_ptr(eps[k].page))->link == (eps[i].page | LINK_QH))
        prev = pool_ptr(eps[k].page);
    if (prev->link == (eps[i].page | LINK_QH))
      prev->link = q->link;
    mdelay(3);                          /* the controller may still be in it */
    if (eps[i].kind == KBD)             /* no key stays down */
      usbkbd_report(none);
    else if (eps[i].kind == MOUSE)
      mouse_input(0, 0, 0);
    page_free(eps[i].page);
  }
  nep = j;
  for (i = 0; i < MAX_MSC; i++)         /* a disk: its drive stays, and fails */
    if (mscs[i].addr == d->addr && mscs[i].hc == h)
      msc_remove(&mscs[i]);
  d->addr = 0;
}

static const char *speed_name(int speed)
{
  return speed == HIGH ? "high speed" : speed == LOW ? "low speed" : "full speed";
}

/* a device answers at address 0 on `port` of the hub `parent` (0: on the
   controller's): give it an address and look at it */
static void new_device(struct ehci *h, int speed, const char *where, struct edev *parent, int port)
{
  uint8_t d[18], cfg[256];
  int addr, total, off, n, cur = -1, nif = 0, i, is_hub = 0, hub_ep = 0, hub_mps = 1;
  int ms_if = -1, ms_in = 0, ms_out = 0, ms_mps = 0;
  struct { int ifnum, ep, mps, mouse; } ifs[2];
  struct edev *u = 0, t;

  for (i = 0; i < MAX_DEV && !u; i++)
    if (!devs[i].addr)
      u = &devs[i];
  for (addr = 1; addr < 128; addr++)    /* the lowest address not in use here */
    if (!by_addr(h, addr))
      break;
  if (!u || addr == 128)
    return;
  memset(&t, 0, sizeof(t));
  t.hc = h;
  t.parent = parent ? parent->addr : 0;
  t.port = port;
  t.speed = speed;
  t.depth = parent ? parent->depth + 1 : 0;
  t.mps = speed == HIGH ? 64 : 8;
  if (speed != HIGH && parent)          /* who translates: the nearest high speed hub */
  {
    t.tthub = parent->speed == HIGH ? parent->addr : parent->tthub;
    t.ttport = parent->speed == HIGH ? port : parent->ttport;
  }
  if (control(&t, 0x80, 6, 0x0100, 0, 8, d) < 8)
  {
    kprintf("ehci: %s: no answer from the device\n", where);
    return;
  }
  if (speed != HIGH && (d[7] == 16 || d[7] == 32 || d[7] == 64))
    t.mps = d[7];
  if (control(&t, 0x00, 5, (uint16_t)addr, 0, 0, 0) < 0)
  {
    kprintf("ehci: %s: cannot set the address\n", where);
    return;
  }
  mdelay(10);
  t.addr = addr;
  if (control(&t, 0x80, 6, 0x0100, 0, 18, d) < 18 || control(&t, 0x80, 6, 0x0200, 0, 9, cfg) < 9)
  {
    kprintf("ehci: %s: cannot read the descriptors\n", where);
    return;
  }
  total = cfg[2] | cfg[3] << 8;
  if (total > (int)sizeof(cfg))
    total = sizeof(cfg);
  n = control(&t, 0x80, 6, 0x0200, 0, (uint16_t)total, cfg);
  if (n < 9)
    return;
  total = n;
  is_hub = d[4] == 9;
  for (off = 0; off + 2 <= total && cfg[off] >= 2; off += cfg[off])
  {
    if (cfg[off + 1] == 4 && off + 9 <= total)          /* interface */
    {
      cur = -1;
      if (cfg[off + 5] == 9)
      {
        if (cfg[off + 3])
          continue;                     /* another setting of the hub's interface */
        is_hub = 1;
        cur = -2;                       /* its endpoint is the hub's */
      }
      else if (nif < 2 && cfg[off + 5] == 3 && cfg[off + 6] == 1 &&
          (cfg[off + 7] == 1 || cfg[off + 7] == 2))     /* HID boot keyboard / mouse */
      {
        cur = nif++;
        ifs[cur].ifnum = cfg[off + 2];
        ifs[cur].mouse = cfg[off + 7] == 2;
        ifs[cur].ep = 0;
      }
      else if (ms_if < 0 && cfg[off + 5] == 8 && cfg[off + 6] == 6 && cfg[off + 7] == 0x50 && !cfg[off + 3])
      {
        ms_if = cfg[off + 2];           /* mass storage, SCSI, bulk only */
        cur = -3;
      }
    }
    else if (cfg[off + 1] == 5 && off + 7 <= total && cur == -3 && (cfg[off + 3] & 3) == 2)   /* bulk */
    {
      if ((cfg[off + 2] & 0x80) && !ms_in)
        ms_in = cfg[off + 2];
      else if (!(cfg[off + 2] & 0x80) && !ms_out)
        ms_out = cfg[off + 2];
      ms_mps = (cfg[off + 4] | cfg[off + 5] << 8) & 0x7ff;
    }
    else if (cfg[off + 1] == 5 && off + 7 <= total && (cfg[off + 2] & 0x80) &&
             (cfg[off + 3] & 3) == 3)                   /* interrupt IN */
    {
      if (cur == -2 && !hub_ep)
      {
        hub_ep = cfg[off + 2];
        hub_mps = (cfg[off + 4] | cfg[off + 5] << 8) & 0x7ff;
      }
      else if (cur >= 0 && !ifs[cur].ep)
      {
        ifs[cur].ep = cfg[off + 2];
        ifs[cur].mps = (cfg[off + 4] | cfg[off + 5] << 8) & 0x7ff;
      }
    }
  }
  kprintf("ehci: %s: device %04x:%04x, address %d, %s\n", where, d[8] | d[9] << 8,
          d[10] | d[11] << 8, addr, speed_name(speed));
  /* from here on the device is known, of use or not: it is left alone
     until it is pulled */
  *u = t;
  if (control(u, 0x00, 9, cfg[5], 0, 0, 0) < 0)         /* SET_CONFIGURATION */
    return;
  if (!is_hub && !nif && ms_if >= 0 && ms_in && ms_out && ms_mps)
  {
    msc_new(u, where, ms_if, ms_in, ms_out, ms_mps);
    return;
  }
  if (is_hub)
  {
    uint8_t hd[16];
    int p;

    if (u->depth >= MAX_DEPTH || control(u, 0xa0, 6, 0x2900, 0, 8, hd) < 7)
      return;
    u->hub_ports = hd[2] > 15 ? 15 : hd[2];
    kprintf("ehci: hub at address %d, %d ports\n", addr, u->hub_ports);
    for (p = 1; p <= u->hub_ports; p++)
      control(u, 0x23, 3, 8, (uint16_t)p, 0, 0);        /* PORT_POWER */
    mdelay(hd[5] * 2u + 100);
    hub_scan(u, 0);
    if (hub_ep)                         /* changes from now on */
      hid_endpoint(u, hub_ep, hub_mps, HUB);
    return;
  }
  for (i = 0; i < nif; i++)
  {
    if (!ifs[i].ep)
      continue;
    control(u, 0x21, 0x0b, 0, (uint16_t)ifs[i].ifnum, 0, 0);      /* boot protocol */
    control(u, 0x21, 0x0a, 0, (uint16_t)ifs[i].ifnum, 0, 0);      /* SET_IDLE: on change */
    {
      struct hidep *e = hid_endpoint(u, ifs[i].ep, ifs[i].mps, ifs[i].mouse ? MOUSE : KBD);
      if (e)
      {
        e->ifnum = ifs[i].ifnum;
        usbkbd_new();
      }
    }
    kprintf("ehci: %s: %s\n", where, ifs[i].mouse ? "mouse" : "keyboard");
  }
}

static void hub_where(char *where, int addr, int p)
{
  where[0] = 'h'; where[1] = 'u'; where[2] = 'b'; where[3] = ' ';
  where[4] = (char)('0' + addr / 10 % 10); where[5] = (char)('0' + addr % 10);
  where[6] = ' '; where[7] = 'p'; where[8] = 'o'; where[9] = 'r'; where[10] = 't'; where[11] = ' ';
  where[12] = (char)('0' + p / 10); where[13] = (char)('0' + p % 10); where[14] = 0;
}

/* a hub: look at every port; devices that went, devices that came (those
   are reset and looked at) */
static void hub_scan(struct edev *u, int settle)
{
  struct ehci *h = u->hc;
  int addr = u->addr, p, i;
  uint8_t st[4];
  char where[24];
  struct edev *c;

  for (p = 1; p <= u->hub_ports; p++)
  {
    if (control(u, 0xa3, 0, 0, (uint16_t)p, 4, st) < 4)
      continue;
    for (i = 0; i < 5; i++)             /* clear C_PORT_CONNECTION .. C_PORT_RESET */
      if (st[2] & 1 << i)
        control(u, 0x23, 1, (uint16_t)(16 + i), (uint16_t)p, 0, 0);
    hub_where(where, addr, p);
    c = find(h, addr, p);
    if (c && ((st[2] & 1) || !(st[0] & 1)))
    {
      kprintf("ehci: %s: device removed\n", where);
      remove_device(c);
      c = 0;
    }
    if (!(st[0] & 1) || c)
      continue;                         /* nothing connected, or known */
    if (settle)
    {
      mdelay(100);                      /* the plug's contacts */
      if (control(u, 0xa3, 0, 0, (uint16_t)p, 4, st) < 4 || !(st[0] & 1))
        continue;
      if (st[2] & 1)
        control(u, 0x23, 1, 16, (uint16_t)p, 0, 0);
    }
    control(u, 0x23, 3, 4, (uint16_t)p, 0, 0);          /* PORT_RESET */
    for (i = 0; i < 50; i++)
    {
      mdelay(10);
      if (control(u, 0xa3, 0, 0, (uint16_t)p, 4, st) == 4 && !(st[0] & 0x10) && (st[2] & 0x10))
        break;
    }
    control(u, 0x23, 1, 20, (uint16_t)p, 0, 0);         /* clear C_PORT_RESET */
    control(u, 0x23, 1, 16, (uint16_t)p, 0, 0);         /* clear C_PORT_CONNECTION */
    if (!(st[0] & 2))
      continue;                         /* not enabled */
    mdelay(20);
    /* port status bits 9 and 10: low speed, high speed */
    new_device(h, st[1] & 4 ? HIGH : st[1] & 2 ? LOW : FULL, where, u, p);
  }
}

/* ---------------------------------------------------------------- */
/* controllers                                                      */

static void root_port(struct ehci *h, int n)
{
  char where[] = "controller 0 port 00";
  uint32_t v = REG(h, PORTSC(n));
  int i;

  if (!(v & PORT_CCS))
    return;
  where[11] = (char)('0' + h->index);
  where[18] = (char)('0' + (n + 1) / 10);
  where[19] = (char)('0' + (n + 1) % 10);
  REG(h, PORTSC(n)) = (v & ~(PORT_W1C | PORT_PE)) | PORT_PR;
  mdelay(50);
  REG(h, PORTSC(n)) = REG(h, PORTSC(n)) & ~(PORT_W1C | PORT_PR);
  for (i = 0; i < 20 && (REG(h, PORTSC(n)) & PORT_PR); i++)
    mdelay(1);
  mdelay(2);
  v = REG(h, PORTSC(n));
  REG(h, PORTSC(n)) = (v & ~PORT_W1C) | PORT_CSC | PORT_PEC;
  if (!(v & PORT_PE))
  {
    /* a low or full speed device: only a companion controller could talk
       to it, and there is none */
    kprintf("ehci: %s: not a high speed device (status %08x): out of reach here\n", where, v);
    return;
  }
  mdelay(20);
  new_device(h, HIGH, where, 0, n + 1);
}

static void ehci_found(int bus, int dev, int fn)
{
  volatile uint8_t *cap;
  struct ehci *h, tmp;
  struct qh *q;
  uint32_t hcs_params, hcc, eecp, *frames;
  int i;

  pci_enable(bus, dev, fn);
  cap = mmio_map(pci_bar(bus, dev, fn, 0x10), 0x400);
  if (!cap)
    return;
  hcs_params = *(volatile uint32_t *)(cap + 4);
  hcc = *(volatile uint32_t *)(cap + 8);
  for (eecp = (hcc >> 8) & 0xff; eecp >= 0x40; eecp = (pci_read32(bus, dev, fn, (int)eecp) >> 8) & 0xff)
  {
    uint32_t v = pci_read32(bus, dev, fn, (int)eecp);
    if ((v & 0xff) != 1)
      continue;                         /* not the legacy support capability */
    pci_write32(bus, dev, fn, (int)eecp, v | 1u << 24);          /* OS owns it */
    for (i = 0; i < 100 && (pci_read32(bus, dev, fn, (int)eecp) & (1u << 16)); i++)
      mdelay(10);
    pci_write32(bus, dev, fn, (int)eecp + 4, 0);                  /* no SMIs */
    break;
  }
  h = &tmp;
  memset(h, 0, sizeof(*h));
  h->op = cap + cap[0];
  REG(h, USBCMD) &= ~CMD_RS;                                      /* stop */
  for (i = 0; i < 50 && !(REG(h, USBSTS) & STS_HALTED); i++)
    mdelay(1);
  REG(h, USBCMD) = CMD_RESET;
  for (i = 0; i < 100 && (REG(h, USBCMD) & CMD_RESET); i++)
    mdelay(1);
  REG(h, USBINTR) = 0;                                            /* polled */
  if ((hcs_params >> 12) & 0xf)
  {
    REG(h, CONFIGFLAG) = 0;             /* every port to its companion (uhci.c, ohci.c) */
    kprintf("ehci: controller at %02x:%02x.%x left to its companions\n", bus, dev, fn);
    return;
  }
  if (nhc == MAX_HC || !(h->frames = page_alloc()) || !(h->page = page_alloc()))
    return;
  h->ports = (int)(hcs_params & 0xf);
  h->index = nhc;
  memset(pool_ptr(h->page), 0, 4096);

  q = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_ASYNC);     /* head: nothing to do */
  q->link = (h->page + QH_CTRL) | LINK_QH;
  q->chars = 1u << 15;
  q->next = q->alt = LINK_T;
  q->token = T_HALTED;
  q = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_CTRL);
  q->link = (h->page + QH_ASYNC) | LINK_QH;
  q->next = q->alt = LINK_T;
  q = (struct qh *)((uint8_t *)pool_ptr(h->page) + QH_PERIODIC);
  q->link = LINK_T;
  q->caps = 1u << 30 | 0x01;
  q->next = q->alt = LINK_T;
  q->token = T_HALTED;
  frames = pool_ptr(h->frames);
  for (i = 0; i < 1024; i++)
    frames[i] = (h->page + QH_PERIODIC) | LINK_QH;

  if (hcc & 1)
    REG(h, CTRLDSSEG) = 0;              /* 64-bit addresses: the upper half */
  REG(h, PERIODIC) = h->frames;
  REG(h, ASYNC) = h->page + QH_ASYNC;
  REG(h, USBSTS) = 0x3f;
  REG(h, USBCMD) = CMD_RS | CMD_PSE | 8u << 16;
  REG(h, CONFIGFLAG) = 1;               /* the ports are this controller's */
  for (i = 0; i < h->ports; i++)        /* power, where it is switched */
    if (!(REG(h, PORTSC(i)) & PORT_PP))
      REG(h, PORTSC(i)) = (REG(h, PORTSC(i)) & ~PORT_W1C) | PORT_PP;
  mdelay(100);
  hcs[nhc] = *h;
  h = &hcs[nhc++];
  kprintf("ehci: controller %d at %02x:%02x.%x, %d ports, no companions\n", h->index, bus, dev, fn,
          h->ports);
  for (i = 0; i < h->ports; i++)
    root_port(h, i);
}

void ehci_init(void)
{
  pci_scan(0x0c0320, ehci_found);
  booting = 0;
}

/* an endpoint's queue head has halted (a stall, three errors in a row):
   start it again, a few times */
static void ep_restart(struct hidep *e)
{
  struct edev *d = by_addr(e->hc, e->addr);

  if (++e->errors > 3 || !d)
  {
    if (e->errors == 4)
      kprintf("ehci: address %d endpoint %02x: given up after errors\n", e->addr, e->ep);
    e->errors = 5;
    return;
  }
  control(d, 0x02, 1, 0, (uint16_t)e->ep, 0, 0);        /* CLEAR_FEATURE(ENDPOINT_HALT): DATA0 again */
  ep_start(e);
}

/* the keyboards' lights: SET_REPORT (output) */
int ehci_leds(uint8_t leds)
{
  int i, n = 0;

  for (i = 0; i < nep; i++)
  {
    struct edev *d = by_addr(eps[i].hc, eps[i].addr);

    if (eps[i].kind != KBD || !d)
      continue;
    if (control(d, 0x21, 9, 0x0200, (uint16_t)eps[i].ifnum, 1, &leds) < 0)
      kprintf("ehci: address %d: the keyboard's lights are not set\n", eps[i].addr);
    n++;
  }
  return n;
}

/* timer tick: collect the reports; ports that changed */
void ehci_poll(void)
{
  static int busy;
  static uint32_t calls;
  int i, p;

  if (busy || !nhc)
    return;
  busy = 1;
  for (i = 0; i < nep; i++)
  {
    struct hidep *e = &eps[i];
    struct qtd *td = ep_tds(e);

    while (e->errors < 5 && e->head != e->tail)
    {
      uint32_t tok = td[e->head].token;
      const uint8_t *r = (uint8_t *)pool_ptr(e->page) + EP_BUF + e->head * 64;
      int len = e->mps - (int)((tok >> 16) & 0x7fff);

      if (tok & T_ACTIVE)
        break;
      if (tok & T_HALTED)
      {
        ep_restart(e);
        break;
      }
      e->errors = 0;
      if (e->kind == MOUSE && len >= 3)
        mouse_input(r[0] & 7, (int8_t)r[1], (int8_t)r[2]);
      else if (e->kind == KBD && len >= 8)
        usbkbd_report(r);
      else if (e->kind == HUB)
      {
        struct edev *d = by_addr(e->hc, e->addr);
        if (d)
          d->changed = 1;
      }
      /* this one becomes the inactive one, the inactive one goes */
      td[e->head].token = 0;
      ep_arm(e, e->tail);
      e->tail = e->head;
      e->head = (e->head + 1) % RING;
    }
  }
  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr && devs[i].changed)
    {
      devs[i].changed = 0;
      hub_scan(&devs[i], 1);
    }
  if (!(++calls & 63))                  /* the root ports, every few seconds */
    for (i = 0; i < nhc; i++)
      for (p = 0; p < hcs[i].ports; p++)
      {
        uint32_t v = REG(&hcs[i], PORTSC(p));
        struct edev *c = find(&hcs[i], 0, p + 1);

        if (v == 0xffffffffu || !(v & (PORT_CSC | PORT_PEC)))
          continue;
        REG(&hcs[i], PORTSC(p)) = (v & ~PORT_W1C) | PORT_CSC | PORT_PEC;
        if (c && ((v & PORT_CSC) || !(v & PORT_CCS)))
        {
          kprintf("ehci: controller %d port %d%d: device removed\n", i, (p + 1) / 10, (p + 1) % 10);
          remove_device(c);
          c = 0;
        }
        if ((v & PORT_CCS) && (v & PORT_CSC) && !c)
        {
          mdelay(100);                  /* the plug's contacts */
          root_port(&hcs[i], p);
        }
      }
  busy = 0;
}
