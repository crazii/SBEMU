#include "vdma.h"
#include "../vdpmi.h"
#include "dpmi/dbgutil.h"

static uint32_t VDMA_Handles[8];
static VDPMI_VDMA_State VDMA_State[8];

static uint32_t VDMA_LAddr[8];

//query state actively, not needed, using callback is OK
#define VDMA_GET_STATE_ACTIVELY 0
//use mmap directly (1) or use VDMA_Get_Region_Info (0)
//mmap only works for VDPMI with 1:1 identity mapping
//VDMA_Get_Region_Info is better because it is theoretically correct
#define VDMA_USEMMAP 0

#if VDMA_GET_STATE_ACTIVELY

static BOOL VDMA_StateOK[8];

#define VDMA_CHECKSTATE(ch) do { \
    if(!VDMA_StateOK[ch]) \
    { \
        VDMA_StateOK[ch] = VDPMI_VDMA_GetState(VDMA_Handles[ch], &VDMA_State[ch]); \
        if(!VDMA_StateOK[ch]) \
            return 0; \
    } \
} while(0)

#else

#define VDMA_CHECKSTATE(ch) 

#endif

#if VDMA_USEMMAP
static uint32_t VDMA_Addr[8];
static uint32_t VDMA_Size[8];
static BOOL VDMA_Mapped[8];

static void VDMA_UpdateMMAP(int channel, uint32_t addr, uint32_t bytes)
{
    if(VDMA_LAddr[channel] != 0
        && !(addr >= VDMA_Addr[channel] && addr+bytes-1 <= VDMA_Addr[channel]+VDMA_Size[channel]))
    {
        _LOG("DMA_ADDR unmap: %x\n", VDMA_LAddr[channel]);
        if(VDMA_Mapped[channel])
            DPMI_UnmappMemory(VDMA_LAddr[channel]);
        VDMA_LAddr[channel] = 0;
        VDMA_Mapped[channel] = FALSE;
    }

    if(VDMA_LAddr[channel] == 0 && addr != 0)
    {
        VDMA_Addr[channel] = addr&~0xFFF;
        _LOG("DMA_ADDR map: %x\n", VDMA_Addr[channel]);
        VDMA_Size[channel] = align(max(addr-VDMA_Addr[channel]+bytes-1, 64*1024), 4096);
        if(addr < 0x100000)
            VDMA_LAddr[channel] = VDMA_Addr[channel];
        else
        {
            VDMA_LAddr[channel] = DPMI_MapMemory(VDMA_Addr[channel], VDMA_Size[channel]);
            VDMA_LAddr[channel] += (VDMA_Addr[channel]-addr);
            VDMA_Mapped[channel] = TRUE;
        }
    }
}

#define VDMA_Ummap(ch) VDMA_UpdateMMAP(ch, 0, 0, 1)
#endif

static BOOL VDMA_Callback(uint32_t vdma_handle, uint32_t flags, VDPMI_VDMA_State* state)
{
    int ch = -1;
    for(int i = 0; i < countof(VDMA_Handles); ++i)
    {
        if(VDMA_Handles[i] == vdma_handle)
        {
            ch = i;
            break;
        }
    }

    if(ch == -1)
        return TRUE;

    VDMA_State[ch] = *state;

    uint32_t bytes = VDMA_GetSize(ch);

    if( VDMA_IsEnabled(ch) && (VDMA_State[ch].base_addr | VDMA_State[ch].page) && bytes)
    {
        //BOTH should be OK, the second is the standard way: always return physical addr, and do the mmap.
        #if VDMA_USEMMAP //VDPMI uses identity map (EMS are guaratee to be mapped, only UMB without VDS is wrong)
        uint32_t addr = VDMA_State[ch].base_addr | (VDMA_State[ch].page<<16);
        VDMA_UpdateMMAP(ch, addr, bytes);
        #else
        //we can always use linear address without mmap
        uint32_t la = 0, pa = 0, size = 0;
        if(VDPMI_VDMA_GetRegionInfo(VDMA_Handles[ch], &la, &pa, &size))
        {
            //pa could be a buffer_id from VDS (behavior of ms VDMAD), and on such case only linear address is available
            //so we don't need the pa and use la directly
            VDMA_LAddr[ch] = la;
        }
        else
            VDMA_LAddr[ch] = 0;
        #endif
    }

    return FALSE; //no need to do DMA contrller IO
}

BOOL VDMA_Virtualize(int channel, BOOL enable)
{
    if(channel >= 0 && channel <= 7)
    {
        if(enable)
            VDMA_Handles[channel] = VDPMI_VDMA_Virtualize(channel, &VDMA_Callback);
        else
        {
            #if VDMA_USEMMAP
            VDMA_Ummap(channel);
            #endif

            VDPMI_VDMA_Unvirtualize(VDMA_Handles[channel]);
            VDMA_Handles[channel] = 0;
        }
    }
    return VDMA_Handles[channel] != 0;
}

void VDMA_InitIRQ(int channel)
{
    #if VDMA_GET_STATE_ACTIVELY
    VDMA_StateOK[channel] = FALSE;
    #endif
}

BOOL VDMA_IsEnabled(int channel)
{
    VDMA_CHECKSTATE(channel);
    return (VDMA_State[channel].mask&(1<<channel)) == 0; //channel not masked?
}

uint32_t VDMA_GetAddress(int channel)
{
    return VDMA_LAddr[channel];
}

uint32_t VDMA_GetCounter(int channel)
{
    VDMA_CHECKSTATE(channel);
    return (VDMA_State[channel].cur_cnt + 1) << (channel >= 4 ? 1 : 0);
}

uint32_t VDMA_GetIndex(int channel)
{
    VDMA_CHECKSTATE(channel);
    //always +1 incase cur_cnt is 0xFFFF
    return (uint32_t)((uint16_t)(VDMA_State[channel].base_cnt+1)) - (uint32_t)((uint16_t)(VDMA_State[channel].cur_cnt+1)) << (channel >= 4 ? 1 : 0);
}

void VDMA_SetCounter(int channel, int32_t counter)
{
    VDMA_CHECKSTATE(channel);
    counter >>= (channel >= 4 ? 1 : 0); //to real counts
    --counter;

    if(counter > VDMA_State[channel].base_cnt)
        counter = VDMA_State[channel].base_cnt;
    if(counter < 0)
    {
        counter = 0xFFFF;
        if(VDMA_IsAuto(channel))
            counter = VDMA_State[channel].base_cnt;
    }
    VDMA_State[channel].cur_cnt = counter;

    uint32_t index_c = (uint32_t)((uint16_t)(VDMA_State[channel].base_cnt+1)) - (uint32_t)((uint16_t)(VDMA_State[channel].cur_cnt+1));
    #if 0 //ISA DMA controller never changes page register.
    uint32_t base = VDMA_State[channel].base_addr + (VDMA_State[channel].page<<16);
    base += (uint16_t)(VDMA_State[channel].base_cnt - VDMA_State[channel].cur_cnt);
    VDMA_State[channel].cur_addr = VDMA_State[channel].base_addr = base&0xFFFF;
    VDMA_State[channel].page = (base>>16)&0xFF;
    #else
    VDMA_State[channel].cur_addr = VDMA_State[channel].base_addr + index_c;
    #endif

    VDPMI_VDMA_SetState(VDMA_Handles[channel], &VDMA_State[channel]);
}

uint32_t VDMA_GetSize(int channel)
{
    return (VDMA_State[channel].base_cnt + 1) << (channel >= 4 ? 1 : 0);
}

int VDMA_IsAuto(int channel)
{
    VDMA_CHECKSTATE(channel);
    return VDMA_State[channel].mode&(1<<4);
}

int VDMA_IsWriteMode(int channel)
{
    VDMA_CHECKSTATE(channel);
    return (VDMA_State[channel].mode&0x0C) == 0x04;
}

int VDMA_WriteData(int channel, uint8_t data)
{
    if(VDMA_IsWriteMode(channel))
    {
        uint32_t addr = VDMA_GetAddress(channel);
        int32_t index = VDMA_GetIndex(channel);
        uint32_t count = VDMA_GetCounter(channel);
        
        if(count >= 1)
        {
            _LOG("dmaw: %x, %d c=%d\n", addr+index, data, count);
            #if VDMA_USEMMAP
            VDMA_UpdateMMAP(channel, addr, VDMA_GetSize(channel));
            DPMI_LMemcpy(VDMA_LAddr[channel]+index, DPMI_PTR2L(&data), 1);
            #else
            if(VDMA_LAddr[channel]) DPMI_LMemcpy(VDMA_LAddr[channel]+index, DPMI_PTR2L(&data), 1); //VDMA_LAddr[channel] should be set valid on callback
            #endif
            VDMA_SetCounter(channel, count-1);
            return 1;
        }
    }
    return 0;
}