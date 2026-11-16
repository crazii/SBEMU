#include "dpmi.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>

//the purpose of this file is to move the program to a known physical addr so
//that external (i.e.EMM386 ring0 callback) code can access it.
//if TSR is only for INT handler or from real mode call, use DPMI callback or DPMI interrupt vector will work without this.

#if defined(__DJ2__)
#include <sys/stat.h>
#include <sys/segments.h>
#include <sys/farptr.h>
#include <sys/exceptn.h>
#include <dpmi.h>
#include <fcntl.h>
#include <unistd.h>
#include <crt0.h>
#include <file.h>
#include <go32.h>
#include <stubinfo.h>
#include "djgpp/coff.h"
#include "dbgutil.h"

#pragma GCC diagnostic ignored "-Wpedantic"

inline uint16_t _my_es()
{
    uint16_t es;
    asm("mov %%es, %0" :"=r"(es));
    return es;
}

BOOL DPMI_TSR()
{
    __djgpp_exception_toggle();

    //this is a DPMI v0.9 hack to leave no rm memory,
    //although it calls v1.0 function.
    __asm__ __volatile__(
        "xor %%edx, %%edx\n\t"
        "mov $0x0C01, %%eax\n\t"
        "int $0x31\n\t"
        :::"eax","edx"
    );
    return FALSE;
}

#endif//__DJ2__



#if defined(__BC__)


#endif//__BC__
