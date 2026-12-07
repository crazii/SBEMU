#ifndef _ALSA_H_
#define _ALSA_H_

#define ALSA_MAX_DEV 4
#define ALSA_DEV_AUTO -1
#define ALSA_NULL_DEV 0

typedef struct _ASLADEV
{
    int index; //1 based, 0 - null
    char name[256];
    int irq;
    int iobase;
    int iotype;
    int bits;
    int min_freq;
    int max_freq;
}ASLADEV;

typedef struct _ALSA_DEVSET
{
    int sfx;
    int fm;
    int mpu;

    //
    ASLADEV devices[ALSA_MAX_DEV];
    int cnt;

    int irq;
    int freq;
    int fm_ioport;
    int mpu_ioport;
    int (*isr)(void); //isr for sfx

    void (*fm_write)(unsigned offset, unsigned val);
    unsigned (*fm_read)(unsigned offset);
    void (*mpu_write)(unsigned offset, unsigned val);
    unsigned (*mpu_read)(unsigned offset);
}ALSA_DEVSET;

int ALSA_Detect(ALSA_DEVSET* devs, int count);

int ALSA_Init(ALSA_DEVSET* devs);

int ALSA_Start(ALSA_DEVSET* devs);

int ALSA_Stop(ALSA_DEVSET* devs);

int ALSA_Close(ALSA_DEVSET* devs);

int ALSA_SetFrequency(ALSA_DEVSET* devs, int freq);

int ALSA_SetVolume(ALSA_DEVSET* devs, int percent);

unsigned ALSA_SFXSpace(ALSA_DEVSET* devs);

int ALSA_SFXOut(ALSA_DEVSET* devs, const void* buf, int bytes);

#endif //_ALSA_H_