#ifndef _IOTRAP_H_
#define _IOTRAP_H_
#include "platform.h"

typedef uint32_t (*SBEMU_IOTRAP_HANDLER)(uint32_t port, uint32_t val, uint32_t out);

typedef struct SBEMU_IODispatchTable
{
    uint32_t    port;
    SBEMU_IOTRAP_HANDLER handler;
}SBEMU_IODT;

typedef struct SBEMU_IOPorTrap
{
    uint32_t memory;
}SBEMU_IOPT;

#define SBEMU_IOPT_ISVALID(SBEMU_IOPT_ptr) (!!((SBEMU_IOPT_ptr)->memory))

//used internally
typedef struct SBEMU_IODT_LINK
{
    SBEMU_IODT* iodt; //owner
    uint8_t* states; //owner
    int count;
    struct SBEMU_IODT_LINK* prev; //observer
    struct SBEMU_IODT_LINK* next; //observer
}SBEMU_IODT_LINK;

void UntrappedIO_OUT(uint16_t port, uint8_t value);
uint8_t UntrappedIO_IN(uint16_t port);

//pass trap chain to previous handler. for IN, return value is ignored.
//this is needed to call builtin port trap handlers of VDPMI.
//IOTRAP_CHAIN_PREVIOUS is generally needed for port 40h-43h, and all DMA ports,
//because those are handled by VDPMI.
#define IOTRAP_CHAIN_PREVIOUS 0xF0000000

#endif