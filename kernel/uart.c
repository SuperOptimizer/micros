/* The first serial port (16550 at 0x3f8): the console of emulators and of boards that still have one. Output by
   waiting for the transmitter; input, once something listens, by interrupt. */
#include "k.h"

#define COM1 0x3f8
static bool present;
static void (*listener)(char);

void uart_init(void)
{
    outb(COM1 + 7, 0x5a); /* the scratch register reads back only if there is a UART */
    if (inb(COM1 + 7) != 0x5a) return;
    outb(COM1 + 1, 0);    /* no interrupts */
    outb(COM1 + 3, 0x80); /* divisor latch */
    outb(COM1 + 0, 1);    /* 115200 */
    outb(COM1 + 1, 0);
    outb(COM1 + 3, 3);    /* 8N1 */
    outb(COM1 + 2, 0xc7); /* FIFOs on and cleared */
    outb(COM1 + 4, 3);    /* DTR, RTS */
    present = true;
}

bool uart_present(void) { return present; }
void uart_putc(char c)
{
    if (!present) return;
    if (c == '\n') uart_putc('\r');
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++) cpu_relax();
    outb(COM1, (uint8_t)c);
}

static void rx_irq(Frame *, void *)
{
    while (inb(COM1 + 5) & 1) listener((char)inb(COM1));
}
void uart_listen(void (*fn)(char))
{
    int vec = present ? irq_alloc(rx_irq, nullptr) : -1;
    if (vec < 0) return;
    listener = fn;
    ioapic_route(4, vec, this_cpu()->apic_id); /* the PC's COM1 line */
    outb(COM1 + 4, 0x0b);                      /* OUT2 too: on a PC it gates the port's interrupt line */
    outb(COM1 + 1, 1);                         /* an interrupt when a byte has arrived */
    uint64_t f = irq_save();
    rx_irq(nullptr, nullptr); /* what arrived before now raised the line before anyone looked: take it, so the next byte is an edge */
    irq_restore(f);
}
