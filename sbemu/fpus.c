#include "fpus.h"

unsigned char fpu_buffer_int[FPUS_COUNT][112] __attribute__((aligned(16)));
unsigned char fpu_buffer_io[FPUS_COUNT][112] __attribute__((aligned(16)));

int fpu_state_saved_int;
int fpu_state_saved_io;
