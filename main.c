#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <conio.h>
#include <stdbool.h>
#include <dos.h>
#include <stdarg.h>
#include <dpmi.h>
#include <go32.h>
#include <stubinfo.h>
#include <dpmi/dbgutil.h>
#include <sbemucfg.h>
#include <pic.h>
#include <opl3emu.h>
#include <mpu401.h>
#include <vdma.h>
#include <virq.h>
#include <sbemu.h>
#include <untrapio.h>
#include <vmpu.h>
#include <vpcspeaker.h>
#include "qemm.h"
#include "hdpmipt.h"
#include "serial.h"
#include "irqguard.h"
#include "utility.h"

#include <au_cards/au_cards.h>
#include <au_cards/pcibios.h>

#define PROGNAME "SBEMU"

static BOOL MAIN_TSRed;

#ifndef MAIN_SBEMU_VER
#define MAIN_SBEMU_VER "1.0 beta7"
#endif

#define MAIN_TRAP_PMPIC_ONDEMAND 0 //now we need a Virtual PIC to hide some IRQ for protected mode games (doom especially)
#define MAIN_TRAP_RMPIC_ONDEMAND 1 //don't hide IRQ for rm, as some driver(i.e.usbuhci) will use it
#define MAIN_INSTALL_RM_ISR 0 //not needed. but to workaround some rm games' problem. need RAW_HOOk in dpmi_dj2.c - disble for more tests.
#define MAIN_ISR_CHAINED 0 //auto calls next handler AFTER current handler exits - cause more mode switches, disable for more tests.
#define MAIN_VMPU_HDPMI_MEMFIX 1 //workaround hdpmi bug that a TSR allocated memory being treated as primary client's, also better by avoiding DPMI memory fragments
                            //details on '_freeclientmemory' at I31MEM.ASM of HDPMI.
#define MAIN_PCM_RESAMPLE_INTERPOLATION 0

#define MAIN_SETIF 1 //merge form vdpmi branch, not suree if this works well enough

//use non-std int 2Dh installation check with no string id, but extra 2 dword signatures (magic num)
#define MAIN_TSRINT_USE_SIGNATURE 1

//note: use __dpmi_get_and_disable_virtual_interrupt_state()/__dpmi_get_and_enable_virtual_interrupt_state() causes crash.
//needs to find why HDPMI traps #GP well but int31h not not working.
#if MAIN_SETIF
#define SETIF()  __asm__ __volatile__("sti") //STI() //call __dpmi_get_and_disable_virtual_interrupt_state() directly
#define RESETIF() __asm__ __volatile__("cli") //CLI() //call __dpmi_get_and_enable_virtual_interrupt_state() directly
#else
#define SETIF() 
#define RESETIF() 
#endif

#if MAIN_TSRINT_USE_SIGNATURE
#define MAIN_TSR_INT 0x2D   //AMIS multiplex.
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

#define MAIN_PCM_SAMPLESIZE 16384

static int16_t MAIN_OPLPCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCM[MAIN_PCM_SAMPLESIZE];
static int16_t MAIN_PCMResample[MAIN_PCM_SAMPLESIZE];
static int MAIN_LastSBRate = 0;
static int16_t MAIN_LastResample[SBEMU_CHANNELS];

static DPMI_ISR_HANDLE MAIN_IntHandlePM;
static DPMI_ISR_HANDLE MAIN_IntHandleRM;
static DPMI_REG MAIN_RMIntREG;
static INTCONTEXT MAIN_IntContext;
static uint32_t MAIN_DMA_Addr = 0;
static uint32_t MAIN_DMA_Size = 0;
static uint32_t MAIN_DMA_MappedAddr = 0;
static uint8_t MAIN_QEMM_Present = 0;
static uint8_t MAIN_HDPMI_Present = 0;
static uint8_t MAIN_InINT;
#define MAIN_ININT_PM 0x01
#define MAIN_ININT_RM 0x02

SBEMU_EXTFUNS MAIN_SbemuExtFun;

static void MAIN_Interrupt();
static void MAIN_InterruptPM();
static void MAIN_InterruptRM();

static DPMI_ISR_HANDLE MAIN_TSRIntHandle;
static DPMI_REG MAIN_TSRREG;
static uint32_t MAIN_TSR_INT_FNO = MAIN_TSR_INTSTART_ID;
static void MAIN_TSR_InstallationCheck();
static void MAIN_TSR_Interrupt();

#define HW_FM_HANDLER(n) do {\
  if (fm_aui.fm) {                                                      \
    if (out) {                                                          \
      if (fm_aui.card_handler->card_fm_write) {                         \
        fm_aui.card_handler->card_fm_write(&fm_aui, n, (uint8_t)(val & 0xff)); \
        return val;                                                     \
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

static uint32_t MAIN_DMA(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (VDMA_Write(port, val), val) : (val &=~0xFF, val |= VDMA_Read(port));
}

static uint32_t MAIN_IRQ(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (VIRQ_Write(port, val), val) : (val &=~0xFF, val |= VIRQ_Read(port));
}

static uint32_t MAIN_SB_MixerAddr(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_WriteAddr(port, val), val) : val;
}
static uint32_t MAIN_SB_MixerData(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_Mixer_Write(port, val), val) : (val &=~0xFF, val |= SBEMU_Mixer_Read(port));
}
static uint32_t MAIN_SB_DSP_Reset(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_DSP_Reset(port, val), val) : val;
}
static uint32_t MAIN_SB_DSP_Read(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_Read(port));
}
static uint32_t MAIN_SB_DSP_Write(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? (SBEMU_DSP_Write(port, val), val) : SBEMU_DSP_WriteStatus(port);
}
static uint32_t MAIN_SB_DSP_ReadStatus(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_ReadStatus(port));
}
static uint32_t MAIN_SB_DSP_ReadINT16BitACK(uint32_t port, uint32_t val, uint32_t out)
{
    return out ? val : (val &=~0xFF, val |= SBEMU_DSP_INT16ACK(port));
}

int mpu_state = 0;
#define MPU_DEBUG 1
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
    MPU401_WriteData(val);
    return 0;
  } else {
    return MPU401_ReadData();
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
    MPU401_WriteCommand(val);
#if MPU_DEBUG
    if (val == 0xff) { // Reset
      mpu_dbg_ctr = 0;
    } else if (val == 0x3f) { // UART mode
      mpu_dbg_ctr = 0;
    }
#endif
    return 0;
  }
  return MPU401_ReadStatus();
}

static uint32_t UART_MPU_330(uint32_t port, uint32_t val, uint32_t out)
{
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
static uint32_t UART_MPU_331(uint32_t port, uint32_t val, uint32_t out)
{
  if (out) {
    if (mpu401_aui.mpu401 && mpu401_aui.card_handler->card_mpu401_write)
      mpu401_aui.card_handler->card_mpu401_write(&mpu401_aui, 1, (uint8_t)(val & 0xff));
    if (val == 0xff) { // Reset
      mpu_state = 1;
    } else if (val == 0x3f) { // UART mode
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

static uint32_t UART_MPU_IO(uint32_t port, uint32_t val, uint32_t out) {
    return (port & 1) ? UART_MPU_331(port, val, out) : UART_MPU_330(port, val, out);
}

static QEMM_IODT MAIN_MPUIODT[2] =
{
    0x330, &MAIN_MPU_330,
    0x331, &MAIN_MPU_331
};

static QEMM_IODT MAIN_OPL3IODT[4] =
{
    0x388, &MAIN_OPL3_388,
    0x389, &MAIN_OPL3_389,
    0x38A, &MAIN_OPL3_38A,
    0x38B, &MAIN_OPL3_38B
};

static QEMM_IODT MAIN_HW_OPL3IODT[4] =
{
    0x388, &MAIN_HW_OPL3_388,
    0x389, &MAIN_HW_OPL3_389,
    0x38A, &MAIN_HW_OPL3_38A,
    0x38B, &MAIN_HW_OPL3_38B
};

static QEMM_IODT MAIN_VDMA_IODT[40] =
{
    0x00, &MAIN_DMA,
    0x01, &MAIN_DMA,
    0x02, &MAIN_DMA,
    0x03, &MAIN_DMA,
    0x04, &MAIN_DMA,
    0x05, &MAIN_DMA,
    0x06, &MAIN_DMA,
    0x07, &MAIN_DMA,
    0x08, &MAIN_DMA,
    0x09, &MAIN_DMA,
    0x0A, &MAIN_DMA,
    0x0B, &MAIN_DMA,
    0x0C, &MAIN_DMA,
    0x0D, &MAIN_DMA,
    0x0E, &MAIN_DMA,
    0x0F, &MAIN_DMA,
    0x81, &MAIN_DMA,
    0x82, &MAIN_DMA,
    0x83, &MAIN_DMA,
    0x87, &MAIN_DMA,

    0xC0, &MAIN_DMA,
    0xC2, &MAIN_DMA,
    0xC4, &MAIN_DMA,
    0xC6, &MAIN_DMA,
    0xC8, &MAIN_DMA,
    0xCA, &MAIN_DMA,
    0xCC, &MAIN_DMA,
    0xCE, &MAIN_DMA,
    0xD0, &MAIN_DMA,
    0xD2, &MAIN_DMA,
    0xD4, &MAIN_DMA,
    0xD6, &MAIN_DMA,
    0xD8, &MAIN_DMA,
    0xDA, &MAIN_DMA,
    0xDC, &MAIN_DMA,
    0xDE, &MAIN_DMA,
    0x89, &MAIN_DMA,
    0x8A, &MAIN_DMA,
    0x8B, &MAIN_DMA,
    0x8F, &MAIN_DMA,
};

static QEMM_IODT MAIN_VIRQ_IODT[4] =
{
    0x20, &MAIN_IRQ,
    0x21, &MAIN_IRQ,
    0xA0, &MAIN_IRQ,
    0xA1, &MAIN_IRQ,
};

static QEMM_IODT MAIN_SB_IODT[13] =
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

QEMM_IOPT OPL3IOPT;
QEMM_IOPT OPL3IOPT_PM;
QEMM_IOPT MPUIOPT;
QEMM_IOPT MPUIOPT_PM;
QEMM_IOPT MAIN_VDMA_IOPT;
QEMM_IOPT MAIN_VIRQ_IOPT;
QEMM_IOPT MAIN_SB_IOPT;
QEMM_IOPT MAIN_VDMA_IOPT_PM1;
QEMM_IOPT MAIN_VDMA_IOPT_PM2;
QEMM_IOPT MAIN_VDMA_IOPT_PM3;
QEMM_IOPT MAIN_VHDMA_IOPT_PM1;
QEMM_IOPT MAIN_VHDMA_IOPT_PM2;
QEMM_IOPT MAIN_VHDMA_IOPT_PM3;
QEMM_IOPT MAIN_VIRQ_IOPT_PM1;
QEMM_IOPT MAIN_VIRQ_IOPT_PM2;
QEMM_IOPT MAIN_SB_IOPT_PM;

// PC Speaker emulation IO trap handles.
// Note: QEMM accepts the whole 3-port table in a single call, but HDPMI requires
// contiguous ranges, so 0x42-0x43 and 0x61 need separate HDPMI trap handles.
#if SBEMU_PCSPEAKER
static QEMM_IODT MAIN_PCSPEAKER_IODT[3];
static QEMM_IOPT MAIN_PCSPEAKER_IOPTRM;
static QEMM_IOPT MAIN_PCSPEAKER_IOPTPM;
static QEMM_IOPT MAIN_PCSPEAKER_IOPT_61;
static BOOL     MAIN_PCSPEAKER_Installed = FALSE;
#endif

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
    "/?", "Show this help screen", FALSE, MAIN_SETCMD_HIDDEN,
    "/DBG", "Debug output (0=console, 1=COM1, 2=COM2, 3=COM3, 4=COM4, otherwise base address)", 0, 0,

    "/A", "IO address (220 or 240) [*]", 0x220, 0,
    "/I", "IRQ number (5 or 7 or 9) [*]", 7, 0,
    "/D", "8-bit DMA channel (0, 1 or 3) [*]", 1, 0,
    "/T", "SB Type (1, 2 or 3=SB; 4 or 5=SBPro; 6=SB16) [*]", 5, 0,
    "/H", "16-bit (\"high\") DMA channel (5, 6 or 7) [*]", 5, 0,

    "/OPL", "Enable OPL3 emulation", TRUE, 0,
    "/PM", "Enable protected mode support (requires HDPMI32I)", TRUE, 0,
    "/RM", "Enable real mode support (requires QEMM or JEMM+QPIEMU)", TRUE, 0,

    "/O", "Select output. 0: headphone, 1: speaker (Intel HDA) or S/PDIF (Xonar DG)", 1, 0,
    "/VOL", "Set master volume (0-" STR(SBEMU_VOLUME_MAX) ")", 80, MAIN_SETCMD_BASE10,

    "/K", "Internal sample rate", 22050, MAIN_SETCMD_BASE10,
    "/FIXTC", "Fix time constant to match 11/22/44 kHz sample rate", TRUE, 0,
    "/SCL", "List installed sound cards", 0, MAIN_SETCMD_HIDDEN,
    "/SCFM", "Select FM(OPL) sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SCMPU", "Select MPU-401 sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/SC", "Select sound card index in list (/SCL)", 0, MAIN_SETCMD_HIDDEN|MAIN_SETCMD_BASE10,
    "/R", "Reset sound card driver", 0, MAIN_SETCMD_HIDDEN,
    "/P", "MPU-401 IO address [*]", 0x330, 0,
    "/MINT", "Enable MPU-401 intelligent mode (0=UART only, 1=enabled)", 1, 0,
    "/MIRQ", "Intelligent mode MPU-401 IRQ number (0 to disable, 5, 7, or 9 to enable)", 9, 0,
    "/MCOM", "UART mode MPU-401 COM port (1=COM1, 2=COM2, 3=COM3, 4=COM4, 9:HW MPU only, otherwise base address)", 9, 0,
    "/COML", "List installed COM ports", 0, MAIN_SETCMD_HIDDEN,
#if MPU_DEBUG
    "/MDBG", "Enable MPU-401 debugging (0 to disable, 1 or 2 to enable)", 0, 0,
#endif
#if SBEMU_VMPU
    "/VMPU","Virtual MPU max voices ([32-256]. 1=64, 0=disabled)", 0, MAIN_SETCMD_BASE10 | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN), //voice num also act as a switch. 0:turn off VMPU
    "/VMSF", "VMPU Soundfont2 file", (uintptr_t)VMPU_DEF_SF2, MAIN_SETCMD_STR | (MAIN_VMPU_HDPMI_MEMFIX ? 0 : MAIN_SETCMD_HIDDEN), //NOTE: string ptr to int conversion always safe for 32bit code
    "/VMSFBF", "", 0, MAIN_SETCMD_INTRL|MAIN_SETCMD_HIDDEN,
#endif
#if SBEMU_PCSPEAKER
    "/PCS", "Enable PC Speaker emualtion", 1, 0,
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
    OPT_PM,
    OPT_RM,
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
    OPT_MPUINTEL,
    OPT_MPUIRQ,
    OPT_MPUCOMPORT,
    OPT_COMPORTLIST,
#if MPU_DEBUG
    OPT_MDBG,
#endif
#if SBEMU_VMPU
    OPT_VMPU_VOICES,
    OPT_VMPU_SF,
    OPT_VMPU_SFBUF,
#endif
#if SBEMU_PCSPEAKER
    OPT_PCS,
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
    #if MAIN_TRAP_RMPIC_ONDEMAND
    if(MAIN_Options[OPT_RM].value) QEMM_Install_IOPortTrap(MAIN_VIRQ_IODT, countof(MAIN_VIRQ_IODT), &MAIN_VIRQ_IOPT);
    #endif
    #if MAIN_TRAP_PMPIC_ONDEMAND
    if(MAIN_Options[OPT_PM].value)
    {
        HDPMIPT_Install_IOPortTrap(0x20, 0x21, MAIN_VIRQ_IODT, 2, &MAIN_VIRQ_IOPT_PM1);
        HDPMIPT_Install_IOPortTrap(0xA0, 0xA1, MAIN_VIRQ_IODT+2, 2, &MAIN_VIRQ_IOPT_PM2);
    }
    #endif

    HDPMIPT_DisableIRQRouting(irq); //disable routing
    #if SBEMU_IRQ_GUARD
    IRQGUARD_Enable();
    #endif
    VIRQ_Invoke(irq, &MAIN_IntContext.regs, MAIN_IntContext.EFLAGS&CPU_VMFLAG);
    #if SBEMU_IRQ_GUARD
    IRQGUARD_Disable();
    #endif
    HDPMIPT_EnableIRQRouting(irq); //restore routing

    #if MAIN_TRAP_RMPIC_ONDEMAND
    if(MAIN_Options[OPT_RM].value) QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT);
    #endif
    #if MAIN_TRAP_PMPIC_ONDEMAND
    if(MAIN_Options[OPT_PM].value)
    {
        HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM1);
        HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM2);
    }
    #endif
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

static BOOL OPLRMInstalled, OPLPMInstalled, MPURMInstalled, MPUPMInstalled;
static HDPMIPT_IRQRoutedHandle OldRoutedHandle = HDPMIPT_IRQRoutedHandle_Default;
static HDPMIPT_IRQRoutedHandle OldRoutedHandle5 = HDPMIPT_IRQRoutedHandle_Default;
static HDPMIPT_IRQRoutedHandle OldRoutedHandle7 = HDPMIPT_IRQRoutedHandle_Default;
static HDPMIPT_IRQRoutedHandle OldRoutedHandle9 = HDPMIPT_IRQRoutedHandle_Default;
static void MAIN_Cleanup()
{
    if(OldRoutedHandle.valid)
        HDPMIPT_InstallIRQRoutedHandlerH(aui.card_irq, &OldRoutedHandle);
    //must be after OldRoutedHandle in case aui.card_irq is 5/7/9
    //because OldRoutedHandle is inited after those three
    //need to restore in reversed order.
    if(OldRoutedHandle5.valid)
        HDPMIPT_InstallIRQRoutedHandlerH(5, &OldRoutedHandle5);
    if(OldRoutedHandle7.valid)
        HDPMIPT_InstallIRQRoutedHandlerH(7, &OldRoutedHandle7);
    if(OldRoutedHandle9.valid)
        HDPMIPT_InstallIRQRoutedHandlerH(9, &OldRoutedHandle9);

    AU_stop(&aui);
    AU_close(&aui, &fm_aui, &mpu401_aui);
    if(OPLRMInstalled)
        QEMM_Uninstall_IOPortTrap(&OPL3IOPT);
    if(OPLPMInstalled)
        HDPMIPT_Uninstall_IOPortTrap(&OPL3IOPT_PM);
    if(MPURMInstalled)
        QEMM_Uninstall_IOPortTrap(&MPUIOPT);
    if(MPUPMInstalled)
        HDPMIPT_Uninstall_IOPortTrap(&MPUIOPT_PM);

#if SBEMU_PCSPEAKER
    // Uninstall PC Speaker IO traps (mirror the install order in main()).
    if(MAIN_PCSPEAKER_Installed)
    {
        if(MAIN_QEMM_Present)
            QEMM_Uninstall_IOPortTrap(&MAIN_PCSPEAKER_IOPTRM);
        if(MAIN_HDPMI_Present)
        {
            HDPMIPT_Uninstall_IOPortTrap(&MAIN_PCSPEAKER_IOPTPM);
            HDPMIPT_Uninstall_IOPortTrap(&MAIN_PCSPEAKER_IOPT_61);
        }
    }
#endif

    #if SBEMU_IRQ_GUARD
    IRQGUARD_Uninstall();
    #endif
}

static int MAIN_HasCPUID(void)
{
    uint32_t f1, f2;
    __asm__ __volatile__("pushfl; pushfl; popl %0; movl %0, %1; xorl $0x200000, %0; pushl %0; popfl; pushfl; popl %0; popfl" : "=&r"(f1), "=&r"(f2));
    return ((f1 ^ f2) & 0x200000) != 0;
}
//Left/right swap of the digital sound. SBEMU swaps by default (SBEMU_SWAP_STEREO).
//With the USB Audio driver a left-channel test tone came out on the right with the
//swap, so the swap is off for that card; SET USBPCM=W turns it on again.
static int MAIN_SwapLR = SBEMU_SWAP_STEREO;
static void MAIN_InitSwap(const char* cardname)
{
    const char *e = getenv("USBPCM");
    MAIN_SwapLR = SBEMU_SWAP_STEREO;
    if(cardname && strncmp(cardname, "USB Audio", 9) == 0)
    {
        MAIN_SwapLR = 0;
        if(e) for(; *e; e++) if(*e == 'W' || *e == 'w') MAIN_SwapLR = 1;
    }
}
int main(int argc, char* argv[])
{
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
            if(((i+1)%18) == 0) system("pause");
            ++i;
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
                (argv[i][len] =='\0' || argv[i][len] == '=' || argv[i][len] == ':' || isdigit(argv[i][len]) || (MAIN_Options[j].setcmd&MAIN_SETCMD_STR)))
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
        printf("Warning: HDMA using 8 bit channel: H=%d, "
        "using 5/6/7 is recommended.\n"
        "set both DMA & HDMA to %d to resolve conflicts\n", MAIN_Options[OPT_HDMA].value, MAIN_Options[OPT_DMA].value);
        MAIN_Options[OPT_HDMA].value = MAIN_Options[OPT_DMA].value; //only one low DMA channel allowed, use same channel for hdma & low dma.
    }

    DPMI_Init();

    MAIN_QEMM_Present = TRUE;
    if(MAIN_Options[OPT_RM].value)
    {
        MAIN_Options[OPT_RM].value = TRUE; //set to known value for compare
        int qemm_version = QEMM_GetVersion();
        int qemm_major = qemm_version >> 8;
        int qemm_minor = qemm_version & 0xFF;

        _LOG("QEMM version: %x.%02x\n", qemm_major, qemm_minor);

        if (qemm_version < 0x0703) {
            if (qemm_major == 0) {
                printf("QEMM or QPIEMU not installed, disabling real mode support.\n");
            } else {
                printf("QEMM or QPIEMU version below 7.03: %d.%02d, disabling real mode support.\n", qemm_major, qemm_minor);
            }

            MAIN_Options[OPT_RM].value = FALSE;
            MAIN_QEMM_Present = FALSE;
        }
    }
    MAIN_HDPMI_Present = FALSE;
    if(MAIN_Options[OPT_PM].value)
    {
        MAIN_Options[OPT_PM].value = TRUE; //set to known value for compare
        BOOL hasHDPMI = HDPMIPT_Detect(); //another DPMI host used other than HDPMI
        if(!hasHDPMI)
            printf("HDPMI not installed, disabling protected mode support.\n");
        MAIN_Options[OPT_PM].value = hasHDPMI;
        MAIN_HDPMI_Present = hasHDPMI;
    }
    MAIN_Options[OPT_OPL].value = !!MAIN_Options[OPT_OPL].value;
    {   //The FNINIT/FNSTSW test behind _8087 is not reliable on CPUs without an FPU that do
        //not trap x87 opcodes (DM&P Vortex86SX returns garbage). A CPU without CPUID
        //(386/486 class) is treated as having no FPU; SET SBEMU_FPU=0 or 1 overrides it.
        const char* fpuenv = getenv("SBEMU_FPU");
        if(fpuenv && (*fpuenv == '0' || *fpuenv == '1'))
            _8087 = (*fpuenv == '1') ? 3 : 0;
        else if(_8087 && !MAIN_HasCPUID())
            _8087 = 0;
    }
    if(!_8087) //no FPU (e.g. DM&P Vortex86SX): OPL3, soundfont and PC speaker emulation use floating point
    {
        if(MAIN_Options[OPT_OPL].value)
            MAIN_CPrintf(YELLOW, "No FPU: OPL3 (FM) emulation disabled.\n");
        MAIN_Options[OPT_OPL].value = 0;
#if SBEMU_VMPU
        MAIN_Options[OPT_VMPU_VOICES].value = 0;
#endif
    }

#if SBEMU_VMPU

    //HW MPU is the default, if VMPU being set, override HW MPU. othewise error.
    //should be checked before MAIN_TSR_InstallationCheck
    if((MAIN_Options[OPT_SCMPU].value || (MAIN_Options[OPT_MPUCOMPORT].value != 9 && MAIN_Options[OPT_MPUCOMPORT].value != 0)) && VMPU_ENABLED)
    {
        MAIN_CPrintf(RED, "Conflict settings: %s with %s or %s.\n", 
            MAIN_Options[OPT_VMPU_VOICES].option, MAIN_Options[OPT_SCMPU].option, MAIN_Options[OPT_MPUCOMPORT].option);
        return -1;
    }
    if(VMPU_ENABLED) //default: /VMPU without params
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

    BOOL enablePM = MAIN_Options[OPT_PM].value;
    BOOL enableRM = MAIN_Options[OPT_RM].value;
    if(!enablePM && !enableRM)
    {
        MAIN_CPrintf(RED, "Both real mode & protected mode support are disabled, exiting.\r\n");
        return 1;
    }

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

    if(aui.card_irq > 15) //UEFI with CSM may have APIC enabled (16-31) - but we need read APIC, not implemented for now.
    {
        printf("Invalid Sound card IRQ: ");
        MAIN_CPrintf(RED, "%d", aui.card_irq);
        printf(", Trying to assign a valid IRQ...\n");
        aui.card_irq = pcibios_AssignIRQ(aui.card_pci_dev);
        if(aui.card_irq == 0xFF)
        {
            MAIN_CPrintf(RED, "Failed to assign a valid IRQ for sound card, abort.\n");
            return 1;
        }
        printf("Sound card IRQ assigned: ");
        MAIN_CPrintf(LIGHTGREEN, "%d", aui.card_irq);
        printf(".\n");
    }
    if(aui.card_irq == MAIN_Options[OPT_IRQ].value)
    {
        printf("Sound card IRQ %d conflict with options /i%d, abort.\n", aui.card_irq, aui.card_irq);
        printf("Please try use /i5 or /i7 switch, or disable some onboard devices in the BIOS settings to release IRQs.\n");
        return 1;
    }
    pcibios_enable_interrupt(aui.card_pci_dev);

    printf("Real mode support: ");
    MAIN_Print_Enabled_Newline(enableRM);

    printf("Protected mode support: ");
    MAIN_Print_Enabled_Newline(enablePM);

    if(enablePM) //prefer PM IO since there's no mode switch and thus more faster. previously QEMM IO was used to avoid bugs/crashes.
    {
        UntrappedIO_OUT_Handler = &HDPMIPT_UntrappedIO_Write;
        UntrappedIO_IN_Handler = &HDPMIPT_UntrappedIO_Read;
    }
    else
    {
        UntrappedIO_OUT_Handler = &QEMM_UntrappedIO_Write;
        UntrappedIO_IN_Handler = &QEMM_UntrappedIO_Read;
    }

    if(MAIN_Options[OPT_OPL].value)
    {
        if (!(fm_aui.fm && fm_aui.fm_port == 0x388)) {
            QEMM_IODT *iodt = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
            if(enableRM && !(OPLRMInstalled=QEMM_Install_IOPortTrap(iodt, 4, &OPL3IOPT)))
            {
                MAIN_CPrintf(RED, "Error: Failed installing IO port trap for QEMM.\n");
                return 1;
            }
            if(enablePM && !(OPLPMInstalled=HDPMIPT_Install_IOPortTrap(0x388, 0x38B, iodt, 4, &OPL3IOPT_PM)))
            {
                MAIN_CPrintf(RED, "Error: Failed installing IO port trap for HDPMI.\n");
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
            if( VMPU_Init(0x330, &MAIN_Options[OPT_VMPU_VOICES].value, aui.freq_card, get_abs_path(fullpath, sizeof(fullpath), sf) ) )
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
        }
#endif

        for(int i = 0; i < countof(MAIN_MPUIODT); ++i) MAIN_MPUIODT[i].port = MAIN_Options[OPT_MPUADDR].value+i;
        if(enableRM && !(MPURMInstalled=QEMM_Install_IOPortTrap(MAIN_MPUIODT, 2, &MPUIOPT)))
        {
            MAIN_CPrintf(RED, "Error: Failed installing MPU-401 IO port trap for QEMM.\n");
            return 1;
        }
        if(enablePM && !(MPUPMInstalled=HDPMIPT_Install_IOPortTrap(MAIN_Options[OPT_MPUADDR].value, MAIN_Options[OPT_MPUADDR].value+1, MAIN_MPUIODT, 2, &MPUIOPT_PM)))
        {
            MAIN_CPrintf(RED, "Error: Failed installing MPU-401 IO port trap for HDPMI.\n");
            return 1;
        }

        const char *emutype = mpu401_aui.mpu401 ? "hardware" : "emulation";
        char hwdesc[64];
        bool intelligent = MAIN_Options[OPT_MPUINTEL].value;
        hwdesc[0] = '\0';
        if (mpu401_aui.mpu401)
          sprintf(hwdesc, "(%d:%s)", mpu401_aui.card_test_index, mpu401_aui.card_handler->shortname);
        printf("MPU-401 UART %s%s", emutype, hwdesc);
        if (!intelligent)
            printf(" at port %x", MAIN_Options[OPT_MPUADDR].value);
        printf(": ");
        MAIN_Print_Enabled_Newline(true);

        // initialize the intelligent MPU-401 emulation
#if SBEMU_VMPU
        if(VMPU_ENABLED)
            MPU401_Init(intelligent, VMPU_MPU);
        else
#endif
        MPU401_Init(intelligent, UART_MPU_IO);

        // check for MPU IRQ conflict with sound card
        if(intelligent && aui.card_irq == MAIN_Options[OPT_MPUIRQ].value)
        {
            MAIN_CPrintf(YELLOW, "Sound card IRQ %d conflicts with MPU IRQ %d. Disabling MPU IRQ.\n", aui.card_irq, aui.card_irq);
            MAIN_Options[OPT_MPUIRQ].value = 0;
        }

        if(intelligent)
        {
            printf("MPU-401 intelligent mode emulation at port %x", MAIN_Options[OPT_MPUADDR].value);
            if(MAIN_Options[OPT_MPUIRQ].value)
                printf(", IRQ %d", MAIN_Options[OPT_MPUIRQ].value);
            printf(": ");
            MAIN_Print_Enabled_Newline(true);
        }
    }
    else
        MPU401_Init(false, NULL);

    VIRQ_Init();

    MAIN_SbemuExtFun.StartPlayback = NULL; //not used
    MAIN_SbemuExtFun.RaiseIRQ = NULL;
    MAIN_SbemuExtFun.DMA_Size = &VDMA_GetCounter;
    MAIN_SbemuExtFun.DMA_Write = &VDMA_WriteData;
    SBEMU_Init(
        MAIN_Options[OPT_IRQ].value,
        MAIN_Options[OPT_DMA].value,
        MAIN_Options[OPT_HDMA].value,
        MAIN_SB_DSPVersion[MAIN_Options[OPT_TYPE].value],
        MAIN_Options[OPT_FIX_TC].value,
        &MAIN_SbemuExtFun);
    VDMA_Virtualize(MAIN_Options[OPT_DMA].value, TRUE);
    VDMA_Virtualize(MAIN_Options[OPT_HDMA].value, TRUE);
    for(int i = 0; i < countof(MAIN_SB_IODT); ++i)
        MAIN_SB_IODT[i].port += MAIN_Options[OPT_ADDR].value;
    QEMM_IODT* SB_Iodt = MAIN_Options[OPT_OPL].value ? MAIN_SB_IODT : MAIN_SB_IODT+4;
    int SB_IodtCount = MAIN_Options[OPT_OPL].value ? countof(MAIN_SB_IODT) : countof(MAIN_SB_IODT)-4;

    {
      char hwdesc[64];
      hwdesc[0] = '\0';
      MAIN_InitSwap(aui.pcm ? aui.card_handler->shortname : NULL);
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

    BOOL QEMMInstalledVDMA = !enableRM || QEMM_Install_IOPortTrap(MAIN_VDMA_IODT, countof(MAIN_VDMA_IODT), &MAIN_VDMA_IOPT);
    #if MAIN_TRAP_RMPIC_ONDEMAND//will crash with VIRQ installed, do it temporarily. TODO: figure out why
    BOOL QEMMInstalledVIRQ = TRUE;
    #else
    BOOL QEMMInstalledVIRQ = !enableRM || QEMM_Install_IOPortTrap(MAIN_VIRQ_IODT, countof(MAIN_VIRQ_IODT), &MAIN_VIRQ_IOPT);
    #endif
    BOOL QEMMInstalledSB = !enableRM || QEMM_Install_IOPortTrap(SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT);

    BOOL HDPMIInstalledVDMA1 = !enablePM || HDPMIPT_Install_IOPortTrap(0x0, 0xF, MAIN_VDMA_IODT, 16, &MAIN_VDMA_IOPT_PM1);
    BOOL HDPMIInstalledVDMA2 = !enablePM || HDPMIPT_Install_IOPortTrap(0x81, 0x83, MAIN_VDMA_IODT+16, 3, &MAIN_VDMA_IOPT_PM2);
    BOOL HDPMIInstalledVDMA3 = !enablePM || HDPMIPT_Install_IOPortTrap(0x87, 0x87, MAIN_VDMA_IODT+19, 1, &MAIN_VDMA_IOPT_PM3);
    BOOL HDPMIInstalledVHDMA1 = !enablePM || HDPMIPT_Install_IOPortTrap(0xC0, 0xDE, MAIN_VDMA_IODT+20, 16, &MAIN_VHDMA_IOPT_PM1);
    BOOL HDPMIInstalledVHDMA2 = !enablePM || HDPMIPT_Install_IOPortTrap(0x89, 0x8B, MAIN_VDMA_IODT+36, 3, &MAIN_VHDMA_IOPT_PM2);
    BOOL HDPMIInstalledVHDMA3 = !enablePM || HDPMIPT_Install_IOPortTrap(0x8F, 0x8F, MAIN_VDMA_IODT+39, 1, &MAIN_VHDMA_IOPT_PM3);
    #if MAIN_TRAP_PMPIC_ONDEMAND
    BOOL HDPMIInstalledVIRQ1 = TRUE;
    BOOL HDPMIInstalledVIRQ2 = TRUE;
    #else
    BOOL HDPMIInstalledVIRQ1 = !enablePM || HDPMIPT_Install_IOPortTrap(0x20, 0x21, MAIN_VIRQ_IODT, 2, &MAIN_VIRQ_IOPT_PM1);
    BOOL HDPMIInstalledVIRQ2 = !enablePM || HDPMIPT_Install_IOPortTrap(0xA0, 0xA1, MAIN_VIRQ_IODT+2, 2, &MAIN_VIRQ_IOPT_PM2);
    #endif
    BOOL HDPMIInstalledSB = !enablePM || HDPMIPT_Install_IOPortTrap(MAIN_Options[OPT_ADDR].value, MAIN_Options[OPT_ADDR].value+0x0F, SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT_PM);

#if SBEMU_PCSPEAKER
    //* --- PC Speaker init (andersrodrig) ---
    // Populate PC Speaker IO trap table.
    // 0x42/0x43 = PIT Channel 2 data/command, 0x61 = System Control Port B (speaker gate).
    // The traps are actually installed later, after AU_start() so aui.freq_card is valid
    // for VPCSPEAKER_Init().
    {
        MAIN_PCSPEAKER_IODT[0].port = 0x42; // PIT Channel 2 Data
        MAIN_PCSPEAKER_IODT[1].port = 0x43; // PIT Command
        MAIN_PCSPEAKER_IODT[2].port = 0x61; // System Control Port B
        for(int i = 0; i < 3; i++) {
            MAIN_PCSPEAKER_IODT[i].handler = (void*)VPCSPEAKER_IOHandler;
        }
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
        TSR_ISR = DPMI_InstallRealModeISR(MAIN_TSR_INT, MAIN_TSR_Interrupt, &MAIN_TSRREG, &MAIN_TSRIntHandle, FALSE) == 0;
        if(!TSR_ISR)
            break;
        #if !MAIN_TSRINT_USE_SIGNATURE
        MAIN_ISR_DOSID = DPMI_HighMalloc((sizeof(MAIN_ISR_DOSID_String)+15)>>4, TRUE);
        //printf("DOSID:%x\n", MAIN_ISR_DOSID);
        //the high word of MAIN_ISR_DOSID still have values (0xFFFF) if it is allcoted from UMB via XMS (when DOS=UMB not specified)
        DPMI_StoreW((((MAIN_ISR_DOSID&0xFFFF)-1)<<4)+1, MAIN_ISR_DOSID); //MCB owner, avoid be freed, because we will use int21h 4ch for TSR
        DPMI_LMemcpy((((MAIN_ISR_DOSID&0xFFFF)-1)<<4)+8, DPMI_PTR2L(PROGNAME), min(sizeof(PROGNAME), 8));
        DPMI_LMemcpy(DPMI_SEGOFF2L((MAIN_ISR_DOSID&0xFFFF),0), DPMI_PTR2L((char*)MAIN_ISR_DOSID_String), sizeof(MAIN_ISR_DOSID_String));
        #endif
        break;
    }

    _LOG("sound card IRQ: %d\n", aui.card_irq);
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
        OPL3EMU_Init(aui.freq_card); //aui.freq_card available after AU_setrate

    BOOL PM_ISR = DPMI_InstallISR(PIC_IRQ2VEC(aui.card_irq), MAIN_InterruptPM, &MAIN_IntHandlePM, MAIN_ISR_CHAINED) == 0;

    #if MAIN_INSTALL_RM_ISR
    BOOL RM_ISR = DPMI_InstallRealModeISR(PIC_IRQ2VEC(aui.card_irq), MAIN_InterruptRM, &MAIN_RMIntREG, &MAIN_IntHandleRM, MAIN_ISR_CHAINED) == 0;
    #else
    BOOL RM_ISR = TRUE;
    MAIN_IntHandleRM.wrapper_cs = MAIN_IntHandleRM.wrapper_offset = -1; //skip for HDPMIPT_InstallIRQRouteHandler
    #endif
    
    #if SBEMU_IRQ_GUARD
    IRQGUARD_Install(MAIN_Options[OPT_IRQ].value);
    #endif
    struct
    {
        int irq;
        HDPMIPT_IRQRoutedHandle* handle;
    }SBIRQRouting[] =
    {
        5, &OldRoutedHandle5,
        7, &OldRoutedHandle7,
        9, &OldRoutedHandle9,
    };
    for(int i = 0; i < countof(SBIRQRouting); ++i)
    {
        HDPMIPT_GetIRQRoutedHandlerH(SBIRQRouting[i].irq, SBIRQRouting[i].handle);
        DPMI_ISR_HANDLE handle;
        DPMI_GetISR(SBIRQRouting[i].irq, &handle);
        //force irq routing to default, skip games. only route to game if the virtual IRQ happens
        HDPMIPT_InstallIRQRoutedHandler(SBIRQRouting[i].irq, handle.old_cs, handle.old_offset, handle.old_rm_cs, handle.old_rm_offset);
    }

    HDPMIPT_GetIRQRoutedHandlerH(aui.card_irq, &OldRoutedHandle);
    #if !MAIN_INSTALL_RM_ISR
    {
        DPMI_ISR_HANDLE handle;
        DPMI_GetISR(aui.card_irq, &handle);
        //need preset irq routing for RM since MAIN_IntHandleRM.wrapper_cs/wrapper_offset is not valid.
        HDPMIPT_InstallIRQRoutedHandler(aui.card_irq, handle.old_cs, handle.old_offset, handle.old_rm_cs, handle.old_rm_offset);
    }
    #endif
    HDPMIPT_InstallIRQRoutedHandler(aui.card_irq, MAIN_IntHandlePM.wrapper_cs, MAIN_IntHandlePM.wrapper_offset,
        MAIN_IntHandleRM.wrapper_cs, (uint16_t)MAIN_IntHandleRM.wrapper_offset);

    HDPMIPT_LockIRQRouting(TRUE);
    PIC_UnmaskIRQ(aui.card_irq);

    AU_prestart(&aui);
    AU_start(&aui);

#if SBEMU_PCSPEAKER
    if(MAIN_Options[OPT_PCS].value)
    {
        // Now that the audio device is running, aui.freq_card is valid for PC Speaker setup.
        // QEMM accepts the whole 3-port table in one call.
        // HDPMI needs two calls because 0x42-0x43 and 0x61 are not contiguous.
        if(_8087) VPCSPEAKER_Init(aui.freq_card); //uses floating point

        if(enableRM && _8087)
        {
            MAIN_PCSPEAKER_Installed = QEMM_Install_IOPortTrap(MAIN_PCSPEAKER_IODT, 3, &MAIN_PCSPEAKER_IOPTRM);
        }

        if(enablePM && _8087)
        {
            HDPMIPT_Install_IOPortTrap(0x42, 0x43, MAIN_PCSPEAKER_IODT,     2, &MAIN_PCSPEAKER_IOPTPM);
            HDPMIPT_Install_IOPortTrap(0x61, 0x61, MAIN_PCSPEAKER_IODT + 2, 1, &MAIN_PCSPEAKER_IOPT_61);
            MAIN_PCSPEAKER_Installed = TRUE;
        }

        printf("PC Speaker emulation (Ports 42,43,61): ");
        MAIN_Print_Enabled_Newline(MAIN_PCSPEAKER_Installed);
    }
#endif // SBEMU_PCSPEAKER

    MAIN_TSRed = TRUE;
    if(!PM_ISR || !RM_ISR || !TSR_ISR
    || !QEMMInstalledVDMA || !QEMMInstalledVIRQ || !QEMMInstalledSB
    || !HDPMIInstalledVDMA1 || !HDPMIInstalledVDMA2 || !HDPMIInstalledVDMA3 || !HDPMIInstalledVHDMA1 || !HDPMIInstalledVHDMA2 || !HDPMIInstalledVHDMA3
    || !HDPMIInstalledVIRQ1 || !HDPMIInstalledVIRQ2 || !HDPMIInstalledSB
    || !(MAIN_TSRed=DPMI_TSR()))
    {
        if(!QEMMInstalledVDMA || !QEMMInstalledVIRQ || !QEMMInstalledSB)
            MAIN_CPrintf(RED, "Error: Failed installing IO port trap for QEMM.\n");
        if(enableRM && QEMMInstalledVDMA) QEMM_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT);
        #if !MAIN_TRAP_RMPIC_ONDEMAND
        if(enableRM && QEMMInstalledVIRQ) QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT);
        #endif
        if(enableRM && QEMMInstalledSB) QEMM_Uninstall_IOPortTrap(&MAIN_SB_IOPT);

        if(!HDPMIInstalledVDMA1 || !HDPMIInstalledVDMA2 || !HDPMIInstalledVDMA3 || !HDPMIInstalledVHDMA1 || !HDPMIInstalledVHDMA2 || !HDPMIInstalledVHDMA3 || !HDPMIInstalledVIRQ1 || !HDPMIInstalledVIRQ2 || !HDPMIInstalledSB)
            MAIN_CPrintf(RED, "Error: Failed installing IO port trap for HDPMI.\n");
        if(enablePM && HDPMIInstalledVDMA1) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM1);
        if(enablePM && HDPMIInstalledVDMA2) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM2);
        if(enablePM && HDPMIInstalledVDMA3) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM3);
        if(enablePM && HDPMIInstalledVHDMA1) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM1);
        if(enablePM && HDPMIInstalledVHDMA2) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM2);
        if(enablePM && HDPMIInstalledVHDMA3) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM3);
        #if !MAIN_TRAP_PMPIC_ONDEMAND
        if(enablePM && HDPMIInstalledVIRQ1) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM1);
        if(enablePM && HDPMIInstalledVIRQ2) HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM2);
        #endif
        if(enablePM && HDPMIInstalledSB) HDPMIPT_Uninstall_IOPortTrap(&MAIN_SB_IOPT_PM);

        if(!PM_ISR)
            MAIN_CPrintf(RED, "Error: Failed installing sound card ISR.\n");
        if(!RM_ISR)
            MAIN_CPrintf(RED, "Error: Failed installing sound card ISR.\n");
        #if MAIN_INSTALL_RM_ISR
        if(RM_ISR) DPMI_UninstallISR(&MAIN_IntHandleRM); //note: orders are important: reverse order of installation
        #endif
        if(PM_ISR) DPMI_UninstallISR(&MAIN_IntHandlePM);
        if(!TSR_ISR)
            MAIN_CPrintf(RED, "Error: Failed installing TSR interrupt.\n");
        if(TSR_ISR) DPMI_UninstallISR(&MAIN_TSRIntHandle);

        if(!MAIN_TSRed)
            MAIN_CPrintf(RED, "Error: Failed installing TSR.\n");
    }
    return 1;
}

//with the modified fork of HDPMI, HDPMI will route PM interrupts to IVT.
//IRQ routing path:
//PM: IDT -> PM handlers after SBEMU -> SBEMU MAIN_InterruptPM(*) -> PM handlers befoe SBEMU -> IVT -> SBEMU MAIN_InterruptRM(*) -> DPMI entrance -> IVT handlers before DPMI installed
//RM: IVT -> RM handlers before SBEMU -> SBEMU MAIN_InterruptRM(*) -> RM handlers after SBEMU -> DPMI entrance -> PM handlers after SBEMU -> SBEMU MAIN_InterruptPM(*) -> PM handlers befoe SBEMU -> IVT handlers before DPMI installed
//(*) means SBEMU might early terminate the calling chain if sound irq is handled (when MAIN_ISR_CHAINED==0).
//early terminating is OK because PCI irq are level triggered, IRQ signal will keep high (raised) unless the hardware IRQ is ACKed.

static void MAIN_InterruptPM()
{
    //if(MAIN_InINT&MAIN_ININT_PM) return; //skip reentrance. go32 will do this so actually we don't need it
    //DBG_Log("INTPM %d\n", MAIN_InINT);
    MAIN_InINT |= MAIN_ININT_PM;

    //note: we have full control of the calling chain, if the irq belongs to the sound card,
    //we send EOI and skip calling the chain - it will be a little faster. if other devices raises irq at the same time,
    //the interrupt handler will entered again (not nested) so won't be a problem.
    //also we send EOI on our own and terminate, this doesn't rely on the default implementation in IVT - some platform (i.e. VirtualBox)
    //don't send EOI on default handler in IVT.
    //
    //it has one problem that if other drivers (shared IRQ) enables interrupts (because it needs wait or is time consuming)
    //then because we're still in MAIN_InterruptPM, so MAIN_InterruptPM is never entered again (guarded by go32 or MAIN_ININT_PM),
    //so the newly coming irq will never be processed and the IRQ will flood the system (freeze)
    //an alternative chained methods will EXIT MAIN_InterruptPM FIRST and calls next handler, which will avoid this case, see @MAIN_ISR_CHAINED
    //but we need a hack if the default handler in IVT doesn't send EOI or masks the irq - this is done in the RM final wrapper, see @DPMI_RMISR_ChainedWrapper

    //MAIN_IntContext.EFLAGS |= (MAIN_InINT&MAIN_ININT_RM) ? (MAIN_IntContext.EFLAGS&CPU_VMFLAG) : 0;
    HDPMIPT_GetInterrupContext(&MAIN_IntContext);
    if(/*!(MAIN_InINT&MAIN_ININT_RM) && */aui.card_handler->irq_routine && aui.card_handler->irq_routine(&aui)) //check if the irq belong the sound card
    {
        SETIF();
        MAIN_Interrupt();
        RESETIF();
        //need sending EOI for our irq. if it is shared and also raise by another device at the same time, the irq will be re-issued immediately after IF=1
        //which goes to the other branch for !MAIN_ISR_CHAINED
        PIC_SendEOIWithIRQ(aui.card_irq);
    }
    #if !MAIN_ISR_CHAINED
    else
    {
        if(/*(MAIN_InINT&MAIN_ININT_RM) || */(MAIN_IntContext.EFLAGS&CPU_VMFLAG))
            DPMI_CallOldISR(&MAIN_IntHandlePM);
        else
            DPMI_CallOldISRWithContext(&MAIN_IntHandlePM, &MAIN_IntContext.regs);
        PIC_UnmaskIRQ(aui.card_irq);
    }
    #endif
    //DBG_Log("INTPME %d\n", MAIN_InINT);
    MAIN_InINT &= ~MAIN_ININT_PM;
}

static void MAIN_InterruptRM()
{
    //if(MAIN_InINT&MAIN_ININT_RM) return; //skip reentrance. go32 will do this so actually we don't need it
    //DBG_Log("INTRM %d\n", MAIN_InINT);
    MAIN_InINT |= MAIN_ININT_RM;

    if(/*!(MAIN_InINT&MAIN_ININT_PM) && */aui.card_handler->irq_routine && aui.card_handler->irq_routine(&aui)) //check if the irq belong the sound card
    {
        MAIN_IntContext.regs = MAIN_RMIntREG;
        MAIN_IntContext.EFLAGS = MAIN_RMIntREG.w.flags | CPU_VMFLAG;
        SETIF();
        MAIN_Interrupt();
        RESETIF();
        //need sending EOI for our irq. if it is shared and also raise by another device at the same time, the irq will be re-issued immediately after IF=1
        //which goes to the other branch for !MAIN_ISR_CHAINED
        PIC_SendEOIWithIRQ(aui.card_irq);
    }
    #if !MAIN_ISR_CHAINED
    else
    {
        DPMI_REG r = MAIN_RMIntREG; //don't modify MAIN_RMIntREG on hardware interrupt
        DPMI_CallRealModeOldISR(&MAIN_IntHandleRM, &r);
        PIC_UnmaskIRQ(aui.card_irq);
    }
    #endif
    //DBG_Log("INTRME %d\n", MAIN_InINT);
    MAIN_InINT &= ~MAIN_ININT_RM;
}

//SB16 mixer volume as on the real card: 5-bit register, 2 dB per step, 31 = 0 dB,
//0 = mute. Q12 gains (4096 = 1.0), integer only.
static const uint16_t MAIN_SB16Gain[32] = {0,4,5,6,8,10,13,16,21,26,33,41,52,65,82,103,130,163,205,258,325,410,516,649,817,1029,1295,1631,2053,2584,3254,4096};
static int32_t MAIN_Gain5(int reg) { return MAIN_SB16Gain[(SBEMU_GetMixerReg(reg) >> 3) & 31]; }

static void MAIN_Interrupt()
{
    if(!(aui.card_infobits&AUINFOS_CARDINFOBIT_PLAYING))
        return;

    if(SBEMU_IRQTriggered())
    {
        MAIN_InvokeIRQ(SBEMU_GetIRQ());
        SBEMU_SetIRQTriggered(FALSE);
    }

    MPU401_SetSampleRate(aui.freq_card);
    if(MAIN_Options[OPT_MPUIRQ].value && MPU401_IRQTriggered())
    {
        MAIN_InvokeIRQ(MAIN_Options[OPT_MPUIRQ].value);
    }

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

    aui.card_outbytes = aui.card_dmasize;
    int samples = AU_cardbuf_space(&aui) / sizeof(int16_t) / SBEMU_CHANNELS; //16 bit, 2 channels
    //_LOG("samples:%d\n",samples);
    if(samples == 0)
        return;

    MPU401_Update(samples);

    RESETIF();
    BOOL vmpu_active = VMPU_IsActive();
    SETIF();
    
    BOOL opl_active = MAIN_Options[OPT_OPL].value && OPL3EMU_IsActive();
    BOOL digital = SBEMU_HasStarted();
    int dma = (SBEMU_GetBits() <= 8 /*|| MAIN_Options[OPT_TYPE].value < 6*/) ? SBEMU_GetDMA() : SBEMU_GetHDMA();
    int32_t DMA_Count = VDMA_GetCounter(dma); //count in bytes
    if(!digital) MAIN_LastSBRate = 0;
    if(digital)//&& DMA_Count != 0x10000) //-1(0xFFFF)+1=0
    {
        uint32_t DMA_Addr = VDMA_GetAddress(dma);
        int32_t DMA_Index = VDMA_GetIndex(dma);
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
        //_LOG("DMA index: %x\n", DMA_Index);
        //_LOG("digital start\n");
        int pos = 0;
        do
        {
            if(MAIN_DMA_MappedAddr != 0
             && !(DMA_Addr >= MAIN_DMA_Addr && DMA_Addr+DMA_Index+DMA_Count <= MAIN_DMA_Addr+MAIN_DMA_Size))
            {
                if(MAIN_DMA_MappedAddr > 1024*1024)
                    DPMI_UnmappMemory(MAIN_DMA_MappedAddr);
                MAIN_DMA_MappedAddr = 0;
            }
            if(MAIN_DMA_MappedAddr == 0)
            {
                MAIN_DMA_Addr = DMA_Addr&~0xFFF;
                MAIN_DMA_Size = align(max(DMA_Addr-MAIN_DMA_Addr+DMA_Index+DMA_Count, 64*1024*2), 4096);
                MAIN_DMA_MappedAddr = (DMA_Addr+DMA_Index+DMA_Count <= 1024*1024) ? (DMA_Addr&~0xFFF) : DPMI_MapMemory(MAIN_DMA_Addr, MAIN_DMA_Size);
            }
            //_LOG("DMA_ADDR:%x, %x, %x\n",DMA_Addr, MAIN_DMA_Addr, MAIN_DMA_MappedAddr);

            int count = samples-pos;
            BOOL resample = TRUE; //don't resample if sample rates are close
            if(SB_Rate < aui.freq_card-50)
                count = max(min(2,count), count*SB_Rate/aui.freq_card); //need at least 2 for interpolation
            else if(SB_Rate > aui.freq_card+50)
                count = count*SB_Rate/aui.freq_card;
            else
                resample = FALSE;
            count = min(count, max(1,(DMA_Count)/samplesize/channels)); //max for stereo initial 1 byte
            count = min(count, max(1,(SB_Bytes-SB_Pos)/samplesize/channels)); //max for stereo initial 1 byte. 1/2channel = 0, make it 1
            if(SBEMU_GetBits()<8) //ADPCM 8bit
                count = max(2, count / (9 / SBEMU_GetBits())); //beginning of ADPCM consume 1B. 1 will cause in cv_bits_n_to_m.
            _LOG("samples:%d %d %d, %d %d, %d %d\n", samples, pos+count, count, DMA_Count, DMA_Index, SB_Bytes, SB_Pos);
            int bytes = count * samplesize * channels;

            {
                int16_t* pcm = resample ? MAIN_PCMResample+channels*MAIN_PCM_RESAMPLE_INTERPOLATION  : MAIN_PCM + pos*2;
                if(MAIN_DMA_MappedAddr == 0) //map failed?
                    memset(pcm, 0, bytes);
                else
                    DPMI_LMemcpy(DPMI_PTR2L(pcm), MAIN_DMA_MappedAddr+(DMA_Addr-MAIN_DMA_Addr)+DMA_Index, bytes);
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
                    count += channels;
                    #endif
                    count = mixer_speed_lq(MAIN_PCM+pos*2, MAIN_PCM_SAMPLESIZE-pos*2, MAIN_PCMResample, count*channels, channels, SB_Rate, aui.freq_card)/channels;
                }
            }
            if(channels == 1) //should be the last step
                cv_channels_1_to_n(MAIN_PCM+pos*2, count, 2, 2);
            pos += count;
            //_LOG("samples:%d %d %d\n", count, pos, samples);
            RESETIF();
            DMA_Index = VDMA_SetIndexCounter(dma, DMA_Index+bytes, DMA_Count-bytes);
            SETIF();
            DMA_Count = VDMA_GetCounter(dma);
            SB_Pos = SBEMU_SetPos(SB_Pos+bytes);
            //_LOG("SB bytes: %d %d\n", SB_Pos, SB_Bytes);
            if(SB_Pos >= SB_Bytes)
            {
                //_LOG("INT:%d,%d,%d,%d\n",MAIN_SBBytes,SBEMU_GetSampleBytes(),MAIN_DMAIndex,DMA_Count);
                //_LOG("SBEMU: Auto: %d\n",SBEMU_GetAuto());
                if(!SBEMU_GetAuto())
                    SBEMU_Stop();
                SB_Pos = SBEMU_SetPos(0);

                MAIN_InvokeIRQ(SBEMU_GetIRQ());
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
                //incase IRQ handler re-programs DMA
                DMA_Index = VDMA_GetIndex(dma);
                DMA_Count = VDMA_GetCounter(dma);
                DMA_Addr = VDMA_GetAddress(dma);
                //_LOG("DMACount: %d, DMAIndex:%d, DMA_Addr:%x\n",DMA_Count, DMA_Index, DMA_Addr);
            }
        } while(VDMA_GetAuto(dma) && (pos < samples) && SBEMU_HasStarted());
        //_LOG("digital end %d %d\n", samples, pos);
        //for(int i = pos; i < samples; ++i)
        //    MAIN_PCM[i*2+1] = MAIN_PCM[i*2] = 0;
        samples = min(samples, pos);
    }
    else if(SBEMU_GetDirectCount()>=3)
    {
        samples = SBEMU_GetDirectCount();
        _LOG("direct out:%d %d\n",samples,aui.card_samples_per_int);
        memcpy(MAIN_PCMResample, SBEMU_GetDirectPCM8(), samples);
        SBEMU_ResetDirect();
#if 0   //fix noise for some games - SBEMU-X NOTE: unlikely to be needed
        //NOTE: it's a noise during game startup that can be ignored.
        int zeros = TRUE;
        for(int i = 0; i < samples && zeros; ++i)
        {
            if(((uint8_t*)MAIN_PCM)[i] != 0)
                zeros = FALSE;
        }
        if(zeros)
        {
            for(int i = 0; i < samples; ++i)
                ((uint8_t*)MAIN_PCM)[i] = 128;
        }
#endif
        //for(int i = 0; i < samples; ++i) _LOG("%d ",((uint8_t*)MAIN_PCM)[i]); _LOG("\n");
        cv_bits_n_to_m(MAIN_PCMResample, samples, 1, 2);
        //for(int i = 0; i < samples; ++i) _LOG("%d ",MAIN_PCM[i]); _LOG("\n");
        // the actual sample rate is derived from current count of samples in direct output buffer
        samples = mixer_speed_lq(MAIN_PCM, MAIN_PCM_SAMPLESIZE, MAIN_PCMResample, samples, 1, (samples * aui.freq_card) / aui.card_samples_per_int, aui.freq_card);
        //for(int i = 0; i < samples; ++i) _LOG("%d ",MAIN_PCM[i]); _LOG("\n");
        cv_channels_1_to_n(MAIN_PCM, samples, 2, 2);
        digital = TRUE;
    }
    else if(!opl_active && !vmpu_active)
    {
        _LOG("muted\n");
        memset(MAIN_PCM, 0, samples*sizeof(int16_t)*2); //output muted samples.
    }

    if(opl_active && !fm_aui.fm
        && !vmpu_active //NOTE: skip OPL if MPU is active
    )
    {
        int16_t* pcm = digital ? MAIN_OPLPCM : MAIN_PCM;
        OPL3EMU_GenSamples(pcm, samples); //will generate samples*2 if stereo
        if(!OPL3EMU_GetMode()) //always use 2 channels, convert opl2 samples to 2 channel
            cv_channels_1_to_n(pcm, samples, 2, SBEMU_BITS/8);

        if(digital)
        {
            for(int i = 0; i < samples*2; i+=2)
            {
                #if !SBEMU_LINEAR_MIX
                // https://stackoverflow.com/questions/12089662/mixing-16-bit-linear-pcm-streams-and-avoiding-clipping-overflow
                int la = (int)(MAIN_PCM[i] * voicevol/256) + 32768;
                int ra = (int)(MAIN_PCM[i+1] * voicevol/256) + 32768;
                if(MAIN_SwapLR) {int x = la; la = ra; ra = x;}
                int lb = (int)((MAIN_OPLPCM[i]+MAIN_OPLPCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256) + 32768;
                int rb = (int)((MAIN_OPLPCM[i+1]+MAIN_OPLPCM[i+1]*SBEMU_OPL_VOLUME_AMPLICATION/2) * midivol/256) + 32768;
                int l = (la < 32768 || lb < 32768) ? (la*lb/32768) : ((la+lb)*2 - la*lb/32768 - 65536);
                if(l == 65536) l = 65535;
                int r = (ra < 32768 || rb < 32768) ? (ra*rb/32768) : ((ra+rb)*2 - ra*rb/32768 - 65536);
                if(r == 65536) r = 65535;
                MAIN_PCM[i] = (l - 32768) * vol/256;
                MAIN_PCM[i+1] = (r - 32768) * vol/256;
                
                #else //simple average: sounds the same as DOSBox

                int la = (int)(MAIN_PCM[i] * voicevol/256); //SFX PCM
                int ra = (int)(MAIN_PCM[i+1] * voicevol/256);
                if(MAIN_SwapLR) {int x = la; la = ra; ra = x;}

                // Fix (85fc657 regression): use MAIN_OPLPCM for both terms.
                // Previously the linear mix used MAIN_PCM in the second term, which double-counted
                // the SFX signal (once as SFX via la/ra, again inside the OPL term via lb/rb),
                // causing audible artifacts (choppy SFX at medium volumes).
                // The non-linear path above already uses MAIN_OPLPCM in both terms; this aligns them.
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
            MAIN_PCM[i] = (MAIN_PCM[i] + MAIN_PCM[i]*SBEMU_OPL_VOLUME_AMPLICATION/2) * SBEMU_OPL_RATIO * midivol/256 * vol/256;
    }
    else if(digital)
    {
        //Per-channel volume; SB16 uses the 5-bit registers with 2 dB steps like the
        //real CT1745 mixer. Without OPL emulation there is nothing to mix with, so the
        //SFX/OPL headroom ratio is not applied.
        int32_t gl, gr, vl, vr;
        int full = !MAIN_Options[OPT_OPL].value;
        if(MAIN_Options[OPT_TYPE].value == 6)
        {
            gl = MAIN_Gain5(SBEMU_MIXRREG_MASTERL); gr = MAIN_Gain5(SBEMU_MIXRREG_MASTERR);
            vl = MAIN_Gain5(SBEMU_MIXRREG_VOICEL); vr = MAIN_Gain5(SBEMU_MIXRREG_VOICER);
        }
        else
        {
            gl = gr = vol * 16; vl = vr = voicevol * 16;
        }
        for(int i = 0; i < samples*2; i+=2)
        {
            int32_t l = ((int32_t)MAIN_PCM[i] * vl >> 12) * gl >> 12;
            int32_t r = ((int32_t)MAIN_PCM[i+1] * vr >> 12) * gr >> 12;
            if(MAIN_SwapLR) {int32_t x = l; l = r; r = x;}
            if(!full) { l = l*SBEMU_SFX_RATIO; r = r*SBEMU_SFX_RATIO; }
            if(l > 32767) l = 32767; else if(l < -32768) l = -32768;
            if(r > 32767) r = 32767; else if(r < -32768) r = -32768;
            MAIN_PCM[i] = (int16_t)l;
            MAIN_PCM[i+1] = (int16_t)r;
        }
    }

#if SBEMU_VMPU
    if(vmpu_active)
    {
        RESETIF();
        VMPU_GenSamples(MAIN_PCM, samples, aui.freq_card, digital);
        SETIF();
    }
#endif

#if SBEMU_PCSPEAKER
    // Mix PC Speaker output on top of whatever is already in MAIN_PCM.
    // VPCSPEAKER_GenSamples() uses additive saturating mix (domix=1), so it is
    // safe even when the SB/OPL stream is currently silent.
    if(VPCSPEAKER_IsActive())
    {
        VPCSPEAKER_GenSamples(MAIN_PCM, samples, aui.freq_card, digital | opl_active | vmpu_active);
    }
#endif

    samples *= 2; //to stereo

    aui.samplenum = samples;
    aui.pcm_sample = MAIN_PCM;
    AU_writedata(&aui);

    //_LOG("MAIN INT END\n");
}

void __NAKED MAIN_UinstallTSR_RM()
{
    _ASM_BEGIN16
        _ASM(mov bx, cs)
        _ASM(mov ds, bx)
        _ASM(mov es, bx)
        _ASM(mov ah, 0x50)
        _ASM(int 0x21) //set psp, bx

        _ASM(pushf)
        _ASM(pop cx)
        _ASM(cli) //cli for changing stack
        _ASM(mov ss, ax)
        _ASM(mov sp, [256+0])
        _ASM(push cx)
        _ASM(popf)

        #if MAIN_TSRINT_USE_SIGNATURE
        _ASM(mov eax, [256+2])
        _ASM(mov edx, [256+6])
        #else
        _ASM(mov ax, [256+2])
        #endif
        _ASM(mov bx, 256)
        _ASM(int 0x2D) //MAIN_TSR_INT
        //should not go here! the 0x2D handler will terminate PM with int21 4ch which terminiates this created psp
        _ASM(mov ax, 0x4C00)
        _ASM(int 0x21)
    _ASM_END16
}
void __NAKED MAIN_UinstallTSR_RM_End(){}

void MAIN_UninstallTSR(uint32_t intid)
{
    uint32_t psp_size = 256;
    uint32_t code_size = (uintptr_t)&MAIN_UinstallTSR_RM_End - (uintptr_t)&MAIN_UinstallTSR_RM;
    uint32_t data_size = 2 + (MAIN_TSRINT_USE_SIGNATURE ? 8 : 2);
    uint32_t stack_size = 512;
    //on exit, djgpp will use _stubinfo->ds_selector as stack with sp=0x400 (1K), see ___exit in crt0.S in djggpp source.
    //_stubinfo->ds_selector's base will be changed to dosmem+256 in int 2D handler function 04 (skipped psp, code discarded after calling int2D)
    //so the min safe size is 1K+256
    uint32_t total_size = max(1024+256, psp_size + code_size + data_size + stack_size);

    uint32_t seg = DPMI_DOSMalloc(total_size>>4);
    if(!seg)
    {
        printf("Failed to unload %s.", PROGNAME);
        exit(-1);
    }

    uint32_t dosmem = seg << 4;
    //psp for tsr termination
    DPMI_LMemset(dosmem, 0, psp_size);
    DPMI_StoreW(dosmem, 0x20cd); //int20
    DPMI_StoreW(dosmem+2, seg + (total_size>>4) - 1); //end seg
    uint32_t dos_fcall = DPMI_LoadD(_go32_info_block.linear_address_of_original_psp+0x06);
    DPMI_StoreB(dosmem+0x05, 0x9A);
    DPMI_StoreD(dosmem+0x06, dos_fcall);
    uint32_t parent_csip = DPMI_LoadD(_go32_info_block.linear_address_of_original_psp+0x0A);
    DPMI_StoreD(dosmem+0x0A, parent_csip);
    uint32_t parent_psp = DPMI_LoadW(_go32_info_block.linear_address_of_original_psp+0x16);
    DPMI_StoreW(dosmem+0x16, parent_psp);
    DPMI_StoreW(dosmem+0x2C, 0); //envseg=0
    DPMI_StoreB(dosmem+0x80, 0); //cmdtail=0

    //mcb owner, avoid it be freed on exit
    DPMI_StoreW(dosmem-16+1, seg);

    DPMI_LMemcpy(dosmem + psp_size + data_size, DPMI_PTR2L(&MAIN_UinstallTSR_RM), code_size);
    DPMI_StoreW(dosmem + psp_size + 0, psp_size + data_size + code_size + stack_size); //rm sp
    #if MAIN_TSRINT_USE_SIGNATURE
    DPMI_StoreD(dosmem + psp_size + 2, (MAIN_INTSIG1&~0xFFFF)|(intid<<8)|4); //int id + function no.
    DPMI_StoreD(dosmem + psp_size + 6, MAIN_INTSIG2);
    #else
    DPMI_StoreW(dosmem + psp_size + 2, (intid<<8)|4); //int id + function no.
    #endif
    
    DPMI_StoreD(_go32_info_block.linear_address_of_original_psp+0x0A, ((dosmem>>4)<<16) | (psp_size + data_size) ); //return to alloced mem block

    printf("%s Unloaded.\n", PROGNAME); //pre-print
    exit(0);
}

void MAIN_TSR_InstallationCheck()
{
    DPMI_REG r = {0};
    int i = -1;
    for(int id = MAIN_TSR_INTSTART_ID; id <= 0xFF; ++id)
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
            exit(0);
        }
        return;
    }

    if(MAIN_Options[OPT_UNLOAD].value)
    {
        r.h.ah = i;
        r.h.al = 0x03; //check
        DPMI_CallRealModeINT(MAIN_TSR_INT, &r);
        if(!r.d.eax)
        {
            printf("Failed to unload %s, %s interrupt %x chained by other programs\n", PROGNAME, (r.d.ebx&0x80000000) ? "PM" : "RM", r.w.bx);
            exit(-1);
        }
        else
        {
            //exit, and switch to rm to uninstall, to avoid HDPMI restore IDT for current instance, because IDT's gonna change
            MAIN_UninstallTSR(i);
        }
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
        MAIN_CPrintf(RED, "Failed to get %s TSR information.\n", PROGNAME);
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
    r.w.flags |= CPU_CFLAG;
    r.d.ebx = DPMI_PTR2L(opt);
    r.d.ecx = sizeof(MAIN_Options);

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

static void MAIN_TSR_Interrupt()
{
    #if MAIN_TSRINT_USE_SIGNATURE
    if((MAIN_TSRREG.d.eax&~0xF) != (MAIN_INTSIG1&~0xF) || MAIN_TSRREG.d.edx != MAIN_INTSIG2)
    #else
    if(MAIN_TSRREG.h.ah != MAIN_TSR_INT_FNO)
    #endif
    {
        DPMI_CallRealModeOldISR(&MAIN_TSRIntHandle, &MAIN_TSRREG);
        return;
    }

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
        return;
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
        }
        break;
        case 0x02: //set
        {
            if(MAIN_TSRREG.d.ecx != sizeof(MAIN_Options)) //different version of SBEMU?
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                break;
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;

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
            }//for

            CLIS();
            char* fpustate = (char*)alloca(108);
            #ifdef DJGPP //make vscode happy
            if(_8087) asm("fsave %0\n\t finit":"=m"(*fpustate));
            #endif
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
                    MAIN_Options[OPT_VOL].setcmd |= MAIN_SETCMD_CHGD;   //mark volume dirty
                }
                _LOG("Change sample rate\n");
                _LOG("FLAGS:%x\n",CPU_FLAGS());

                int samplerate = MAIN_Options[OPT_RATE].value;
                mpxplay_audio_decoder_info_s adi = {NULL, 0, 1, samplerate, SBEMU_CHANNELS, SBEMU_CHANNELS, NULL, SBEMU_BITS, SBEMU_BITS/8, 0};
                AU_setrate(&aui, &adi);
                if(OPT_CHANGED(OPT_RATE))
                {
                    OPL3EMU_Init(aui.freq_card);
                    #if SBEMU_PCSPEAKER
                    if(MAIN_Options[OPT_PCS].value && _8087)
                        VPCSPEAKER_Init(aui.freq_card);
                    #endif
                }
                AU_prestart(&aui); //setsamplerate/reset will do stop
                AU_start(&aui);
            }
            if(OPT_CHANGED(OPT_VOL))
            {
                _LOG("Reset volume\n");
                AU_setmixer_one(&aui, AU_MIXCHAN_MASTER, MIXER_SETMODE_ABSOLUTE, MAIN_Options[OPT_VOL].value);
            }
            #ifdef DJGPP //make vscode happy
            if(_8087) asm("frstor %0" ::"m"(*fpustate));
            #endif
            PIC_UnmaskIRQ(irq);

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
                HDPMIPT_LockIRQRouting(FALSE);
                #if SBEMU_IRQ_GUARD
                IRQGUARD_Install(MAIN_Options[OPT_IRQ].value);
                #endif
                HDPMIPT_LockIRQRouting(TRUE);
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
                if(!OPT_CHANGED(OPT_OPL) && OPT_CHANGED(OPT_ADDR) && !OPT_CHANGED(OPT_PM) && !OPT_CHANGED(OPT_RM) && !OPT_CHANGED(OPT_FIX_TC) &&
                !OPT_CHANGED(OPT_MPUADDR) && OPT_CHANGED(OPT_MPUCOMPORT)
    #if SBEMU_VMPU
                    && !OPT_CHANGED(OPT_VMPU_VOICES) && (!VMPU_ENABLED || !OPT_CHANGED(OPT_VMPU_SF))
    #endif
                )
                {
                    break;
                }

                //re-install all
                if(MAIN_Options[OPT_RM].value)
                {
                    _LOG("uninstall qemm\n");
                    if(MAIN_Options[OPT_OPL].value && OPLRMInstalled) QEMM_Uninstall_IOPortTrap(&OPL3IOPT);
                    if(MAIN_Options[OPT_MPUADDR].value && MAIN_Options[OPT_MPUCOMPORT].value) QEMM_Uninstall_IOPortTrap(&MPUIOPT);
                    QEMM_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT);
                    #if !MAIN_TRAP_RMPIC_ONDEMAND
                    QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT);
                    #endif
                    QEMM_Uninstall_IOPortTrap(&MAIN_SB_IOPT);
                }
                if(MAIN_Options[OPT_PM].value)
                {
                    _LOG("uninstall hdpmi\n");
                    if(MAIN_Options[OPT_OPL].value && OPLPMInstalled) HDPMIPT_Uninstall_IOPortTrap(&OPL3IOPT_PM);
                    if(MAIN_Options[OPT_MPUADDR].value && MAIN_Options[OPT_MPUCOMPORT].value) HDPMIPT_Uninstall_IOPortTrap(&MPUIOPT_PM);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM1);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM2);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM3);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM1);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM2);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM3);
                    #if !MAIN_TRAP_PMPIC_ONDEMAND
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM1);
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM2);
                    #endif
                    HDPMIPT_Uninstall_IOPortTrap(&MAIN_SB_IOPT_PM);
                }
                MAIN_Options[OPT_PM].value = MAIN_Options[OPT_PM].value && MAIN_HDPMI_Present;
                MAIN_Options[OPT_RM].value = MAIN_Options[OPT_RM].value && MAIN_QEMM_Present;

                if(MAIN_Options[OPT_OPL].value && !(fm_aui.fm && fm_aui.fm_port == 0x388))
                {
                    _LOG("install opl\n");
                    QEMM_IODT *iodt = fm_aui.fm ? MAIN_HW_OPL3IODT : MAIN_OPL3IODT;
                    if(MAIN_Options[OPT_RM].value) QEMM_Install_IOPortTrap(iodt, 4, &OPL3IOPT);
                    if(MAIN_Options[OPT_PM].value) HDPMIPT_Install_IOPortTrap(0x388, 0x38B, iodt, 4, &OPL3IOPT_PM);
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
                            (const char*)MAIN_Options[OPT_VMPU_SF].value, MAIN_Options[OPT_VMPU_SFBUF].value+sizeof(size), size) )
                        {
                            MAIN_CPrintf(YELLOW, "VMPU warning: setup failed with SF: %s, functions disabled.\n", (const char*)MAIN_Options[OPT_VMPU_SF].value);
                            #if MAIN_VMPU_HDPMI_MEMFIX
                            MAIN_VMPU_ALLOCMEM();
                            #endif
                        }
                        MAIN_Options[OPT_VMPU_SFBUF].value = 0;
                        MPU401_Init(MAIN_Options[OPT_MPUINTEL].value, VMPU_MPU);
                    }
                    else MPU401_Init(MAIN_Options[OPT_MPUINTEL].value, UART_MPU_IO);
#endif
                    for(int i = 0; i < countof(MAIN_MPUIODT); ++i) MAIN_MPUIODT[i].port = MAIN_Options[OPT_MPUADDR].value+i;
                    if(MAIN_Options[OPT_RM].value) QEMM_Install_IOPortTrap(MAIN_MPUIODT, 2, &MPUIOPT);
                    if(MAIN_Options[OPT_PM].value) HDPMIPT_Install_IOPortTrap(MAIN_Options[OPT_MPUADDR].value, MAIN_Options[OPT_MPUADDR].value+1, MAIN_MPUIODT, 2, &MPUIOPT_PM);
                }
                else MPU401_Init(false, NULL);

                QEMM_IODT* SB_Iodt = MAIN_Options[OPT_OPL].value ? MAIN_SB_IODT : MAIN_SB_IODT+4;
                int SB_IodtCount = MAIN_Options[OPT_OPL].value ? countof(MAIN_SB_IODT) : countof(MAIN_SB_IODT)-4;
                if(OPT_CHANGED(OPT_ADDR))
                {
                    for(int i = 0; i < countof(MAIN_SB_IODT); ++i)
                        MAIN_SB_IODT[i].port = MAIN_SB_IODT[i].port - old_opt[OPT_ADDR].value + MAIN_Options[OPT_ADDR].value;
                }

                if(MAIN_Options[OPT_RM].value)
                {
                    _LOG("install qemm\n");
                    QEMM_Install_IOPortTrap(MAIN_VDMA_IODT, countof(MAIN_VDMA_IODT), &MAIN_VDMA_IOPT);
                    QEMM_Install_IOPortTrap(SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT);
                    #if !MAIN_TRAP_RMPIC_ONDEMAND
                    QEMM_Install_IOPortTrap(MAIN_VIRQ_IODT, countof(MAIN_VIRQ_IODT), &MAIN_VIRQ_IOPT);
                    #endif
                }

                if(MAIN_Options[OPT_PM].value)
                {
                    _LOG("install hdpmi\n");
                    HDPMIPT_Install_IOPortTrap(0x0, 0xF, MAIN_VDMA_IODT, 16, &MAIN_VDMA_IOPT_PM1);
                    HDPMIPT_Install_IOPortTrap(0x81, 0x83, MAIN_VDMA_IODT+16, 3, &MAIN_VDMA_IOPT_PM2);
                    HDPMIPT_Install_IOPortTrap(0x87, 0x87, MAIN_VDMA_IODT+19, 1, &MAIN_VDMA_IOPT_PM3);
                    HDPMIPT_Install_IOPortTrap(0xC0, 0xDE, MAIN_VDMA_IODT+20, 16, &MAIN_VHDMA_IOPT_PM1);
                    HDPMIPT_Install_IOPortTrap(0x89, 0x8B, MAIN_VDMA_IODT+36, 3, &MAIN_VHDMA_IOPT_PM2);
                    HDPMIPT_Install_IOPortTrap(0x8F, 0x8F, MAIN_VDMA_IODT+39, 1, &MAIN_VHDMA_IOPT_PM3);
                    #if !MAIN_TRAP_PMPIC_ONDEMAND
                    HDPMIPT_Install_IOPortTrap(0x20, 0x21, MAIN_VIRQ_IODT, 2, &MAIN_VIRQ_IOPT_PM1);
                    HDPMIPT_Install_IOPortTrap(0xA0, 0xA1, MAIN_VIRQ_IODT+2, 2, &MAIN_VIRQ_IOPT_PM2);
                    #endif
                    HDPMIPT_Install_IOPortTrap(MAIN_Options[OPT_ADDR].value, MAIN_Options[OPT_ADDR].value+0x0F, SB_Iodt, SB_IodtCount, &MAIN_SB_IOPT_PM);
                }

                if(MAIN_Options[OPT_RM].value)
                {
                    UntrappedIO_OUT_Handler = &QEMM_UntrappedIO_Write;
                    UntrappedIO_IN_Handler = &QEMM_UntrappedIO_Read;
                }
                else
                {
                    UntrappedIO_OUT_Handler = &HDPMIPT_UntrappedIO_Write;
                    UntrappedIO_IN_Handler = &HDPMIPT_UntrappedIO_Read;
                }
            } while(0);

            //cleanup changed states for all
            for(int i = 0; i < countof(MAIN_Options); ++i)
                MAIN_Options[i].setcmd &= ~MAIN_SETCMD_CHGD;
            STIL();
        }//case 2
        break;
        case 0x3: //unload check
        {
            BOOL ok = TRUE;
            MAIN_TSRREG.d.ebx = 0;
            #if MAIN_INSTALL_RM_ISR
            ok = ok && DPMI_CheckUninstallISR(&MAIN_IntHandleRM);
            if(!ok && !MAIN_TSRREG.d.ebx)
                MAIN_TSRREG.d.ebx = MAIN_IntHandleRM.n;
            #endif
            ok = ok && DPMI_CheckUninstallISR(&MAIN_TSRIntHandle);
            if(!ok && !MAIN_TSRREG.d.ebx)
                MAIN_TSRREG.d.ebx = MAIN_TSRIntHandle.n;
            ok = ok && DPMI_CheckUninstallISR(&MAIN_IntHandlePM);
            if(!ok && !MAIN_TSRREG.d.ebx)
                MAIN_TSRREG.d.ebx = MAIN_IntHandlePM.n | 0x80000000;
            MAIN_TSRREG.d.eax = ok;
        }
        break;
        case 0x4: //unload
        {
            CLIS();

            //uninstall pm vec not work because IDT will be restored by HDPMI on foreground instance exit.
            //need hacks in rm (MAIN_UninstallTSR), still won't work if any PM TSR installed after SBEMU: IDT restored to the hooked value again.
            BOOL isr_uninst = TRUE; 
            _LOG("uninstall tsr int %d\n", isr_uninst);
            #if MAIN_INSTALL_RM_ISR
            isr_unist = isr_unist && DPMI_UninstallISR(&MAIN_IntHandleRM) == 0;
            #endif
            isr_uninst = isr_uninst && DPMI_UninstallISR(&MAIN_TSRIntHandle) == 0;
            _LOG("uninstall tsr int %d\n", isr_uninst);
            isr_uninst = isr_uninst && DPMI_UninstallISR(&MAIN_IntHandlePM) == 0;
            _LOG("uninstall pm isr %d\n", isr_uninst);
            if(!isr_uninst) //IVT hooked/chains by other programs, don't bother.
            {
                MAIN_TSRREG.w.flags |= CPU_CFLAG;
                break;
            }

            if(MAIN_Options[OPT_RM].value)
            {
                _LOG("uninstall qemm\n");
                //if(MAIN_Options[OPT_OPL].value && OPLRMInstalled) QEMM_Uninstall_IOPortTrap(&OPL3IOPT); //done in cleanup
                //if(MAIN_Options[OPT_MPUADDR].value && MAIN_Options[OPT_MPUCOMPORT].value) QEMM_Uninstall_IOPortTrap(&MPUIOPT); //done in cleanup
                QEMM_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT);
                #if !MAIN_TRAP_RMPIC_ONDEMAND
                QEMM_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT);
                #endif
                QEMM_Uninstall_IOPortTrap(&MAIN_SB_IOPT);
            }
            if(MAIN_Options[OPT_PM].value)
            {
                _LOG("uninstall hdpmi\n");
                //if(MAIN_Options[OPT_OPL].value && OPLPMInstalled) HDPMIPT_Uninstall_IOPortTrap(&OPL3IOPT_PM); //done in cleanup
                //if(MAIN_Options[OPT_MPUADDR].value && MAIN_Options[OPT_MPUCOMPORT].value) HDPMIPT_Uninstall_IOPortTrap(&MPUIOPT_PM); //done in cleanup
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM1);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM2);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VDMA_IOPT_PM3);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM1);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM2);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VHDMA_IOPT_PM3);
                #if !MAIN_TRAP_PMPIC_ONDEMAND
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM1);
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_VIRQ_IOPT_PM2);
                #endif
                HDPMIPT_Uninstall_IOPortTrap(&MAIN_SB_IOPT_PM);
            }
            MAIN_TSRREG.w.flags &= ~CPU_CFLAG;
            //stop the sound card while interrupts are still disabled: its IRQ handler is
            //gone, and a card that keeps playing (level-triggered PCI IRQ) would raise
            //interrupts nobody clears as soon as they are enabled again before exit().
            PIC_MaskIRQ(aui.card_irq);
            AU_stop(&aui);
            #if !MAIN_TSRINT_USE_SIGNATURE
            DPMI_HighFree(MAIN_ISR_DOSID);
            #endif
            QEMM_Shutdown(); //free QEMM dos memory

            //use rm passed memory as stub memory for termination, because the original stub memory is freed during TSR via int21h 4ch
            __dpmi_set_segment_base_address(_stubinfo->ds_selector, (MAIN_TSRREG.w.ds<<4) + MAIN_TSRREG.w.bx);
            __dpmi_set_segment_base_address(_stubinfo->cs_selector, (MAIN_TSRREG.w.ds<<4) + MAIN_TSRREG.w.bx);
            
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
            exit(0); //ONLY works if SBEMU is on top of TSR stack!
        }
        break;
    }//switch
}
