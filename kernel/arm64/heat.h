/* So that the Anbernic RG Cube does not get too hot (unisoc_heat.c). */
#ifndef HEAT_H
#define HEAT_H

void heat_start(void); /* as a thread, if there is anything that says how warm it is, or a fan; after pads_start */
int heat_test(void);

#endif
