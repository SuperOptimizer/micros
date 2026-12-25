/* The sticks and the touch screen of the Anbernic RG Cube (unisoc_pads.c). */
#ifndef PADS_H
#define PADS_H
#include "../k.h"

enum { LEFT_X, LEFT_Y, RIGHT_X, RIGHT_Y, L2, R2, AXES }; /* 12 bits each */
enum { FINGERS = 10 };
typedef struct {
    uint16_t x, y;
    bool down;
} Finger;
bool sticks_said(const uint8_t *in, uint16_t axis[AXES]);
int touch_said(const uint8_t *in, int n, Finger f[FINGERS]);
void pads_start(volatile uint32_t *pins); /* as a thread, if there are any */
int pads_test(void);

#endif
