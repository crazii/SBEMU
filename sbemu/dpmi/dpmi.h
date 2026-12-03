#ifndef _DPMI_H_
#define _DPMI_H_
#include <platform.h>

//a DPMI wrapper for different compilers. Borland C++, DJGPP, WatCom etc.
//the porpose of this file is to hide all __dpmi* or int 31h calls from outside

typedef union {
struct
{
    uint16_t di, hdi;
    uint16_t si, hsi;
    uint16_t bp, hbp;
    uint16_t _reservedl, _reservedh;
    uint16_t bx, hbx;
    uint16_t dx, hdx;
    uint16_t cx, hcx;
    uint16_t ax, hax;
    uint16_t flags;
    uint16_t es;
    uint16_t ds;
    uint16_t fs;
    uint16_t gs;
    uint16_t ip;
    uint16_t cs;
    uint16_t sp;
    uint16_t ss;
}w; //BC doesn't support unamed struct.

struct
{
    uint32_t edi;
    uint32_t esi;
    uint32_t ebp;
    uint32_t _reserved;
    uint32_t ebx;
    uint32_t edx;
    uint32_t ecx;
    uint32_t eax;
}d;

struct
{
    uint8_t edi4b[4];
    uint8_t esi4b[4];
    uint8_t ebp4b[4];
    uint8_t _reserved4b[4];
    uint8_t bl, bh, eb2, eb3;
    uint8_t dl, dh, ed2, ed3;
    uint8_t cl, ch, ec2, ec3;
    uint8_t al, ah, ea2, ea3;
}h;
}DPMI_REG;

//DPMI_SPACE && DPMI_ADDRESSING usage: get physical addr and setup paging/gdt, then set to DPMI wrapper to use.

typedef struct//TSR/callback usage
{
    uint32_t baseds;        //physical base for ds,es, ss
    uint32_t limitds;       //limit for ds, in bytes
    uint32_t basecs;        //physical base for cs
    uint32_t limitcs;       //limit for cs, in bytes
    uint32_t stackpointer;  //esp
}DPMI_SPACE;

typedef struct//TSR/callback usage. state for linear DPMI_Load*/DPMI_Store*/DPMI_Mask*/DPMI_LMemcpy functions
{
    uint16_t selector; //selector created from outside
    uint16_t physical; //1: physical addr instead of virutal. used when not called through DPMI/DPMI, and context unavailable, and no paging
}DPMI_ADDRESSING;

typedef struct //old interrupt handler info returned by install isr. 
{
    uint32_t old_offset;
    uint16_t old_cs;
    uint16_t old_rm_offset;
    uint16_t old_rm_cs;
    uint32_t wrapper_offset;
    uint16_t wrapper_cs;
    uint8_t n; //INTn

    //internal informations
    uint32_t internal1[8];
    uint32_t internal2[8];
}DPMI_ISR_HANDLE;

#ifdef __cplusplus
extern "C"
{
#endif

#if defined(__BC__)

//convert a linear (virtual) addr to physical addr (current segment)
//only working with memory allocated with DPMI_DMAMalloc, or DPMI_MapMemory
#define DPMI_L2P(addr) (addr)

//convert a physical addr to linear addr (current segment)
//only working with memory allocated with DPMI_DMAMalloc, or DPMI_MapMemory
#define DPMI_P2L(addr) (addr)

//convert a DATA ptr to linear (page mapped) addr
//ptr must in data segment, not code, i.e. function address
uint32_t DPMI_PTR2L(void* ptr);

void* DPMI_L2PTR(uint32_t addr);

#elif defined(__DJ2__)

#include <dpmi.h>
#include <go32.h>
#include <stubinfo.h>

extern uint16_t __djgpp_ds;

//note: DJGPP use paged flat mode linear address.

//convert a linear (virtual) addr to physical addr
//only working with memory allocated with DPMI_DMAMalloc, or DPMI_MapMemory
uint32_t DPMI_L2P(uint32_t vaddr);

//convert a physical addr to linear addr
//only working with memory allocated with DPMI_DMAMalloc, or DPMI_MapMemory
uint32_t DPMI_P2L(uint32_t paddr);

//convert a ptr to linear (page mapped) addr
uint32_t DPMI_PTR2L(void* ptr);

void* DPMI_L2PTR(uint32_t addr);


#elif defined(__WC__)

//flat mode for Watcom, on real mode or v86 mode.
//since ds,cs segment base is 0 on DOS/4GW
//we can directly access linear address as near pointer (PTR==L)

//convert a linear (virtual) addr to physical addr
#define DPMI_L2P(addr) (addr)   /*temporary implementation*/

//convert a physical addr to linear addr
#define DPMI_P2L(addr) (addr)   /*temporary implementation*/

//convert a ptr to linear (page mapped) addr
#define DPMI_PTR2L(ptr) ((uint32_t)ptr)

#define DPMI_L2PTR(addr) ((void*)(addr))

#define DPMI_CallProtectedModeINT(n, regs) int x[-1] //gen error, not implemented.

#else //stub

//convert a linear (virtual) addr to physical addr
uint32_t DPMI_L2P(uint32_t addr);
//convert a physical addr to linear addr
uint32_t DPMI_P2L(uint32_t addr);
//convert a ptr to linear (page mapped) addr
uint32_t DPMI_PTR2L(void* ptr);
void* DPMI_L2PTR(uint32_t addr);
#define DPMI_CallProtectedModeINT(n, regs) 

#endif

//convert ptr to physical addr
#define DPMI_PTR2P(ptr) DPMI_L2P(DPMI_PTR2L(ptr))
//convert physical addr to ptr
#define DPMI_P2PTR(addr) DPMI_L2PTR(DPMI_P2L(addr))

//return virtual mapped memory in linear space, usually for device IO
//get the device base address in physical space and map it to the linear space to access it
//input physical addr must < 1M (0x100000)
//http://www.delorie.com/djgpp/v2faq/faq18_7.html
uint32_t DPMI_MapMemory(uint32_t physicaladdr, uint32_t size);
BOOL DPMI_UnmappMemory(uint32_t mappedaddr);
//allocate DOS conventional memory (below 640K)
//input: size in paragraphs (16 bytes)
//return: high 16: selector, low 16: segment base address.
//allocated memory is 1:1 mapped (physical==linear)
uint32_t DPMI_DOSMalloc(uint16_t size);
void DPMI_DOSFree(uint32_t segment);

//RM call. return 0 on succeed.
uint16_t DPMI_CallRealModeRETF(DPMI_REG* reg);
uint16_t DPMI_CallRealModeINT(uint8_t i, DPMI_REG* reg);
uint16_t DPMI_CallRealModeIRET(DPMI_REG* reg);
uint16_t DPMI_UninstallISR(DPMI_ISR_HANDLE* inputp handle);

//virtual interrupt states
uint8_t DPMI_DisableInterrupt();
void DPMI_RestoreInterrupt(uint8_t state);

BOOL DPMI_TSR(void);

void DPMI_Init(void);
//void DPMI_Shutdown(void); auto called atexit

#if defined(__WC__)

//linear memory access
#define DPMI_LoadB(addr) (*((volatile uint8_t*)(addr)))
#define DPMI_StoreB(addr, val) do { *((volatile uint8_t*)(addr)) = (val); } while(0)
#define DPMI_MaskB(addr, mand, mor) do\
{    uint8_t val = *((volatile uint8_t*)(addr));\
    val &= mand;\
    val |= mor;\
    *((volatile uint8_t*)addr) = val;\
}while(0)

#define DPMI_LoadW(addr) (*((volatile uint16_t*)(addr)))
#define DPMI_StoreW(addr, val) do{ *((volatile uint16_t*)(addr)) = (val); }while(0);
#define DPMI_MaskW(addr, mand, mor) do\
{\
    uint16_t val = *((volatile uint16_t*)(addr));\
    val &= mand;\
    val |= mor;\
    *((volatile uint16_t*)(addr)) = val;\
}while(0)

#define DPMI_LoadD(addr) (*((volatile uint32_t*)(addr)))
#define DPMI_StoreD(addr, val) do { *((volatile uint32_t*)(addr)) = (val); } while(0)
#define DPMI_MaskD(addr, mand, mor) do\
{\
    uint32_t val = *((volatile uint32_t*)(addr));\
    val &= mand;\
    val |= mor;\
    *((volatile uint32_t*)(addr)) = val;\
}while(0)

#else

//linear memory access
uint8_t DPMI_LoadB(uint32_t addr);
void DPMI_StoreB(uint32_t addr, uint8_t val);
void DPMI_MaskB(uint32_t addr, uint8_t mand, uint8_t mor);

uint16_t DPMI_LoadW(uint32_t addr);
void DPMI_StoreW(uint32_t addr, uint16_t val);
void DPMI_MaskW(uint32_t addr, uint16_t mand, uint16_t mor);

uint32_t DPMI_LoadD(uint32_t addr);
void DPMI_StoreD(uint32_t addr, uint32_t val);
void DPMI_MaskD(uint32_t addr, uint32_t mand, uint32_t mor);

#endif

void DPMI_LMemcpy(uint32_t dest, uint32_t src, uint32_t size);
void DPMI_LMemset(uint32_t dest, uint8_t val, uint32_t size);
int32_t DPMI_LMemcmp(uint32_t addr1, uint32_t addr2, uint32_t size);
int32_t DPMI_LStrcmp(uint32_t addr1, uint32_t addr2);
int32_t DPMI_LStricmp(uint32_t addr1, uint32_t addr2);
uint32_t DPMI_LStrlen(uint32_t addr32);
void DPMI_LStrcpy(uint32_t addr1, uint32_t addr2);

//topdown allocation of DPMI_DOSMalloc, from high address (640K/1024K downwards).
//input: size in paragraphs (16 bytes)
//UMB: use UMB memory (640K~1024K), memory may not be 1:1 mapped.
//output: segment address in low 16 bit.
//note: only conventional 640K is 1:1 mapped.
//UMB returned addr not essentially equals to physical addr
//do not use UMB if physical addr (DPMI_L2P) is needed.
uint32_t DPMI_HighMalloc(uint16_t size, BOOL UMB);
void DPMI_HighFree(uint32_t segment);

//convert real mode far pointer to linear addr
#define DPMI_FP2L(f32) ((((f32)>>12)&0xFFFF0)+((f32)&0xFFFF))
//convert far pointer (seg:off) to linear
#define DPMI_SEGOFF2L(seg, off) ((((uint32_t)(((uint32_t)(seg))&0xFFFF))<<4) + ((off)&0xFFFF))
//convert far pointer (seg:off) to 32bit far ptr
#define DPMI_MKFP(seg, off) ((((uint32_t)((seg)&0xFFFF))<<16) | ((off)&0xFFFF))

#ifdef __cplusplus
}
#endif

/*
#define CLIS() int DPMI_IFlag = DPMI_DisableInterrupt()
#define STIL() do { DPMI_RestoreInterrupt(DPMI_IFlag); } while(0)
*/
#endif
