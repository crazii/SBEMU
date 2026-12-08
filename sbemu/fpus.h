

//FPU state save/restore functions

#ifndef _FPUS_H_
#define _FPUS_H_
#include "platform.h"

#ifdef __cplusplus
extern "C"
{
#endif


extern unsigned char fpu_buffer_int[108] __attribute__((aligned(16)));
extern unsigned char fpu_buffer_io[108] __attribute__((aligned(16)));
extern int fpu_state_saved_int;
extern int fpu_state_saved_io;

//fpu state save for interrupts
static inline void FPUSS_INT()
{
    if(!fpu_state_saved_int)
    {
        fpu_save(fpu_buffer_int);
        fpu_state_saved_int = 1;
    }
}

//fpu state restore
static inline void FPUSR_INT()
{
    if(fpu_state_saved_int)
    {
        fpu_restore(fpu_buffer_int);
        fpu_state_saved_int = 0;
    }
}


//fpu state save for IO traps
static inline void FPUSS_IO()
{
    if(!fpu_state_saved_io)
    {
        fpu_save(fpu_buffer_io);
        fpu_state_saved_io = 1;
    }
}

//fpu state restore
static inline void FPUSR_IO()
{
    if(fpu_state_saved_io)
    {
        fpu_restore(fpu_buffer_io);
        fpu_state_saved_io = 0;
    }
}



#ifdef __cplusplus
}
#endif

#endif //_FPUS_H_
