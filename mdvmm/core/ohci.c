/* MDVMM core - USB keyboards and mice on OHCI controllers
 *
 * The other USB 1.1 host controller (boards without Intel's or VIA's
 * UHCI: AMD, NVIDIA, SiS chipsets, add-in cards), alone or as the
 * companion of an EHCI controller, which ehci.c then leaves unconfigured.
 * Polled; HID boot keyboards and mice on its root ports and behind hubs,
 * as uhci.c has them.
 *
 * Lists: every frame runs the periodic list, a chain of endpoint
 * descriptors behind one that is always skipped, one per HID or hub
 * endpoint; each has a ring of transfers of which one is the empty tail.
 * The control list has one endpoint descriptor, skipped but during a
 * control transfer. The controller chains what it has done into a queue
 * of its own, through the transfers' link field: that queue is never
 * read, a transfer is done when its condition code says so.
 */
#include "core.h"

#define MAX_HC      8
#define MAX_EP      16                  /* HID and hub endpoints, all controllers */
#define MAX_DEV     24                  /* devices, all controllers */
#define NTD         8                   /* reports queued per endpoint */
#define RING        (NTD + 1)
#define MAX_DEPTH   4                   /* hubs behind hubs */

/* registers */
#define CONTROL     0x04
#define CMDSTATUS   0x08
#define INTSTATUS   0x0c
#define INTDISABLE  0x14
#define HCCA        0x18
#define CTRLHEAD    0x20
#define CTRLCUR     0x24
#define BULKHEAD    0x28
#define FMINTERVAL  0x34
#define PERIODSTART 0x40
#define RHDESCA     0x48
#define RHSTATUS    0x50
#define RHPORT(n)   (0x54 + (n) * 4)

#define CTL_PLE     0x04u
#define CTL_CLE     0x10u
#define CTL_OPER    0x80u               /* functional state: operational */
#define CTL_FS      0xc0u
#define CTL_IR      0x100u              /* the firmware's (SMM) */
#define CMD_HCR     0x01u
#define CMD_CLF     0x02u
#define CMD_OCR     0x08u

#define PORT_CCS    0x00001u
#define PORT_PES    0x00002u
#define PORT_PRS    0x00010u            /* write: reset */
#define PORT_PPS    0x00100u            /* write: power */
#define PORT_LSDA   0x00200u
#define PORT_CSC    0x10000u
#define PORT_PESC   0x20000u
#define PORT_PRSC   0x100000u
#define PORT_CHANGES 0x1f0000u

/* endpoint descriptor */
#define ED_IN       (2u << 11)
#define ED_LS       (1u << 13)
#define ED_SKIP     (1u << 14)
#define ED_HALTED   1u                  /* in the head pointer */

/* transfer descriptor */
#define TD_R        (1u << 18)          /* less data than asked for is no error */
#define TD_SETUP    (0u << 19)
#define TD_OUT      (1u << 19)
#define TD_IN       (2u << 19)
#define TD_NOINT    (7u << 21)
#define TD_DATA0    (2u << 24)
#define TD_DATA1    (3u << 24)
#define TD_NEW      (0xfu << 28)        /* condition code: not looked at yet */
#define TD_CC(t)    ((t) >> 28)

struct ed {
  volatile uint32_t flags, tail, head, next;
};

struct td {
  volatile uint32_t flags, cbp, next, be;
};

struct ohci {
  volatile uint8_t *reg;
  uint32_t page;                        /* communication area, descriptors, control data */
  int ports, index;
};

/* layout of ohci.page */
#define ED_PERIODIC 0x100               /* every frame starts here */
#define ED_CTRL     0x110
#define CTRL_TDS    0x140
#define CTRL_SETUP  0x200
#define CTRL_DATA   0x800
#define CTRL_MAXDATA 1024

/* layout of an endpoint's page */
#define EP_TDS      0x40
#define EP_BUF      0x800

enum { KBD, MOUSE, HUB };

struct odev {                           /* a device with an address */
  struct ohci *hc;
  int addr;                             /* 0: entry not in use */
  int parent, port;                     /* its hub's address (0: the controller) and port */
  int ls, mps, depth;
  int hub_ports;
  int changed;
};

struct hidep {
  struct ohci *hc;
  int addr, ep, kind, ifnum, ls, ep0mps, mps;
  uint32_t page;                        /* descriptor at 0, transfers at EP_TDS, buffers at EP_BUF */
  int head, tail;                       /* the next to complete; the empty one */
  int errors;
};

static struct ohci hcs[MAX_HC];
static struct hidep eps[MAX_EP];
static struct odev devs[MAX_DEV];
static int nhc, nep;

#define REG(h, r)   (*(volatile uint32_t *)((h)->reg + (r)))

static void mdelay(uint32_t ms)
{
  udelay(ms * 1000);
}

/* ---------------------------------------------------------------- */
/* control transfers                                                */

/* one control transfer on device `addr` (0: the default address);
   returns the number of data bytes moved, -1 on failure */
static int control(struct ohci *h, int addr, int ls, int mps, uint8_t type, uint8_t req,
                   uint16_t value, uint16_t index, uint16_t len, void *data)
{
  uint8_t *page = pool_ptr(h->page);
  struct ed *ed = (struct ed *)(page + ED_CTRL);
  struct td *td = (struct td *)(page + CTRL_TDS);
  uint8_t *setup = page + CTRL_SETUP, *buf = page + CTRL_DATA;
  uint32_t base = h->page;
  int in = type & 0x80, n = 0, i, moved = 0, ok = 0;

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

  td[n].flags = TD_NEW | TD_NOINT | TD_SETUP | TD_DATA0;
  td[n].cbp = base + CTRL_SETUP;
  td[n].be = base + CTRL_SETUP + 7;
  n++;
  if (len)                              /* the controller cuts it into packets */
  {
    td[n].flags = TD_NEW | TD_NOINT | (in ? TD_IN : TD_OUT) | TD_DATA1 | TD_R;
    td[n].cbp = base + CTRL_DATA;
    td[n].be = base + CTRL_DATA + len - 1;
    n++;
  }
  td[n].flags = TD_NEW | TD_NOINT | (in && len ? TD_OUT : TD_IN) | TD_DATA1;   /* status stage */
  td[n].cbp = 0;
  td[n].be = 0;
  n++;
  for (i = 0; i < n; i++)
    td[i].next = base + CTRL_TDS + (uint32_t)(i + 1) * sizeof(*td);
  td[n].flags = td[n].cbp = td[n].next = td[n].be = 0;  /* the empty tail */
  ed->tail = base + CTRL_TDS + (uint32_t)n * sizeof(*td);
  ed->head = base + CTRL_TDS;
  ed->flags = (uint32_t)addr | (ls ? ED_LS : 0) | (uint32_t)mps << 16;
  REG(h, CMDSTATUS) = CMD_CLF;

  for (i = 0; i < 20000; i++)           /* two seconds */
  {
    if (ed->head & ED_HALTED)
      break;
    if (TD_CC(td[n - 1].flags) != 0xf)
    {
      ok = TD_CC(td[n - 1].flags) == 0;
      break;
    }
    udelay(100);
  }
  ed->flags |= ED_SKIP;
  mdelay(2);                            /* the controller may still be in it */
  if (!ok)
    return -1;
  if (len)
    moved = td[1].cbp ? (int)(td[1].cbp - (base + CTRL_DATA)) : (int)len;
  if (in && moved > 0)
    memcpy(data, buf, (size_t)moved);
  return moved;
}

/* ---------------------------------------------------------------- */
/* devices                                                          */

static struct td *ep_tds(struct hidep *e)
{
  return (struct td *)((uint8_t *)pool_ptr(e->page) + EP_TDS);
}

static uint32_t ep_td_phys(struct hidep *e, int i)
{
  return e->page + EP_TDS + (uint32_t)i * sizeof(struct td);
}

static void ep_arm(struct hidep *e, int i)
{
  struct td *td = ep_tds(e);

  td[i].cbp = e->page + EP_BUF + (uint32_t)i * 64;
  td[i].be = td[i].cbp + (uint32_t)e->mps - 1;
  td[i].next = ep_td_phys(e, (i + 1) % RING);
  td[i].flags = TD_NEW | TD_NOINT | TD_IN | TD_R;       /* the data toggle is the endpoint's */
}

/* all transfers anew: the controller is not at this endpoint (it is new,
   or skipped) */
static void ep_start(struct hidep *e)
{
  struct ed *ed = pool_ptr(e->page);
  int i;

  for (i = 0; i < NTD; i++)
    ep_arm(e, i);
  e->head = 0;
  e->tail = NTD;
  ed->tail = ep_td_phys(e, NTD);
  ed->head = ep_td_phys(e, 0);          /* not halted, DATA0 */
}

static struct hidep *hid_endpoint(struct ohci *h, int addr, int ls, int ep, int mps, int kind)
{
  struct hidep *e;
  struct ed *ed, *start;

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
  ed = pool_ptr(e->page);
  e->hc = h;
  e->addr = addr;
  e->ep = ep;
  e->kind = kind;
  e->ls = ls;
  e->mps = mps;
  ep_start(e);
  ed->flags = (uint32_t)addr | (uint32_t)(ep & 0xf) << 7 | ED_IN | (ls ? ED_LS : 0) | (uint32_t)mps << 16;
  start = (struct ed *)((uint8_t *)pool_ptr(h->page) + ED_PERIODIC);
  ed->next = start->next;
  start->next = e->page;
  nep++;
  return e;
}

static void hub_scan(struct odev *d, int settle);

static struct odev *find(struct ohci *h, int parent, int port)
{
  int i;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr && devs[i].hc == h && devs[i].parent == parent && devs[i].port == port)
      return &devs[i];
  return 0;
}

/* a device is gone: its endpoints leave the list; what was behind a hub
   goes with it */
static void remove_device(struct odev *d)
{
  struct ohci *h = d->hc;
  static const uint8_t none[8];
  int i, j, k;

  for (i = 0; i < MAX_DEV; i++)
    if (devs[i].addr && devs[i].hc == h && devs[i].parent == d->addr)
      remove_device(&devs[i]);
  for (i = j = 0; i < nep; i++)
  {
    struct ed *ed = pool_ptr(eps[i].page), *prev;

    if (eps[i].hc != h || eps[i].addr != d->addr)
    {
      eps[j++] = eps[i];
      continue;
    }
    prev = (struct ed *)((uint8_t *)pool_ptr(h->page) + ED_PERIODIC);
    for (k = 0; k < nep; k++)           /* the descriptor that points to this one */
      if (eps[k].hc == h && ((struct ed *)pool_ptr(eps[k].page))->next == eps[i].page)
        prev = pool_ptr(eps[k].page);
    if (prev->next == eps[i].page)
      prev->next = ed->next;
    mdelay(3);                          /* the controller may still be in it */
    if (eps[i].kind == KBD)             /* no key stays down */
      usbkbd_report(none);
    else if (eps[i].kind == MOUSE)
      mouse_input(0, 0, 0);
    page_free(eps[i].page);
  }
  nep = j;
  d->addr = 0;
}

/* a device answers at address 0 on `port` of the hub at address `parent`
   (0: of the controller): give it an address and look at it */
static void new_device(struct ohci *h, int ls, int depth, const char *where, int parent, int port)
{
  uint8_t d[18], cfg[256];
  int mps = 8, addr, total, off, n, cur = -1, nif = 0, i, is_hub = 0, hub_ep = 0, hub_mps = 1;
  struct { int ifnum, ep, mps, mouse; } ifs[2];
  struct odev *u = 0;

  for (i = 0; i < MAX_DEV && !u; i++)
    if (!devs[i].addr)
      u = &devs[i];
  for (addr = 1; addr < 128; addr++)    /* the lowest address not in use here */
  {
    for (i = 0; i < MAX_DEV; i++)
      if (devs[i].addr == addr && devs[i].hc == h)
        break;
    if (i == MAX_DEV)
      break;
  }
  if (!u || addr == 128)
    return;
  if (control(h, 0, ls, 8, 0x80, 6, 0x0100, 0, 8, d) < 8)
  {
    kprintf("ohci: %s: no answer from the device\n", where);
    return;
  }
  if (d[7] == 16 || d[7] == 32 || d[7] == 64)
    mps = d[7];
  if (control(h, 0, ls, mps, 0x00, 5, (uint16_t)addr, 0, 0, 0) < 0)
  {
    kprintf("ohci: %s: cannot set the address\n", where);
    return;
  }
  mdelay(10);
  if (control(h, addr, ls, mps, 0x80, 6, 0x0100, 0, 18, d) < 18 ||
      control(h, addr, ls, mps, 0x80, 6, 0x0200, 0, 9, cfg) < 9)
  {
    kprintf("ohci: %s: cannot read the descriptors\n", where);
    return;
  }
  total = cfg[2] | cfg[3] << 8;
  if (total > (int)sizeof(cfg))
    total = sizeof(cfg);
  n = control(h, addr, ls, mps, 0x80, 6, 0x0200, 0, (uint16_t)total, cfg);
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
  kprintf("ohci: %s: device %04x:%04x, address %d%s\n", where, d[8] | d[9] << 8,
          d[10] | d[11] << 8, addr, ls ? ", low speed" : "");
  /* from here on the device is known, of use or not: it is left alone
     until it is pulled */
  memset(u, 0, sizeof(*u));
  u->hc = h;
  u->addr = addr;
  u->parent = parent;
  u->port = port;
  u->ls = ls;
  u->mps = mps;
  u->depth = depth;
  if (control(h, addr, ls, mps, 0x00, 9, cfg[5], 0, 0, 0) < 0)    /* SET_CONFIGURATION */
    return;
  if (is_hub)
  {
    uint8_t hd[16];
    int p;

    if (depth >= MAX_DEPTH || control(h, addr, 0, mps, 0xa0, 6, 0x2900, 0, 8, hd) < 7)
      return;
    u->hub_ports = hd[2] > 15 ? 15 : hd[2];
    kprintf("ohci: hub at address %d, %d ports\n", addr, u->hub_ports);
    for (p = 1; p <= u->hub_ports; p++)
      control(h, addr, 0, mps, 0x23, 3, 8, (uint16_t)p, 0, 0);    /* PORT_POWER */
    mdelay(hd[5] * 2u + 100);
    hub_scan(u, 0);
    if (hub_ep)                         /* changes from now on */
      hid_endpoint(h, addr, 0, hub_ep, hub_mps, HUB);
    return;
  }
  for (i = 0; i < nif; i++)
  {
    struct hidep *e;

    if (!ifs[i].ep)
      continue;
    control(h, addr, ls, mps, 0x21, 0x0b, 0, (uint16_t)ifs[i].ifnum, 0, 0);   /* boot protocol */
    control(h, addr, ls, mps, 0x21, 0x0a, 0, (uint16_t)ifs[i].ifnum, 0, 0);   /* SET_IDLE: on change */
    e = hid_endpoint(h, addr, ls, ifs[i].ep, ifs[i].mps, ifs[i].mouse ? MOUSE : KBD);
    if (e)
    {
      e->ifnum = ifs[i].ifnum;
      e->ep0mps = mps;
      usbkbd_new();
    }
    kprintf("ohci: %s: %s\n", where, ifs[i].mouse ? "mouse" : "keyboard");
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
static void hub_scan(struct odev *u, int settle)
{
  struct ohci *h = u->hc;
  int addr = u->addr, mps = u->mps, p, i;
  uint8_t st[4];
  char where[24];
  struct odev *c;

  for (p = 1; p <= u->hub_ports; p++)
  {
    if (control(h, addr, 0, mps, 0xa3, 0, 0, (uint16_t)p, 4, st) < 4)
      continue;
    for (i = 0; i < 5; i++)             /* clear C_PORT_CONNECTION .. C_PORT_RESET */
      if (st[2] & 1 << i)
        control(h, addr, 0, mps, 0x23, 1, (uint16_t)(16 + i), (uint16_t)p, 0, 0);
    hub_where(where, addr, p);
    c = find(h, addr, p);
    if (c && ((st[2] & 1) || !(st[0] & 1)))
    {
      kprintf("ohci: %s: device removed\n", where);
      remove_device(c);
      c = 0;
    }
    if (!(st[0] & 1) || c)
      continue;                         /* nothing connected, or known */
    if (settle)
    {
      mdelay(100);                      /* the plug's contacts */
      if (control(h, addr, 0, mps, 0xa3, 0, 0, (uint16_t)p, 4, st) < 4 || !(st[0] & 1))
        continue;
      if (st[2] & 1)
        control(h, addr, 0, mps, 0x23, 1, 16, (uint16_t)p, 0, 0);
    }
    control(h, addr, 0, mps, 0x23, 3, 4, (uint16_t)p, 0, 0);    /* PORT_RESET */
    for (i = 0; i < 50; i++)
    {
      mdelay(10);
      if (control(h, addr, 0, mps, 0xa3, 0, 0, (uint16_t)p, 4, st) == 4 && !(st[0] & 0x10) &&
          (st[2] & 0x10))
        break;
    }
    control(h, addr, 0, mps, 0x23, 1, 20, (uint16_t)p, 0, 0);   /* clear C_PORT_RESET */
    control(h, addr, 0, mps, 0x23, 1, 16, (uint16_t)p, 0, 0);   /* clear C_PORT_CONNECTION */
    if (!(st[0] & 2))
      continue;                         /* not enabled */
    mdelay(20);
    new_device(h, st[1] & 2 ? 1 : 0, u->depth + 1, where, addr, p);   /* bit 9: low speed */
  }
}

/* ---------------------------------------------------------------- */
/* controllers                                                      */

static void root_port(struct ohci *h, int n)
{
  char where[] = "controller 0 port 00";
  uint32_t v = REG(h, RHPORT(n));
  int i, k;

  if (!(v & PORT_CCS))
    return;
  where[11] = (char)('0' + h->index);
  where[18] = (char)('0' + (n + 1) / 10);
  where[19] = (char)('0' + (n + 1) % 10);
  for (k = 0; k < 5; k++)               /* a reset is 10 ms long here; a device wants 50 */
  {
    REG(h, RHPORT(n)) = PORT_PRS;
    for (i = 0; i < 30 && !(REG(h, RHPORT(n)) & PORT_PRSC); i++)
      mdelay(1);
    REG(h, RHPORT(n)) = PORT_PRSC;
  }
  v = REG(h, RHPORT(n));
  REG(h, RHPORT(n)) = PORT_CHANGES;
  if (!(v & PORT_PES))
  {
    kprintf("ohci: %s: device does not come up (status %08x)\n", where, v);
    return;
  }
  mdelay(20);
  new_device(h, v & PORT_LSDA ? 1 : 0, 0, where, 0, n + 1);
}

static void found(int bus, int dev, int fn)
{
  struct ohci *h;
  struct ed *ed;
  uint8_t *page;
  uint32_t fi, desc, *table;
  int i;

  if (nhc == MAX_HC)
    return;
  h = &hcs[nhc];
  memset(h, 0, sizeof(*h));
  pci_enable(bus, dev, fn);
  h->reg = mmio_map(pci_bar(bus, dev, fn, 0x10), 0x1000);
  if (!h->reg || !(h->page = page_alloc()))
    return;
  h->index = nhc;
  if (REG(h, CONTROL) & CTL_IR)         /* the firmware has it: ask for it */
  {
    REG(h, CMDSTATUS) = CMD_OCR;
    for (i = 0; i < 1000 && (REG(h, CONTROL) & CTL_IR); i++)
      mdelay(1);
  }
  REG(h, INTDISABLE) = 0xc000007fu;     /* polled */
  fi = REG(h, FMINTERVAL) & 0x3fff;
  if (fi < 11000 || fi > 13000)
    fi = 11999;
  REG(h, CONTROL) = 0;                  /* the bus in reset */
  mdelay(50);

  page = pool_ptr(h->page);
  memset(page, 0, 4096);
  ed = (struct ed *)(page + ED_PERIODIC);
  ed->flags = ED_SKIP;
  ed = (struct ed *)(page + ED_CTRL);
  ed->flags = ED_SKIP;
  table = (uint32_t *)page;
  for (i = 0; i < 32; i++)
    table[i] = h->page + ED_PERIODIC;

  REG(h, CMDSTATUS) = CMD_HCR;
  for (i = 0; i < 1000 && (REG(h, CMDSTATUS) & CMD_HCR); i++)
    udelay(10);
  /* now suspended: operational within 2 ms, or the devices go to sleep */
  REG(h, FMINTERVAL) = ((REG(h, FMINTERVAL) ^ 0x80000000u) & 0x80000000u) | ((fi - 210) * 6 / 7) << 16 | fi;
  REG(h, PERIODSTART) = fi * 9 / 10;
  REG(h, HCCA) = h->page;
  REG(h, CTRLHEAD) = h->page + ED_CTRL;
  REG(h, CTRLCUR) = 0;
  REG(h, BULKHEAD) = 0;
  REG(h, CONTROL) = CTL_OPER | CTL_PLE | CTL_CLE | 3;
  REG(h, INTSTATUS) = 0x7f;

  desc = REG(h, RHDESCA);
  h->ports = (int)(desc & 0xff) > 15 ? 15 : (int)(desc & 0xff);
  REG(h, RHSTATUS) = 0x10000;           /* power: all ports, or each */
  for (i = 0; i < h->ports; i++)
    REG(h, RHPORT(i)) = PORT_PPS;
  mdelay((desc >> 24) * 2 + 100);       /* power good; ports come over from EHCI */
  nhc++;
  kprintf("ohci: controller %d at %02x:%02x.%x, %d ports\n", h->index, bus, dev, fn, h->ports);
  for (i = 0; i < h->ports; i++)
    root_port(h, i);
}

void ohci_init(void)
{
  pci_scan(0x0c0310, found);
}

/* an endpoint has halted (a stall, three errors in a row): start it
   again, a few times */
static void ep_restart(struct hidep *e)
{
  struct ed *ed = pool_ptr(e->page);

  if (++e->errors > 3)
  {
    if (e->errors == 4)
      kprintf("ohci: address %d endpoint %02x: given up after errors\n", e->addr, e->ep);
    e->errors = 5;
    return;
  }
  ed->flags |= ED_SKIP;
  mdelay(2);
  control(e->hc, e->addr, e->ls, e->ep0mps ? e->ep0mps : 8, 0x02, 1, 0, (uint16_t)e->ep, 0, 0);   /* CLEAR_FEATURE(ENDPOINT_HALT) */
  ep_start(e);
  ed->flags &= ~ED_SKIP;
}

/* the keyboards' lights: SET_REPORT (output) */
int ohci_leds(uint8_t leds)
{
  int i, n = 0;

  for (i = 0; i < nep; i++)
    if (eps[i].kind == KBD)
    {
      if (control(eps[i].hc, eps[i].addr, eps[i].ls, eps[i].ep0mps, 0x21, 9, 0x0200,
                  (uint16_t)eps[i].ifnum, 1, &leds) < 0)
        kprintf("ohci: address %d: the keyboard's lights are not set\n", eps[i].addr);
      n++;
    }
  return n;
}

/* timer tick: collect the reports; ports that changed */
void ohci_poll(void)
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
    struct td *td = ep_tds(e);
    struct ed *ed = pool_ptr(e->page);

    while (e->errors < 5 && e->head != e->tail)
    {
      struct td *t = &td[e->head];
      uint32_t cc = TD_CC(t->flags), buf = e->page + EP_BUF + (uint32_t)e->head * 64;
      const uint8_t *r = (uint8_t *)pool_ptr(e->page) + EP_BUF + e->head * 64;
      int len = t->cbp ? (int)(t->cbp - buf) : e->mps;

      if (cc == 0xf)
      {
        if (ed->head & ED_HALTED)
          ep_restart(e);
        break;
      }
      /* done only when the endpoint has moved on: the controller writes
         the transfer's words one by one, the condition code first */
      if ((ed->head & ~0xfu) == ep_td_phys(e, e->head))
        break;
      len = t->cbp ? (int)(t->cbp - buf) : e->mps;
      if (cc)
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
        for (p = 0; p < MAX_DEV; p++)
          if (devs[p].addr == e->addr && devs[p].hc == e->hc)
            devs[p].changed = 1;
      }
      /* the empty one is filled, this one becomes the empty one */
      ep_arm(e, e->tail);
      ed->tail = ep_td_phys(e, e->head);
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
    {
      REG(&hcs[i], INTSTATUS) = 0x7f;   /* the queue of what is done may go on */
      for (p = 0; p < hcs[i].ports; p++)
      {
        uint32_t v = REG(&hcs[i], RHPORT(p));
        struct odev *c = find(&hcs[i], 0, p + 1);

        if (v == 0xffffffffu || !(v & (PORT_CSC | PORT_PESC)))
          continue;
        REG(&hcs[i], RHPORT(p)) = PORT_CSC | PORT_PESC;
        if (c && ((v & PORT_CSC) || !(v & PORT_CCS)))
        {
          kprintf("ohci: controller %d port %d%d: device removed\n", i, (p + 1) / 10, (p + 1) % 10);
          remove_device(c);
          c = 0;
        }
        if ((v & PORT_CCS) && (v & PORT_CSC) && !c)
        {
          mdelay(100);                  /* the plug's contacts */
          root_port(&hcs[i], p);
        }
      }
    }
  busy = 0;
}
