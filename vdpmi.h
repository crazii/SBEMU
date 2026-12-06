#ifndef _VDPMI_H_
#define _VDPMI_H_
#include "iotrap.h"
#include "sbemu/dpmi/dpmi.h"

//client mode drvier for VDPMI

//irq handler returned in EAX
//skip passing IRQ to vm
#define VDPMI_DRVF_SKIPVM 0x80000000L

//DPMI server event in EAX
#define VDPMI_EVT_ACTIVATE 0x00000001L
#define VDPMI_EVT_DEACTIVATE 0x00000000L

BOOL VDPMI_Detect();

//install io port traps, MUST be done before VDPMI_InstallISR

BOOL VDPMI_Install_IOPortTrap(SBEMU_IODT* inputp iodt, uint16_t count, SBEMU_IOPT* outputp iopt);

BOOL VDPMI_Uninstall_IOPortTrap(SBEMU_IOPT* inputp iopt);

void VDPMI_UntrappedIO_Write(uint16_t port, uint8_t value);
uint8_t VDPMI_UntrappedIO_Read(uint16_t port);

//install client mode driver
typedef void(*VDPMI_EVT_HANDLER)(int);

BOOL VDPMI_InstallISR(uint8_t irq, void(*irqhandler)(), VDPMI_EVT_HANDLER evt_handler, DPMI_ISR_HANDLE* handle);
BOOL VDPMI_UninstallISR(DPMI_ISR_HANDLE* handle);

//raise virq
BOOL VDPMI_RaiseIRQ(uint8_t irq);

//get physical addr from linear addr
//NOT used anymore
uint32_t VDPMI_GetPhysicalAddr(uint32_t laddr);

//Virtual DMA

//same as DMA_State_Struc for win9x
typedef struct _VDMA_State
{
    uint8_t mode;
    uint8_t commnad;
    uint8_t request;
    uint8_t mask;
    uint16_t base_addr;
    uint16_t base_cnt;
    uint16_t cur_addr;
    uint16_t cur_cnt;
    union
    {
        struct
        {
            uint8_t page;
            uint8_t page_high;
        };
        uint16_t base_high;
    };
}VDPMI_VDMA_State;

//callback flags for field of changes
#define VDMAS_ADDR (1<<0)
#define VDMAS_COUNT (1<<1)
#define VDMAS_MODE (1<<2)
#define VDMAS_MASK (1<<3)
#define VDMAS_PAGE (1<<4)

//the return value indicating whether perform phyiscal DMA controller port IO
typedef BOOL (*VDPMI_VDMA_CB)(uint32_t vdma_handle, uint32_t flags, VDPMI_VDMA_State* state);

//return VDMA handle, 0 if fails
//MUST be done after VDPMI_InstallISR
uint32_t VDPMI_VDMA_Virtualize(uint32_t channel, VDPMI_VDMA_CB cb);

BOOL VDPMI_VDMA_Unvirtualize(uint32_t vdma_handle);
BOOL VDPMI_VDMA_GetState(uint32_t vdma_handle, VDPMI_VDMA_State* s);
BOOL VDPMI_VDMA_SetState(uint32_t vdma_handle, const VDPMI_VDMA_State* s);
BOOL VDPMI_VDMA_GetRegionInfo(uint32_t vdma_handle, uint32_t* la, uint32_t *pa, uint32_t* size);

//allocate small bytes from VDPMI server
//returns seg:off far address or 0 if failed
//NOT used anymore
uint32_t VDPMI_AllocRMMemory(uint32_t bytes);

//the return value indicates whether to chain the INT
typedef BOOL (*VDPMI_RMINT_HOOK)();

//install RM hook in PM without touching IVT
//MUST be done after VDPMI_InstallISR
BOOL VDPMI_Install_RMINT_Hook(uint32_t intno, VDPMI_RMINT_HOOK rmint_handler, DPMI_REG* preg);

BOOL VDPMI_Uninstall_RMINT_Hook(uint32_t intno);

#endif //_VDPMI_H_
