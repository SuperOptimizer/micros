/* A DWC3 (the Cube's USB controller) as a device: a serial port for who is at the other end of the cable, and our console behind it. dwc3.c; unisoc_usb.c gives it power. */
#ifndef DWC3_H
#define DWC3_H
#include "../k.h"

typedef struct [[gnu::packed]] {
    uint8_t type, request;
    uint16_t value, index, length;
} Ask; /* what the host wants, as it comes */
typedef struct {
    uint8_t address, config, line[7];
    bool open, slow; /* somebody has the port open; full speed, not high */
} SerialUsb;
int serial_answer(SerialUsb *s, const Ask *a, uint8_t *to); /* how many bytes to send, or with which it goes on (serial_took); -1: no */
void serial_took(SerialUsb *s, const Ask *a, const uint8_t *from);

bool dwc3_start(uint64_t at); /* all that it needs is on */
void dwc3_look(void);         /* what has happened since; to be called again and again */
void dwc3_stop(void);
void serial_putc(char c);     /* from anywhere */
void serial_typed(char c);    /* who has the port open has typed that: whoever starts this says where it goes */

/* unisoc_usb.c */
void usb_console(void);       /* a thread, if the command line wants it (usb=) */
void usb_console_end(void);

#endif
