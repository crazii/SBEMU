#include <dpmi/dpmi.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include "utility.h"

// http://www.techhelpmanual.com/346-dos_environment.html
// NOTE: this replaces the libc's default implementation of 'setenv'
// the default setenv only sets env for current program (and its children)
// this implementation set a global env (env block of COMMAND.COM) 
int setenv(const char *name, const char *value, int rewrite)
{
    int namelen;
    int vallen;
    if(name == NULL || value == NULL || (namelen=strlen(name)) == 0 || (vallen=strlen(value)) == 0)
        return -1;

    //find PSP of COMMAND.COM
    uint32_t psp = 0;
    uint32_t parent = 0;
    {
        DPMI_REG r = {0};
        r.h.ah = 0x62;
        DPMI_CallRealModeINT(0x21, &r);
        parent = psp = r.w.bx;
    }
    do
    {
        psp = parent;
        //printf("PSP:%x\n",psp);
        parent = DPMI_LoadW((psp<<4)+0x16);
    }while(parent != psp);
    uint16_t env = DPMI_LoadW((parent<<4)+0x2C);
    uint16_t mcb = env - 1;
    uint16_t size = DPMI_LoadW((mcb<<4) + 0x03) << 4;
    //printf("size:%d\n",size);

    char* buf = (char*)malloc(size+namelen+1+vallen+1);
    memset(buf, 0, size+namelen+1+vallen+1);
    DPMI_LMemcpy(DPMI_PTR2L(buf), env<<4, size);
    char* s;
    s = buf;
    do
    {
#if DEBUG && 0
        s += printf("%s\n", s);
#else
        s += strlen(s) + 1;
#endif        
    }while(*s);
    
    if((s-buf+1) + (namelen+1)+1+(vallen+1) > size) //not enough space. TODO: allocate new
    {
        free(buf);
        return -1;
    }
    
    s = buf;
    do
    {
        int len = strlen(s);
        if(memicmp(s, name, namelen) == 0 && s[namelen] == '=')
        {
            if(rewrite)
            {
                memmove(s, s+len+1, size-(s-buf+len+1));
                if(!*s) break; //bugfix (exposed in FreeDOS)
                len = strlen(s);
            }
            else
            {
                free(buf);
                return -1;
            }
        }
        s += len+1;
    }while(*s);
    
    *(s + sprintf(s, "%s=%s", name, value)+1)='\0';
    //size = namelen + vallen + 3;

    #if DEBUG && 0
    s = buf;
    do
    {
        s += printf("%s\n", s);
    }while(*s);
    #endif

    //DPMI_StoreW((mcb<<4), (size+15)>>4);
    DPMI_LMemcpy(env<<4, DPMI_PTR2L(buf), size);
    free(buf);
    
    return 0;
}

#ifdef DJGPP
extern char **__crt0_argv;
#define __argv __crt0_argv
#endif

int get_program_path(char* buf, int size)
{
    int len = strlen(__argv[0]);
    len = min(len, size-1);

    memcpy(buf, __argv[0], len);
    buf[len] = '\0';
    //djgpp path uses /
    for(int i = 0; i < len; ++i)
    {
        if(buf[i] == '/') buf[i] = '\\';
    }

    int i = len;
    while(buf[i] != '\\' && i > 0) --i;

    if(buf[i] != '\\') //not full path?
        i = 0;

    buf[i] = '\0';
    return i;
}

char* get_abs_path(char* dest, int size, const char* path)
{
    if(!is_path_abs(path))
    {
        char p_path[_MAX_PATH];
        int p_path_len;
        p_path_len = get_program_path(p_path, sizeof(p_path));

        int len = strlen(path);
        if(p_path_len + 1 < sizeof(p_path)
            && p_path_len + len + 1 < size)
        {
            p_path[p_path_len++] = '\\';
            p_path[p_path_len] = '\0';

            memcpy(dest, p_path, p_path_len);
            memcpy(dest+p_path_len, path, len + 1);
            return dest;
        }
    }

    int len = min(strlen(path),size-1);
    memcpy(dest, path, len+1);
    dest[len] = '\0';
    return dest;
}

void* load_file(const char* file, uint32_t buff_offset, uint32_t* size)
{
    *size = 0;
    FILE* fp = fopen(file, "rb");
    if(!fp)
        return NULL;
    
    BOOL ok = FALSE;
    char* buf = NULL;
    do
    {
        if(fseek(fp, 0, SEEK_END))
            break;
        long p = ftell(fp);
        if(p == -1)
            break;
        *size = p;
        if(fseek(fp, 0, SEEK_SET))
            break;
        buf = (char*)malloc(p+buff_offset);
        if(!buf)
            break;

        if(fread(buf+buff_offset, p, 1, fp) != 1)
            break;
        ok = TRUE;
    } while(0);

    if(!ok)
    {
        *size = 0;
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}


static void cv_8bits_unsigned_to_signed(void *pcm,unsigned int samplenum)
{
 uint8_t *inptr=(uint8_t*)pcm;

 do{
  int32_t insamp=(int32_t)*inptr;
  insamp-=128;
  *((int8_t*)inptr)=(int8_t)insamp;
  inptr++;
 }while(--samplenum);
}

static void cv_8bits_signed_to_unsigned(void *pcm,unsigned int samplenum)
{
 int8_t *inptr=(int8_t *)pcm;

 do{
  int32_t insamp=(int32_t)*inptr;
  insamp+=128;
  *((uint8_t *)inptr)=(uint8_t)insamp;
  inptr++;
 }while(--samplenum);
}

//compress (32->24,32->16,32->8,24->16,24->8,16->8)
static void cv_bits_down(void *pcm,unsigned int samplenum,unsigned int instep,unsigned int outstep)
{
 int8_t *inptr=(int8_t *)pcm;
 int8_t *outptr=(int8_t *)pcm;
 unsigned int skip=instep-outstep;

 do{
  unsigned int oi=outstep;
  inptr+=skip;
  do{
   *outptr=*inptr;
   outptr++;inptr++;
  }while(--oi);
 }while(--samplenum);
}

//expand (8->16,8->24,8->32,16->24,16->32,24->32)
static void cv_bits_up(void *pcm,unsigned int samplenum,unsigned int instep,unsigned int outstep)
{
 int8_t *inptr=(int8_t *)pcm;
 int8_t *outptr=(int8_t *)pcm;
 inptr+=samplenum*instep;
 outptr+=samplenum*outstep;

 do{
  unsigned int ii=instep;
  unsigned int oi=outstep;
  do{    //copy upper bits (bytes) to the right/correct place
   inptr--;
   outptr--;
   *outptr=*inptr;
   oi--;
  }while(--ii);
  do{    //fill lower bits (bytes) with zeroes
   outptr--;
   *outptr=0;
  }while(--oi);
 }while(--samplenum);
}

void cv_bits_n_to_m(void *pcm,unsigned int samplenum,unsigned int in_bytespersample,unsigned int out_bytespersample)
{
 if(out_bytespersample>in_bytespersample){
  if(in_bytespersample==1)
   cv_8bits_unsigned_to_signed(pcm,samplenum);
  cv_bits_up(pcm,samplenum,in_bytespersample,out_bytespersample);
 }else{
  if(out_bytespersample<in_bytespersample){
   cv_bits_down(pcm,samplenum,in_bytespersample,out_bytespersample);
   if(out_bytespersample==1)
    cv_8bits_signed_to_unsigned(pcm,samplenum);
  }
 }
}

//channels
unsigned int cv_channels_1_to_n(int16_t *pcm_sample,unsigned int samplenum,unsigned int newchannels,unsigned int bytespersample)
{
 register unsigned int i,ch,b;
 int8_t *pcms=((int8_t *)pcm_sample)+(samplenum*bytespersample);
 int8_t *pcmt=((int8_t *)pcm_sample)+(samplenum*bytespersample*newchannels);

 for(i=samplenum;i;i--){
  pcms-=bytespersample;
  for(ch=newchannels;ch;ch--){
   pcmt-=bytespersample;
   for(b=0;b<bytespersample;b++)
    pcmt[b]=pcms[b];
  }
 }
 return (samplenum*newchannels);
}


unsigned int mixer_speed_lq(int16_t* dest, unsigned int destsample, const int16_t* source, unsigned int sourcesample, unsigned int channels, unsigned int samplerate, unsigned int newrate)
{
 if(!sourcesample)
  return 0;

 const unsigned int instep=((samplerate/newrate)<<12) | (((4096*(samplerate%newrate)-1)/(newrate-1))&0xFFF);
 const unsigned int total = sourcesample>>(channels-1);
 //const unsigned int inend=(total - 1) << 12; //for n samples, interpolation n-1 steps
 const unsigned int inend=total << 12; //beta6rc2: revert to 1.0beta3: this provide better buffer size alignment to improve timing & performance
 int16_t *pcm; int16_t const* intmp;
 unsigned int inpos = 0;
 assert(((sourcesample/channels)&0xFFF00000) == 0); //too many samples, need other approches.
 unsigned int buffcount = max(((unsigned long long)max(sourcesample,512)*newrate+samplerate-1)/samplerate,max(sourcesample,512))*2+32;
 assert(buffcount <= destsample);
 int16_t* buff = dest;

 pcm = buff;
 intmp = source;

 do{
  int m1,m2;
  unsigned int ipi,ch;
  const int16_t *intmp1,*intmp2;
  ipi = inpos >> 12;
  m2=inpos&0xFFF;
  m1=4096-m2;
  ch=channels;
  ipi <<= (ch-1);
  intmp1=intmp+ipi;
  //intmp2=intmp1+ch;
  intmp2=ipi < total-ch ? intmp1+ch : intmp1; //beta6rc2: revert to 1.0beta3: this provide better buffer size alignment to improve timing & performance
  do{
   *pcm++= ((*intmp1++)*m1+(*intmp2++)*m2)/4096;// >> 12; //don't use shift, signed right shift impl defined, maybe logical shift
  }while(--ch);
  inpos+=instep;

  if(pcm - buff >= destsample) //check overflow
  {
    assert(FALSE);
    return pcm - buff;
  }
 }while(inpos<inend);
 //_LOG("MIXER_SPEED_LQ: %d, %d\n", pcm-buff, buffcount);
 assert(pcm-buff <= buffcount);
 return pcm - buff;
}
