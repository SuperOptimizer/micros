/* input.c: buttons, sticks and touch screens, for programs (/dev/input). The numbers are linux/input-event-codes.h's. */
#ifndef INPUT_H
#define INPUT_H
#include "k.h"

enum { EV_SYN, EV_KEY, EV_REL, EV_ABS, INPUT_TYPES = 8 };
enum { SYN_REPORT, SYN_DROPPED = 3 };
enum { BTN_TOUCH = 0x14a, BTN_UP = 0x220, BTN_DOWN, BTN_LEFT, BTN_RIGHT };
enum { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_HAT_X = 0x10, ABS_HAT_Y, ABS_MT_SLOT = 0x2f, ABS_MT_FIRST, ABS_MT_X = 0x35, ABS_MT_Y, ABS_MT_ID = 0x39 };
enum { INPUT_KEYS = 768, INPUT_AXES = 64, INPUT_SLOTS = 10, MT_ID = ABS_MT_ID - ABS_MT_FIRST, INPUT_MAJOR = 13, INPUT_MINOR = 64 };
typedef struct {
    int32_t value, min, max, fuzz, flat, per_mm;
} Axis;
typedef struct Input {
    char name[48], phys[32];
    uint16_t id[4]; /* bus, vendor, product, version */
    int n;          /* event so many */
    uint64_t props, can[INPUT_TYPES][INPUT_KEYS / 64] /* 0: which types */, down[INPUT_KEYS / 64];
    Axis axis[INPUT_AXES];
    int slots, slot;
    int32_t finger[INPUT_SLOTS][INPUT_AXES - ABS_MT_FIRST];
    uint32_t fingers; /* so far */
    bool open_frame;
    struct Reader *readers;
    struct Reader *_Atomic only; /* who has it for himself */
} Input;
Input *input_new(const char *name, const char *phys, uint16_t bus, uint16_t vendor, uint16_t product, uint16_t version);
void input_can(Input *d, uint16_t type, uint16_t code);
void input_axis(Input *d, uint16_t code, int32_t min, int32_t max, int32_t fuzz, int32_t flat);
void input_fingers(Input *d, int n, int32_t x, int32_t y);
bool input_there(Input *d); /* false: no room, and d is gone */
void input_gone(Input *d);
void input_say(Input *d, uint16_t type, uint16_t code, int32_t value); /* d null: nothing */
void input_finger(Input *d, int slot, bool down, int32_t x, int32_t y);
void input_end(Input *d);
bool input_taken(const Input *d); /* a program has it for itself: it is not for the console */
Input *input_nth(int n);

long input_open(struct File *f);
extern const FileOps input_ops;
void fs_input(const Input *d, bool gone);  /* fs.c: its file */
void sys_input(const Input *d, bool gone); /* sysdev.c: what it is, in /sys */

#endif
