/* The first serial port (16550 at 0x3f8): the console of emulators and of boards that still have one. Output only. */
#include "k.h"

#define COM1 0x3f8
static bool present;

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

void uart_putc(char c)
{
    if (!present) return;
    if (c == '\n') uart_putc('\r');
    for (int i = 0; i < 100000 && !(inb(COM1 + 5) & 0x20); i++) cpu_relax();
    outb(COM1, (uint8_t)c);
}
