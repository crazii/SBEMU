#ifndef _VDMA_H_
#define _VDMA_H_
//ISA DMA virtualization
//https://wiki.osdev.org/ISA_DMA


#include <stdint.h>
#include "platform.h"

#ifdef __cplusplus
extern "C"
{
#endif

BOOL VDMA_Virtualize(int channel, BOOL enable);
void VDMA_InitIRQ(int channel);

BOOL VDMA_IsEnabled(int channel);
uint32_t VDMA_GetAddress(int channel);
uint32_t VDMA_GetCounter(int channel); //always in bytes, even for 16bit channel (count_reg*2)
uint32_t VDMA_GetIndex(int channel); //always in bytes
void VDMA_SetCounter(int channel, int32_t counter); //counter and returned value always in bytes
uint32_t VDMA_GetSize(int channel); //total size
BOOL VDMA_IsAuto(int channel); //auto init mode
int VDMA_IsWriteMode(int channel); //DMA write mode (device is writing to DMA)
int VDMA_WriteData(int channel, uint8_t data);

#ifdef __cplusplus
}
#endif

#endif//_VDMA_H_