#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#ifndef __GNUC__ //make vscode happy
#define __attribute__(x)
#define __asm__
#define __volatile__(...)
typedef struct {
  unsigned long size;
  unsigned long pm_offset;
  unsigned short pm_selector;
  unsigned short rm_offset;
  unsigned short rm_segment;
} _go32_dpmi_seginfo;
#else
#include <sys/segments.h>
#include <dpmi.h>
#endif
#include <dpmi/dbgutil.h>

#include "vdpmi.h"

#define VDPMI_STACKSIZE     8192    //port trap stack size
#define VDPMI_STACKCOUNT    4       //number of re-entrance.
                                    //reentrance happens when trap hanlder raises irq and the other clients performs IO in the int handler


#define VDPMI_IOPL 1 //host support IOPL for client driver, this boost IO/CLI/STI instructions

typedef struct
{
    uint32_t offset32;
    uint16_t sel;
    uint16_t padding;
}SBEMU_FARPTR;

//vendor string
static const char* DPMI_VENDOR = "VDPMI";
static SBEMU_FARPTR VDPMI_Entry;
static SBEMU_FARPTR VDPMI_Stack[VDPMI_STACKCOUNT];
//nested count for being called from host, used as an index to VDPMI_Stack
static volatile uint32_t VDPMI_NestedCBCount;

static SBEMU_IODT_LINK VDPMI_IODT_header;
static SBEMU_IODT_LINK* VDPMI_IODT_Link = &VDPMI_IODT_header;
static SBEMU_FARPTR VDPMI_OldHandler;

static SBEMU_IOTRAP_HANDLER VDPMI_IOTrapTable[0x10000];

static VDPMI_VDMA_State VDPMI_VDMA_StateCache;
static VDPMI_VDMA_CB VDPMI_VDMA_Callbacks[8];

//far entry (cs:eip) and far reg data
static SBEMU_FARPTR VDPMI_PrevINTs[256][2];
//installed int handlers
static VDPMI_RMINT_HOOK VDPMI_INT_Handlers[256];
static VDPMI_EVT_HANDLER VDPMI_EVT_Handlers[16];

static void __attribute__((naked)) DPMI_VDMA_CB_Wrapper();
static void __attribute__((naked)) DPMI_INT_Wrapper();
static void __attribute__((naked)) DPMI_EVT_Wrapper();

static uint16_t VDPMI_GetDS()
{
    uint16_t ds;
    __asm__ __volatile__("mov %%ds, %0":"=a"(ds));
    return ds;
}

static uint32_t VDPMI_GetESP()
{
    uint32_t esp;
    __asm__ __volatile__("mov %%esp, %0":"=a"(esp));
    return esp;
}

static int VDPMI_GetVendorEntry()
{
    int result = 0;
    __asm__ __volatile__(
    "pushl %%es \n\t"
    "pushl %%esi \n\t"
    "pushl %%edi \n\t"
    "xor %%eax, %%eax \n\t"
    "xor %%edi, %%edi \n\t"
    "mov %%di, %%es \n\t"
    "movw $0x168A, %%ax \n\t"
    "movl %3, %%esi \n\t"
    "int $0x2F \n\t"
    "mov %%es, %%cx \n\t"
    "mov %%edi, %%edx \n\t"
    "popl %%edi \n\t"
    "popl %%esi \n\t"
    "popl %%es \n\t"
    "movl %%eax, %0 \n\t"
    "movw %%cx, %1 \n\t"
    "movl %%edx, %2 \n\t"
    : "=a"(result),"=m"(VDPMI_Entry.sel),"=m"(VDPMI_Entry.offset32)
    : "m"(DPMI_VENDOR)
    : "ecx", "edx","memory"
    );
    return (result&0xFF) == 0; //al=0 to succeed
}

#define DPMI_TRAPF_OUT  0x01

static uint32_t __attribute__((noinline)) VDPMI_TrapHandler()
{
    uint32_t port, trapflags, outval;
    __asm__ __volatile__(
    "nop"
    :"=d"(port),"=c"(trapflags),"=a"(outval)
    );

    if(port <= 0xFFFF)
    {
        if(VDPMI_IOTrapTable[port])
        {
            //_LOG("porttrap: %x, %d, %x\n", port, trapflags&DPMI_TRAPF_OUT, outval&0xFF);
            return VDPMI_IOTrapTable[port](port, outval&0xFF, trapflags&DPMI_TRAPF_OUT);
        }
    }
    return IOTRAP_CHAIN_PREVIOUS;
}

static void __attribute__((naked)) VDPMI_TrapHandlerWrapper()
{
    //change ds,es
    __asm__ __volatile__(
        "movl $0x4321ABCD, %eax\n\t" //will be patched by VDPMI_Detect
        "mov %eax, %ds \n\t"
        "mov %eax, %es \n\t"
        "movl %ss:12(%esp), %edx \n\t" //port
        "movl %ss:16(%esp), %ecx \n\t" //trapflags
        "movl %ss:20(%esp), %eax \n\t" //outval
    );

    //switch to local stack from locked pm stack
    __asm__ __volatile__(
    "movl %0, %%ebx \n\t"
    "incl %0 \n\t"
    "shl $0x3, %%ebx \n\t" //sizeof(SBEMU_FARPTR)
    "movl %%esp, %%esi \n\t"
    "mov %%ss, %%edi \n\t"
    "lss %1(%%ebx), %%esp \n\t"
    "pushl %%edi \n\t"
    "pushl %%esi \n\t"
    :"+m"(VDPMI_NestedCBCount)
    :"m"(VDPMI_Stack)
    :"ebx","esi","edi","memory"
    );

    //NOTE: don't use extra C code here because
    //it will overwrite edx, ecx, eax
    uint32_t result = VDPMI_TrapHandler();

    __asm__ __volatile__(
        "decl %0 \n\t"
        "lss %%ss:(%%esp), %%esp \n\t" 
        :"+m"(VDPMI_NestedCBCount)
    ); //restore stack

    __asm__ __volatile__(
        "cmp $0xF0000000, %0 \n\t" //IOTRAP_CHAIN_PREVIOUS
        "je 1f \n\t"
        "andl $0x7FFFFFFF, %0 \n\t"
        "movl %0, %%ss:8(%%esp) \n\t" //inval
        "lret \n\t" //retf

        "1: \n\t"
        :
        :"a"(result)
        :
    );
    __asm__ __volatile__(
        "ljmp *%0"
        :
        :"m"(VDPMI_OldHandler)
    );
}

static BOOL VDPMI_Internal_InstallTrap(uint32_t cs, void(*handler)(void))
{
    BOOL result = 0;
    SBEMU_FARPTR ptr32;
    __asm__ __volatile__(
    "movl $0x01, %%eax \n\t"    //function no 1. get
    "lcall *%3 \n\t"
    "jc ERROR \n\t"
    "movl %%edx, %1 \n\t"
    "movw %%cx, %2 \n\t"
    "movl $0x02, %%eax \n\t"    //function no 2. set
    "movl %4, %%ecx \n\t"
    "movl %5, %%edx \n\t"
    "lcall *%3 \n\t"
    "jc ERROR \n\t"
    "movl $1, %%eax \n\t"
    "jmp DONE \n\t"
    "ERROR: xor %%eax, %%eax \n\t"
    "DONE: \n\t"
    :"=a"(result),"=m"(ptr32.offset32),"=m"(ptr32.sel)
    :"m"(VDPMI_Entry),"m"(cs),"m"(handler)
    :"ecx", "edx"
    );

    if(cs == _my_cs() && ptr32.sel != _my_cs())
        VDPMI_OldHandler = ptr32;
    return result;
}

static BOOL VDPMI_GetPortTrap(uint16_t port, uint8_t* trapped)
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x03, %%eax \n\t" //function no.
    //"movzxw %3, %%edx \n\t"   //dx=port
    "lcall *%2 \n\t"
    "jnc 1f \n\t"
    "xorl %%eax, %%eax \n\t"
    "jmp 2f \n\t"
    "1: mov %%al, %1 \n\t" //ax=enabled
    "movl $0x1, %%eax \n\t"
    "2: \n\t"
    :"=a"(result),"=m"(*trapped)
    :"m"(VDPMI_Entry),"d"(port) //dx=port
    );
    return result;
}

static BOOL VDPMI_SetPortTrap(uint16_t port, BOOL trapped)
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x04, %%eax \n\t" //function no.
    "movzxw %2, %%edx \n\t" //edx=port
                            //ecx=enable trap
    "lcall *%1\n\t"
    "jnc 1f \n\t"
    "xor %%eax, %%eax\n\t"
    "jmp 2f\n\t"
    "1: movl $0x1, %%eax\n\t"
    "2: \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"d"(port),"c"(trapped)
    :
    );
    return result;
}

static BOOL VDPMI_InstallDriver(uint8_t irq, void(*irqhandler)(), nullable void(*evt_handler)())
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x06, %%eax \n\t"    //function no.
                                //cs
    "movzxb %2, %%ecx \n\t"     //ecx=irq
                                //cs:edx=handler
                                //cs:ebx=evt handler
    "lcall *%1 \n\t"
    "jnc 1f \n\t"
    "xor %0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"c"(irq),"d"(irqhandler),"b"(evt_handler)
    :
    );
    return result;
}

BOOL VDPMI_Detect()
{
    BOOL result = VDPMI_GetVendorEntry();
    result =  result && (VDPMI_Entry.offset32 || VDPMI_Entry.sel);

    if(result)
    {
        //patch VDPMI_TrapHandlerWrapper
        uint8_t* opcodes = (uint8_t*)&VDPMI_TrapHandlerWrapper;
        //mov eax, 0x4321ABCD
        assert(opcodes[0] == 0xB8);
        assert( *(uint32_t*)&opcodes[1] == 0x4321ABCD );
        //mov eax, imm of DS
        *(uint32_t*)&opcodes[1] = VDPMI_GetDS();

        //patch DPMI_VDMA_CB_Wrapper
        opcodes = (uint8_t*)&DPMI_VDMA_CB_Wrapper;
        //mov ecx, 0x4321ABCD
        assert(opcodes[0] == 0xB9);
        assert( *(uint32_t*)&opcodes[1] == 0x4321ABCD );
        //mov ecx, imm of DS
        *(uint32_t*)&opcodes[1] = VDPMI_GetDS();

        //patch DPMI_INT_Wrapper
        opcodes = (uint8_t*)&DPMI_INT_Wrapper;
        //mov edx, 0x4321ABCD
        assert(opcodes[0] == 0xBA);
        assert( *(uint32_t*)&opcodes[1] == 0x4321ABCD );
        //mov edx, imm of DS
        *(uint32_t*)&opcodes[1] = VDPMI_GetDS();

        opcodes = (uint8_t*)&DPMI_EVT_Wrapper;
        //mov edx, 0x4321ABCD
        assert(opcodes[0] == 0xBA);
        assert( *(uint32_t*)&opcodes[1] == 0x4321ABCD );
        //mov edx, imm of DS
        *(uint32_t*)&opcodes[1] = VDPMI_GetDS();
    }

    return result;
}

BOOL VDPMI_Install_IOPortTrap(SBEMU_IODT* inputp iodt, uint16_t count, SBEMU_IOPT* outputp iopt)
{
    if(!iodt || !iopt)
    {
        assert(FALSE);
        return FALSE;
    }

    if(VDPMI_IODT_header.next == NULL)
    {
        assert(VDPMI_Entry.sel);
        //_LOG("VDPMI vendor entry: %04x:%08x\n", VDPMI_Entry.sel, VDPMI_Entry.offset32);
        if(!VDPMI_Internal_InstallTrap(_my_cs(), &VDPMI_TrapHandlerWrapper))
        {
            _LOG("Failed to install VDPMI io port trap.\n");
            return FALSE;
        }

        VDPMI_Stack[0].offset32 = (uintptr_t)malloc(VDPMI_STACKSIZE*VDPMI_STACKCOUNT) + VDPMI_STACKSIZE;
        VDPMI_Stack[0].sel = VDPMI_GetDS();
        for(int i = 1; i < VDPMI_STACKCOUNT; ++i)
        {
            VDPMI_Stack[i].offset32 = VDPMI_Stack[i-1].offset32 + VDPMI_STACKSIZE;
            VDPMI_Stack[i].sel = VDPMI_GetDS();
        }
    }
   
    SBEMU_IODT* Iodt = (SBEMU_IODT*)malloc(sizeof(SBEMU_IODT)*count);
    memcpy(Iodt, iodt, sizeof(SBEMU_IODT)*count);
    uint8_t* states = (uint8_t*)malloc(sizeof(uint8_t)*count);

    SBEMU_IODT_LINK* newlink = (SBEMU_IODT_LINK*)malloc(sizeof(SBEMU_IODT_LINK));
    newlink->iodt = Iodt;
    newlink->states = states;
    newlink->count = count;
    newlink->prev = VDPMI_IODT_Link;
    newlink->next = NULL;
    VDPMI_IODT_Link->next = newlink;
    VDPMI_IODT_Link = newlink;
    iopt->memory = (uintptr_t)newlink;

    for(uint16_t i = 0; i < count; ++i)
    {
        _LOG("port: %x, h=%x\n", iodt[i].port, iodt[i].handler);
        VDPMI_IOTrapTable[iodt[i].port] = iodt[i].handler;
        *states = 0;
        BOOL result = VDPMI_GetPortTrap(iodt[i].port, states++);
        assert(result);
        result = VDPMI_SetPortTrap(iodt[i].port, TRUE);
        assert(result);
    }
    return TRUE;
}

BOOL VDPMI_Uninstall_IOPortTrap(SBEMU_IOPT* inputp iopt)
{
    CLIS();
    SBEMU_IODT_LINK* link = (SBEMU_IODT_LINK*)iopt->memory;
    if(link)
    {
        link->prev->next = link->next;
        if(link->next) link->next->prev = link->prev;
        if(VDPMI_IODT_Link == link)
            VDPMI_IODT_Link = link->prev;
    }
    else
    {
        STIL();
        return FALSE;
    }
    iopt->memory = 0;
    STIL();
    for(int i = 0; i < link->count; ++i)
    {
        VDPMI_IOTrapTable[link->iodt[i].port] = NULL;
        VDPMI_SetPortTrap(link->iodt[i].port, link->states[i]);
    }
    free(link->iodt);
    free(link->states);
    free(link);
    
    if(VDPMI_IODT_header.next == NULL)
    {
        //uninstall trap handler: restore to old
        BOOL result = VDPMI_Internal_InstallTrap(VDPMI_OldHandler.sel, (void(*)(void))VDPMI_OldHandler.offset32);
        if(!result)
            _LOG("Failed to uninstall VDPMI io port trap.\n");
        free((void*)(VDPMI_Stack[0].offset32-VDPMI_STACKSIZE));
    }
    return TRUE;
}

void VDPMI_UntrappedIO_Write(uint16_t port, uint8_t value)
{
    __asm__ __volatile__(
    "movl $0x05, %%eax \n\t" //function no.
    "movzxw %1, %%edx \n\t"     //edx=port
    "movl $0x1, %%ecx \n\t"     //ecx=out
    "movzxb %2, %%ebx \n\t"     //ebx=outval
    "lcall *%0\n\t"
    :
    :"m"(VDPMI_Entry),"d"(port),"b"(value)
    :"eax", "ecx"
    );
}

uint8_t VDPMI_UntrappedIO_Read(uint16_t port)
{
    uint32_t result = 0;
    __asm__ __volatile__(
    "movl $0x05, %%eax \n\t" //function no.
    "movzxw %2, %%edx \n\t"     //edx=port
    "xor %%ecx, %%ecx \n\t"   //ecx=out
    "lcall *%1\n\t"
    //"mov %%eax, %0 \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"d"(port)
    :"ecx"
    );
    return result;
}

void UntrappedIO_OUT(uint16_t port, uint8_t value) __attribute__((alias("VDPMI_UntrappedIO_Write")));
uint8_t UntrappedIO_IN(uint16_t port) __attribute__((alias("VDPMI_UntrappedIO_Read")));

BOOL VDPMI_InstallISR(uint8_t irq, void(*irqhandler)(), VDPMI_EVT_HANDLER evt_handler, DPMI_ISR_HANDLE* handle)
{
    _go32_dpmi_seginfo go32pa;
    go32pa.pm_selector = (uint16_t)_my_cs();
    go32pa.pm_offset = (uintptr_t)irqhandler;
    if( _go32_dpmi_allocate_iret_wrapper(&go32pa) != 0)
        return FALSE;
    BOOL result = VDPMI_InstallDriver(irq, (void(*)())go32pa.pm_offset, DPMI_EVT_Wrapper);
    if(!result)
        _go32_dpmi_free_iret_wrapper(&go32pa);
    else
    {
        VDPMI_EVT_Handlers[irq] = evt_handler;
        handle->n = irq;
        handle->wrapper_cs = go32pa.pm_selector;
        handle->wrapper_offset = go32pa.pm_offset;
    }
    return result;
}

BOOL VDPMI_UninstallISR(DPMI_ISR_HANDLE* handle)
{
    BOOL result = VDPMI_InstallDriver(handle->n, NULL, NULL);
    if(result)
    {
        _go32_dpmi_seginfo go32pa;
        go32pa.pm_selector = handle->wrapper_cs;
        go32pa.pm_offset = handle->wrapper_offset;
        _go32_dpmi_free_iret_wrapper(&go32pa);
    }
    return result;
}

BOOL VDPMI_RaiseIRQ(uint8_t irq)
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x07, %%eax \n\t" //function no.
    "movzxb %2, %%ecx \n\t"   //ecx=irq
    "lcall *%1 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"c"(irq)
    :
    );
    return result;
}

uint32_t VDPMI_GetPhysicalAddr(uint32_t laddr)
{
    BOOL result = 0;
    uint32_t paddr = 0;
    __asm__ __volatile__(
    "movl $0x08, %%eax \n\t" //function no.
    "lcall *%2 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result),"=d"(paddr)
    :"m"(VDPMI_Entry),"c"(laddr)
    :
    );
    return result ? paddr : 0;
}

//just like VDPMI_TrapHandler,
//the DPMI_VDMA_CallCB is used because calling to VDPMI_VDMA_Callbacks
//have parameters on the stack, but the inline asm using RETF maybe placed before cleaning the stack,
//and gcc doesn't know we're perform RETF inside DPMI_VDMA_CB_Wrapper.
//so calls DPMI_VDMA_CallCB without parameters with a clean stack and then perform RETF
static uint32_t __attribute__((noinline)) DPMI_VDMA_CallCB()
{
    uint32_t handle, flags, channel;
    __asm__ __volatile__(
    "nop"
    :"=a"(handle),"=d"(flags),"=S"(channel)
    );
    return VDPMI_VDMA_Callbacks[channel](handle, flags, &VDPMI_VDMA_StateCache);
}

//EAX=handle, EBX=vmhandle (not used), EDX=flags, ESI=channel
//VDPMI_VDMA_StateCache updated by host.
static void __attribute__((naked)) DPMI_VDMA_CB_Wrapper()
{
    //change ds,es
    __asm__ __volatile__(
        "movl $0x4321ABCD, %%ecx\n\t" //will be patched by VDPMI_Detect
        "mov %%ecx, %%ds \n\t"
        "mov %%ecx, %%es \n\t"
        :::"ecx"
    );

    //switch to local stack from locked pm stack
    __asm__ __volatile__(
    "movl %0, %%ecx \n\t"
    "incl %0 \n\t"
    "shl $0x3, %%ecx \n\t" //sizeof(SBEMU_FARPTR)
    "movl %%esp, %%ebx \n\t"
    "mov %%ss, %%edi \n\t"
    "lss %1(%%ecx), %%esp \n\t"
    "pushl %%edi \n\t"
    "pushl %%ebx \n\t"
    :"+m"(VDPMI_NestedCBCount)
    :"m"(VDPMI_Stack)
    :"ebx","ecx", "edi","memory"
    );

    uint32_t result = DPMI_VDMA_CallCB();

    __asm__ __volatile__(
        "decl %0 \n\t"
        "lss %%ss:(%%esp), %%esp \n\t" 
        //set CF
        "cmpl $0x0, %1\n\t"
        "cmc\n\t"
        //RETF
        "lret\n\t"
        :"+m"(VDPMI_NestedCBCount)
        :"a"(result)
    ); //restore stack
}

uint32_t VDPMI_VDMA_Virtualize(uint32_t channel, VDPMI_VDMA_CB cb)
{
    BOOL result = 0;
    uint32_t handle = 0;
    __asm__ __volatile__(
    "movl $0x09, %%eax \n\t" //function no.
    "lcall *%2 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result),"=d"(handle) //EDX: output 
    :"m"(VDPMI_Entry),"c"(channel),"b"(&VDPMI_VDMA_StateCache),"d"(DPMI_VDMA_CB_Wrapper) //ECX, EBX, EDX: input
    :
    );

    if(result)
        VDPMI_VDMA_Callbacks[channel] = cb;
    return result ? handle : 0;
}

BOOL VDPMI_VDMA_Unvirtualize(uint32_t handle)
{
    BOOL result = 0;
    uint32_t channel = 0;
    __asm__ __volatile__(
    "movl $0x0A, %%eax \n\t" //function no.
    "lcall *%2 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result),"=d"(channel) //EDX: output (channel)
    :"m"(VDPMI_Entry),"c"(handle) //ECX: input
    :
    );

    if(result)
        VDPMI_VDMA_Callbacks[channel] = NULL;
    return result;
}

BOOL VDPMI_VDMA_GetState(uint32_t handle, VDPMI_VDMA_State* s)
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x0B, %%eax \n\t" //function no.
    "lcall *%1 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"c"(handle),"d"(s) //ECX, EDX: input
    :
    );
    return result;
}

BOOL VDPMI_VDMA_SetState(uint32_t handle, const VDPMI_VDMA_State* s)
{
    BOOL result = 0;
    __asm__ __volatile__(
    "movl $0x0C, %%eax \n\t" //function no.
    "lcall *%1 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result)
    :"m"(VDPMI_Entry),"c"(handle),"d"(s) //ECX, EDX: input
    :
    );
    return result;
}

BOOL VDPMI_VDMA_GetRegionInfo(uint32_t handle, uint32_t* la, uint32_t *pa, uint32_t* size)
{
    BOOL result = 0;
    uint32_t la32 = 0, pa32 = 0, size32 = 0;

    __asm__ __volatile__(
    "movl $0x0D, %%eax \n\t" //function no.
    "lcall *%4 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result),"=d"(la32), "=b"(pa32), "=c"(size32) //EDX,EBX,ECX: output
    :"m"(VDPMI_Entry),"c"(handle) //ECX: input
    :
    );

    if(result)
    {
        *la = la32;
        *pa = pa32;
        *size = size32;
    }
    return result;
}

uint32_t VDPMI_AllocRMMemory(uint32_t bytes)
{
    uint32_t rm_fa16 = 0;

    __asm__ __volatile__(
    "movl $0x0E, %%eax \n\t" //function no.
    "lcall *%1 \n\t"
    :"=d"(rm_fa16) //EDX: output
    :"m"(VDPMI_Entry),"c"(bytes) //ECX: input
    :"eax" //clobber eax, return as error code
    );

    return rm_fa16;
}

static uint32_t __attribute__((noinline)) DPMI_CallINT(uint32_t intno)
{
    return VDPMI_INT_Handlers[intno]();
}

//eax=interrupt num
//ds:esi=dpmi_reg
static void __attribute__((naked)) DPMI_INT_Wrapper()
{
    //change ds,es
    __asm__ __volatile__(
        "movl $0x4321ABCD, %%edx\n\t" //will be patched by VDPMI_Detect
        "mov %%edx, %%ds \n\t"
        "mov %%edx, %%es \n\t"
        :::"edx"
    );

    //switch to local stack from locked pm stack
    __asm__ __volatile__(
    "movl %0, %%ecx \n\t"
    "incl %0 \n\t"
    "shl $0x3, %%ecx \n\t" //sizeof(SBEMU_FARPTR)
    "movl %%esp, %%ebx \n\t"
    "mov %%ss, %%edi \n\t"
    "lss %1(%%ecx), %%esp \n\t"
    "pushl %%edi \n\t"
    "pushl %%ebx \n\t"
    :"+m"(VDPMI_NestedCBCount)
    :"m"(VDPMI_Stack)
    :"ebx","ecx", "edi","memory"
    );

    uint32_t intno;
    __asm__ __volatile__(
    "mov %0, %%ebp"
    :"=a"(intno)
    );

    uint32_t result = DPMI_CallINT(intno);

    if(result) //chain previous. the dpmi server will invoke the chain, we just return the previous handler datas
    {
        __asm__ __volatile__(
        "mov %%ebp, %0"
        :"=a"(intno)
        );

        //dx:edi
        uint32_t prev_handler_cs = VDPMI_PrevINTs[intno][0].sel;
        uint32_t prev_handler_eip = VDPMI_PrevINTs[intno][0].offset32;
        //bx:esi
        uint32_t prev_handler_ds = VDPMI_PrevINTs[intno][1].sel;
        uint32_t prev_handler_esi = VDPMI_PrevINTs[intno][1].offset32;
        __asm__ __volatile__(
        "nop"
        ::"d"(prev_handler_cs), "D"(prev_handler_eip), "b"(prev_handler_ds),"S"(prev_handler_esi)
        :);
    }

    __asm__ __volatile__(
        "decl %0 \n\t"
        "lss %%ss:(%%esp), %%esp \n\t" 
        //RETF
        "lret\n\t"
        :"+m"(VDPMI_NestedCBCount)
        :"a"(result)
    ); //restore stack
}

BOOL VDPMI_Install_RMINT_Hook(uint32_t intno, VDPMI_RMINT_HOOK rmint_handler, DPMI_REG* preg)
{
    BOOL result = 0;
    uint32_t prev_handler_cs = 0;
    uint32_t prev_handler_eip = 0;
    uint32_t prev_handler_ds = 0;
    uint32_t prev_handler_esi = 0;

    __asm__ __volatile__(
    "movl $0x0F, %%eax \n\t" //function no.
    "movl %%cs, %%edx\n\t" //DX
    "movl %%ds, %%ebx\n\t" //BX
    "lcall *%5 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result),"=d"(prev_handler_cs), "=D"(prev_handler_eip), "=b"(prev_handler_ds), "=S"(prev_handler_esi) //ECX, DX:ESI, BX:EDI: output
    :"m"(VDPMI_Entry),"c"(intno),"D"(&DPMI_INT_Wrapper),"S"(preg) //ECX, DX:EDI, BX:ESI: input
    :
    );

    if(result)
    {
        VDPMI_INT_Handlers[intno] = rmint_handler;
        //save previous handler for chaining
        VDPMI_PrevINTs[intno][0].sel = prev_handler_cs;
        VDPMI_PrevINTs[intno][0].offset32 = prev_handler_eip;
        VDPMI_PrevINTs[intno][1].sel = prev_handler_ds;
        VDPMI_PrevINTs[intno][1].offset32 = prev_handler_esi;
    }
    return result;
}

BOOL VDPMI_Uninstall_RMINT_Hook(uint32_t intno)
{
    BOOL result = FALSE;
    if(!VDPMI_INT_Handlers[intno])
        return result;

    uint32_t prev_handler_cs = VDPMI_PrevINTs[intno][0].sel;
    uint32_t prev_handler_eip = VDPMI_PrevINTs[intno][0].offset32;
    uint32_t prev_handler_ds = VDPMI_PrevINTs[intno][1].sel;
    uint32_t prev_handler_esi = VDPMI_PrevINTs[intno][1].offset32;

    uint32_t dummy0, dummy1, dummy2, dummy3, dummy4; //cannot put input registers in clobber list, use dummy outputs

    __asm__ __volatile__(
    "movl $0x0F, %%eax \n\t" //function no.
    "lcall *%6 \n\t"
    "jnc 1f \n\t"
    "movl $0x0, %0 \n\t"
    "jmp 2f \n\t"
    "1: movl $0x1, %0 \n\t"
    "2: \n\t"
    :"=a"(result), "=c"(dummy0), "=d"(dummy1), "=D"(dummy2), "=b"(dummy2), "=S"(dummy4)
    :"m"(VDPMI_Entry), "c"(intno), "d"(prev_handler_cs), "D"(prev_handler_eip), "b"(prev_handler_ds), "S"(prev_handler_esi) //ECX, DX:EDI, BX:ESI: input
    );

    if(result)
    {
        VDPMI_INT_Handlers[intno] = NULL;
        //save previous handler for chaining
        VDPMI_PrevINTs[intno][0].sel = 0;
        VDPMI_PrevINTs[intno][0].offset32 = 0;
        VDPMI_PrevINTs[intno][1].sel = 0;
        VDPMI_PrevINTs[intno][1].offset32 = 0;
    }
    return result;
}

static void __attribute__((naked)) DPMI_EVT_Wrapper()
{
    //change ds,es
    __asm__ __volatile__(
        "movl $0x4321ABCD, %%edx\n\t" //will be patched by VDPMI_Detect
        "mov %%edx, %%ds \n\t"
        "mov %%edx, %%es \n\t"
        :::"edx"
    );

    //switch to local stack from locked pm stack
    __asm__ __volatile__(
    "movl %0, %%ecx \n\t"
    "incl %0 \n\t"
    "shl $0x3, %%ecx \n\t" //sizeof(SBEMU_FARPTR)
    "movl %%esp, %%edx \n\t"
    "mov %%ss, %%edi \n\t"
    "lss %1(%%ecx), %%esp \n\t"
    "pushl %%edi \n\t"
    "pushl %%edx \n\t"
    :"+m"(VDPMI_NestedCBCount)
    :"m"(VDPMI_Stack)
    :"ecx","edx", "edi","memory"
    );

    uint32_t evt, irq;
    __asm__ __volatile__(
    "nop"
    :"=a"(evt),"=b"(irq)
    );

    {
        if(VDPMI_EVT_Handlers[irq])
            VDPMI_EVT_Handlers[irq](evt);
    }

    __asm__ __volatile__(
        "decl %0 \n\t"
        "lss %%ss:(%%esp), %%esp \n\t" 
        //RETF
        "lret\n\t"
        :"+m"(VDPMI_NestedCBCount)
    ); //restore stack
}