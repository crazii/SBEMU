#ifndef _UTILITY_H_
#define _UTILITY_H_

#ifndef _MAX_PATH
#define _MAX_PATH 260
#endif

#ifdef __cplusplus
extern "C"
{
#endif

inline int is_path_abs(const char* path)
{
    return path[0] == '\\' || path[1] == ':';
}

//get the path of the running program (not current path/cwd)
//e.g. if SBEMU located and C:\SNDDRV\SBEMU.EXE, then returns C:\SNDDRV
int get_program_path(char* buf, int size);

//transform a given path to abs path using get_program_path
//simple concat without processing ".\" and ".\\"
char* get_abs_path(char* dest, int size, const char* path);

//load file to memory using malloc.
void* load_file(const char* file, uint32_t buff_offset, uint32_t* size);

extern void cv_bits_n_to_m(void* pcm,unsigned int samplenum,unsigned int in_bytespersample,unsigned int out_bytespersample);
extern unsigned int cv_channels_1_to_n(int16_t *pcm_sample,unsigned int samplenum,unsigned int newchannels,unsigned int bytespersample);
extern unsigned int mixer_speed_lq(int16_t* dest, unsigned int destsample, const int16_t* source, unsigned int sourcesample, unsigned int channels, unsigned int samplerate, unsigned int newrate);

#ifdef __cplusplus
}
#endif

#endif