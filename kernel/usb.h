/* What the controller (xhci.c) and what drives the devices on it (usb.c) know of each other. All that is done with a controller is done by one thread of its
   own, but for what comes by interrupt: whatever keyboards and hubs have to say. */
#ifndef USB_H
#define USB_H
#include "k.h"

enum { FULL = 1, LOW, HIGH, SUPER /* and more */, USB_PORTS = 255, USB_SLOTS = 64 };
enum { DONE = 1, BROKEN = 4, STALL = 6, SHORT = 13 }; /* how a transfer ended */
typedef struct {
    uint64_t param;
    uint32_t status;
    _Atomic uint32_t control;
} Trb;
typedef struct {
    Trb *t; /* a page of them */
    uint32_t at, cycle;
} Ring;
typedef struct Usb Usb;
typedef struct Pipe { /* an endpoint that says something now and then */
    Ring ring;
    Usb *dev;
    int address, interval, size, id; /* id: the controller's number for it */
    uint8_t *buf;
    void (*said)(struct Pipe *p, uint32_t n); /* in an interrupt, with the controller's lock */
    bool halted;
    int errors; /* in a row */
} Pipe;
typedef struct Hub {
    Pipe pipe;
    int nports;
    bool changed; /* one of its ports has something to say (lock) */
    Usb *port[32];
    bool failed[32];
    uint8_t think; /* its transaction translator's time */
} Hub;
struct Usb { /* a device */
    struct Hc *hc;
    int slot, speed, root /* its port on the controller, or that of the hub it hangs on */, port, depth;
    uint32_t route;
    Usb *parent;    /* a hub, or null */
    Usb *tt;        /* the fast hub that speaks slowly for it, or null */
    int tt_port;
    char name[24];  /* "1.4.2": the ports on the way to it */
    uint8_t *ctx;   /* what the controller says of it */
    Ring ring;      /* the control endpoint's */
    uint64_t last;  /* the end of what is asked there (lock, as these) */
    int code;
    uint32_t left;
    bool ended;
    Pipe *pipe[4];
    int npipes;
    Hub *hub;
    struct Keyboard *keyboard;
};
typedef struct Hc {
    int number;
    PciDev *pci;
    volatile uint8_t *cap, *op, *run;
    volatile uint32_t *bell;
    int nports, nslots, ctx_size;
    bool wide, dead;
    bool fast[USB_PORTS + 1]; /* USB 3's ports; each socket has one of these and one of the others */
    uint64_t *devices;
    uint8_t *in;      /* what the controller is told of a device */
    uint8_t *buf;     /* a page for control transfers */
    Ring commands, events;
    Spin lock;
    WaitQ wait;       /* the thread */
    bool work;        /* something for the thread to look at */
    bool interrupts;
    uint64_t command; /* the one under way (lock, as these) */
    int code, slot;
    bool ended;
    Usb *slots[USB_SLOTS + 1], *port[USB_PORTS + 1];
    bool failed[USB_PORTS + 1];
} Hc;

/* xhci.c */
bool hc_start(Hc *hc);
void hc_stop(Hc *hc);
bool hc_wait(Hc *hc, const bool *what, uint64_t until); /* until something says so with the lock held, or it is that late (false) */
uint32_t hc_port(Hc *hc, int port);
void hc_port_set(Hc *hc, int port, uint32_t bits);
bool usb_address(Usb *u, uint32_t packet); /* it is given a number, and can be asked things from then on */
bool usb_packet(Usb *u, uint32_t packet);  /* its control endpoint takes so much at a time after all */
bool usb_configure(Usb *u);                /* its pipes, and that it is a hub if it is */
void usb_forget(Usb *u);
long usb_control(Usb *u, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t len); /* in or out of hc->buf: how much; or how it failed, negated */
void usb_listen(Pipe *p);                  /* (lock) for the next thing that it says */
bool usb_revive(Pipe *p);
#endif
