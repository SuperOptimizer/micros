/* The sticks and the touch screen of the Anbernic RG Cube (unisoc_pads.c). */
#ifndef PADS_H
#define PADS_H
#include "../k.h"
#include "../input.h"

enum { LEFT_X, LEFT_Y, RIGHT_X, RIGHT_Y, L2, R2, AXES }; /* 12 bits each */
enum { FINGERS = 10 };
enum { STICK_FAR = 16384, PULL_FAR = 14300 }; /* for programs: eight for each of what is measured, as the maker's says it; the Cube's reach some 16000 and 14400 */
typedef struct {
    uint16_t x, y;
    bool down;
} Finger;
bool sticks_said(const uint8_t *in, uint16_t axis[AXES]);
int touch_said(const uint8_t *in, int n, Finger f[FINGERS]);
int32_t stick_value(int axis, uint16_t now, uint16_t rest); /* for programs */
Input *joypad(void); /* unisoc.c; may be null */
void pads_start(volatile uint32_t *pins); /* as a thread, if there are any */
void pin_put(uint32_t n, bool high); /* one of the processor's pins, as an output; after pads_start */
int pads_test(void);

#endif
