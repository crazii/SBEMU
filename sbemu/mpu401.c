/*
 *  Copyright (C) 2002-2021  The DOSBox Team
 *  Copyright (C) 2013-2014  bjt, elianda
 *  Copyright (C) 2026       Bryan Cain
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */


#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <dpmi/dbgutil.h>
#include <au_cards/au_cards.h>
#include "mpu401.h"

static void UART_WriteData(uint32_t val);
static uint32_t UART_ReadData(void);
static void UART_WriteCommand(uint32_t val);
static uint32_t UART_ReadStatus(void);

static void MIDI_RawOutByte(uint32_t val);

static void MPU401_Event(void);
static void MPU401_Reset(void);
static void MPU401_ResetDone(void);
static void MPU401_EOIHandler(void);
static void MPU401_EOIHandlerDispatch(void);

static void MPU401_AddEvent(int type, int delay);
static void MPU401_RemoveEvents(int type);

// Sample rate of the PCI sound card that SBEMU outputs PCM to. Used for timing.
static int sample_rate = 48000;

static UART_IO uart_io = NULL;

#define MPU401_VERSION      0x15
#define MPU401_REVISION     0x01
#define MPU401_QUEUE        32
#define MPU401_TIMECONSTANT (60 * sample_rate) // 1 minute
#define MPU401_RESETBUSY    (14 * sample_rate / 1000) // 14 milliseconds

typedef enum { M_UART,M_INTELLIGENT } MpuMode;
typedef enum {T_OVERFLOW,T_MARK,T_MIDI_SYS,T_MIDI_NORM,T_COMMAND} MpuDataType;

/* Messages sent to MPU-401 from host */
#define MSG_EOX                         0xf7
#define MSG_OVERFLOW                    0xf8
#define MSG_MARK                        0xfc

/* Messages sent to host from MPU-401 */
#define MSG_MPU_OVERFLOW                0xf8
#define MSG_MPU_COMMAND_REQ             0xf9
#define MSG_MPU_END                     0xfc
#define MSG_MPU_CLOCK                   0xfd
#define MSG_MPU_ACK                     0xfe

static struct {
    bool intelligent;
    MpuMode mode;
    Bitu irq;
    bool irq_activated;
    Bit8u queue[MPU401_QUEUE];
    Bitu queue_pos,queue_used;
    struct track {
        Bits counter;
        Bit8u value[8],sys_val;
        Bit8u vlength,length;
        MpuDataType type;
    } playbuf[8],condbuf;
    struct {
        bool conductor,cond_req,cond_set, block_ack;
        bool playing,reset;
        bool wsd,wsm,wsd_start;
        bool irq_pending;
        bool send_now;
        bool eoi_scheduled;
        Bits data_onoff;
        Bitu command_byte,cmd_pending;
        Bit8u tmask,cmask,amask;
        Bit16u midi_mask;
        Bit16u req_mask;
        Bit8u channel,old_chan;
    } state;
    struct {
        Bit8u timebase;
        Bit8u tempo,tempo_rel,tempo_grad;
        Bit8u cth_rate,cth_counter,cth_savecount;
        bool clock_to_host;
    } clock;
    struct {
        void (*handler)(void);
        int time_until; // time measured in samples
    } events[3];
} mpu;

enum EventType {
    MPU_EVENT,
    RESET_DONE,
    EOI_HANDLER,
    EVENT_TYPE_MAX
};


void MPU401_SetSampleRate(int rate) {
    sample_rate = rate;
}

bool MPU401_IRQTriggered(void) {
    return mpu.irq_activated;
}

static void MPU401_ActivateIRQ(void) {
    mpu.irq_activated = true;
}

static void MPU401_DeActivateIRQ(void) {
    mpu.irq_activated = false;
}

static void QueueByte(Bit8u data) {
    if (mpu.state.block_ack) {mpu.state.block_ack=false;return;}
    if (mpu.queue_used==0 && mpu.intelligent) {
        mpu.state.irq_pending=true;
        MPU401_ActivateIRQ();
    }
    if (mpu.queue_used<MPU401_QUEUE) {
        Bitu pos=mpu.queue_used+mpu.queue_pos;
        if (mpu.queue_pos>=MPU401_QUEUE) mpu.queue_pos-=MPU401_QUEUE;
        if (pos>=MPU401_QUEUE) pos-=MPU401_QUEUE;
        mpu.queue_used++;
        mpu.queue[pos]=data;
    } else _LOG("MPU401:Data queue full\n");
}

static void ClrQueue(void) {
    mpu.queue_used=0;
    mpu.queue_pos=0;
}

Bitu MPU401_ReadStatus(void) {
    if (!mpu.intelligent) return UART_ReadStatus();

    Bit8u ret = 0x3f; /* Bits 6 and 7 clear */

    // take a cue from SoftMPU here and reflect whether the underlying UART MPU has a command pending
    ret |= UART_ReadStatus() & 0x40;

    if (mpu.state.cmd_pending) ret |= 0x40;
    if (!mpu.queue_used) ret |= 0x80;
    // _LOG("MPU401:Returning status 0x%02x\n", ret);

    // take another cue from SoftMPU: avoid spinning forever on status with interrupts disabled
    if (mpu.state.reset) {
        MPU401_Update(1000);
    }
    return ret;
}

void MPU401_WriteCommand(Bitu val) {
    if (!mpu.intelligent) { UART_WriteCommand(val); return; }

    if (mpu.mode==M_UART && val!=0xff) return;
    if (mpu.state.reset) {
        if (mpu.state.cmd_pending || val!=0xff) {
            mpu.state.cmd_pending=val+1;
            return;
        }
        MPU401_RemoveEvents(RESET_DONE);
        mpu.state.reset=false;
    }
    if (val<=0x2f) {
        switch (val&3) { /* MIDI stop, start, continue */
            case 1: {MIDI_RawOutByte(0xfc);mpu.clock.cth_savecount=mpu.clock.cth_counter;break;}
            case 2: {MIDI_RawOutByte(0xfa);mpu.clock.cth_counter=mpu.clock.cth_savecount=0;break;}
            case 3: {MIDI_RawOutByte(0xfb);mpu.clock.cth_counter=mpu.clock.cth_savecount;break;}
        }
        if (val&0x20) _LOG("MPU-401:Unhandled Recording Command %x\n",(int)val);
        switch (val&0xc) {
            case 0x4:    /* Stop */
                if (mpu.state.playing && !mpu.clock.clock_to_host)
                    MPU401_RemoveEvents(MPU_EVENT);
                mpu.state.playing=false;
                for (Bitu i=0xb0;i<0xbf;i++) {    /* All notes off */
                    MIDI_RawOutByte(i);
                    MIDI_RawOutByte(0x7b);
                    MIDI_RawOutByte(0);
                }
                break;
            case 0x8:    /* Play */
                _LOG("MPU-401:Intelligent mode playback started\n");
                if (!mpu.state.playing && !mpu.clock.clock_to_host)
                    MPU401_AddEvent(MPU_EVENT,MPU401_TIMECONSTANT/(mpu.clock.tempo*mpu.clock.timebase));
                mpu.state.playing=true;
                ClrQueue();
                break;
        }
    }
    else if (val>=0xa0 && val<=0xa7) {    /* Request play counter */
        if (mpu.state.cmask&(1<<(val&7))) QueueByte(mpu.playbuf[val&7].counter);
    }
    else if (val>=0xd0 && val<=0xd7) {    /* Send data */
        mpu.state.old_chan=mpu.state.channel;
        mpu.state.channel=val&7;
        mpu.state.wsd=true;
        mpu.state.wsm=false;
        mpu.state.wsd_start=true;
    }
    else
    switch (val) {
        case 0xdf:    /* Send system message */
            mpu.state.wsd=false;
            mpu.state.wsm=true;
            mpu.state.wsd_start=true;
            break;
        case 0x8e:    /* Conductor */
            mpu.state.cond_set=false;
            break;
        case 0x8f:
            mpu.state.cond_set=true;
            break;
        case 0x94: /* Clock to host */
            if (mpu.clock.clock_to_host && !mpu.state.playing)
                MPU401_RemoveEvents(MPU_EVENT);
            mpu.clock.clock_to_host=false;
            break;
        case 0x95:
            if (!mpu.clock.clock_to_host && !mpu.state.playing)
                MPU401_AddEvent(MPU_EVENT, MPU401_TIMECONSTANT/(mpu.clock.tempo*mpu.clock.timebase));
            mpu.clock.clock_to_host=true;
            break;
        case 0xc2: /* Internal timebase */
            mpu.clock.timebase=48;
            break;
        case 0xc3:
            mpu.clock.timebase=72;
            break;
        case 0xc4:
            mpu.clock.timebase=96;
            break;
        case 0xc5:
            mpu.clock.timebase=120;
            break;
        case 0xc6:
            mpu.clock.timebase=144;
            break;
        case 0xc7:
            mpu.clock.timebase=168;
            break;
        case 0xc8:
            mpu.clock.timebase=192;
            break;
        /* Commands with data byte */
        case 0xe0: case 0xe1: case 0xe2: case 0xe4: case 0xe6:
        case 0xe7: case 0xec: case 0xed: case 0xee: case 0xef:
            mpu.state.command_byte=val;
            break;
        /* Commands 0xa# returning data */
        case 0xab:    /* Request and clear recording counter */
            QueueByte(MSG_MPU_ACK);
            QueueByte(0);
            return;
        case 0xac:    /* Request version */
            QueueByte(MSG_MPU_ACK);
            QueueByte(MPU401_VERSION);
            return;
        case 0xad:    /* Request revision */
            QueueByte(MSG_MPU_ACK);
            QueueByte(MPU401_REVISION);
            return;
        case 0xaf:    /* Request tempo */
            QueueByte(MSG_MPU_ACK);
            QueueByte(mpu.clock.tempo);
            return;
        case 0xb1:    /* Reset relative tempo */
            mpu.clock.tempo_rel=40;
            break;
        case 0xb9:    /* Clear play map */
        case 0xb8:    /* Clear play counters */
            for (Bitu i=0xb0;i<0xbf;i++) {    /* All notes off */
                MIDI_RawOutByte(i);
                MIDI_RawOutByte(0x7b);
                MIDI_RawOutByte(0);
            }
            for (Bitu i=0;i<8;i++) {
                mpu.playbuf[i].counter=0;
                mpu.playbuf[i].type=T_OVERFLOW;
            }
            mpu.condbuf.counter=0;
            mpu.condbuf.type=T_OVERFLOW;
            if (!(mpu.state.conductor=mpu.state.cond_set)) mpu.state.cond_req=0;
            mpu.state.amask=mpu.state.tmask;
            mpu.state.req_mask=0;
            mpu.state.irq_pending=true;
            break;
        case 0xff:    /* Reset MPU-401 */
            _LOG("MPU-401:Reset %x\n",(int)val);
            MPU401_AddEvent(RESET_DONE,MPU401_RESETBUSY);
            mpu.state.reset=true;
            if (mpu.mode==M_UART) {
                MPU401_Reset();
                return;    //do not send ack in UART mode
            }
            MPU401_Reset();
            break;
        case 0x3f:    /* UART mode */
            _LOG("MPU-401:Set UART mode %x\n", (int)val);
            mpu.mode=M_UART;
            // UART_WriteCommand(0x3f); // pass this command through to the UART MPU-401
            break;
        default:;
            //_LOG("MPU-401:Unhandled command %X\n",val);
    }
    QueueByte(MSG_MPU_ACK);
}

Bitu MPU401_ReadData(void) {
    if (!mpu.intelligent) return UART_ReadData();

    Bit8u ret=MSG_MPU_ACK;
    if (mpu.queue_used) {
        if (mpu.queue_pos>=MPU401_QUEUE) mpu.queue_pos-=MPU401_QUEUE;
        ret=mpu.queue[mpu.queue_pos];
        mpu.queue_pos++;mpu.queue_used--;
    }

    if (mpu.queue_used == 0) MPU401_DeActivateIRQ();

    if (ret>=0xf0 && ret<=0xf7) { /* MIDI data request */
        mpu.state.channel=ret&7;
        mpu.state.data_onoff=0;
        mpu.state.cond_req=false;
    }
    if (ret==MSG_MPU_COMMAND_REQ) {
        mpu.state.data_onoff=0;
        mpu.state.cond_req=true;
        if (mpu.condbuf.type!=T_OVERFLOW) {
            mpu.state.block_ack=true;
            MPU401_WriteCommand(mpu.condbuf.value[0]);
            if (mpu.state.command_byte) MPU401_WriteData(mpu.condbuf.value[1]);
        }
    mpu.condbuf.type=T_OVERFLOW;
    }
    if (ret==MSG_MPU_END || ret==MSG_MPU_CLOCK || ret==MSG_MPU_ACK) {
        mpu.state.data_onoff=-1;
        MPU401_EOIHandlerDispatch();
    }
    // _LOG("MPU401:Returning data 0x%02x (intelligent)\n", ret);
    return ret;
}

void MPU401_WriteData(Bitu val) {
    if (!mpu.intelligent) { UART_WriteData(val); return; }
    if (mpu.mode == M_UART) { MIDI_RawOutByte(val); return; }

    switch (mpu.state.command_byte) {    /* 0xe# command data */
        case 0x00:
            break;
        case 0xe0:    /* Set tempo */
            mpu.state.command_byte=0;
            if (val>250) val=250; //range clamp of true MPU-401
            else if (val<4) val=4;
            mpu.clock.tempo=val;
            return;
        case 0xe1:    /* Set relative tempo */
            mpu.state.command_byte=0;
            if (val!=0x40) //default value
                _LOG("MPU-401:Relative tempo change not implemented\n");
            return;
        case 0xe7:    /* Set internal clock to host interval */
            mpu.state.command_byte=0;
            mpu.clock.cth_rate=val>>2;
            return;
        case 0xec:    /* Set active track mask */
            mpu.state.command_byte=0;
            mpu.state.tmask=val;
            return;
        case 0xed: /* Set play counter mask */
            mpu.state.command_byte=0;
            mpu.state.cmask=val;
            return;
        case 0xee: /* Set 1-8 MIDI channel mask */
            mpu.state.command_byte=0;
            mpu.state.midi_mask&=0xff00;
            mpu.state.midi_mask|=val;
            return;
        case 0xef: /* Set 9-16 MIDI channel mask */
            mpu.state.command_byte=0;
            mpu.state.midi_mask&=0x00ff;
            mpu.state.midi_mask|=((Bit16u)val)<<8;
            return;
        //case 0xe2:    /* Set graduation for relative tempo */
        //case 0xe4:    /* Set metronome */
        //case 0xe6:    /* Set metronome measure length */
        default:
            mpu.state.command_byte=0;
            return;
    }
    static Bitu length,cnt,posd;
    if (mpu.state.wsd) {    /* Directly send MIDI message */
        if (mpu.state.wsd_start) {
            mpu.state.wsd_start=0;
            cnt=0;
                switch (val&0xf0) {
                    case 0xc0:case 0xd0:
                        mpu.playbuf[mpu.state.channel].value[0]=val;
                        length=2;
                        break;
                    case 0x80:case 0x90:case 0xa0:case 0xb0:case 0xe0:
                        mpu.playbuf[mpu.state.channel].value[0]=val;
                        length=3;
                        break;
                    case 0xf0:
                        _LOG("MPU-401:Illegal WSD byte\n");
                        mpu.state.wsd=0;
                        mpu.state.channel=mpu.state.old_chan;
                        return;
                    default: /* MIDI with running status */
                        cnt++;
                        MIDI_RawOutByte(mpu.playbuf[mpu.state.channel].value[0]);
                }
        }
        if (cnt<length) {MIDI_RawOutByte(val);cnt++;}
        if (cnt==length) {
            mpu.state.wsd=0;
            mpu.state.channel=mpu.state.old_chan;
        }
        return;
    }
    if (mpu.state.wsm) {    /* Directly send system message */
        if (val==MSG_EOX) {MIDI_RawOutByte(MSG_EOX);mpu.state.wsm=0;return;}
        if (mpu.state.wsd_start) {
            mpu.state.wsd_start=0;
            cnt=0;
            switch (val) {
                case 0xf2:{ length=3; break;}
                case 0xf3:{ length=2; break;}
                case 0xf6:{ length=1; break;}
                case 0xf0:{ length=0; break;}
                default:
                    length=0;
            }
        }
        if (!length || cnt<length) {MIDI_RawOutByte(val);cnt++;}
        if (cnt==length) mpu.state.wsm=0;
        return;
    }
    if (mpu.state.cond_req) { /* Command */
        switch (mpu.state.data_onoff) {
            case -1:
                return;
            case  0: /* Timing byte */
                mpu.condbuf.vlength=0;
                if (val<0xf0) mpu.state.data_onoff++;
                else {
                    mpu.state.data_onoff=-1;
                    MPU401_EOIHandlerDispatch();
                    return;
                }
                if (val==0) mpu.state.send_now=true;
                else mpu.state.send_now=false;
                mpu.condbuf.counter=val;
                break;
            case  1: /* Command byte #1 */
                mpu.condbuf.type=T_COMMAND;
                if (val==0xf8 || val==0xf9) mpu.condbuf.type=T_OVERFLOW;
                mpu.condbuf.value[mpu.condbuf.vlength]=val;
                mpu.condbuf.vlength++;
                if ((val&0xf0)!=0xe0) MPU401_EOIHandlerDispatch();
                else mpu.state.data_onoff++;
                break;
            case  2:/* Command byte #2 */
                mpu.condbuf.value[mpu.condbuf.vlength]=val;
                mpu.condbuf.vlength++;
                MPU401_EOIHandlerDispatch();
                break;
        }
        return;
    }
    switch (mpu.state.data_onoff) { /* Data */
        case   -1:
            return;
        case    0: /* Timing byte */
            if (val<0xf0) mpu.state.data_onoff=1;
            else {
                mpu.state.data_onoff=-1;
                MPU401_EOIHandlerDispatch();
                return;
            }
            if (val==0) mpu.state.send_now=true;
            else mpu.state.send_now=false;
            mpu.playbuf[mpu.state.channel].counter=val;
            break;
        case    1: /* MIDI */
            mpu.playbuf[mpu.state.channel].vlength++;
            posd=mpu.playbuf[mpu.state.channel].vlength;
            if (posd==1) {
                switch (val&0xf0) {
                    case 0xf0: /* System message or mark */
                        if (val>0xf7) {
                            mpu.playbuf[mpu.state.channel].type=T_MARK;
                            mpu.playbuf[mpu.state.channel].sys_val=val;
                            length=1;
                        } else {
                            _LOG("MPU-401:Illegal message\n");
                            mpu.playbuf[mpu.state.channel].type=T_MIDI_SYS;
                            mpu.playbuf[mpu.state.channel].sys_val=val;
                            length=1;
                        }
                        break;
                    case 0xc0: case 0xd0: /* MIDI Message */
                        mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
                        length=mpu.playbuf[mpu.state.channel].length=2;
                        break;
                    case 0x80: case 0x90: case 0xa0:  case 0xb0: case 0xe0:
                        mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
                        length=mpu.playbuf[mpu.state.channel].length=3;
                        break;
                    default: /* MIDI data with running status */
                        posd++;
                        mpu.playbuf[mpu.state.channel].vlength++;
                        mpu.playbuf[mpu.state.channel].type=T_MIDI_NORM;
                        length=mpu.playbuf[mpu.state.channel].length;
                        break;
                }
            }
            if (!(posd==1 && val>=0xf0)) mpu.playbuf[mpu.state.channel].value[posd-1]=val;
            if (posd==length) MPU401_EOIHandlerDispatch();
    }
}

static void MPU401_IntelligentOut(Bit8u chan) {
    Bitu val;
    switch (mpu.playbuf[chan].type) {
        case T_OVERFLOW:
            break;
        case T_MARK:
            val=mpu.playbuf[chan].sys_val;
            if (val==0xfc) {
                MIDI_RawOutByte(val);
                mpu.state.amask&=~(1<<chan);
                mpu.state.req_mask&=~(1<<chan);
            }
            break;
        case T_MIDI_NORM:
            for (Bitu i=0;i<mpu.playbuf[chan].vlength;i++)
                MIDI_RawOutByte(mpu.playbuf[chan].value[i]);
            break;
        default:
            break;
    }
}

static void UpdateTrack(Bit8u chan) {
    MPU401_IntelligentOut(chan);
    if (mpu.state.amask&(1<<chan)) {
        mpu.playbuf[chan].vlength=0;
        mpu.playbuf[chan].type=T_OVERFLOW;
        mpu.playbuf[chan].counter=0xf0;
        mpu.state.req_mask|=(1<<chan);
    } else {
        if (mpu.state.amask==0 && !mpu.state.conductor) mpu.state.req_mask|=(1<<12);
    }
}

static void UpdateConductor(void) {
    if (mpu.condbuf.value[0]==0xfc) {
        mpu.condbuf.value[0]=0;
        mpu.state.conductor=false;
        mpu.state.req_mask&=~(1<<9);
        if (mpu.state.amask==0) mpu.state.req_mask|=(1<<12);
        return;
    }
    mpu.condbuf.vlength=0;
    mpu.condbuf.counter=0xf0;
    mpu.state.req_mask|=(1<<9);
}

static void MPU401_Event(void) {

    if (mpu.mode == M_UART) return;

    if (mpu.state.irq_pending) goto next_event;
    if (mpu.state.playing) {
        for (Bitu i=0;i<8;i++) { /* Decrease counters */
            if (mpu.state.amask&(1<<i)) {
                mpu.playbuf[i].counter--;
                if (mpu.playbuf[i].counter<=0) UpdateTrack(i);
            }
        }
        if (mpu.state.conductor) {
            mpu.condbuf.counter--;
            if (mpu.condbuf.counter<=0) UpdateConductor();
        }
    }
    if (mpu.clock.clock_to_host) {
        mpu.clock.cth_counter++;
        if (mpu.clock.cth_counter >= mpu.clock.cth_rate) {
            mpu.clock.cth_counter=0;
            mpu.state.req_mask|=(1<<13);
        }
    }
    if (!mpu.state.irq_pending && mpu.state.req_mask) MPU401_EOIHandler();
next_event:
    MPU401_AddEvent(MPU_EVENT,MPU401_TIMECONSTANT/(mpu.clock.tempo*mpu.clock.timebase));
}


static void MPU401_EOIHandlerDispatch(void) {
    if (mpu.state.send_now) {
        mpu.state.eoi_scheduled=true;
        MPU401_AddEvent(EOI_HANDLER,sample_rate * 6 / 1000); //6 ms, possibly a bit longer
    }
    else if (!mpu.state.eoi_scheduled) MPU401_EOIHandler();
}

//Updates counters and requests new data on "End of Input"
static void MPU401_EOIHandler() {
    mpu.state.eoi_scheduled=false;
    if (mpu.state.send_now) {
        mpu.state.send_now=false;
        if (mpu.state.cond_req) UpdateConductor();
        else UpdateTrack(mpu.state.channel);
    }
    mpu.state.irq_pending=false;
    if (!mpu.state.req_mask) return;
    Bitu i=0;
    do {
        if (mpu.state.req_mask&(1<<i)) {
            QueueByte(0xf0+i);
            mpu.state.req_mask&=~(1<<i);
            break;
        }
    } while ((i++)<16);
}

static void MPU401_ResetDone(void) {
    mpu.state.reset=false;
    if (mpu.state.cmd_pending) {
        MPU401_WriteCommand(mpu.state.cmd_pending-1);
        mpu.state.cmd_pending=0;
    }
}

static void MPU401_Reset(void) {
    MPU401_DeActivateIRQ();
    mpu.mode=(mpu.intelligent ? M_INTELLIGENT : M_UART);
    MPU401_RemoveEvents(MPU_EVENT);
    MPU401_RemoveEvents(EOI_HANDLER);
    mpu.state.eoi_scheduled=false;
    mpu.state.wsd=false;
    mpu.state.wsm=false;
    mpu.state.conductor=false;
    mpu.state.cond_req=false;
    mpu.state.cond_set=false;
    mpu.state.playing=false;
    mpu.state.irq_pending=false;
    mpu.state.cmask=0xff;
    mpu.state.amask=mpu.state.tmask=0;
    mpu.state.midi_mask=0xffff;
    mpu.state.data_onoff=-1;
    mpu.state.command_byte=0;
    mpu.state.block_ack=false;
    mpu.clock.tempo=100;
    mpu.clock.timebase=120;
    mpu.clock.tempo_rel=40;
    mpu.clock.tempo_grad=0;
    mpu.clock.clock_to_host=false;
    mpu.clock.cth_rate=60;
    mpu.clock.cth_counter=0;
    mpu.clock.cth_savecount=0;
    mpu.state.req_mask=0;
    mpu.condbuf.counter=0;
    mpu.condbuf.type=T_OVERFLOW;
    for (Bitu i=0;i<8;i++) {mpu.playbuf[i].type=T_OVERFLOW;mpu.playbuf[i].counter=0;}
}

static void MPU401_AddEvent(int type, int delay) {
    mpu.events[type].time_until = delay;
}

static void MPU401_RemoveEvents(int type) {
    mpu.events[type].time_until = 0;
}

// handles timed events for intelligent mode
void MPU401_Update(int samples) {
    for (int i = 0; i < EVENT_TYPE_MAX; i++) {
        if (mpu.events[i].time_until > 0) {
            mpu.events[i].time_until -= samples;
            if (mpu.events[i].time_until <= 0) {
                mpu.events[i].handler();
            }
        }
    }
}

// somewhat based on the MPU401 class constructor from DOSbox
void MPU401_Init(int intelligent, UART_IO uart_io_function) {
    mpu.queue_used = 0;
    mpu.queue_pos = 0;
    mpu.mode = M_UART;
    mpu.intelligent = intelligent;

    mpu.events[0].handler = MPU401_Event;
    mpu.events[0].time_until = 0;
    mpu.events[1].handler = MPU401_ResetDone;
    mpu.events[1].time_until = 0;
    mpu.events[2].handler = MPU401_EOIHandler;
    mpu.events[2].time_until = 0;

    /*Set IRQ and unmask it(for timequest/princess maker 2) */
    // DOSbox does this, but in this SBEMU version, Princess Maker 2 works
    // without any extra effort. Timequest, not so much.
    // PIC_SetIRQMask(mpu.irq,false);

    MPU401_Reset();

    uart_io = uart_io_function;

    if (mpu.intelligent) {
        // go ahead and set the destination MPU to UART mode
        UART_WriteCommand(0xff); // reset
        // TODO read the ACK from the UART MPU-401 after this command?
        // while (UART_ReadStatus() != MSG_MPU_ACK) {}
        UART_WriteCommand(0x3f); // set to UART mode
    }
}

// wait until the UART MPU is ready for new data to be written
static void UART_WaitUntilReady() {
    if (uart_io) {
        for (uint32_t status = UART_ReadStatus();; status = UART_ReadStatus()) {
            // flush any remaining ACKs out of the MPU
            if ((status & 0x80) == 0) {
                UART_ReadData();
                continue;
            } else if ((status & 0x40) == 0) {
                break;
            }
        }
    }
}

static void UART_WriteData(uint32_t val) {
    if (uart_io) {
        uart_io(0x330, val, 1);
    }
}

static void MIDI_RawOutByte(uint32_t val) {
    UART_WaitUntilReady();
    UART_WriteData(val);
}

static uint32_t UART_ReadData(void) {
    if (uart_io) {
        return uart_io(0x330, 0, 0);
    } else {
        return 0;
    }
}

static void UART_WriteCommand(uint32_t val) {
    if (uart_io) {
        uart_io(0x331, val, 1);
    }
}

static uint32_t UART_ReadStatus(void) {
    if (uart_io) {
        return uart_io(0x331, 0, 0);
    } else {
        return 0;
    }
}
