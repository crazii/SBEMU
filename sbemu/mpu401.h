#ifndef _MPU401_H_
#define _MPU401_H_

#include <stdbool.h>
#include <stdint.h>

typedef uint32_t Bitu; // there's also a definition of this in dbopl.h
typedef int32_t Bits;
typedef uint8_t Bit8u;
typedef uint16_t Bit16u;

typedef uint32_t (*UART_IO)(uint32_t port, uint32_t val, uint32_t out);

Bitu MPU401_ReadStatus(void);
void MPU401_WriteCommand(Bitu val);
Bitu MPU401_ReadData(void);
void MPU401_WriteData(Bitu val);
void MPU401_Init(int intelligent, UART_IO uart_io);
bool MPU401_IRQTriggered(void);
void MPU401_SetSampleRate(int rate);
void MPU401_Update(int samples);

#endif
