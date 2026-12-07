#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <conio.h>
#include <stdbool.h>
#include <dos.h>
#include <stdarg.h>
#include <dpmi/dbgutil.h>
#include <sbemucfg.h>
#include <pic.h>
#include <opl3emu.h>
#include <vdma.h>
#include <sbemu.h>
#include <vmpu.h>
#include <vgus.h>
#include <vdisney.h>
#include <vpcspeaker.h>
#include <fpus.h>
#include "vdpmi.h"
#include "serial.h"
#include "utility.h"

#include <au_cards/au_cards.h>
#include <au_cards/pcibios.h>

extern void _go32_dpmi_set_iret_eax(unsigned val, unsigned esp, unsigned ss);
extern unsigned int _go32_dpmi_get_eax(unsigned esp, unsigned ss);

#define PROGNAME "SBEMU"

static BOOL MAIN_TSRed;

#ifndef MAIN_SBEMU_VER
#define MAIN_SBEMU_VER "1.0 beta7"
#endif

#define MAIN_PCM_RESAMPLE_INTERPOLATION 0 //causing slight noises, don't enable
#define MAIN_VMPU_HDPMI_MEMFIX 1 //workaround hdpmi bug that a TSR allocated memory being treated as primary client's, also better by avoiding DPMI memory fragments
                            //details on '_freeclientmemory' at I31MEM.ASM of HDPMI.
#define MAIN_TSRINT_USE_SIGNATURE 1 //use signature number for tsr int instead of rm strings to avoid memory usage

//we can enable IF but VIF cannot be enabled because we don't know if current vm is safe for (virtual) interrupts,
//and the primary client's rm stack will be used for rm ints and it is not safe when VIF=0.
//TODO: shedule for event when VIF=1, e.g. Call_When_VM_Ints_Enabled (not supported by VDPMI yet, no temporary implementation and wait for VxD)
#define MAIN_SETIF 1

#if MAIN_SETIF
#define SETIF() __asm __volatile__ ("sti")
#define RESETIF() __asm __volatile__ ("cli")
#else
#define SETIF() 
#define RESETIF() 
#endif

#if SBEMU_VMPU 

#define VMPU_ENABLED (MAIN_Options[OPT_VMPU_VOICES].value)

#if MAIN_VMPU_HDPMI_MEMFIX

#define MAIN_VMPU_MEMSIZE (7*1024*1024) //OK for a 4M SF and a 6M (Yamaha XG) SF with TSF_FLOAT_LUT

static void* VMPU_Mem; //pre-alloc mem. this works because free() does not return dpmi memory immediately to dpmi host.

#define MAIN_VMPU_ALLOCMEM() while(!VMPU_Mem) { \
    VMPU_Mem = malloc(MAIN_VMPU_MEMSIZE); \
    if(!VMPU_Mem) { MAIN_CPrintf(RED, "Failed to allocate memory.\n"); exit(-1); } \
}

#define MAIN_VMPU_FREEMEM() do { \
    if(VMPU_Mem) {free(VMPU_Mem); VMPU_Mem = NULL; } \
} while(0)
#endif //MAIN_VMPU_HDPMI_MEMFIX

#else //SBEMU_VMPU

#define VMPU_ENABLED FALSE

#endif

static mpxplay_audioout_info_s aui = {0};
static mpxplay_audioout_info_s fm_aui = {0};
static mpxplay_audioout_info_s mpu401_aui = {0};
static BOOL aui_started;
static const uint32_t AUI_STOP_DELAY = 128; //delay of interrupt count to stop sound card
static uint32_t aui_stop_delay;

#define MAIN_PCM_SAMPLESIZE 16384
static uint8_t MAIN_PCI_CONFIG[4096];
static int16_t MAIN_OPLPCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCMResample[MAIN_PCM_SAMPLESIZE];
#if MAIN_PCM_RESAMPLE_INTERPOLATION
static int16_t MAIN_LastResample[SBEMU_CHANNELS];
static int MAIN_LastSBRate = 0;
#endif

static DPMI_ISR_HANDLE MAIN_IntHandlePM;
static DPMI_REG MAIN_RMIntREG;
static uint8_t MAIN_VDPMI_Present = 0;
static uint32_t MAIN_OriPICMask;

SBEMU_EXTFUNS MAIN_SbemuExtFun;

static void MAIN_Interrupt();
static void MAIN_InterruptPM(unsigned esp, unsigned ss);
static void MAIN_EventHandler(int evt);

#if MAIN_TSRINT_USE_SIGNATURE
#define MAIN_TSR_INT 0x2D   //AMIS multiplex. this is a non-std installation check without using string ids, but uses 2 dword registers
#define MAIN_TSR_INTSTART_ID 0xFF
#define MAIN_INTSIG1 0x5BE0FF00UL
#define MAIN_INTSIG2 0x4D454253UL
#define MAIN_INTREPLY1 0x5BE0A5A5
#define MAIN_INTREPLY2 0x534559
#else
#define MAIN_TSR_INT 0x2D   //AMIS multiplex. TODO: 0x2F?
#define MAIN_TSR_INTSTART_ID 0x01 //start id
static uint32_t MAIN_ISR_DOSID;
static const char MAIN_ISR_DOSID_String[] = "Crazii  SBEMU   Sound Blaster emulation on AC97"; //8:8:asciiz
#endif
static DPMI_ISR_HANDLE MAIN_TSRIntHandle;
static DPMI_REG MAIN_TSRREG;
static uint32_t MAIN_TSR_INT_FNO = MAIN_TSR_INTSTART_ID;
static void MAIN_TSR_InstallationCheck();
static BOOL MAIN_TSR_Interrupt();

#define HW_FM_HANDLER(n) do {\
  if (fm_aui.fm) {                                                      \
    if (out) {                                                          \
      if (fm_aui.card_handler->card_fm_write) {                         \
        fm_aui.card_handler->card_fm_write(&fm_aui, n, (uint8_t)(val & 0xff)); \
        return 0;                                                     \
      }                                                                 \
    } else {                                                            \
      if (fm_aui.card_handler->card_fm_read)                            \
        return fm_aui.card_handler->card_fm_read(&fm_aui, n);           \
    }                                                                   \
  }                                                                     \
  return 0;                                                             \
  } while (0)

static uint32_t MAIN_OPL3_388(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_PrimaryWriteIndex(val) : OPL3EMU_PrimaryRead(val);
}
static uint32_t MAIN_OPL3_389(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_PrimaryWriteData(val) : OPL3EMU_PrimaryRead(val);
}
static uint32_t MAIN_OPL3_38A(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_SecondaryWriteIndex(val) : OPL3EMU_SecondaryRead(val);
}
static uint32_t MAIN_OPL3_38B(uint32_t port, uint32_t val, uint32_t out)
{
  return out ? OPL3EMU_SecondaryWriteData(val) : OPL3EMU_SecondaryRead(val);
}

static uint32_t MAIN_HW_OPL3_388(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(0);
}
static uint32_t MAIN_HW_OPL3_389(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(1);
}
static uint32_t MAIN_HW_OPL3_38A(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(2);
}
static uint32_t MAIN_HW_OPL3_38B(uint32_t port, uint32_t val, uint32_t out)
{
  HW_FM_HANDLER(3);
}

static uint32_t MAIN_SB_MixerAddr(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_WriteAddr(port, val), 0) : val;
}
static uint32_t MAIN_SB_MixerData(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_Write(port, val), 0) : SBEMU_Mixer_Read(port);
}
static uint32_t MAIN_SB_DSP_Reset(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_DSP_Reset(port, val), 0) : val;
}
static uint32_t MAIN_SB_DSP_Read(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? 0 : SBEMU_DSP_Read(port);
}
static uint32_t MAIN_SB_DSP_Write(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_DSP_Write(port, val), 0) : SBEMU_DSP_WriteStatus(port);
}
static uint32_t MAIN_SB_DSP_ReadStatus(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? 0 : (val &=~0xFF, val |= SBEMU_DSP_ReadStatus(port));
}
static uint32_t MAIN_SB_DSP_ReadINT16BitACK(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? 0 : (val &=~0xFF, val |= SBEMU_DSP_INT16ACK(port));
}

int mpu_state = 0;
#define MPU_DEBUG 0
#if MPU_DEBUG
static int mpu_debug = 0;
static int mpu_dbg_ctr = 0;
#endif

static uint32_t MAIN_MPU_330(uint32_t port, uint32_t val, uint32_t out)
{
#if MPU_DEBUG
  if (mpu_debug) {
    if (out) {
      if (mpu_debug >= 2) {
        mpu_dbg_ctr++;
        char c = ' ';
        if (mpu_dbg_ctr == 26) {
          c = '\n';
          mpu_dbg_ctr = 0;
        }
        DBG_Logi("%02x%c", val, c);
      }
    } else {
      DBG_Logi("r%x\n", mpu_state);
    }
  }
#endif
  if (out) {
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_write)
      mpu401_aui.card_handler->card_mpu401_write(&mpu401_aui, 0, (uint8_t)(val & 0xff));
    ser_putbyte((int)(val & 0xff));
    return 0;
  } else {
    uint8_t val, hwval, hwval_valid = 0;
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_read) {
      hwval = mpu401_aui.card_handler->card_mpu401_read(&mpu401_aui, 0);
      if (!mpu401_aui.mpu401_softread)
        hwval_valid = 1;
    }
    if (mpu_state == 1) {
      mpu_state = 0;
      val = 0xfe;
    } else if (mpu_state == 2) {
      mpu_state = 4;
      val = 0xfe;
    } else {
      val = 0;
    }
    if (hwval_valid)
      return hwval;
    else
      return val;
  }
}
static uint32_t MAIN_MPU_331(uint32_t port, uint32_t val, uint32_t out)
{
#if MPU_DEBUG
  if (mpu_debug) {
    if (out) {
      DBG_Logi("s%x\n", val);
    } else {
      if (mpu_dbg_ctr < 10 && mpu_state <= 2) {
        DBG_Logi("sr%x\n", mpu_state);
        mpu_dbg_ctr++;
      }
    }
  }
#endif
  if (out) {
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_write)
      mpu401_aui.card_handler->card_mpu401_write(&mpu401_aui, 1, (uint8_t)(val & 0xff));
    if (val == 0xff) { // Reset
#if MPU_DEBUG
      mpu_dbg_ctr = 0;
#endif
      mpu_state = 1;
    } else if (val == 0x3f) { // UART mode
#if MPU_DEBUG
      mpu_dbg_ctr = 0;
#endif
      mpu_state = 2;
    }
    return 0;
  }
  if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_read) {
    uint8_t hwval = mpu401_aui.card_handler->card_mpu401_read(&mpu401_aui, 1);
    if (!mpu401_aui.mpu401_softread)
      return hwval;
  }
  if ((mpu_state & 3) == 0) {
    return 0x80;
  } else {
    return 0;
  }
}

static SBEMU_IODT MAIN_MPUIODT[2] =
{
    0x330, &MAIN_MPU_330,
    0x331, &MAIN_MPU_331
};

static SBEMU_IODT MAIN_OPL3IODT[4] =
{
    0x388, &MAIN_OPL3_388,
    0x389, &MAIN_OPL3_389,
    0x38A, &MAIN_OPL3_38A,
    0x38B, &MAIN_OPL3_38B
};

static SBEMU_IODT MAIN_HW_OPL3IODT[4] =
{
    0x388, &MAIN_HW_OPL3_388,
    0x389, &MAIN_HW_OPL3_389,
    0x38A, &MAIN_HW_OPL3_38A,
    0x38B, &MAIN_HW_OPL3_38B
};

static SBEMU_IODT MAIN_SB_IODT[13] =
{ //MAIN_Options[OPT_ADDR].value will be added at runtime
    0x00, &MAIN_OPL3_388,
    0x01, &MAIN_OPL3_389,
    0x02, &MAIN_OPL3_38A,
    0x03, &MAIN_OPL3_38B,
    0x04, &MAIN_SB_MixerAddr,
    0x05, &MAIN_SB_MixerData,
    0x06, &MAIN_SB_DSP_Reset,
    0x08, &MAIN_OPL3_388,
    0x09, &MAIN_OPL3_389,
    0x0A, &MAIN_SB_DSP_Read,
    0x0C, &MAIN_SB_DSP_Write,
    0x0E, &MAIN_SB_DSP_ReadStatus,
    0x0F, &MAIN_SB_DSP_ReadINT16BitACK,
};

SBEMU_IOPT OPL3IOPT;
SBEMU_IOPT MPUIOPT;
SBEMU_IOPT MAIN_SB_IOPT;

#if SBEMU_PCSPEAKER
SBEMU_IODT MAIN_PCSPEAKER_IODT[3] = 
{
    0x42, &VPCSPEAKER_IOHandler,
    0x43, &VPCSPEAKER_IOHandler,
    0x61, &VPCSPEAKER_IOHandler,
};
SBEMU_IOPT MAIN_PCSPEAKER_IOPT;
#endif

#if SBEMU_DISNEY
// Ports 0x378 (Data), 0x379 (Status), 0x37A (Control)
SBEMU_IODT MAIN_DISNEY_IODT[3] =
{
    VDISNEY_BASE + 0, &VDISNEY_IOHandler,
    VDISNEY_BASE + 1, &VDISNEY_IOHandler,
    VDISNEY_BASE + 2, &VDISNEY_IOHandler,
};
SBEMU_IOPT MAIN_DISNEY_IOPT;
#endif

#if SBEMU_GUS
// GUS IO handler — single entry point dispatching all GUS ports
static uint32_t MAIN_GUS_IO(uint32_t port, uint32_t val, uint32_t out)
{
    return VGUS_IOHandler(port, val, out);
}

// GUS IO descriptor table: 2X0..2XF + 3X0..3X7 (24 ports total, base filled at runtime)
#define MAIN_GUS_IODT_COUNT 24
static SBEMU_IODT MAIN_GUS_IODT[MAIN_GUS_IODT_COUNT];
static SBEMU_IOPT MAIN_GUS_IOPT;

static void MAIN_GUS_FillIODT(int base)
{
    int idx = 0;
    // Map all 16 ports in 2X0..2XF group
    for(int i = 0; i < 16; i++) {
        MAIN_GUS_IODT[idx].port = base + i;
        MAIN_GUS_IODT[idx].handler = &MAIN_GUS_IO;
        idx++;
    }
    // Map all 8 ports in 3X0..3X7 group
    for(int i = 0; i < 8; i++) {
        MAIN_GUS_IODT[idx].port = base + 0x100 + i;
        MAIN_GUS_IODT[idx].handler = &MAIN_GUS_IO;
        idx++;
    }
}
#endif // SBEMU_GUS

#if SBEMU_GUS
// Forward declaration — full definition is later in this file.
static void MAIN_InvokeIRQ(uint8_t irq);
// ---------------------------------------------------------------------------
// MAIN_GUS_ProcessDMA — service a pending GUS DMA transfer immediately.
// Called both as an on-demand callback (triggered from the I/O trap when
// register 0x41 is written) AND as a backup path inside the audio interrupt.
// Extracting it here avoids duplicating the mapping / transfer logic.
// ---------------------------------------------------------------------------
static void MAIN_GUS_ProcessDMA(void)
{
    VGUS_State* gstate = VGUS_GetState();
    if(!gstate) return;
    if(!(gstate->dma_ctrl & VGUS_DMA_ENABLE)) return;
    if(gstate->dma_ctrl  & VGUS_DMA_DONE)     return; // already complete

    int      gus_dma = gstate->dma;
    int32_t  count   = VDMA_GetCounter(gus_dma);
    uint32_t addr    = VDMA_GetAddress(gus_dma);

    if(count <= 0 || count > 65536) return; // sanity: max ISA DMA burst

    uint32_t mapped   = 0;
    BOOL     is_mapped = FALSE;
    if(addr < 0x100000)
        mapped = addr;            // conventional memory — no mapping needed
    else
    {
        mapped    = DPMI_MapMemory(addr, count);
        is_mapped = TRUE;
    }

    if(mapped)
    {
        VGUS_DMATransfer((uint8_t*)mapped, count);
        if(is_mapped)
            DPMI_UnmappMemory(mapped);

        if (gstate->dma_irq_pending) {
            gstate->dma_irq_pending = 0;
            MAIN_InvokeIRQ(gstate->irq);
        }
    }
}
#endif // SBEMU_GUS (ProcessDMA)

#define MAIN_SETCMD_INTRL 0x80000000L //hack: internal. used by TSR communication
#define MAIN_SETCMD_CHGD 0x40000000L //value changed (extra states)
#define OPT_CHANGED(i) (MAIN_Options[i].setcmd&MAIN_SETCMD_CHGD)

#define MAIN_SETCMD_SET 0x01 //set in command line
#define MAIN_SETCMD_HIDDEN 0x02 //hidden flag on report
#define MAIN_SETCMD_BASE10 0x04 //use decimal value (default hex)
#define MAIN_SETCMD_STR 0x08 //string
#define MAIN_SETCMD_STRCS 0x10 //case sensitive
#define MAIN_SETCMD_STRCPY 0x20 //a copy of string, needs free

struct MAIN_OPT
{
    const char* option;
    const char* desc;
    int value;
    int setcmd; //set by command line
}MAIN_Options[] =
{
    "/?", "Show this help screen", FALSE, 0,
    "/DBG", "Debug output (0=console, 1=COM1, 2=COM2, 3=COM3, 4=COM4, otherwise base address)", 0, 0,

    "/A", "IO address (220 or 240) [*]", 0x220, 0,
    "/I", "IRQ number (5 or 7 or 9) [*]", 7, 0,
    "/D", "8-bit DMA channel (0, 1 or 3) [*]", 1, 0,
    "/T", "SB Type (1, 2 or 3=SB; 4 or 5=SBPro; 6=SB16) [*]", 5, 0,
    "/H", "16-bit (\"high\") DMA channel (5, 6 or 7) [*]", 5, 0,

    "/OPL", "Enable OPL3 emulation", TRUE, 0,

    "/O", "Select output. 0: headphone, 1: speaker (Intel HDA) or S/PDIF (Xonar DG)", 1, 0,
    "/VOL", "Set master volume (0-" STR(SBEMU_VOLUME_MAX) ")", 80, MAIN_SETCMD_BASE10,

    "/K", "Internal sample rate", 22050, MAIN_SETCMD_BASE10,
    "/FIXTC", "Fix time constant to match 11/22/44 kHz sample rate", TRUE, 0,
    "/SCL", "List installed sound cards", 0, MAIN_SETCMD_HIDDEN,
    "/SCFM", "Select FM(OPL) sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SCMPU", "Select MPU-401 sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SC", "Select sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/R", "Reset sound card driver", 0, MAIN_SETCMD_HIDDEN,
    "/P", "UART mode MPU-401 IO address [*]", 0x330, 0,
    "/MCOM", "UART mode MPU-401 COM port (1=COM1, 2=COM2, 3=COM3, 4=COM4, 9:HW MPU only, otherwise base address)", 9, 0,
    "/COML", "List installed COM ports", 0, MAIN_SETCMD_HIDDEN,
#if SBEMU_PCSPEAKER
    "/PCS", "Enable PC Speaker emulation", 1, 0,
#endif
#if SBEMU_DISNEY
    "/DSS", "Enable Disney Sound Source emulation", 1, 0,
#endif
#if SBEMU_GUS
    "/GUS",  "Enable Gravis UltraSound emulation (0=disabled)", 0, MAIN_SETCMD_BASE10,
    "/GA",   "GUS I/O base address (220 or 240)", 0x240, 0,
    "/GI",   "GUS IRQ number (3,5,7,11,12,15)", 5, MAIN_SETCMD_BASE10,
    "/GD",   "GUS DMA channel (1,3,5,6,7)", 1, MAIN_SETCMD_BASE10,
#endif
#if MPU_DEBUG
    "/MDBG", "Enable MPU-401 debugging (0 to disable, 1 or 2 to enable)", 0, 0,
#endif
#if SBEMU_VMPU
    "/VMPU","Virtual MPU max voices ([32-256]. 1=64, 0=disabled)", 0, MAIN_SETCMD_BASE10 | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN), //voice num also act as a switch. 0:turn off VMPU
    "/VMSF", "VMPU Soundfont2 file", (uintptr_t)VMPU_DEF_SF2, MAIN_SETCMD_STR | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN), //NOTE: string ptr to int conversion always safe for 32bit code
    "/VMSFBF", "", 0, MAIN_SETCMD_INTRL|MAIN_SETCMD_HIDDEN,
#endif
    "/U", "Unload " PROGNAME, 0, MAIN_SETCMD_HIDDEN,
    NULL, NULL, 0,
};
enum EOption
{
    OPT_Help,
    OPT_DEBUG_OUTPUT,

    OPT_ADDR,
    OPT_IRQ,
    OPT_DMA,
    OPT_TYPE,
    OPT_HDMA,
    OPT_OPL,
    OPT_OUTPUT,
    OPT_VOL,
    OPT_RATE,
    OPT_FIX_TC,
    OPT_SCLIST,
    OPT_SCFM,
    OPT_SCMPU,
    OPT_SC,
    OPT_RESET,
    OPT_MPUADDR,
    OPT_MPUCOMPORT,
    OPT_COMPORTLIST,
#if SBEMU_PCSPEAKER
    OPT_VPCS,
#endif
#if SBEMU_DISNEY
    OPT_VDISNEY,
#endif
#if SBEMU_GUS
    OPT_GUS,
    OPT_GUS_ADDR,
    OPT_GUS_IRQ,
    OPT_GUS_DMA,
#endif
#if MPU_DEBUG
    OPT_MDBG,
#endif
#if SBEMU_VMPU
    OPT_VMPU_VOICES,
    OPT_VMPU_SF,
    OPT_VMPU_SFBUF,
#endif
    OPT_UNLOAD,
    OPT_COUNT,
};

//T1~T6 maps
static const char* MAIN_SBTypeString[] =
{
    "0",
    "1.0/1.5",
    "Pro (old)",
    "2.0",
    "Pro",
    "Pro",
    "16",
};
static int MAIN_SB_DSPVersion[] =
{
    0,
    0x0100,
    0x0300,
    0x0202,
    0x0302,
    0x0302,
    0x0400,
};

static void MAIN_InvokeIRQ(uint8_t irq) //generate virtual IRQ
{
    VDPMI_RaiseIRQ(irq);
}

static void MAIN_SoundStart() //start sound callback. sound auto stops so there's no stop cb.
{
    if(!aui_started)
    {
        PIC_UnmaskIRQ(aui.card_irq);
        pcibios_enable_interrupt(aui.card_pci_dev);
        AU_prestart(&aui);
        AU_start(&aui);
        aui_started = TRUE;
        aui_stop_delay = 0;
    }
}

static void MAIN_SetBlasterEnv(struct MAIN_OPT* opt) //alter BLASTER env.
{
    char buf[256];
    if(opt[OPT_TYPE].value != 6) //T5 not working for some games, should use T4 for SBPro (t=4/5)
        sprintf(buf, "A%x I%x D%x P%x T%x", opt[OPT_ADDR].value, opt[OPT_IRQ].value, opt[OPT_DMA].value, opt[OPT_MPUADDR].value, opt[OPT_TYPE].value == 5 ? 4 : opt[OPT_TYPE].value);
    else
        sprintf(buf, "A%x I%x D%x T%x H%x P%x", opt[OPT_ADDR].value, opt[OPT_IRQ].value, opt[OPT_DMA].value, opt[OPT_TYPE].value, opt[OPT_HDMA].value, opt[OPT_MPUADDR].value);
    #ifdef DJGPP //makes vscode happy
    setenv("BLASTER", buf, TRUE);
    #endif
}

#if SBEMU_GUS
static void MAIN_SetUltraSndEnv(struct MAIN_OPT* opt)
{
    // ULTRASND format: A<base>,D<dma8>,D<dma16>,I<irq>,I<irq>
    // e.g.: "240,1,1,5,5"
    char buf[64];
    sprintf(buf, "%x,%d,%d,%d,%d",
        opt[OPT_GUS_ADDR].value,
        opt[OPT_GUS_DMA].value,
        opt[OPT_GUS_DMA].value,
        opt[OPT_GUS_IRQ].value,
        opt[OPT_GUS_IRQ].value);
    #ifdef DJGPP
    setenv("ULTRASND", buf, TRUE);
    #endif
}
#endif // SBEMU_GUS

static void MAIN_CPrintf(int color, const char* fmt, ...)
{
    char buf[2048]; //limit for cprintf (DJGPP): 2048
    va_list aptr;
    va_start(aptr, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, aptr);
    va_end(aptr);
    int crlf = strcmp(buf+n-2,"\r\n") == 0 || strcmp(buf+n-2,"\n\r") == 0;
    int lf = !crlf && buf[n-1] == '\n';
    buf[n-2] = crlf ? '\0' : buf[n-2];
    buf[n-1] = lf ? '\0' : buf[n-1];
    textcolor(color);
    cputs(buf); //more safe with a fmt string, incase buf contains any fmt.
    textcolor(LIGHTGRAY);
    if(crlf || lf) cputs("\r\n");
}

static void
MAIN_Print_Enabled_Newline(bool enabled)
{
    MAIN_CPrintf(enabled ? LIGHTGREEN : LIGHTRED, "%s", enabled ? "enabled" : "disabled");
    cputs(".\r\n");
}

static int
update_serial_debug_output()
{
    bool enabled = (MAIN_Options[OPT_DEBUG_OUTPUT].value != 0);
    if (!enabled) {
        _LOG("Serial port debugging disabled.\n");
    }
    #if MPU_DEBUG
    int err = ser_setup(MAIN_Options[OPT_MDBG].value ? SBEMU_SERIAL_TYPE_FASTDBG : SBEMU_SERIAL_TYPE_DBG, MAIN_Options[OPT_DEBUG_OUTPUT].value);
    #else
    int err = ser_setup(SBEMU_SERIAL_TYPE_DBG, MAIN_Options[OPT_DEBUG_OUTPUT].value);
    #endif
    if (enabled) {
        _LOG("Serial port debugging enabled.\n");
    }
    return err;
}

static int
update_serial_mpu_output()
{
    bool enabled = (MAIN_Options[OPT_MPUCOMPORT].value != 0);
    if (!enabled) {
        _LOG("MPU-401 serial output disabled.\n");
    }
    int err = ser_setup(SBEMU_SERIAL_TYPE_MIDI, MAIN_Options[OPT_MPUCOMPORT].value);
    if (enabled) {
        _LOG("MPU-401 serial output enabled.\n");
    }
    return err;
}

static void MAIN_Cleanup()
{
    AU_stop(&aui);
    AU_close(&aui, &fm_aui, &mpu401_aui);
    if(SBEMU_IOPT_ISVALID(&OPL3IOPT))
        VDPMI_Uninstall_IOPortTrap(&OPL3IOPT);
    if(SBEMU_IOPT_ISVALID(&MPUIOPT))
        VDPMI_Uninstall_IOPortTrap(&MPUIOPT);
#if SBEMU_GUS
    if(SBEMU_IOPT_ISVALID(&MAIN_GUS_IOPT))
    {
        VDPMI_Uninstall_IOPortTrap(&MAIN_GUS_IOPT);
        VGUS_Shutdown();
    }
#endif
}

int main(int argc, char* argv[])
{
    DPMI_Init();

    MAIN_CPrintf(CYAN, "\r\n%s ", PROGNAME);
    MAIN_CPrintf(LIGHTCYAN, "%s ", MAIN_SBEMU_VER);
    MAIN_CPrintf(LIGHTGRAY,"(");
    MAIN_CPrintf(WHITE, "https://github.com/crazii/SBEMU");
    MAIN_CPrintf(LIGHTGRAY, ")\r\n");
    MAIN_CPrintf(WHITE, "Sound Blaster emulation on PCI sound cards for DOS.\r\n");
    MAIN_CPrintf(LIGHTGRAY, "Based on MPXPlay (drivers) and DOSBox (OPL-3 emulation).\r\n");
    printf("\n");

    if((argc == 2 && stricmp(argv[1],"/?") == 0))
    {
        printf("Usage:\n");

        int i = 0;
        while(MAIN_Options[i].option)
        {
            if(MAIN_Options[i].setcmd&MAIN_SETCMD_INTRL) {++i; continue;}

            printf(" %-7s: %s", MAIN_Options[i].option, MAIN_Options[i].desc);
            if (i != 0) {
                if(MAIN_Options[i].setcmd&MAIN_SETCMD_STR)
                    printf(", default: %s.\n", (const char*)MAIN_Options[i].value);
                else if(MAIN_Options[i].setcmd&MAIN_SETCMD_BASE10)
                    printf(", default: %d.\n", MAIN_Options[i].value);
                else
                    printf(", default: %x.\n", MAIN_Options[i].value);
            } else {
                printf(".\n");
            }
            ++i;
            if((i%18) == 0) system("pause");
        }

        printf("\n");
        printf("  [*] Values will default to the BLASTER variable if not specified.\n");

        return 0;
    }

    //parse BLASTER env first.
    {
        char* blaster = getenv("BLASTER");
        if(blaster != NULL)
        {
            char c;
            while((c=toupper(*(blaster++))))
            {
                if(c == 'I')
                    MAIN_Options[OPT_IRQ].value = *(blaster++) - '0';
                else if(c == 'D')
                    MAIN_Options[OPT_DMA].value = *(blaster++) - '0';
                else if(c == 'A')
                    MAIN_Options[OPT_ADDR].value = strtol(blaster, &blaster, 16);
                else if(c == 'P')
                    MAIN_Options[OPT_MPUADDR].value = strtol(blaster, &blaster, 16);
                else if(c =='T')
                    MAIN_Options[OPT_TYPE].value = *(blaster++) - '0';
                else if(c =='H')
                    MAIN_Options[OPT_HDMA].value = *(blaster++) - '0';
            }
        }
    }

    for(int i = 1; i < argc; ++i)
    {
        for(int j = 0; j < OPT_COUNT; ++j)
        {
            int len = strlen(MAIN_Options[j].option);
            if(memicmp(argv[i], MAIN_Options[j].option, len) == 0 && 
                (argv[i][len] == '\0' || argv[i][len] == '=' || argv[i][len] == ':' || isdigit(argv[i][len]) || (MAIN_Options[j].setcmd&MAIN_SETCMD_STR)) )
            {
                if(argv[i][len] == '=' || argv[i][len] == ':') ++len; //optional separator
                int arglen = strlen(argv[i]);
                if(MAIN_Options[j].setcmd&MAIN_SETCMD_STR)
                    MAIN_Options[j].value = arglen == len ? MAIN_Options[j].value : (uintptr_t)&argv[i][len]; //default set to NULL.
                else
                {
                    int base = (MAIN_Options[j].setcmd&MAIN_SETCMD_BASE10) ? 10 : 16;
                    MAIN_Options[j].value = arglen == len ? 1 : strtol(&argv[i][len], NULL, base);
                }
                MAIN_Options[j].setcmd |= MAIN_SETCMD_SET;
                break;
            }
        }
    }

#if MPU_DEBUG
    mpu_debug = MAIN_Options[OPT_MDBG].value;
#endif
    if (MAIN_Options[OPT_DEBUG_OUTPUT].value) {
        if (update_serial_debug_output()) {
            return 1;
        }
    }

    if (MAIN_Options[OPT_COMPORTLIST].value) {
      ser_print_com_ports();
      return 0;
    }

    if (MAIN_Options[OPT_MPUCOMPORT].value) {
        if (update_serial_mpu_output()) {
            return 1;
        }
    }

    if(MAIN_Options[OPT_ADDR].value != 0x220 && MAIN_Options[OPT_ADDR].value != 0x240)
    {
        MAIN_CPrintf(RED, "Error: Invalid IO port address: %x.\n", MAIN_Options[OPT_ADDR].value);
        return 1;
    }
    if(MAIN_Options[OPT_IRQ].value != 0x5 && MAIN_Options[OPT_IRQ].value != 0x7 && MAIN_Options[OPT_IRQ].value != 0x9)
    {
        MAIN_CPrintf(RED, "Error: invalid IRQ: %d.\n", MAIN_Options[OPT_IRQ].value);
        return 1;
    }
    if(MAIN_Options[OPT_DMA].value != 0x0 && MAIN_Options[OPT_DMA].value != 0x1 && MAIN_Options[OPT_DMA].value != 0x3)
    {
        MAIN_CPrintf(RED, "Error: invalid DMA channel.\n");
        return 1;
    }
    if(MAIN_Options[OPT_TYPE].value <= 0 || MAIN_Options[OPT_TYPE].value > 6)
    {
        MAIN_CPrintf(RED, "Error: invalid SB Type.\n");
        return 1;
    }
    if(MAIN_Options[OPT_OUTPUT].value != 0 && MAIN_Options[OPT_OUTPUT].value != 1)
    {
        MAIN_CPrintf(RED, "Error: Invalid Output.\n");
        return 1;
    }
    if(MAIN_Options[OPT_VOL].value < 0 || MAIN_Options[OPT_VOL].value > SBEMU_VOLUME_MAX)
    {
        MAIN_CPrintf(RED, "Error: Invalid Volume.\n");
        return 1;
    }
    if(MAIN_Options[OPT_RATE].value < 4000 || MAIN_Options[OPT_RATE].value > 192000)
    {
        MAIN_CPrintf(RED, "Error: Invalid Sample rate.\n");
        return 1;
    }
    if(MAIN_Options[OPT_HDMA].value < 5 && MAIN_Options[OPT_HDMA].value != MAIN_Options[OPT_DMA].value) //16 bit transfer through 8 bit dma
    {
        MAIN_CPrintf(YELLOW, "Warning: HDMA using 8 bit channel: H=%d, "
        "using 5/6/7 is recommended.\n"
        "set both DMA & HDMA to %d to resolve conflicts\n", MAIN_Options[OPT_HDMA].value, MAIN_Options[OPT_DMA].value);
        MAIN_Options[OPT_HDMA].value = MAIN_Options[OPT_DMA].value; //only one low DMA channel allowed, use same channel for hdma & low dma.
    }

    MAIN_VDPMI_Present = VDPMI_Detect(); //another DPMI host used other than VDPMI
    if(!MAIN_VDPMI_Present)
    {
        MAIN_CPrintf(RED, "Error: VDPMI not installed.\n");
        exit(-1);
    }
    MAIN_Options[OPT_OPL].value = !!(MAIN_Options[OPT_OPL].value);

#if SBEMU_VMPU
    //HW MPU is the default, if VMPU being set, override HW MPU. othewise error.
    //should be checked before MAIN_TSR_InstallationCheck
    if((MAIN_Options[OPT_SCMPU].value || (MAIN_Options[OPT_MPUCOMPORT].value != 9 && MAIN_Options[OPT_MPUCOMPORT].value != 0)) && VMPU_ENABLED)
    {
        MAIN_CPrintf(RED, "Conflict settings: %s with %s or %s.\n", 
            MAIN_Options[OPT_VMPU_VOICES].option, MAIN_Options[OPT_SCMPU].option, MAIN_Options[OPT_MPUCOMPORT].option);
        return -1;
    }
    if(VMPU_ENABLED && MAIN_Options[OPT_VMPU_VOICES].value == 1) //default: /VMPU without params
        MAIN_Options[OPT_VMPU_VOICES].value = 64;
    if(!MAIN_Options[OPT_VMPU_SF].value) //NULL="/VMSF"
        MAIN_Options[OPT_VMPU_SF].value = (uintptr_t)VMPU_DEF_SF2;
#endif

    //TSR installation check: update parameter & exit if already installed
    MAIN_TSR_InstallationCheck();

#if SBEMU_VMPU && MAIN_VMPU_HDPMI_MEMFIX
    MAIN_VMPU_ALLOCMEM();
#endif

    MAIN_SetBlasterEnv(MAIN_Options);

    if(MAIN_Options[OPT_SCLIST].value)
        aui.card_controlbits |= AUINFOS_CARDCNTRLBIT_TESTCARD; //note: this bit will make aui.card_handler == NULL and quit.
    if(MAIN_Options[OPT_SCFM].value)
        aui.card_select_index_fm = MAIN_Options[OPT_SCFM].value;
    if(MAIN_Options[OPT_SCMPU].value)
        aui.card_select_index_mpu401 = MAIN_Options[OPT_SCMPU].value;
    if(MAIN_Options[OPT_SC].value)
        aui.card_select_index = MAIN_Options[OPT_SC].value;
    aui.card_select_config = MAIN_Options[OPT_OUTPUT].value;
    AU_init(&aui, &fm_aui, &mpu401_aui);
    if(!aui.card_handler)
        return 1;
    atexit(&MAIN_Cleanup);

    if(aui.card_irq > 15 || aui.card_irq < 2) //UEFI with CSM may have APIC enabled (16-31) - but we need read APIC, not implemented for now.
    {
        printf("Invalid Sound card IRQ: ");
        MAIN_CPrintf(RED, "%d", aui.card_irq);
        printf(", Trying to assign a valid IRQ...\n");
        aui.card_irq = pcibios_AssignIRQ(aui.card_pci_dev);
        if(aui.card_irq == 0xFF || aui.card_irq < 2)
        {
            MAIN_CPrintf(RED, "Failed to assign a valid IRQ for sound card, abort.\n");
            return 1;
        }
        printf("Sound card IRQ assigned: ");
        MAIN_CPrintf(LIGHTGREEN, "%d", aui.card_irq);
        printf(".\n");
    }
    pcibios_disable_interrupt(aui.card_pci_dev); //pcibios_enable_interrupt(aui.card_pci_dev);

    printf("Real mode support: ");
    MAIN_Print_Enabled_Newline(TRUE);

    printf("Protected mode support: ");
    MAIN_Print_Enabled_Newline(TRUE);

    if(MAIN_Options[OPT_OPL].value)
    {
        if (!(fm_aui.fm && fm_aui.fm_port == 0x388)) {
            SBEMU_IODT *iodt = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
            if(!(VDPMI_Install_IOPortTrap(iodt, 4, &OPL3IOPT)))
            {
                MAIN_CPrintf(RED, "Error: Failed installing IO port trap for VDPMI.\n");
                return 1;
            }
        } else {
            printf("Not installing IO port trap. Using hardware OPL3 at port 388.\n");
        }

        const char *emutype = fm_aui.fm ? "hardware" : "emulation";
        char hwdesc[64];
        hwdesc[0] = '\0';
        if (fm_aui.fm)
          sprintf(hwdesc, "(%d:%s)", fm_aui.card_test_index, fm_aui.card_handler->shortname);
        printf("OPL3 %s%s at port 388: ", emutype, hwdesc);
        MAIN_Print_Enabled_Newline(true);
    }

    if(MAIN_Options[OPT_MPUADDR].value && 
        (MAIN_Options[OPT_MPUCOMPORT].value || VMPU_ENABLED)
    )
    {
#if SBEMU_VMPU
        if(VMPU_ENABLED)
        {
            #if MAIN_VMPU_HDPMI_MEMFIX
            MAIN_VMPU_FREEMEM(); //not needed because there is an init, will re-alloc if init failed.
            #endif

            const char* sf = (const char*)MAIN_Options[OPT_VMPU_SF].value;
            char fullpath[_MAX_PATH];
            if( VMPU_Init(MAIN_Options[OPT_MPUADDR].value, &MAIN_Options[OPT_VMPU_VOICES].value, aui.freq_card, get_abs_path(fullpath, sizeof(fullpath), sf), &MAIN_SoundStart) )
            {
                MAIN_CPrintf(LIGHTGRAY, "MPU voices: %d, SoundFont: ", MAIN_Options[OPT_VMPU_VOICES].value);
                MAIN_CPrintf(LIGHTBLUE, "%s\n", fullpath);
            }
            else
            {
                MAIN_CPrintf(YELLOW, "VMPU warning: sound font file not found: %s, functions disabled.\n", fullpath);
                #if MAIN_VMPU_HDPMI_MEMFIX
                MAIN_VMPU_ALLOCMEM();
                #endif
            }
            //always set
            MAIN_MPUIODT[0].handler = &VMPU_MPU; //330
            MAIN_MPUIODT[1].handler = &VMPU_MPU; //331
        }
#endif

        for(int i = 0; i < countof(MAIN_MPUIODT); ++i) MAIN_MPUIODT[i].port = MAIN_Options[OPT_MPUADDR].value+i;
        if(!(VDPMI_Install_IOPortTrap(MAIN_MPUIODT, 2, &MPUIOPT)))
        {
            MAIN_CPrintf(RED, "Error: Failed installing MPU-401 IO port trap for VDPMI.\n");
            return 1;
        }

        const char *emutype = mpu401_aui.mpu401 ? "hardware" : "emulation";
        char hwdesc[64];
        hwdesc[0] = '\0';
        if (mpu401_aui.mpu401)
          sprintf(hwdesc, "(%d:%s)", mpu401_aui.card_test_index, mpu401_aui.card_handler->shortname);
        printf("MPU-401 UART %s%s at address %x: ",
               emutype, hwdesc, MAIN_Options[OPT_MPUADDR].value);
        MAIN_Print_Enabled_Newline(true);
    }

    MAIN_SbemuExtFun.StartPlayback = &MAIN_SoundStart;
    MAIN_SbemuExtFun.RaiseIRQ = &MAIN_InvokeIRQ;
    MAIN_SbemuExtFun.DMA_Size = &VDMA_GetCounter;
    MAIN_SbemuExtFun.DMA_Write = &VDMA_WriteData;
    SBEMU_Init(
        MAIN_Options[OPT_IRQ].value,
        MAIN_Options[OPT_DMA].value,
        MAIN_Options[OPT_HDMA].value,
        MAIN_SB_DSPVersion[MAIN_Options[OPT_TYPE].value],
        MAIN_Options[OPT_FIX_TC].value,
        &MAIN_SbemuExtFun);
    for(int i = 0; i < countof(MAIN_SB_IODT); ++i)
        MAIN_SB_IODT[i].port += MAIN_Options[OPT_ADDR].value;
    SBEMU_IODT* SB_Iodt = MAIN_Options[OPT_OPL].value ? MAIN_SB_IODT : MAIN_SB_IODT+4;
    int SB_IodtCount = MAIN_Options[OPT_OPL].value ? countof(MAIN_SB_IODT) : countof(MAIN_SB_IODT)-4;

    {
      char hwdesc[64];
      hwdesc[0] = '\0';
      if (aui.pcm)
        sprintf(hwdesc, "(%d:%s)", aui.card_test_index, aui.card_handler->shortname);
      printf("SB %s%s emulation at address %x, IRQ %x, DMA %x: ",
             MAIN_SBTypeString[MAIN_Options[OPT_TYPE].value],
             hwdesc,
             MAIN_Options[OPT_ADDR].value,
             MAIN_Options[OPT_IRQ].value,
             MAIN_Options[OPT_DMA].value);
    }
    MAIN_Print_Enabled_Newline(true);

    BOOL InstalledSB = VDPMI_Install_IOPortTrap(SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT);

    _LOG("sound card IRQ: %d\n", aui.card_irq);
    MAIN_OriPICMask = PIC_GetIRQMask();
    PIC_MaskIRQ(aui.card_irq);
    AU_ini_interrupts(&aui);
    int samplerate = MAIN_Options[OPT_RATE].value;
    mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, samplerate, SBEMU_CHANNELS, SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
    AU_setrate(&aui, &adi);
    AU_setmixer_init(&aui);
    AU_setmixer_outs(&aui, MIXER_SETMODE_ABSOLUTE, 100);
    //set volume
    AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
    if(MAIN_Options[OPT_OPL].value)
        OPL3EMU_Init(aui.freq_card, &MAIN_SoundStart); //aui.freq_card available after AU_setrate

    BOOL PM_ISR = VDPMI_InstallISR(aui.card_irq, (void(*)(void))MAIN_InterruptPM, &MAIN_EventHandler, &MAIN_IntHandlePM);

#if SBEMU_GUS
    if(MAIN_Options[OPT_GUS].value)
    {
        int gus_base = MAIN_Options[OPT_GUS_ADDR].value;
        int gus_irq  = MAIN_Options[OPT_GUS_IRQ].value;
        int gus_dma  = MAIN_Options[OPT_GUS_DMA].value;
        if(VGUS_Init(gus_base, gus_irq, gus_dma, aui.freq_card))
        {
            MAIN_GUS_FillIODT(gus_base);
            GUSInstalled = VDPMI_Install_IOPortTrap(MAIN_GUS_IODT, MAIN_GUS_IODT_COUNT, &MAIN_GUS_IOPT);
            if(!GUSInstalled)
                MAIN_CPrintf(RED, "Warning: Failed to install GUS IO trap.\n");
            else
            {
                VDMA_Virtualize(gus_dma, TRUE); // Capture ISA DMA writes for GUS
                // Register the immediate-DMA callback so that games that poll the
                // DMA DONE bit right after writing register 0x41 do not time out.
                VGUS_SetDMACallback(&MAIN_GUS_ProcessDMA);
            }
        }
        else
        {
            MAIN_CPrintf(RED, "Warning: GUS DRAM allocation failed (need 1MB free memory).\n");
            MAIN_Options[OPT_GUS].value = 0;
        }
        printf("GUS emulation at address %x, IRQ %d, DMA %d: ",
               gus_base, gus_irq, gus_dma);
        MAIN_Print_Enabled_Newline(GUSInstalled);
        if(GUSInstalled)
            MAIN_SetUltraSndEnv(MAIN_Options);
    }
#endif // SBEMU_GUS

#if SBEMU_DISNEY
    // Disney Sound Source / Covox emulation (LPT1 parallel port DAC)
    if(MAIN_Options[OPT_VDISNEY].value)
    {
        BOOL DisneyInstalled = FALSE;
        VDISNEY_Init(aui.freq_card, &MAIN_SoundStart);
        DisneyInstalled = VDPMI_Install_IOPortTrap(MAIN_DISNEY_IODT, 3, &MAIN_DISNEY_IOPT);
        printf("Disney Sound Source emulation (LPT1 0x378): ");
        MAIN_Print_Enabled_Newline(DisneyInstalled);
    }
#endif // SBEMU_DISNEY

#if SBEMU_PCSPEAKER
    //* --- PC Speaker init (andersrodrig) ---
    if(MAIN_Options[OPT_VPCS].value)
    {
        BOOL PCSpeakerInstalled = FALSE;
        VPCSPEAKER_Init(aui.freq_card, &MAIN_SoundStart);
        PCSpeakerInstalled = VDPMI_Install_IOPortTrap(MAIN_PCSPEAKER_IODT, 3, &MAIN_PCSPEAKER_IOPT);
        printf("PC Speaker emulation (Ports 42,43,61): ");
        MAIN_Print_Enabled_Newline(PCSpeakerInstalled);
    }
#endif // SBEMU_PCSPEAKER

    BOOL TSR_ISR = FALSE;
    for(int i = MAIN_TSR_INTSTART_ID; i <= 0xFF; ++i)
    {
        #if !MAIN_TSRINT_USE_SIGNATURE
        DPMI_REG r = {0};
        r.h.ah = i;
        //DBG_DumpREG(&r);
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(r.h.al != 0) //find free multiplex number
            continue;
        #endif
        MAIN_TSR_INT_FNO = i;
        TSR_ISR = VDPMI_Install_RMINT_Hook(MAIN_TSR_INT, MAIN_TSR_Interrupt, &MAIN_TSRREG);
        if(!TSR_ISR)
            break;
        #if !MAIN_TSRINT_USE_SIGNATURE
        MAIN_ISR_DOSID = VDPMI_AllocRMMemory((sizeof(MAIN_ISR_DOSID_String)+15)>>4);
        //printf("DOSID:%x\n", MAIN_ISR_DOSID);
        DPMI_LMemcpy(DPMI_SEGOFF2L(MAIN_ISR_DOSID>>16,MAIN_ISR_DOSID&0xFFFF), DPMI_PTR2L((char*)MAIN_ISR_DOSID_String), sizeof(MAIN_ISR_DOSID_String));
        #endif
        break;
    }

    //vdma available after ISR installed.
    BOOL InstalledVDMA = VDMA_Virtualize(MAIN_Options[OPT_DMA].value, TRUE) &&
                            VDMA_Virtualize(MAIN_Options[OPT_HDMA].value, TRUE);
    
    BOOL MAIN_TSRed = TRUE;
    if(!PM_ISR || !TSR_ISR || !InstalledSB)
    {
        if(!InstalledSB)
            MAIN_CPrintf(RED, "Error: Failed installing IO port trap for VDPMI.\n");
        if(!InstalledVDMA )
            MAIN_CPrintf(RED, "Error: Failed virtualize DMA channel for VDPMI.\n");

        if(InstalledSB) VDPMI_Uninstall_IOPortTrap(&MAIN_SB_IOPT);

        if(!PM_ISR)
            MAIN_CPrintf(RED, "Error: Failed installing sound card ISR.\n");
        else
            VDPMI_UninstallISR(&MAIN_IntHandlePM);

        if(!TSR_ISR)
            MAIN_CPrintf(RED, "Error: Failed installing TSR interrupt.\n");
        else
            DPMI_UninstallISR(&MAIN_TSRIntHandle);
        exit(-1);
    }

    PIC_SetIRQMask(MAIN_OriPICMask);

    if(!(MAIN_TSRed=DPMI_TSR()))
        MAIN_CPrintf(RED, "Error: Failed installing TSR.\n"); 
    return 1;
}

static void MAIN_InterruptPM(unsigned esp, unsigned ss)
{
    uint32_t retval = 0; //pass down to vm for shared irq.
    if(aui.card_handler->irq_routine && aui.card_handler->irq_routine(&aui)) //check if the irq belong the sound card
    {
        SETIF();
        MAIN_Interrupt();
        RESETIF();

        retval = VDPMI_DRVF_SKIPVM; //processed, don't pass to vm.
        PIC_SendSpeficicEOI(aui.card_irq);
    }
    _go32_dpmi_set_iret_eax(retval, esp, ss);
}

static void MAIN_EventHandler(int evt)
{
    if(evt == VDPMI_EVT_DEACTIVATE) //DPMI deactivation (e.g. Windows startup)
    {
        AU_stop(&aui); //terminate any possible delayed stop
        pcibios_disable_interrupt(aui.card_pci_dev);
        PIC_SetIRQMask(MAIN_OriPICMask);
        aui_started = FALSE;

        pcibios_save_config(aui.card_pci_dev, MAIN_PCI_CONFIG, pcibios_is_express(aui.card_pci_dev) ? 4096 : 256);
    }
    else if(evt == VDPMI_EVT_ACTIVATE)
    {
        pcibios_poweron(aui.card_pci_dev);
        pcibios_load_config(aui.card_pci_dev, MAIN_PCI_CONFIG, pcibios_is_express(aui.card_pci_dev) ? 4096 : 256); //this is a dirty hack and breaks W1C regs
        FPUSS_INT();
        AU_close(&aui, &fm_aui, &mpu401_aui);
        memset(&aui, 0, sizeof(aui));
        memset(&fm_aui, 0, sizeof(fm_aui));
        memset(&mpu401_aui, 0, sizeof(mpu401_aui));
        aui.card_select_config = MAIN_Options[OPT_OUTPUT].value;
        aui.card_select_index =  MAIN_Options[OPT_SC].value;
        aui.card_controlbits |= AUINFOS_CARDCNTRLBIT_SILENT; //don't print anything in interrupt
        AU_init(&aui, &fm_aui, &mpu401_aui);
        AU_ini_interrupts(&aui);
        AU_setmixer_init(&aui);
        AU_setmixer_outs(&aui, MIXER_SETMODE_ABSOLUTE, 100);
        AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
        int samplerate = MAIN_Options[OPT_RATE].value;
        mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, samplerate, SBEMU_CHANNELS, SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
        AU_setrate(&aui, &adi);
        AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
        FPUSR_INT();
    }
}

static void MAIN_Interrupt()
{
    if(!(aui.card_infobits&AUINFOS_CARDINFOBIT_PLAYING))
        return;
    aui.card_outbytes = aui.card_dmasize;
    uint32_t samples = AU_cardbuf_space(&aui) / sizeof(int16_t) / SBEMU_CHANNELS; //16 bit, 2 channels
    if(samples == 0)
        return;
        
    int32_t vol;
    int32_t voicevol;
    int32_t midivol;
    int32_t cdvol; // 0-100 (percentage)
    static int32_t last_cdvol = -1;
    if(MAIN_Options[OPT_TYPE].value == 1 || MAIN_Options[OPT_TYPE].value == 3) //SB2.0 and before
    {
        vol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MASTERVOL) >> 1)*256/7;
        voicevol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_VOICEVOL) >> 1)*256/3;
        midivol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MIDIVOL) >> 1)*256/7;
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDVOL) >> 1)*100/7;
    }
    else if(MAIN_Options[OPT_TYPE].value == 6) //SB16
    {
        // TODO: This only uses the left channel volume as volume for both left and right
        vol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MASTERSTEREO)>>4)*256/15; //4:4
        voicevol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_VOICESTEREO)>>4)*256/15; //4:4
        midivol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MIDISTEREO)>>4)*256/15; //4:4
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDSTEREO)>>4)*100/15; //4:4
        //_LOG("vol: %d, voicevol: %d, midivol: %d\n", vol, voicevol, midivol);
    }
    else //SBPro
    {
        // TODO: This only uses the left channel volume as volume for both left and right
        vol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MASTERSTEREO)>>5)*256/7; //3:1:3:1 stereo usually the same for both channel for games?;
        voicevol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_VOICESTEREO)>>5)*256/7; //3:1:3:1
        midivol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_MIDISTEREO)>>5)*256/7;
        cdvol = (SBEMU_GetMixerReg(SBEMU_MIXERREG_CDSTEREO)>>5)*100/7;
        //_LOG("vol: %d, voicevol: %d, midivol: %d\n", vol, voicevol, midivol);
    }

    if (cdvol != last_cdvol) {
        // Apply CD-Audio volume to device mixer (CDDA mixing is handled purely on soundcard,
        // so plug in your 4-pin audio cable from the CD-ROM drive to the soundcard CD-IN)
        AU_setmixer_one(&aui, AU_MIXCHAN_CDIN, MIXER_SETMODE_ABSOLUTE, cdvol);
        last_cdvol = cdvol;
    }

    //_LOG("samples:%d\n",samples);

    RESETIF();
    BOOL vmpu_active = VMPU_IsActive();
    BOOL opl_active = MAIN_Options[OPT_OPL].value && !fm_aui.fm && OPL3EMU_IsActive();
    SETIF();
    BOOL pcspeaker_active = VPCSPEAKER_IsActive();
    BOOL disney_ss_active = VDISNEY_IsActive();

    if(vmpu_active || pcspeaker_active)
        FPUSS_INT();

    int dma = (SBEMU_GetBits() <= 8 || MAIN_Options[OPT_TYPE].value < 6) ? SBEMU_GetDMA() : SBEMU_GetHDMA();
    VDMA_InitIRQ(dma);
    BOOL digital = SBEMU_HasStarted() && VDMA_IsEnabled(dma);
    BOOL paused = SBEMU_IsPaused(); //need raise interrupt after pause, still need do the timing
    #if MAIN_PCM_RESAMPLE_INTERPOLATION
    if(!digital) MAIN_LastSBRate = 0;
    #endif
    if(digital)
    {
        uint32_t SB_Bytes = SBEMU_GetSampleBytes();
        uint32_t SB_Pos = SBEMU_GetPos();
        uint32_t SB_Rate = SBEMU_GetSampleRate();
        #if MAIN_PCM_RESAMPLE_INTERPOLATION
        if(MAIN_LastSBRate != SB_Rate)
        {
            for(int i = 0; i < SBEMU_CHANNELS; ++i) MAIN_LastResample[i] = 0;
            MAIN_LastSBRate = SB_Rate;
        }
        #endif
        int samplesize = max(1, SBEMU_GetBits()/8); //sample size in bytes 1 for 8bit. 2 for 16bit
        int channels = SBEMU_GetChannels();
        _LOG("sample rate: %d %d\n", SB_Rate, aui.freq_card);
        _LOG("channels: %d, size:%d\n", channels, samplesize);
        int pos = 0;
        do
        {
            int32_t DMA_Count = VDMA_GetCounter(dma); //count in bytes
            uint32_t DMA_Addr = VDMA_GetAddress(dma);
            int32_t DMA_Index = VDMA_GetIndex(dma);
            _LOG("DMA_ADDR:%x index: %d\n", DMA_Addr, DMA_Index);

            int count = samples-pos;
            BOOL resample = TRUE; //don't resample if sample rates are close
            if(SB_Rate < aui.freq_card-50)
            {
                _LOG("count %d, %d\n", count, count*SB_Rate/aui.freq_card);
                count = max(min(2,count), count*SB_Rate/aui.freq_card); //need at least 2 for interpolation
            }
            else if(SB_Rate > aui.freq_card+50)
                count = max(1, count*SB_Rate/aui.freq_card);
            else
                resample = FALSE;
            count = min(count, max(1,(DMA_Count)>>(samplesize-1)>>(channels-1))); //max for stereo initial 1 byte
            count = min(count, max(1,(SB_Bytes-SB_Pos)>>(samplesize-1)>>(channels-1))); //max for stereo initial 1 byte. 1/2channel = 0, make it 1
            if(SBEMU_GetBits()<8) //ADPCM 8bit
                count = max(2, count / (9 / SBEMU_GetBits()));
            _LOG("samples:%d %d %d, %d %d, %d %d res=%d\n", samples, pos+count, count, DMA_Count, DMA_Index, SB_Bytes, SB_Pos, resample);
            int bytes = count * samplesize * channels;

            {
                int16_t* pcm = resample ? MAIN_PCMResample + channels*MAIN_PCM_RESAMPLE_INTERPOLATION : MAIN_PCM + pos*2;
                if(DMA_Addr == 0 || paused) //DMA error?
                    memset(pcm, 0, bytes);
                else
                    DPMI_LMemcpy(DPMI_PTR2L(pcm), DMA_Addr+DMA_Index, bytes);
                if(SBEMU_GetBits()<8) //ADPCM  8bit
                    count = SBEMU_DecodeADPCM((uint8_t*)(pcm), bytes);
                if(samplesize != 2)
                    cv_bits_n_to_m(pcm, count*channels, samplesize, 2);
                if(resample/*SB_Rate != aui.freq_card*/)
                {
                    #if MAIN_PCM_RESAMPLE_INTERPOLATION
                    for(int i = 0; i < channels; ++i)
                    {
                        MAIN_PCMResample[i] = MAIN_LastResample[i]; //put last sample at beginning for interpolation
                        MAIN_LastResample[i] = *(pcm + (count-1)*channels + i); //record last sample
                    }
                    count += 1;
                    #endif
                    count = mixer_speed_lq(MAIN_PCM+pos*2, MAIN_PCM_SAMPLESIZE-pos*2, MAIN_PCMResample, count*channels, channels, SB_Rate, aui.freq_card)/channels;
                }
            }
            if(channels == 1) //should be the last step
                cv_channels_1_to_n(MAIN_PCM+pos*2, count, 2, 2);
            pos += count;
            //_LOG("samples:%d %d %d\n", count, pos, samples);
            if(!paused)
            {
                //_LOG("DMA counter: %d\n",DMA_Count-bytes);
                VDMA_SetCounter(dma, DMA_Count-bytes);
            }
            SB_Pos = SBEMU_SetPos(SB_Pos+bytes);
            //_LOG("SB bytes: %d %d\n", SB_Pos, SB_Bytes);
            if(SB_Pos >= SB_Bytes)
            {
                //_LOG("INT:%d,%d,%d,%d\n",SB_Bytes,SBEMU_GetSampleBytes(),DMA_Index,DMA_Count);
                //_LOG("SBEMU: Auto: %d\n",SBEMU_GetAuto());
                if(!SBEMU_GetAuto())
                    SBEMU_Stop();
                SB_Pos = SBEMU_SetPos(0);

                MAIN_InvokeIRQ(SBEMU_GetIRQ());

                #if 1
                //NOTE: with vdpmi the irq may not triggered immediately (VIF=0 or IRQ with higher priority (e.g.0,1) in process),
                //should do break here
                //NOTE: doom (DMX) uses prepending method to fill data "after" transferred data address, this also require no further transfer, wait needed.
                break;
                #else
                if(SB_Bytes <= 32) //detection routine?
                {
                    int c = SBEMU_GetDetectionCounter();
                    if(++c >= 256) //Miles Sound will "freeze" or crash when we continually send virtual interrupt to it, it seems it processes slow and virtual interrupt keeps happening until crash.
                        SBEMU_Stop(); //fix problem when Miles Sound using SB driver on SBPro emulation
                    SBEMU_SetDetectionCounter(c);
                    break; //fix crash in virtualbox.
                }

                SB_Bytes = SBEMU_GetSampleBytes();
                SB_Pos = SBEMU_GetPos();
                SB_Rate = SBEMU_GetSampleRate();
                //_LOG("DMACount: %d, DMAIndex:%d, DMA_Addr:%x\n",DMA_Count, DMA_Index, DMA_Addr);
                #endif
            }
        } while((pos < samples) && SBEMU_HasStarted() && VDMA_IsAuto(dma));
        //_LOG("digital end %d %d\n", samples, pos);
        samples = min(samples, pos);
    }
    else if(SBEMU_GetDirectCount()>=3)
    {
        samples = SBEMU_GetDirectCount();
        _LOG("direct out:%d %d\n",samples,aui.card_samples_per_int);
        memcpy(MAIN_PCMResample, SBEMU_GetDirectPCM8(), samples);
        SBEMU_ResetDirect();
        cv_bits_n_to_m(MAIN_PCMResample, samples, 1, 2);
        // the actual sample rate is derived from current count of samples in direct output buffer
        samples = mixer_speed_lq(MAIN_PCM, MAIN_PCM_SAMPLESIZE, MAIN_PCMResample, samples, 1, (samples * aui.freq_card) / aui.card_samples_per_int, aui.freq_card);
        cv_channels_1_to_n(MAIN_PCM, samples, 2, 2);
        digital = TRUE;
    }
    else if(!opl_active && !vmpu_active && !pcspeaker_active && !disney_ss_active)
    {
        _LOG("muted\n");
        memset(MAIN_PCM, 0, samples*sizeof(int16_t)*2); //output muted samples.
        if(aui_started && ++aui_stop_delay > AUI_STOP_DELAY) //just wait for the remaining feeded buffer being played completely. may also avoid on/off pingpong
        {
            AU_stop(&aui);
            pcibios_disable_interrupt(aui.card_pci_dev);
            PIC_SetIRQMask(MAIN_OriPICMask);
            //DBG_Logi("sound auto stopped.\n");
            aui_started = FALSE;
        }
    }

    if(opl_active && !vmpu_active) //NOTE: skip OPL if MPU is active
    {
        int16_t* pcm = digital ? MAIN_OPLPCM : MAIN_PCM;
        OPL3EMU_GenSamples(pcm, samples); //will generate samples*2 if stereo
        if(!OPL3EMU_GetMode()) //always use 2 channels, convert opl2 samples to 2 channel
            cv_channels_1_to_n(pcm, samples, 2, SBEMU_BITS/8);

        if(digital)
        {
            for(int i = 0; i < samples*2; i+=2)
            {
                #if SBEMU_MIX == SBEMU_MIX_MUL
                // https://stackoverflow.com/questions/12089662/mixing-16-bit-linear-pcm-streams-and-avoiding-clipping-overflow
                int la = (int)(MAIN_PCM[i] * voicevol/256) + 32768;
                int ra = (int)(MAIN_PCM[i+1] * voicevol/256) + 32768;
                #if SBEMU_SWAP_STEREO
                {int x = la; la = ra; ra = x;}
                #endif
                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256) + 32768;
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256) + 32768;
                int l = (la < 32768 || lb < 32768) ? (la*lb/32768) : ((la+lb)*2 - la*lb/32768 - 65536);
                if(l == 65536) l = 65535;
                int r = (ra < 32768 || rb < 32768) ? (ra*rb/32768) : ((ra+rb)*2 - ra*rb/32768 - 65536);
                if(r == 65536) r = 65535;
                MAIN_PCM[i] = (l - 32768) * vol/256;
                MAIN_PCM[i+1] = (r - 32768) * vol/256;

                #elif SBEMU_MIX == SBEMU_MIX_CLIP
                
                int la = (int)(MAIN_PCM[i] * voicevol/256);
                int ra = (int)(MAIN_PCM[i+1] * voicevol/256);
                #if SBEMU_SWAP_STEREO
                {int x = la; la = ra; ra = x;}
                #endif
                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256);
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256);
                int l = la+lb;
                l = (l > 23767 ? 23767 : (l < -32768 ? -32768 : l));
                int r = ra + rb;
                r = (r > 23767 ? 23767 : (r < -32768 ? -32768 : r));

                MAIN_PCM[i] = l * vol/256;
                MAIN_PCM[i+1] = r * vol/256;

                #else //SBEMU_MIX_LINEAR

                int la = (int)(MAIN_PCM[i] * voicevol/256); //SFX PCM
                int ra = (int)(MAIN_PCM[i+1] * voicevol/256);
                #if SBEMU_SWAP_STEREO
                /*if(channels == 2)*/ {int x = la; la = ra; ra = x;}
                #endif

                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256); //OPL PCM
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256);
                int l = (la*SBEMU_SFX_RATIO + lb*SBEMU_OPL_RATIO) * vol/256;
                int r = (ra*SBEMU_SFX_RATIO + rb*SBEMU_OPL_RATIO) * vol/256;


                //FIX (hard clipping / crackle):
                //  The linear mix path is the only one without any kind of limiter. Whenever
                //  SFX + OPL + master volume pushed the result outside [-32768, 32767], the
                //  implicit int16_t truncation at assignment produced a hard wrap-around
                //  (audible as periodic clicks/crackle, worst on tracks with strong FM + PCM).
                //  The non-linear path above avoids this via its soft-limiter formula; this
                //  path now mirrors that safety with an explicit clamp after the master volume
                //  stage (so user-requested volume reduction still recovers headroom, but no
                //  sample can ever wrap).
                if (l >  32767) l =  32767;
                if (l < -32768) l = -32768;
                if (r >  32767) r =  32767;
                if (r < -32768) r = -32768;

                MAIN_PCM[i] = l;
                MAIN_PCM[i+1] = r;
                #endif
            }
        }
        else for(int i = 0; i < samples*2; ++i) //MAIN_PCM is opl here
            MAIN_PCM[i] = (MAIN_PCM[i] + MAIN_PCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256 * SBEMU_OPL_RATIO * vol/256;
    }
    else if(digital)
        for(int i = 0; i < samples*2; i+=2)
        {
            int16_t l = MAIN_PCM[i] * voicevol/256 * 1 * vol/256;
            int16_t r = MAIN_PCM[i+1] * voicevol/256 * 1 * vol/256;
            #if SBEMU_SWAP_STEREO
            {int x = l; l = r; r = x;}
            #endif
            MAIN_PCM[i] = l;
            MAIN_PCM[i+1] = r;
        }

#if SBEMU_VMPU
    if(vmpu_active)
    {
        RESETIF();
        VMPU_GenSamples(MAIN_PCM, samples, aui.freq_card, digital);
        SETIF();
    }
#endif

#if SBEMU_GUS
    if(VGUS_IsActive())
    {
        // Service any pending GUS DMA first.  The immediate callback already
        // handled the common case; this is a safety net for any transfer that
        // may have been queued while the callback was not yet reachable.
        MAIN_GUS_ProcessDMA();

        // Tick GUS timers (delta = samples produced at the card's PCM rate)
        VGUS_TickTimers((uint32_t)samples, aui.freq_card, &MAIN_InvokeIRQ);

        // Mix all active GUS voices additively into the existing PCM buffer
        VGUS_GenSamples(MAIN_PCM, samples, aui.freq_card, /*domix=*/1);
    }
#endif

#if SBEMU_PCSPEAKER
    if(pcspeaker_active)
    {
        VPCSPEAKER_GenSamples(MAIN_PCM, samples, aui.freq_card, /*domix=*/digital|vmpu_active|opl_active);
    }
#endif

#if SBEMU_DISNEY
    if(disney_ss_active)
    {
        VDISNEY_GenSamples(MAIN_PCM, samples, aui.freq_card, /*domix=*/digital|vmpu_active|opl_active|pcspeaker_active);
    }
#endif

    samples *= 2; //to stereo

    aui.samplenum = samples;
    aui.pcm_sample = MAIN_PCM;
    AU_writedata(&aui);
    //_LOG("MAIN INT END\n");

    if(vmpu_active || pcspeaker_active)
        FPUSR_INT();
}

void MAIN_TSR_InstallationCheck()
{
    DPMI_REG r = {0};
    int i = -1;
    for(int id = MAIN_TSR_INTSTART_ID; i <= 0xFF; ++id)
    { //detect TSR existence
        #if MAIN_TSRINT_USE_SIGNATURE
        r.d.eax = MAIN_INTSIG1;
        r.d.edx = MAIN_INTSIG2;
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(r.d.eax == MAIN_INTREPLY1 && r.d.edx == MAIN_INTREPLY2)
        {
            i = id;
            r.d.eax = MAIN_INTSIG1;
            r.d.edx = MAIN_INTSIG2;
        }
        break;
        #else
        r.h.ah = id;
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(r.h.al == 0)
            continue;
        //printf("DOSID:%x\n", DPMI_SEGOFF2L(r.w.dx, r.w.di));
        if(DPMI_LMemcmp(DPMI_SEGOFF2L(r.w.dx, r.w.di), DPMI_PTR2L((char*)MAIN_ISR_DOSID_String), 16) == 0)
        {
            i = id;
            break;
        }
        #endif
    }

    if(i == -1) //not installed
    {
        if(MAIN_Options[OPT_UNLOAD].value)
        {
            printf("Cannot uninstall %s, not installed.\n", PROGNAME);
            exit(1);
        }
        return;
    }

    if(MAIN_Options[OPT_UNLOAD].value)
    {
        r.h.ah = i;
        r.h.al = 0x03; //uninstall
        __dpmi_get_segment_base_address(_stubinfo->ds_selector, &r.d.ebx); //share stub with TSR
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        printf("%s Unloaded.\n", PROGNAME);
        exit(0);
    }

    printf("%s is active.\n", PROGNAME);

    //note: copy array won't copy string pointers in the array, don't reference them, use string in MAIN_Options.
    //except for MAIN_SETCMD_STR, they are converted to linear addresses.
    struct MAIN_OPT* opt = (struct MAIN_OPT*)alloca(sizeof(MAIN_Options));
    r.h.ah = i;
    r.h.al = 0x01; //get current settings
    r.d.ebx = DPMI_PTR2L(opt); //dest
    r.d.ecx = sizeof(MAIN_Options); //size: in case that a different version of SBEMU is installed
    r.w.flags |= CPU_CFLAG;
    DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
    if((r.w.flags&CPU_CFLAG))
    {
        MAIN_CPrintf(RED, "Failed to get SBEMU TSR information.\n", r.d.eax, r.d.edx);
        exit(-1);
    }

    for(int j = 0; j < OPT_COUNT; ++j)
    {
        if(!(MAIN_Options[j].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[j].setcmd&MAIN_SETCMD_HIDDEN))
            continue;
        if((MAIN_Options[j].setcmd&MAIN_SETCMD_STR) && 
            ( (MAIN_Options[j].setcmd&MAIN_SETCMD_STRCS) && DPMI_LStrcmp(opt[j].value, DPMI_PTR2L((char*)MAIN_Options[j].value)) != 0
                || DPMI_LStricmp(opt[j].value, DPMI_PTR2L((char*)MAIN_Options[j].value)) != 0 ) )
        {
            uint32_t len = DPMI_LStrlen(opt[j].value);
            char* buf = alloca(len+1);
            DPMI_LMemcpy(DPMI_PTR2L(buf), opt[j].value, len+1);
            MAIN_CPrintf(WHITE, "%8s", MAIN_Options[j].option); MAIN_CPrintf(LIGHTGRAY, " changed from ");
            MAIN_CPrintf(RED, "%s", buf); MAIN_CPrintf(LIGHTGRAY, " to "); MAIN_CPrintf(LIGHTGREEN, "%s\n", (const char*)MAIN_Options[j].value);
            opt[j].value = DPMI_PTR2L((char*)MAIN_Options[j].value);
        }
        else if(!(MAIN_Options[j].setcmd&MAIN_SETCMD_STR) && MAIN_Options[j].value != opt[j].value)
        {
            int radix10 = MAIN_Options[j].setcmd&MAIN_SETCMD_BASE10;
            MAIN_CPrintf(WHITE, "%8s", MAIN_Options[j].option); MAIN_CPrintf(LIGHTGRAY, " changed from ");
            MAIN_CPrintf(RED, radix10 ? "%d" : "%x", opt[j].value); MAIN_CPrintf(LIGHTGRAY, " to ");
            MAIN_CPrintf(LIGHTGREEN, radix10 ? "%d\n" : "%x\n", MAIN_Options[j].value);
            opt[j].value = MAIN_Options[j].value;
        }
    }

#if SBEMU_VMPU //special handling for VMPU. the TSR has freed its RM translation buffer so it cannot do IO in PM.
    opt[OPT_VMPU_SFBUF].value = 0;
    if(MAIN_Options[OPT_VMPU_VOICES].value && MAIN_Options[OPT_MPUADDR].value)
    {
        char path[_MAX_PATH];
        const char* sf = (const char*)MAIN_Options[OPT_VMPU_SF].value;
        uint32_t len = 0;
        void* sf_data = load_file(get_abs_path(path, sizeof(path), sf), sizeof(uint32_t), &len); //freed on exit
        if(!sf_data)
        {
            MAIN_CPrintf(RED, "Failed to load Soundfont file to memory: %s\n", path); //OOM? should be streaming but unable to do that.
            exit(-1);
        }
        *(uint32_t*)sf_data = len;
        opt[OPT_VMPU_SFBUF].value = DPMI_PTR2L(sf_data);
    }
#endif

    if(MAIN_Options[OPT_RESET].value)
        printf("Resetting sound card driver...\n");
    printf("\n");

    if((MAIN_Options[OPT_ADDR].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[OPT_IRQ].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[OPT_DMA].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[OPT_TYPE].setcmd&MAIN_SETCMD_SET) || (MAIN_Options[OPT_HDMA].setcmd&MAIN_SETCMD_SET))
        MAIN_SetBlasterEnv(opt);

    r.h.ah = i;
    r.h.al = 0x02; //set new settings
    r.d.ebx = DPMI_PTR2L(opt);
    r.d.ecx = sizeof(MAIN_Options);
    r.w.flags |= CPU_CFLAG;
    DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
    if((r.w.flags&CPU_CFLAG))
    {
        MAIN_CPrintf(RED, "Failed to update settings to SBEMU TSR.\n");
        exit(-1);
    }

    r.h.ah = i;
    r.h.al = 0x01; //read back to confirm
    r.d.ebx = DPMI_PTR2L(opt);
    r.d.ecx = sizeof(MAIN_Options);
    r.w.flags |= CPU_CFLAG;
    DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
    if((r.w.flags&CPU_CFLAG))
    {
        MAIN_CPrintf(RED, "Failed to get SBEMU TSR information.\n");
        exit(-1);
    }

    printf("Current settings:\n");
    for(int i = OPT_Help+1; i < OPT_COUNT; ++i)
    {
        if(!(MAIN_Options[i].setcmd&MAIN_SETCMD_HIDDEN))
        {
            if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
            {
                uint32_t len = DPMI_LStrlen(opt[i].value);
                char* buf = alloca(len+1);
                DPMI_LMemcpy(DPMI_PTR2L(buf), opt[i].value, len+1);
                printf("%-8s: %s\n", MAIN_Options[i].option, buf);
            }
            else
                printf( (MAIN_Options[i].setcmd&MAIN_SETCMD_BASE10) ? "%-8s: %d\n":"%-8s: %x\n", MAIN_Options[i].option, opt[i].value);
        }
    }
    exit(0);
}

static BOOL MAIN_TSR_Interrupt()
{
    #if MAIN_TSRINT_USE_SIGNATURE
    if((MAIN_TSRREG.d.eax&~0xF) != (MAIN_INTSIG1&~0xF) || MAIN_TSRREG.d.edx != MAIN_INTSIG2)
        return TRUE; //chain prev
    #else
    if(MAIN_TSRREG.h.ah != MAIN_TSR_INT_FNO)
        return TRUE; //chain prev
    #endif

    switch(MAIN_TSRREG.h.al)
    {
        case 0x00:  //AMIS installation check
            #if MAIN_TSRINT_USE_SIGNATURE
            MAIN_TSRREG.d.eax = MAIN_INTREPLY1;
            MAIN_TSRREG.d.edx = MAIN_INTREPLY2;
            #else
            MAIN_TSRREG.h.al = 0xFF;
            MAIN_TSRREG.w.cx = 0x0100; //bcd version
            MAIN_TSRREG.w.dx = (MAIN_ISR_DOSID&0xFFFF); //a real mode string buffer of identification: segment
            MAIN_TSRREG.w.di = 0; //offset
            #endif
        break;
        case 0x01: //query
        {
            if(MAIN_TSRREG.d.ecx != sizeof(MAIN_Options)) //different version of SBEMU?
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                break;
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;
            //convert string to linear addr, for the SBEMU client to access
            for(int i = 0; i < countof(MAIN_Options); ++i)
            {
                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                    MAIN_Options[i].value = DPMI_PTR2L((char*)MAIN_Options[i].value);
            }
            DPMI_LMemcpy(MAIN_TSRREG.d.ebx, DPMI_PTR2L(MAIN_Options), sizeof(MAIN_Options));

            for(int i = 0; i < countof(MAIN_Options); ++i) //convert back
            {
                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                    MAIN_Options[i].value = (uintptr_t)DPMI_L2PTR(MAIN_Options[i].value);
            }
        } //case 01
        break;
        case 0x02: //set
        {
            if(MAIN_TSRREG.d.ecx != sizeof(MAIN_Options)) //different version of SBEMU?
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                break;
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;
            CLIS();

            struct MAIN_OPT* _opt = (struct MAIN_OPT*)alloca(sizeof(MAIN_Options));
            DPMI_LMemcpy(DPMI_PTR2L(_opt), MAIN_TSRREG.d.ebx, sizeof(MAIN_Options));

            for(int i = 0; i < countof(MAIN_Options); ++i)
            {
                if(!(MAIN_Options[i].setcmd&MAIN_SETCMD_STR))
                {
                    MAIN_Options[i].setcmd |= (MAIN_Options[i].value != _opt[i].value) ? MAIN_SETCMD_CHGD : 0;
                    swapi(MAIN_Options[i].value, _opt[i].value);
                    continue;
                }

                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STRCS) && DPMI_LStrcmp(_opt[i].value, DPMI_PTR2L((char*)MAIN_Options[i].value)) == 0)
                    continue;
                if(!(MAIN_Options[i].setcmd&MAIN_SETCMD_STRCS) && DPMI_LStricmp(_opt[i].value, DPMI_PTR2L((char*)MAIN_Options[i].value)) == 0)
                    continue;

                uint32_t len = DPMI_LStrlen(_opt[i].value);
                char* str = malloc(len+1);
                DPMI_LMemcpy(DPMI_PTR2L(str), _opt[i].value, len+1);
                if((MAIN_Options[i].setcmd&MAIN_SETCMD_STRCPY))
                    free((void*)MAIN_Options[i].value);
                MAIN_Options[i].value = (uintptr_t)str;
                MAIN_Options[i].setcmd |= MAIN_SETCMD_STRCPY|MAIN_SETCMD_CHGD;
            }

            FPUSS_INT();
            int irq = aui.card_irq;
            PIC_MaskIRQ(irq);

            struct MAIN_OPT* old_opt = _opt; //readibility. value swapped.
#if MPU_DEBUG
            mpu_debug = MAIN_Options[OPT_MDBG].value;
#endif
            if(OPT_CHANGED(OPT_DEBUG_OUTPUT))
            {
                update_serial_debug_output();
            }
            if(OPT_CHANGED(OPT_MPUCOMPORT))
            {
                unsigned int oldval = old_opt[OPT_MPUCOMPORT].value;
                update_serial_mpu_output();
                MAIN_Options[OPT_MPUCOMPORT].value = oldval; //TODO: don't know why keep the old val.
            }

            if(OPT_CHANGED(OPT_OUTPUT) || OPT_CHANGED(OPT_RATE) || MAIN_Options[OPT_RESET].value)
            {
                if(OPT_CHANGED(OPT_OUTPUT) || MAIN_Options[OPT_RESET].value)
                {
                    _LOG("Reset\n");
                    AU_close(&aui, &fm_aui, &mpu401_aui);
                    memset(&aui, 0, sizeof(aui));
                    memset(&fm_aui, 0, sizeof(fm_aui));
                    memset(&mpu401_aui, 0, sizeof(mpu401_aui));
                    aui.card_select_config = MAIN_Options[OPT_OUTPUT].value;
                    aui.card_select_index =  MAIN_Options[OPT_SC].value;
                    aui.card_controlbits |= AUINFOS_CARDCNTRLBIT_SILENT; //don't print anything in interrupt
                    AU_init(&aui, &fm_aui, &mpu401_aui);
                    AU_ini_interrupts(&aui);
                    AU_setmixer_init(&aui);
                    AU_setmixer_outs(&aui, MIXER_SETMODE_ABSOLUTE, 100);
                    AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
                    MAIN_Options[OPT_VOL].setcmd |= MAIN_SETCMD_CHGD;   //mark volume dirty
                }
                _LOG("Change sample rate\n");
                _LOG("FLAGS:%x\n",CPU_FLAGS());

                int samplerate = MAIN_Options[OPT_RATE].value;
                mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, samplerate, SBEMU_CHANNELS, SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
                AU_setrate(&aui, &adi);
                if(OPT_CHANGED(OPT_RATE) || MAIN_Options[OPT_RESET].value)
                {
                    #if SBEMU_PCSPEAKER
                    VPCSPEAKER_Init(aui.freq_card, &MAIN_SoundStart);
                    #endif
                    OPL3EMU_Init(aui.freq_card, &MAIN_SoundStart);
                }
                aui_started = FALSE;
            }
            if(OPT_CHANGED(OPT_VOL) || MAIN_Options[OPT_RESET].value)
            {
                _LOG("Reset volume\n");
                AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
            }
            FPUSR_INT();

            if(OPT_CHANGED(OPT_DMA))
            {
                _LOG("Change DMA\n");
                VDMA_Virtualize(old_opt[OPT_DMA].value, FALSE);
                VDMA_Virtualize(MAIN_Options[OPT_DMA].value, TRUE);
            }
            if(OPT_CHANGED(OPT_HDMA))
            {
                _LOG("Change HDMA\n");
                VDMA_Virtualize(old_opt[OPT_HDMA].value, FALSE);
                VDMA_Virtualize(MAIN_Options[OPT_HDMA].value, TRUE);
            }
            if(OPT_CHANGED(OPT_DMA) || OPT_CHANGED(OPT_HDMA) || OPT_CHANGED(OPT_IRQ) || OPT_CHANGED(OPT_TYPE) || OPT_CHANGED(OPT_FIX_TC))
            {
                _LOG("Reinit SBEMU\n");
                SBEMU_Init(
                    MAIN_Options[OPT_IRQ].value,
                    MAIN_Options[OPT_DMA].value,
                    MAIN_Options[OPT_HDMA].value,
                    MAIN_SB_DSPVersion[MAIN_Options[OPT_TYPE].value],
                    MAIN_Options[OPT_FIX_TC].value,
                    &MAIN_SbemuExtFun);
            }

            do
            {
                if(!OPT_CHANGED(OPT_OPL) && OPT_CHANGED(OPT_ADDR) && !OPT_CHANGED(OPT_FIX_TC) &&
                !OPT_CHANGED(OPT_MPUADDR) && OPT_CHANGED(OPT_MPUCOMPORT)
    #if SBEMU_VMPU
                    && !OPT_CHANGED(OPT_VMPU_VOICES) && (!VMPU_ENABLED || !OPT_CHANGED(OPT_VMPU_SF))
    #endif
                )
                {
                    break;
                }

                //re-install all
                _LOG("uninstall opl, dma, sb iotraps\n");
                if(MAIN_Options[OPT_OPL].value) VDPMI_Uninstall_IOPortTrap(&OPL3IOPT);
                if(MAIN_Options[OPT_MPUADDR].value && MAIN_Options[OPT_MPUCOMPORT].value) VDPMI_Uninstall_IOPortTrap(&MPUIOPT);
                VDPMI_Uninstall_IOPortTrap(&MAIN_SB_IOPT);

                if(MAIN_Options[OPT_OPL].value && !(fm_aui.fm && fm_aui.fm_port == 0x388))
                {
                    _LOG("install opl\n");
                    SBEMU_IODT *iodt = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
                    VDPMI_Install_IOPortTrap(iodt, 4, &OPL3IOPT);
                }

                if(MAIN_Options[OPT_MPUADDR].value && (MAIN_Options[OPT_MPUCOMPORT].value || VMPU_ENABLED) )
                {
                    _LOG("install mpu\n");
#if SBEMU_VMPU
                    if(VMPU_ENABLED) //NOTE: OPT_VMPU_SF maybe not changed when changed previously but not enabled
                    {
                        #if MAIN_VMPU_HDPMI_MEMFIX
                        MAIN_VMPU_FREEMEM();
                        #endif

                        uint32_t size = DPMI_LoadD(MAIN_Options[OPT_VMPU_SFBUF].value);
                        if(!VMPU_Reset(MAIN_Options[OPT_MPUADDR].value, &MAIN_Options[OPT_VMPU_VOICES].value, aui.freq_card, 
                            (const char*)MAIN_Options[OPT_VMPU_SF].value, MAIN_Options[OPT_VMPU_SFBUF].value+sizeof(size), size, &MAIN_SoundStart))
                        {
                            MAIN_CPrintf(YELLOW, "VMPU warning: setup failed with SF: %s, functions disabled.\n", (const char*)MAIN_Options[OPT_VMPU_SF].value);
                        }
                        MAIN_Options[OPT_VMPU_SFBUF].value = 0;
                        //always set
                        MAIN_MPUIODT[0].handler = &VMPU_MPU; //330
                        MAIN_MPUIODT[1].handler = &VMPU_MPU; //331
                    }
                    else
#endif //SBEMU_VMPU
                    {
                        MAIN_MPUIODT[0].handler = &MAIN_MPU_330; //330
                        MAIN_MPUIODT[1].handler = &MAIN_MPU_331; //331
                    }

                    for(int i = 0; i < countof(MAIN_MPUIODT); ++i) MAIN_MPUIODT[i].port = MAIN_Options[OPT_MPUADDR].value+i;
                    VDPMI_Install_IOPortTrap(MAIN_MPUIODT, 2, &MPUIOPT);
                }

                SBEMU_IODT* SB_Iodt = MAIN_Options[OPT_OPL].value ? MAIN_SB_IODT : MAIN_SB_IODT+4;
                int SB_IodtCount = MAIN_Options[OPT_OPL].value ? countof(MAIN_SB_IODT) : countof(MAIN_SB_IODT)-4;
                if(OPT_CHANGED(OPT_ADDR))
                {
                    for(int i = 0; i < countof(MAIN_SB_IODT); ++i)
                        MAIN_SB_IODT[i].port = MAIN_SB_IODT[i].port - old_opt[OPT_ADDR].value + MAIN_Options[OPT_ADDR].value;
                }

                _LOG("install vdma+sb iotraps\n");
                VDPMI_Install_IOPortTrap(SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT);

            } while(0);

            //cleanup changed states for all
            for(int i = 0; i < countof(MAIN_Options); ++i)
                MAIN_Options[i].setcmd &= ~MAIN_SETCMD_CHGD;

            STIL();
        } //case 02
        break;
        case 0x03: //uninstall
        {
            CLIS();
            PIC_SetIRQMask(MAIN_OriPICMask);
            AU_stop(&aui);

            VDMA_Virtualize(MAIN_Options[OPT_DMA].value, FALSE);
            VDMA_Virtualize(MAIN_Options[OPT_HDMA].value, FALSE);
            VDPMI_Uninstall_RMINT_Hook(MAIN_TSR_INT);
            VDPMI_UninstallISR(&MAIN_IntHandlePM);
            VDPMI_Uninstall_IOPortTrap(&MAIN_SB_IOPT);
            VDPMI_Uninstall_IOPortTrap(&MAIN_PCSPEAKER_IOPT);
            VDPMI_Uninstall_IOPortTrap(&MAIN_DISNEY_IOPT);
            #if !MAIN_TSRINT_USE_SIGNATURE
            DPMI_HighFree(MAIN_ISR_DOSID);
            #endif

            //use caller's stub
            __dpmi_set_segment_base_address(_stubinfo->ds_selector, MAIN_TSRREG.d.ebx);
            __dpmi_set_segment_base_address(_stubinfo->cs_selector, MAIN_TSRREG.d.ebx);
            
            //we are now on a int stack allcoated by go32, using __djgpp_ds_alias.
            //in exit __djgpp_ds_alias will be freed. restore to original ds.
            __asm__ __volatile__(
                "movzx %0, %%eax \n\t"
                "mov %%eax, %%ds \n\t"
                "mov %%eax, %%es \n\t"
                "mov %%eax, %%ss"
                ::"m"(__djgpp_ds)
                :"eax"
            );

            STIL();
            exit(0); //calls pm int2f 4ch and will be handled
        }
    }//switch
    return FALSE;
}
