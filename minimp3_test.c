#ifdef MINIMP3_TEST
static int malloc_num = 0, fail_malloc_num = -1;
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
static void *local_malloc(size_t size)
{
    /*printf("%d malloc(%d)\n", malloc_num, (int)size);*/
    if (fail_malloc_num == malloc_num)
        return 0;
    malloc_num++;
    return malloc(size);
}
#define malloc local_malloc
void *local_realloc(void *ptr, size_t new_size)
{
    /*printf("%d realloc(%d)\n", malloc_num, (int)new_size);*/
    if (fail_malloc_num == malloc_num)
        return 0;
    malloc_num++;
    return realloc(ptr, new_size);
}
#define realloc local_realloc
void *local_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    /*printf("%d mmap(%d)\n", malloc_num, (int)length);*/
    if (fail_malloc_num == malloc_num)
        return MAP_FAILED;
    malloc_num++;
    return mmap(addr, length, prot, flags, fd, offset);
}
#define mmap local_mmap
#endif

/*#define MINIMP3_ONLY_MP3*/
/*#define MINIMP3_ONLY_SIMD*/
/*#define MINIMP3_NONSTANDARD_BUT_LOGICAL*/
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ALLOW_MONO_STEREO_TRANSITION
#include "minimp3_ex.h"
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <time.h>
#if defined(_MSC_VER)
    #define strcasecmp(str1, str2) _strnicmp(str1, str2, strlen(str2))
#else
    #include <strings.h>
#endif

#define MODE_LOAD     0
#define MODE_LOAD_BUF 1
#define MODE_LOAD_CB  2
#define MODE_ITERATE  3
#define MODE_ITERATE_BUF 4
#define MODE_ITERATE_CB  5
#define MODE_STREAM     6
#define MODE_STREAM_BUF 7
#define MODE_STREAM_CB  8
#define MODE_DETECT     9
#define MODE_DETECT_BUF 10
#define MODE_DETECT_CB  11

static int16_t read16le(const void *p)
{
    const uint8_t *src = (const uint8_t *)p;
    return ((src[0]) << 0) | ((src[1]) << 8);
}

#ifndef MINIMP3_NO_WAV
static char *wav_header(int hz, int ch, int bips, int data_bytes)
{
    static char hdr[] = "RIFFsizeWAVEfmt \x10\0\0\0\1\0ch_hz_abpsbabsdatasize";
    unsigned long nAvgBytesPerSec = bips*ch*hz >> 3;
    unsigned int nBlockAlign      = bips*ch >> 3;

    *(int32_t *)(void*)(hdr + 0x04) = 44 + data_bytes - 8;   /* File size - 8 */
    *(int16_t *)(void*)(hdr + 0x14) = 1;                     /* Integer PCM format */
    *(int16_t *)(void*)(hdr + 0x16) = ch;
    *(int32_t *)(void*)(hdr + 0x18) = hz;
    *(int32_t *)(void*)(hdr + 0x1C) = nAvgBytesPerSec;
    *(int16_t *)(void*)(hdr + 0x20) = nBlockAlign;
    *(int16_t *)(void*)(hdr + 0x22) = bips;
    *(int32_t *)(void*)(hdr + 0x28) = data_bytes;
    return hdr;
}
#endif

static unsigned char *preload(FILE *file, int *data_size)
{
    unsigned char *data;
    *data_size = 0;
    if (!file)
        return 0;
    if (fseek(file, 0, SEEK_END))
        return 0;
    *data_size = (int)ftell(file);
    if (*data_size < 0)
        return 0;
    if (fseek(file, 0, SEEK_SET))
        return 0;
    data = (unsigned char*)malloc(*data_size);
#define FAIL_MEM(data) \
    if (!(data)) \
    { \
        printf("error: not enough memory\n"); \
        exit(1); \
    }
    FAIL_MEM(data);
    if ((int)fread(data, 1, *data_size, file) != *data_size)
        exit(1);
    return data;
}

static int io_num, fail_io_num = -1;
static int wave_out = 0, mode = 0, position = 0, portion = 0, seek_to_byte = 0;

static size_t read_cb(void *buf, size_t size, void *user_data)
{
    /*printf("%d read_cb(%d)\n", io_num, (int)size);*/
    if (fail_io_num == io_num++)
        return -1;
    return fread(buf, 1, size, (FILE*)user_data);
}

static int seek_cb(uint64_t position, void *user_data)
{
    /*printf("%d seek_cb(%d)\n", io_num, (int)position);*/
    if (fail_io_num == io_num++)
        return -1;
    return fseek((FILE*)user_data, position, SEEK_SET);
}

typedef struct
{
    mp3dec_t *mp3d;
    mp3dec_file_info_t *info;
    size_t allocated;
} frames_iterate_data;

static int frames_iterate_cb(void *user_data, const uint8_t *frame, int frame_size, int free_format_bytes, size_t buf_size, uint64_t offset, mp3dec_frame_info_t *info)
{
    frames_iterate_data *d = user_data;
    int samples;
    (void)buf_size;
    (void)offset;
    (void)free_format_bytes;
    d->info->channels = info->channels;
    d->info->hz       = info->hz;
    d->info->layer    = info->layer;
    /*printf("%d %d %d\n", frame_size, (int)offset, info->channels);*/
    if ((d->allocated - d->info->samples*sizeof(mp3d_sample_t)) < MINIMP3_MAX_SAMPLES_PER_FRAME*sizeof(mp3d_sample_t))
    {
        mp3d_sample_t *alloc_buf;
        if (!d->allocated)
            d->allocated = 1024*1024;
        else
            d->allocated *= 2;
        alloc_buf = realloc(d->info->buffer, d->allocated);
        if (!alloc_buf)
            return MP3D_E_MEMORY;
        d->info->buffer = alloc_buf;
    }
    samples = mp3dec_decode_frame(d->mp3d, frame, frame_size, d->info->buffer + d->info->samples, info);
    if (samples)
    {
        d->info->samples += samples*info->channels;
    }
    return 0;
}

static int progress_cb(void *user_data, size_t file_size, uint64_t offset, mp3dec_frame_info_t *info)
{
    (void)user_data;
    (void)file_size;
    (void)offset;
    (void)info;
    return MP3D_E_USER;
}

static void decode_file(const char *input_file_name, const unsigned char *buf_ref, int ref_size, FILE *file_out)
{
    mp3dec_t mp3d;
    int i, res = -1, data_bytes, total_samples = 0, maxdiff = 0;
    int no_std_vec = strstr(input_file_name, "nonstandard") || strstr(input_file_name, "ILL");
    uint8_t *buf = 0;
    double MSE = 0.0, psnr;
    int16_t *buffer;

    mp3dec_io_t io;
    mp3dec_file_info_t info;
    memset(&info, 0, sizeof(info));
    io.read = read_cb;
    io.seek = seek_cb;
    if (MODE_LOAD == mode)
    {
        res = mp3dec_load(&mp3d, input_file_name, &info, 0, 0);
    } else if (MODE_LOAD_BUF == mode)
    {
        int size = 0;
        FILE *file = fopen(input_file_name, "rb");
        uint8_t *buf = preload(file, &size);
        fclose(file);
        res = buf ? mp3dec_load_buf(&mp3d, buf, size, &info, 0, 0) : MP3D_E_IOERROR;
        free(buf);
    } else if (MODE_LOAD_CB == mode)
    {
        uint8_t *io_buf = malloc(MINIMP3_IO_SIZE);
        FILE *file;
        FAIL_MEM(io_buf);
        file = fopen(input_file_name, "rb");
        io.read_data = io.seek_data = file;
        res = file ? mp3dec_load_cb(&mp3d, &io, io_buf, MINIMP3_IO_SIZE, &info, 0, 0) : MP3D_E_IOERROR;
        fclose((FILE*)io.read_data);
        free(io_buf);
    } else if (MODE_ITERATE == mode)
    {
        frames_iterate_data d;
        d.mp3d = &mp3d;
        d.info = &info;
        d.allocated = 0;
        mp3dec_init(&mp3d);
        res = mp3dec_iterate(input_file_name, frames_iterate_cb, &d);
    } else if (MODE_ITERATE_BUF == mode)
    {
        int size = 0;
        FILE *file = fopen(input_file_name, "rb");
        uint8_t *buf = preload(file, &size);
        frames_iterate_data d;
        fclose(file);
        d.mp3d = &mp3d;
        d.info = &info;
        d.allocated = 0;
        mp3dec_init(&mp3d);
        res = buf ? mp3dec_iterate_buf(buf, size, frames_iterate_cb, &d) : MP3D_E_IOERROR;
        free(buf);
    } else if (MODE_ITERATE_CB == mode)
    {
        uint8_t *io_buf = malloc(MINIMP3_IO_SIZE);
        FILE *file;
        frames_iterate_data d;
        FAIL_MEM(io_buf);
        file = fopen(input_file_name, "rb");
        io.read_data = io.seek_data = file;
        d.mp3d = &mp3d;
        d.info = &info;
        d.allocated = 0;
        mp3dec_init(&mp3d);
        res = file ? mp3dec_iterate_cb(&io, io_buf, MINIMP3_IO_SIZE, frames_iterate_cb, &d) : MP3D_E_IOERROR;
        fclose((FILE*)io.read_data);
        free(io_buf);
    } else if (MODE_STREAM == mode || MODE_STREAM_BUF == mode || MODE_STREAM_CB == mode)
    {
        mp3dec_ex_t dec;
        size_t readed;
        int samples, samples_readed = 0;
        if (MODE_STREAM == mode)
        {
            res = mp3dec_ex_open(&dec, input_file_name, (seek_to_byte ? MP3D_SEEK_TO_BYTE : MP3D_SEEK_TO_SAMPLE) | MP3D_ALLOW_MONO_STEREO_TRANSITION);
        } else if (MODE_STREAM_BUF == mode)
        {
            int size = 0;
            FILE *file = fopen(input_file_name, "rb");
            buf = preload(file, &size);
            fclose(file);
            res = buf ? mp3dec_ex_open_buf(&dec, buf, size, (seek_to_byte ? MP3D_SEEK_TO_BYTE : MP3D_SEEK_TO_SAMPLE) | MP3D_ALLOW_MONO_STEREO_TRANSITION) : MP3D_E_IOERROR;
        } else if (MODE_STREAM_CB == mode)
        {
            FILE *file = fopen(input_file_name, "rb");
            io.read_data = io.seek_data = file;
            res = file ? mp3dec_ex_open_cb(&dec, &io, (seek_to_byte ? MP3D_SEEK_TO_BYTE : MP3D_SEEK_TO_SAMPLE) | MP3D_ALLOW_MONO_STEREO_TRANSITION) : MP3D_E_IOERROR;
        }
        if (res)
        {
            printf("error: mp3dec_ex_open()=%d failed\n", res);
            exit(1);
        }
        info.samples = dec.samples;
        info.buffer  = malloc(dec.samples*sizeof(mp3d_sample_t));
        FAIL_MEM(info.buffer);
        info.hz      = dec.info.hz;
        info.layer   = dec.info.layer;
        info.channels = dec.info.channels;
        if (position < 0 && -2 != position)
        {
#ifdef _WIN32
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            srand(t.QuadPart);
#else
            srand(time(0));
#endif
            position = info.samples > 500 ? (uint64_t)(info.samples - 500)*rand()/RAND_MAX : 0;
            printf("info: seek to %d/%d\n", position, (int)info.samples);
        }
        if (position)
        {
            if (-2 == position)
                position = 0;
            if (!seek_to_byte)
            {
                int skip_ref;
                info.samples -= MINIMP3_MIN(info.samples, (size_t)position);
                skip_ref = MINIMP3_MIN((size_t)ref_size, position*sizeof(int16_t));
                buf_ref  += skip_ref;
                ref_size -= skip_ref;
            }
            res = mp3dec_ex_seek(&dec, position);
            if (res)
            {
                printf("error: mp3dec_ex_seek()=%d failed\n", res);
                exit(1);
            }
        }
        if (portion < 0)
        {
            portion = (uint64_t)(info.samples + 150)*rand()/RAND_MAX;
            printf("info: read by %d samples\n", portion);
        }
        if (0 == portion)
            portion = info.samples;
        samples = info.samples, samples_readed = 0;
        while (samples)
        {
            int to_read = MINIMP3_MIN(samples, portion);
            readed = mp3dec_ex_read(&dec, info.buffer + samples_readed, portion);
            samples -= readed;
            samples_readed += readed;
            if (readed != (size_t)to_read)
            {
                if (seek_to_byte && readed < (size_t)to_read)
                    break;
                printf("error: mp3dec_ex_read() readed less than expected, last_error=%d\n", dec.last_error);
                exit(1);
            }
        }
        readed = mp3dec_ex_read(&dec, info.buffer, 1);
        if (readed)
        {
            printf("error: mp3dec_ex_read() readed more than expected, last_error=%d\n", dec.last_error);
            exit(1);
        }
        if (seek_to_byte)
        {
            info.samples = samples_readed;
        }
        mp3dec_ex_close(&dec);
        if (MODE_STREAM_BUF == mode && buf)
            free(buf);
        if (MODE_STREAM_CB == mode)
            fclose((FILE*)io.read_data);
    } else if (MODE_DETECT == mode || MODE_DETECT_BUF == mode || MODE_DETECT_CB == mode)
    {
        if (MODE_DETECT == mode)
        {
            res = mp3dec_detect(input_file_name);
        } else if (MODE_DETECT_BUF == mode)
        {
            int size = 0;
            FILE *file = fopen(input_file_name, "rb");
            buf = preload(file, &size);
            fclose(file);
            res = buf ? mp3dec_detect_buf(buf, size) : MP3D_E_IOERROR;
        } else if (MODE_DETECT_CB == mode)
        {
            uint8_t *io_buf = malloc(MINIMP3_BUF_SIZE);
            FILE *file;
            FAIL_MEM(io_buf);
            file = fopen(input_file_name, "rb");
            io.read_data = io.seek_data = file;
            res = file ? mp3dec_detect_cb(&io, io_buf, MINIMP3_BUF_SIZE) : MP3D_E_IOERROR;
            free(io_buf);
        }
        if (MP3D_E_USER == res)
        {
            printf("info: not an mp3/mpa file\n");
            exit(1);
        } else if (res)
        {
            printf("error: mp3dec_detect*()=%d failed\n", res);
            exit(1);
        }
        printf("info: mp3/mpa file detected\n");
        exit(0);
    } else
    {
        printf("error: unknown mode\n");
        exit(1);
    }
    if (res && MP3D_E_DECODE != res)
    {
        printf("error: read function failed, code=%d\n", res);
        exit(1);
    }
#ifdef MINIMP3_FLOAT_OUTPUT
    buffer = malloc(info.samples*sizeof(int16_t));
    FAIL_MEM(buffer);
    mp3dec_f32_to_s16(info.buffer, buffer, info.samples);
    free(info.buffer);
#else
    buffer = info.buffer;
#endif
#ifndef MINIMP3_NO_WAV
    if (wave_out && file_out)
        fwrite(wav_header(0, 0, 0, 0), 1, 44, file_out);
#endif
    total_samples += info.samples;
    if (buf_ref)
    {
        size_t ref_samples = ref_size/2;
        int len_match = ref_samples == info.samples;
        int relaxed_len_match = len_match || (ref_samples + 1152) == info.samples || (ref_samples + 2304) == info.samples;
        int seek_len_match = (ref_samples <= info.samples) || (ref_samples + 2304) >= info.samples;
        int max_samples;
        if ((((!relaxed_len_match && MODE_STREAM != mode && MODE_STREAM_BUF != mode && MODE_STREAM_CB != mode) || !seek_len_match) && (3 == info.layer || 0 == info.layer) && !no_std_vec) || (no_std_vec && !len_match))
        {   /* some standard vectors are for some reason a little shorter */
            printf("error: reference and produced number of samples do not match (%d/%d)\n", (int)ref_samples, (int)info.samples);
            exit(1);
        }
        max_samples = MINIMP3_MIN(ref_samples, info.samples);
        for (i = 0; i < max_samples; i++)
        {
            int MSEtemp = abs((int)buffer[i] - (int)(int16_t)read16le(&buf_ref[i*sizeof(int16_t)]));
            if (MSEtemp > maxdiff)
                maxdiff = MSEtemp;
            MSE += (float)MSEtemp*(float)MSEtemp;
        }
    }
    if (file_out)
        fwrite(buffer, info.samples, sizeof(int16_t), file_out);
    if (buffer)
        free(buffer);

#ifndef LIBFUZZER
    MSE /= total_samples ? total_samples : 1;
    if (0 == MSE)
        psnr = 99.0;
    else
        psnr = 10.0*log10(((double)0x7fff*0x7fff)/MSE);
    printf("rate=%d samples=%d max_diff=%d PSNR=%f\n", info.hz, total_samples, maxdiff, psnr);
    if (psnr < 96)
    {
        printf("error: PSNR compliance failed\n");
        exit(1);
    }
#endif
#ifndef MINIMP3_NO_WAV
    if (wave_out && file_out)
    {
        data_bytes = ftell(file_out) - 44;
        rewind(file_out);
        fwrite(wav_header(info.hz, info.channels, 16, data_bytes), 1, 44, file_out);
    }
#endif
}

static int count_frames(const uint8_t *buf, int size)
{
    mp3dec_t dec;
    mp3dec_frame_info_t info;
    int pos = 0, n = 0;
    mp3dec_init(&dec);
    while (pos < size && n < 16)
    {
        memset(&info, 0, sizeof(info));
        mp3dec_decode_frame(&dec, buf + pos, size - pos, 0, &info);
        if (!info.frame_bytes)
            break;
        pos += info.frame_bytes;
        n++;
    }
    return n;
}

typedef struct
{
    const uint8_t *data;
    size_t size;
    size_t pos;
} mem_io_t;

static size_t mem_read_cb(void *buf, size_t size, void *user_data)
{
    mem_io_t *m = (mem_io_t *)user_data;
    size_t avail = m->size - m->pos;
    if (size > avail)
        size = avail;
    if (size)
    {
        memcpy(buf, m->data + m->pos, size);
        m->pos += size;
    }
    return size;
}

static int mem_seek_cb(uint64_t position, void *user_data)
{
    mem_io_t *m = (mem_io_t *)user_data;
    if (position > m->size)
        return -1;
    m->pos = (size_t)position;
    return 0;
}

typedef struct
{
    mem_io_t mio;
    size_t max_read;
} guarded_io_t;

static size_t guarded_read_cb(void *buf, size_t size, void *user_data)
{
    guarded_io_t *g = (guarded_io_t *)user_data;
    if (size > g->max_read)
        g->max_read = size;
    if (size > MINIMP3_IO_SIZE)
        return 0;
    return mem_read_cb(buf, size, &g->mio);
}

typedef struct
{
    int count;
    uint64_t first_offset;
    uint64_t last_offset;
} iterate_track_t;

static int track_iterate_cb(void *user_data, const uint8_t *frame, int frame_size, int free_format_bytes, size_t buf_size, uint64_t offset, mp3dec_frame_info_t *info)
{
    iterate_track_t *tr = (iterate_track_t *)user_data;
    (void)frame;
    (void)frame_size;
    (void)free_format_bytes;
    (void)buf_size;
    (void)info;
    if (0 == tr->count)
        tr->first_offset = offset;
    tr->last_offset = offset;
    tr->count++;
    return 0;
}

static int self_test(const char *input_file_name)
{
    int ret, size = 0;
    mp3dec_t mp3d;
    mp3dec_ex_t dec;
    mp3dec_frame_info_t frame_info;
    mp3dec_file_info_t finfo;
    mp3dec_io_t io;
    FILE *file = fopen(input_file_name, "rb");
    uint8_t *buf = preload(file, &size);
    int samples;
    mp3d_sample_t sample;
    size_t readed;

    fclose(file);
    samples = mp3dec_decode_frame(&mp3d, buf, size, 0, &frame_info);
#define ASSERT(c) if (!(c)) { printf("failed, line=%d\n", __LINE__); exit(1); }
    ASSERT(1152 == samples);

    {
        /* Regression: compile as C11 with -fsanitize=shift to catch signed-shift UB. */
        static const struct { uint8_t bytes[4]; uint32_t value; } tags[] = {
            { { 0x7f, 0xff, 0xff, 0xff }, 0x7fffffffu },
            { { 0x80, 0x00, 0x00, 0x00 }, 0x80000000u },
            { { 0x89, 0xab, 0xcd, 0xef }, 0x89abcdefu },
            { { 0xff, 0xff, 0xff, 0xff }, 0xffffffffu }
        };
        uint8_t ape[33] = { 0 };
        uint8_t frame[417] = { 0xff, 0xfb, 0x90, 0xc0 }; /* MPEG-1 Layer III, mono. */
        size_t i, j;
        memcpy(ape + 1, "APETAGEX", 8);
        frame[28] = 1; /* FRAMES_FLAG */
        for (i = 0; i < sizeof(tags)/sizeof(tags[0]); i++)
        {
            size_t remaining = sizeof(ape);
            uint32_t frames = 0;
            int delay, padding;
            for (j = 0; j < 4; j++)
                ape[13 + j] = tags[i].bytes[3 - j]; /* APEv2 size is little-endian. */
            mp3dec_skip_id3v1(ape, &remaining);
            ASSERT(1 == remaining);
            memcpy(frame + 29, tags[i].bytes, 4); /* Xing/Info frame count is big-endian. */
            for (j = 0; j < 2; j++)
            {
                memcpy(frame + 21, j ? "Info" : "Xing", 4);
                ret = mp3dec_check_vbrtag(frame, sizeof(frame), &frames, &delay, &padding);
                ASSERT(1 == ret && tags[i].value == frames);
                ASSERT(0 == delay && 0 == padding);
            }
        }
    }

    {
        /* mp3d_match_frame() must accept a zero-padded or ID3v1 tail as end-of-stream, but must not be fooled by a single zero byte
           of a genuine frame header nor truncate on a random "TAG". */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x92, 0x00 }; /* MPEG-1 Layer III, 128 kbps, 44.1 kHz, stereo; 4th byte is zero */
        uint8_t s[2 * 418 + 128];
        int fsz = hdr_frame_bytes(fh, 0) + hdr_padding(fh);
        ASSERT(418 == fsz);
#define TWO_FRAMES() do { memset(s, 0xa5, sizeof(s)); memcpy(s, fh, 4); memcpy(s + fsz, fh, 4); } while (0)
        TWO_FRAMES();
        ASSERT(1 == mp3d_match_frame(s, 2 * fsz, fsz));            /* two matching frames, exact fit */
        memset(s + 2 * fsz, 0, 4);
        ASSERT(1 == mp3d_match_frame(s, 2 * fsz + 4, fsz));         /* zero padding after the last frame */
        TWO_FRAMES();
        memcpy(s + 2 * fsz, "TAG", 3);                              /* real ID3v1: 'TAG' + space-padded fields */
        ASSERT(1 == mp3d_match_frame(s, 2 * fsz + 128, fsz));
        TWO_FRAMES();
        ASSERT(0 == mp3d_match_frame(s, 2 * fsz + 4, fsz));         /* garbage tail: must resync, not truncate */
        memcpy(s + 2 * fsz, "TAG", 3);
        ASSERT(0 == mp3d_match_frame(s, 2 * fsz + 103, fsz));       /* "TAG" that is not a trailing 128-byte tag */
#undef TWO_FRAMES
    }

    {
        /* A stream shorter than MAX_FRAME_SYNC_MATCHES must decode all of its frames when it ends in padding (A, C)
           or in an ID3v1 tag (B). */
        static const uint8_t h128[4] = { 0xff, 0xfb, 0x92, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz, stereo, padding */
        static const uint8_t h64[4]  = { 0xff, 0xfb, 0x50, 0x00 }; /* MPEG-1 L3,  64 kbps: makes the stream VBR      */
        uint8_t sb[6 * 512 + 128];
        int s128 = hdr_frame_bytes(h128, 0) + hdr_padding(h128);
        int s64  = hdr_frame_bytes(h64, 0) + hdr_padding(h64);
        ASSERT(418 == s128 && 208 == s64);
        memset(sb, 0xa5, sizeof(sb));
        memcpy(sb, h128, 4); memcpy(sb + s128, h128, 4);
        memcpy(sb + 2 * s128, h128, 4); memcpy(sb + 3 * s128, h128, 4);
        memset(sb + 4 * s128, 0, 4);
        ASSERT(4 == count_frames(sb, 4 * s128 + 4));               /* A: zero padding after the last frame */
        memcpy(sb + 4 * s128, "TAG", 3); memset(sb + 4 * s128 + 3, ' ', 125);
        ASSERT(4 == count_frames(sb, 4 * s128 + 128));             /* B: real ID3v1 tail (space-padded)    */
        memset(sb, 0xa5, sizeof(sb));
        memcpy(sb, h128, 4); memcpy(sb + s128, h64, 4);
        memcpy(sb + s128 + s64, h128, 4); memcpy(sb + 2 * s128 + s64, h64, 4);
        memset(sb + 2 * s128 + 2 * s64, 0, 4);
        ASSERT(4 == count_frames(sb, 2 * s128 + 2 * s64 + 4));     /* C: VBR stream with a padded tail     */
    }

    ret = mp3dec_detect_buf(0, size);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_detect_buf(buf, (size_t)-1);
    ASSERT(MP3D_E_PARAM == ret);

    ret = mp3dec_load_buf(0, buf, size, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_buf(&mp3d, 0, size, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_buf(&mp3d, buf, (size_t)-1, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_buf(&mp3d, buf, size, 0, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);

    memset(&finfo, 0xff, sizeof(finfo));
    ret = mp3dec_load_buf(&mp3d, buf, 0, &finfo, 0, 0);
    ASSERT(0 == ret && 0 == finfo.samples);

    ret = mp3dec_detect_cb(&io, 0, size);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_detect_cb(&io, buf, (size_t)-1);
    ASSERT(MP3D_E_PARAM == ret);

    ret = mp3dec_load_cb(0, &io, buf, size, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_cb(&mp3d, &io, 0, size, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_cb(&mp3d, &io, buf, (size_t)-1, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_cb(&mp3d, &io, buf, size, 0, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load_cb(&mp3d, &io, buf, 0, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);

    ret = mp3dec_iterate_buf(0, size, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_buf(buf, (size_t)-1, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_buf(buf, size, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_buf(buf, 0, frames_iterate_cb, 0);
    ASSERT(0 == ret);

    ret = mp3dec_iterate_cb(0, buf, size, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_cb(&io, 0, size, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_cb(&io, buf, (size_t)-1, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_cb(&io, buf, size, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate_cb(&io, buf, 0, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);

    memset(&dec, 0, sizeof(dec));
    ret = mp3dec_ex_seek(&dec, 10); /* seek with zero initialized decoder - no-op without fail */
    ASSERT(0 == ret);
    ret = mp3dec_ex_read(&dec, (mp3d_sample_t*)buf, 10); /* read with zero initialized decoder - reads zero samples */
    ASSERT(0 == ret);
    mp3dec_ex_close(&dec); /* close zero initialized decoder - should not crash */

    ret = mp3dec_ex_open_buf(0, buf, size, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_buf(&dec, 0, size, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_buf(&dec, buf, (size_t)-1, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_buf(&dec, buf, size, MP3D_SEEK_TO_SAMPLE | (MP3D_FLAGS_MASK + 1));
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_buf(&dec, buf, 0, MP3D_SEEK_TO_SAMPLE);
    ASSERT(0 == ret);
    ret = mp3dec_ex_read(&dec, (mp3d_sample_t*)buf, 10);
    ASSERT(0 == ret);
    mp3dec_ex_close(&dec);

    {
        /* Regression: out-of-range sample seek must not corrupt to_skip and crash in mp3dec_ex_read(). */
        static const uint8_t seek_oob_buf[] = {
            0xff,0xfd,0x16,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
            0xa5,0xce,0xa7,0x8b,0xff,0xff,0x00,0x00,0x00,0x00,
            0x47,0x45,0x58,0x00,0xff,0xfd,0x18,0xd6,0x64,0x41,
            0xae,0xce,0xd6,0x97,0x8a,0x4e,0x18,0x8b,0x82,0xff,
            0xfd,0x18,0xd6,0x45,0x54,0x18,0x8b,0x82,0x47,0x45,
            0x58,0x00,0xff,0xfd,0x18,0xd6,0x64,0x41,0x50,0x45,
            0x54,0x41,0x01,0x18,0xd6,0x64,0x41,0x50,0x45,0x54,
            0x41,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x23,0xff,
            0xfd,0x18,0xd6,0x64,0x41,0x50,0x45,0x54,0x41,0x47,
            0x45,0x58,0x00,0xff,0xfd,0x18,0xd6
        };
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        size_t r, total = 0;
        ret = mp3dec_ex_open_buf(&dec, seek_oob_buf, sizeof(seek_oob_buf), MP3D_SEEK_TO_SAMPLE | MP3D_ALLOW_MONO_STEREO_TRANSITION);
        ASSERT(0 == ret);
        do
        {
            r = mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
            total += r;
        } while (r);
        ASSERT(2304 == total);
        ret = mp3dec_ex_seek(&dec, (uint64_t)3888454656);
        ASSERT(0 == ret);
        r = mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
        ASSERT(0 == r);
        mp3dec_ex_close(&dec);
    }

    ret = mp3dec_ex_open_cb(0, &io, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_cb(&dec, 0, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open_cb(&dec, &io, MP3D_SEEK_TO_SAMPLE | (MP3D_FLAGS_MASK + 1));
    ASSERT(MP3D_E_PARAM == ret);

    ret = mp3dec_ex_seek(0, 0);
    ASSERT(MP3D_E_PARAM == ret);

    ret = mp3dec_ex_read(0, (mp3d_sample_t*)buf, 10);
    ASSERT(0 == ret); /* invalid param case, no decoder structure to report an error */
    ret = mp3dec_ex_read(&dec, 0, 10);
    ASSERT(0 == ret && MP3D_E_PARAM == dec.last_error); /* invalid param case */
    ret = mp3dec_ex_read_frame(0, (mp3d_sample_t**)buf, &frame_info, 10);
    ASSERT(0 == ret); /* invalid param case, no decoder structure to report an error */
    ret = mp3dec_ex_read_frame(&dec, 0, &frame_info, 10);
    ASSERT(0 == ret && MP3D_E_PARAM == dec.last_error); /* invalid param case */
    ret = mp3dec_ex_read_frame(&dec, (mp3d_sample_t**)buf, 0, 10);
    ASSERT(0 == ret && MP3D_E_PARAM == dec.last_error); /* invalid param case */
    free(buf);

    ret = mp3dec_load(0, input_file_name, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load(&mp3d, 0, &finfo, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load(&mp3d, input_file_name, 0, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_load(&mp3d, "not_foud", &finfo, 0, 0);
    ASSERT(MP3D_E_IOERROR == ret);

    memset(&mp3d, 0xff, sizeof(mp3d));
    memset(&finfo, 0xff, sizeof(finfo));
    ret = mp3dec_load(&mp3d, input_file_name, &finfo, progress_cb, 0);
    ASSERT(MP3D_E_USER == ret && 2304 == finfo.samples && 44100 == finfo.hz && 2 == finfo.channels && 3 == finfo.layer);
    ASSERT(NULL != finfo.buffer);
    free(finfo.buffer);

    ret = mp3dec_iterate(0, frames_iterate_cb, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate(input_file_name, 0, 0);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_iterate("not_foud", frames_iterate_cb, 0);
    ASSERT(MP3D_E_IOERROR == ret);

    ret = mp3dec_ex_open(0, input_file_name, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open(&dec, 0, MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_PARAM == ret);
    ret = mp3dec_ex_open(&dec, input_file_name, MP3D_SEEK_TO_SAMPLE | (MP3D_FLAGS_MASK + 1));
    ASSERT(MP3D_E_PARAM == ret);
    memset(&dec, 0x5a, sizeof(dec));
    ret = mp3dec_ex_open(&dec, input_file_name, MP3D_SEEK_TO_SAMPLE | (MP3D_FLAGS_MASK + 1));
    ASSERT(MP3D_E_PARAM == ret);
    ASSERT(NULL == dec.file.buffer && NULL == dec.index.frames && NULL == dec.io);
    ret = mp3dec_ex_open(&dec, "not_foud", MP3D_SEEK_TO_SAMPLE);
    ASSERT(MP3D_E_IOERROR == ret);

    file = fopen(input_file_name, "rb");
    io.read = read_cb;
    io.seek = seek_cb;
    io.read_data = io.seek_data = file;

    ret = mp3dec_ex_open_cb(&dec, &io, MP3D_SEEK_TO_SAMPLE);
    ASSERT(0 == ret);
    ASSERT(5 == io_num);
    ASSERT(725760 == dec.samples); /* num samples detected */
    fail_io_num = 5;
    readed = mp3dec_ex_read(&dec, &sample, 1);
    ASSERT(0 == readed);
    ASSERT(MP3D_E_IOERROR == dec.last_error);
    readed = mp3dec_ex_read(&dec, &sample, 1);
    ASSERT(0 == readed);
    ASSERT(MP3D_E_IOERROR == dec.last_error); /* stays in error state */
    ret = mp3dec_ex_seek(&dec, 0);
    ASSERT(0 == ret);
    ASSERT(0 == dec.last_error); /* error state reset */
    readed = mp3dec_ex_read(&dec, &sample, 1);
    ASSERT(1 == readed);
    mp3dec_ex_close(&dec);

    ret = mp3dec_ex_open_cb(&dec, &io, MP3D_SEEK_TO_SAMPLE | MP3D_DO_NOT_SCAN);
    ASSERT(0 == ret);
    ASSERT(0 == dec.samples); /* num samples do not detected because of MP3D_DO_NOT_SCAN */
    ret = mp3dec_ex_seek(&dec, 2304);
    ASSERT(0 == ret);
    ASSERT(725760 == dec.samples); /* lazy seek scan preserves counted samples */
    readed = mp3dec_ex_read(&dec, &sample, 1);
    ASSERT(1 == readed);
    mp3dec_ex_close(&dec);

    {
        /* Regression: mp3dec_load_cb must report MP3D_E_IOERROR if io->read fails during decode loop. */
        uint8_t *io_buf = (uint8_t *)malloc(MINIMP3_IO_SIZE);
        ASSERT(NULL != io_buf);
        io_num = 0;
        fail_io_num = 3;
        ret = mp3dec_load_cb(&mp3d, &io, io_buf, MINIMP3_IO_SIZE, &finfo, 0, 0);
        fail_io_num = -1;
        ASSERT(MP3D_E_IOERROR == ret);
        if (finfo.buffer)
            free(finfo.buffer);
        free(io_buf);
    }

    {
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x92, 0x00 };
        int fsz = hdr_frame_bytes(fh, 0) + hdr_padding(fh);
        size_t junk = MINIMP3_BUF_SIZE + 512;
        size_t total = junk + (size_t)(2 * fsz);
        uint8_t *stream = (uint8_t *)malloc(total);
        uint8_t *io_buf = (uint8_t *)malloc(MINIMP3_BUF_SIZE);
        mem_io_t mio;
        mp3dec_io_t mem_io;
        iterate_track_t tr;
        ASSERT(NULL != stream && NULL != io_buf);
        memset(stream, 0, junk);
        memset(stream + junk, 0xa5, (size_t)(2 * fsz));
        memcpy(stream + junk, fh, 4);
        memcpy(stream + junk + fsz, fh, 4);
        mio.data = stream;
        mio.size = total;
        mio.pos = 0;
        mem_io.read = mem_read_cb;
        mem_io.read_data = &mio;
        mem_io.seek = mem_seek_cb;
        mem_io.seek_data = &mio;
        tr.count = 0;
        tr.first_offset = 0;
        ret = mp3dec_iterate_cb(&mem_io, io_buf, MINIMP3_BUF_SIZE, track_iterate_cb, &tr);
        ASSERT(0 == ret);
        ASSERT(2 == tr.count);
        ASSERT((uint64_t)junk == tr.first_offset);
        free(io_buf);
        free(stream);
    }

    {
        /* Regression: a junk gap larger than the io buffer in the middle of the stream must not
           stop iteration: the frames after the gap are still reported, and their offsets account
           for the junk skipped in the previous buffer. The frame right before the gap is dropped
           by mp3d_match_frame() on purpose (it needs consecutive matching headers). */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x92, 0x00 };
        int fsz = hdr_frame_bytes(fh, 0) + hdr_padding(fh);
        size_t gap = MINIMP3_BUF_SIZE + 512;
        size_t total = (size_t)fsz + gap + (size_t)(2 * fsz);
        uint8_t *stream = (uint8_t *)malloc(total);
        uint8_t *io_buf = (uint8_t *)malloc(MINIMP3_BUF_SIZE);
        mem_io_t mio;
        mp3dec_io_t mem_io;
        iterate_track_t tr;
        ASSERT(NULL != stream && NULL != io_buf);
        memset(stream, 0xa5, total);
        memcpy(stream, fh, 4);
        memcpy(stream + fsz + gap, fh, 4);
        memcpy(stream + fsz + gap + fsz, fh, 4);
        mio.data = stream;
        mio.size = total;
        mio.pos = 0;
        mem_io.read = mem_read_cb;
        mem_io.read_data = &mio;
        mem_io.seek = mem_seek_cb;
        mem_io.seek_data = &mio;
        tr.count = 0;
        tr.first_offset = 0;
        tr.last_offset = 0;
        ret = mp3dec_iterate_cb(&mem_io, io_buf, MINIMP3_BUF_SIZE, track_iterate_cb, &tr);
        ASSERT(0 == ret);
        ASSERT(2 == tr.count);                                   /* the two frames after the gap */
        ASSERT((uint64_t)(fsz + gap) == tr.first_offset);        /* offset counts the skipped junk */
        ASSERT(tr.first_offset + (uint64_t)fsz == tr.last_offset); /* offsets stay contiguous */
        free(io_buf);
        free(stream);
    }

    {
        int fail_at;
        for (fail_at = 0; fail_at < 5; fail_at++)
        {
            io_num = 0;
            fail_io_num = fail_at;
            ret = mp3dec_ex_open_cb(&dec, &io, MP3D_SEEK_TO_SAMPLE);
            fail_io_num = -1;
            ASSERT(MP3D_E_IOERROR == ret);
            ASSERT(NULL == dec.file.buffer);
            ASSERT(NULL == dec.index.frames);
        }
    }

#ifdef MINIMP3_TEST
    {
        /* Regression: mp3dec_ex_open_buf() must release the frame index when it fails. Direct
           callers do not go through mp3dec_ex_open_mapinfo(), which closes on error. Fail the
           MINIMP3_REALLOC that grows the index past its initial 4096 frames. */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x50, 0x00 }; /* MPEG-1 L3, 64 kbps, 44.1 kHz */
        int fsz = hdr_frame_bytes(fh, 0) + hdr_padding(fh);
        size_t nframes = 4096 + 16, total, i;
        uint8_t *stream;
        int saved_malloc_num = malloc_num;
        ASSERT(208 == fsz);
        total = nframes * (size_t)fsz;
        stream = (uint8_t *)malloc(total);
        ASSERT(NULL != stream);
        memset(stream, 0xa5, total);
        for (i = 0; i < nframes; i++)
            memcpy(stream + i * (size_t)fsz, fh, 4);
        malloc_num = 0; /* allocator call 0 = initial index, 1 = growth */
        fail_malloc_num = 1;
        ret = mp3dec_ex_open_buf(&dec, stream, total, MP3D_SEEK_TO_SAMPLE);
        fail_malloc_num = -1;
        malloc_num = saved_malloc_num;
        ASSERT(MP3D_E_MEMORY == ret);
        ASSERT(NULL == dec.index.frames);  /* released, not leaked */
        ASSERT(0 == dec.index.num_frames); /* index state left consistent */
        mp3dec_ex_close(&dec);             /* still a harmless no-op: no double free */
        free(stream);
    }
#endif

    {
        /* Regression: trailing non-MP3 bytes after the last frame must end cleanly at EOF
           instead of setting last_error = MP3D_E_DECODE, and a large mid-stream junk gap in
           callback mode must be skipped rather than aborting with MP3D_E_DECODE. */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x92, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz */
        int fsz = hdr_frame_bytes(fh, 0) + hdr_padding(fh);
        size_t nframes = 12, tail = 32, k;
        size_t buf_total = nframes * (size_t)fsz + tail;
        uint8_t *stream = (uint8_t *)malloc(buf_total);
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        size_t r, total_samples = 0;
        ASSERT(NULL != stream);
        memset(stream, 0, buf_total);
        for (k = 0; k < nframes; k++)
            memcpy(stream + k * (size_t)fsz, fh, 4);
        memset(stream + nframes * (size_t)fsz, 0x55, tail);
        ret = mp3dec_ex_open_buf(&dec, stream, buf_total, MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret);
        do
        {
            r = mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
            total_samples += r;
        } while (r);
        ASSERT(0 == dec.last_error);
        ASSERT(total_samples >= (nframes - 1) * 1152 * 2);
        mp3dec_ex_close(&dec);
        free(stream);

        {
            size_t gap = MINIMP3_BUF_SIZE + 512;
            size_t cb_total = nframes * (size_t)fsz + gap + nframes * (size_t)fsz + tail;
            mem_io_t mio;
            mp3dec_io_t mem_io;
            stream = (uint8_t *)malloc(cb_total);
            ASSERT(NULL != stream);
            memset(stream, 0, cb_total);
            for (k = 0; k < nframes; k++)
                memcpy(stream + k * (size_t)fsz, fh, 4);
            memset(stream + nframes * (size_t)fsz, 0x55, gap);
            for (k = 0; k < nframes; k++)
                memcpy(stream + nframes * (size_t)fsz + gap + k * (size_t)fsz, fh, 4);
            memset(stream + 2 * nframes * (size_t)fsz + gap, 0x55, tail);
            mio.data = stream;
            mio.size = cb_total;
            mio.pos = 0;
            mem_io.read = mem_read_cb;
            mem_io.read_data = &mio;
            mem_io.seek = mem_seek_cb;
            mem_io.seek_data = &mio;
            ret = mp3dec_ex_open_cb(&dec, &mem_io, MP3D_SEEK_TO_SAMPLE | MP3D_DO_NOT_SCAN);
            ASSERT(0 == ret);
            total_samples = 0;
            do
            {
                r = mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
                total_samples += r;
            } while (r);
            ASSERT(0 == dec.last_error);
            ASSERT(total_samples >= (2 * nframes - 2) * 1152 * 2);
            mp3dec_ex_close(&dec);
            free(stream);
        }
    }

    {
        /* Regression: seeking past EOF after MP3D_DO_NOT_SCAN must clamp cur_sample
           to the scanned sample count, seeking into the last frame must stay in bounds
           under linear index search, and empty streams must reset cur_sample to 0. */
        static const uint8_t empty_buf[64] = { 0 };
        mp3d_sample_t pcm[32];
        size_t r;
        ret = mp3dec_ex_open(&dec, input_file_name, MP3D_SEEK_TO_SAMPLE | MP3D_DO_NOT_SCAN);
        ASSERT(0 == ret);
        ret = mp3dec_ex_seek(&dec, (uint64_t)100000000);
        ASSERT(0 == ret);
        ASSERT(dec.samples > 0);
        ASSERT(dec.cur_sample == dec.samples);
        r = mp3dec_ex_read(&dec, pcm, 32);
        ASSERT(0 == r);
        ASSERT(0 == dec.last_error);
        ret = mp3dec_ex_seek(&dec, dec.samples - 10);
        ASSERT(0 == ret);
        r = mp3dec_ex_read(&dec, pcm, 32);
        ASSERT(10 == r);
        ASSERT(0 == dec.last_error);
        mp3dec_ex_close(&dec);

        ret = mp3dec_ex_open_buf(&dec, empty_buf, sizeof(empty_buf), MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret);
        ret = mp3dec_ex_seek(&dec, 100);
        ASSERT(0 == ret);
        ASSERT(0 == dec.cur_sample);
        mp3dec_ex_close(&dec);
    }

    {
        /* Regression: APEv2 Tag Size includes the 32-byte footer and excludes the
           optional 32-byte header (flags bit 31). Headerless tags must not trim 32 bytes
           from the preceding audio, and tag_size < 32 must not trim past the footer. */
        static const uint8_t frame_hdr[4] = { 0xff, 0xfb, 0x92, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz */
        uint8_t tag_buf[200];
        size_t rem;
        int fsz = hdr_frame_bytes(frame_hdr, 0) + hdr_padding(frame_hdr);
        size_t nframes = 4, audio = nframes*(size_t)fsz + 4, total = audio + 50, k;
        uint8_t *raw = (uint8_t *)malloc(audio);
        uint8_t *ape = (uint8_t *)malloc(total);
        mp3dec_file_info_t base_info, ape_info;
        ASSERT(NULL != raw && NULL != ape);
        memset(tag_buf, 0xaa, sizeof(tag_buf));

        /* 100 bytes audio + 18 bytes items + 32 bytes footer (no header, tag_size = 50). */
        memset(tag_buf + 118, 0, 32);
        memcpy(tag_buf + 118, "APETAGEX", 8);
        tag_buf[118 + 8] = 0xd0; tag_buf[118 + 9] = 0x07; /* version 2000 */
        tag_buf[118 + 12] = 50;                           /* tag_size = 50 */
        tag_buf[118 + 23] = 0x00;                         /* no header flag */
        rem = 150;
        mp3dec_skip_id3v1(tag_buf, &rem);
        ASSERT(100 == rem);

        /* 100 bytes audio + 32 bytes header + 18 bytes items + 32 bytes footer (tag_size = 50). */
        memset(tag_buf, 0xaa, sizeof(tag_buf));
        memset(tag_buf + 150, 0, 32);
        memcpy(tag_buf + 150, "APETAGEX", 8);
        tag_buf[150 + 8] = 0xd0; tag_buf[150 + 9] = 0x07;
        tag_buf[150 + 12] = 50;
        tag_buf[150 + 23] = 0x80;                         /* contains header */
        rem = 182;
        mp3dec_skip_id3v1(tag_buf, &rem);
        ASSERT(100 == rem);

        /* Corrupt tag_size < 32: strip only the 32-byte footer. */
        memset(tag_buf, 0xaa, sizeof(tag_buf));
        memset(tag_buf + 100, 0, 32);
        memcpy(tag_buf + 100, "APETAGEX", 8);
        tag_buf[100 + 12] = 10;
        tag_buf[100 + 23] = 0x00;
        rem = 132;
        mp3dec_skip_id3v1(tag_buf, &rem);
        ASSERT(100 == rem);

        /* Standalone 32-byte empty headerless APE footer. */
        memset(tag_buf, 0, 32);
        memcpy(tag_buf, "APETAGEX", 8);
        tag_buf[12] = 32;
        rem = 32;
        mp3dec_skip_id3v1(tag_buf, &rem);
        ASSERT(0 == rem);

        /* End-to-end decode: appending a headerless APEv2 tag must not drop the last frame. */
        memset(raw, 0, audio);
        for (k = 0; k < nframes; k++)
            memcpy(raw + k*(size_t)fsz, frame_hdr, 4);
        memcpy(raw + nframes*(size_t)fsz, frame_hdr, 4); /* stub header, no frame body */
        memcpy(ape, raw, audio);
        memset(ape + audio, 0, 50);
        memcpy(ape + audio + 18, "APETAGEX", 8);
        ape[audio + 18 + 8] = 0xd0; ape[audio + 18 + 9] = 0x07;
        ape[audio + 18 + 12] = 50;   /* tag_size = items(18) + footer(32) */
        ape[audio + 18 + 23] = 0x00; /* no header flag */
        ret = mp3dec_load_buf(&mp3d, raw, audio, &base_info, 0, 0);
        ASSERT(0 == ret && base_info.samples > 0);
        ret = mp3dec_load_buf(&mp3d, ape, total, &ape_info, 0, 0);
        ASSERT(0 == ret && ape_info.samples == base_info.samples);
        free(base_info.buffer);
        free(ape_info.buffer);
        free(ape);
        free(raw);
    }

    {
        /* Regression: mp3dec_iterate_cb() sets eof = 1 when the initial read returns
           fewer than buf_size bytes, so it must strip trailing ID3v1/APEv2 tags on eof
           even when filled >= MINIMP3_BUF_SIZE. */
        static const uint8_t frame_hdr[4] = { 0xff, 0xfb, 0x92, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz */
        int fsz = hdr_frame_bytes(frame_hdr, 0) + hdr_padding(frame_hdr);
        size_t nframes = 48, audio = nframes*(size_t)fsz;
        size_t tag_items = (size_t)fsz * 2, tag_size = tag_items + 32;
        size_t total = audio + tag_size, k;
        uint8_t *stream = (uint8_t *)malloc(total);
        uint8_t *io_buf = (uint8_t *)malloc(MINIMP3_IO_SIZE);
        mem_io_t mio;
        mp3dec_io_t mem_io;
        iterate_track_t buf_tr, cb_tr;
        ASSERT(NULL != stream && NULL != io_buf);
        ASSERT(audio >= MINIMP3_BUF_SIZE && total < MINIMP3_IO_SIZE);
        memset(stream, 0, total);
        for (k = 0; k < nframes; k++)
            memcpy(stream + k*(size_t)fsz, frame_hdr, 4);
        /* Place valid MP3 frames inside an APEv2 tag body; they must not be iterated. */
        memcpy(stream + audio, frame_hdr, 4);
        memcpy(stream + audio + (size_t)fsz, frame_hdr, 4);
        memcpy(stream + audio + tag_items, "APETAGEX", 8);
        stream[audio + tag_items + 8]  = 0xd0;
        stream[audio + tag_items + 9]  = 0x07;
        stream[audio + tag_items + 12] = (uint8_t)(tag_size & 0xff);
        stream[audio + tag_items + 13] = (uint8_t)((tag_size >> 8) & 0xff);
        stream[audio + tag_items + 14] = (uint8_t)((tag_size >> 16) & 0xff);
        stream[audio + tag_items + 15] = (uint8_t)((tag_size >> 24) & 0xff);
        memset(&buf_tr, 0, sizeof(buf_tr));
        memset(&cb_tr, 0, sizeof(cb_tr));
        ret = mp3dec_iterate_buf(stream, total, track_iterate_cb, &buf_tr);
        ASSERT(0 == ret && (int)nframes == buf_tr.count);
        mio.data = stream;
        mio.size = total;
        mio.pos = 0;
        mem_io.read = mem_read_cb;
        mem_io.read_data = &mio;
        mem_io.seek = mem_seek_cb;
        mem_io.seek_data = &mio;
        ret = mp3dec_iterate_cb(&mem_io, io_buf, MINIMP3_IO_SIZE, track_iterate_cb, &cb_tr);
        ASSERT(0 == ret && buf_tr.count == cb_tr.count);
        free(io_buf);
        free(stream);
    }

    {
        /* Regression: mp3dec_ex_seek() bit-reservoir walk must guard frame_size
           against < HDR_SIZE (e.g. a free-format frame in a CBR stream) and
           against exceeding the buffer size instead of underflowing frame_size - HDR_SIZE. */
        static const uint8_t cbr_hdr[4]  = { 0xff, 0xfb, 0x90, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz */
        static const uint8_t free_hdr[4] = { 0xff, 0xfb, 0x00, 0x00 }; /* MPEG-1 L3, free-format, 44.1 kHz */
        int fsz = hdr_frame_bytes(cbr_hdr, 0);
        size_t nframes = 350, total = nframes*(size_t)fsz, k, free_idx = 0;
        uint8_t *stream = (uint8_t *)malloc(total);
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        guarded_io_t gio;
        mp3dec_io_t mem_io;
        mp3dec_ex_t ex;
        size_t readed;
        ASSERT(NULL != stream);
        ASSERT(total > MINIMP3_IO_SIZE);
        memset(stream, 0, total);
        for (k = 0; k < nframes; k++)
            memcpy(stream + k*(size_t)fsz, (k >= 20 && k <= 40) ? free_hdr : cbr_hdr, 4);

        ret = mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret);
        for (k = 0; k < ex.index.num_frames; k++)
        {
            if (!memcmp(stream + ex.index.frames[k].offset, free_hdr, 4))
            {
                free_idx = k;
                break;
            }
        }
        ASSERT(free_idx > 0 && free_idx + 3 < ex.index.num_frames);
        ret = mp3dec_ex_seek(&ex, ex.index.frames[free_idx + 3].sample);
        ASSERT(0 == ret);
        /* the walk must not start decoding at the frame whose size it could not compute */
        ASSERT(ex.offset == ex.index.frames[free_idx + 1].offset);
        readed = mp3dec_ex_read(&ex, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
        ASSERT(readed > 0 && 0 == ex.last_error);
        mp3dec_ex_close(&ex);

        gio.mio.data = stream;
        gio.mio.size = total;
        gio.mio.pos = 0;
        gio.max_read = 0;
        mem_io.read = guarded_read_cb;
        mem_io.read_data = &gio;
        mem_io.seek = mem_seek_cb;
        mem_io.seek_data = &gio.mio;
        ret = mp3dec_ex_open_cb(&ex, &mem_io, MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret && free_idx + 3 < ex.index.num_frames);
        ret = mp3dec_ex_seek(&ex, ex.index.frames[free_idx + 3].sample);
        /* frame_size - HDR_SIZE must not underflow into a huge read request */
        ASSERT(gio.max_read <= MINIMP3_IO_SIZE);
        ASSERT(0 == ret);
        readed = mp3dec_ex_read(&ex, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
        ASSERT(readed > 0 && 0 == ex.last_error);
        mp3dec_ex_close(&ex);
        free(stream);
    }

    {
        uint8_t exact_xing[156];
        uint8_t short_ext[182];
        mp3dec_ex_t ex;
        /* MPEG-1 Layer III, 48 kbps, 44100 Hz, stereo: 156 bytes exact (0 bytes left for LAME ext) */
        memset(exact_xing, 0, sizeof(exact_xing));
        exact_xing[0] = 0xFF;
        exact_xing[1] = 0xFB;
        exact_xing[2] = 0x30;
        exact_xing[3] = 0x00;
        memcpy(exact_xing + 36, "Xing", 4);
        exact_xing[43] = 0x0F;
        exact_xing[47] = 12;
        ret = mp3dec_ex_open_buf(&ex, exact_xing, sizeof(exact_xing), MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret);
        ASSERT(1 == ex.vbr_tag_found);
        ASSERT(12 * 1152 * 2 == ex.samples);
        ASSERT(sizeof(exact_xing) == ex.start_offset);
        mp3dec_ex_close(&ex);

        /* MPEG-1 Layer III, 56 kbps, 44100 Hz, stereo: 182 bytes (26 bytes left, shorter than 36-byte LAME ext) */
        memset(short_ext, 0, sizeof(short_ext));
        short_ext[0] = 0xFF;
        short_ext[1] = 0xFB;
        short_ext[2] = 0x40;
        short_ext[3] = 0x00;
        memcpy(short_ext + 36, "Xing", 4);
        short_ext[43] = 0x0F;
        short_ext[47] = 7;
        memcpy(short_ext + 156, "LAME3.99", 8);
        ret = mp3dec_ex_open_buf(&ex, short_ext, sizeof(short_ext), MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret);
        ASSERT(1 == ex.vbr_tag_found);
        ASSERT(7 * 1152 * 2 == ex.samples);
        ASSERT(sizeof(short_ext) == ex.start_offset);
        mp3dec_ex_close(&ex);
    }

    {
        /* Regression: with CRC protection (lame -p) the VBR tag stays at the offset it has
           without CRC, so the tag frame must not be decoded as audio. */
        static const uint8_t frame_hdr[2][4] = {
            { 0xff, 0xfa, 0x90, 0x00 }, /* MPEG-1 L3, 128 kbps, 44.1 kHz, stereo, CRC */
            { 0xff, 0xf2, 0x80, 0xc0 }  /* MPEG-2 L3, 64 kbps, 22.05 kHz, mono, CRC */
        };
        static const int tag_offset[2] = { 36, 13 };
        int j;
        for (j = 0; j < 2; j++)
        {
            int fsz = hdr_frame_bytes(frame_hdr[j], 0), channels = j ? 1 : 2;
            size_t nframes = 12, total = (nframes + 1)*(size_t)fsz, k;
            uint8_t *stream = (uint8_t *)malloc(total), *tag = stream + tag_offset[j];
            mp3dec_file_info_t track;
            mp3dec_ex_t ex;
            uint64_t samples = (nframes*hdr_frame_samples(frame_hdr[j]) - 576 - 529 - 100)*channels;
            ASSERT(NULL != stream);
            memset(stream, 0, total);
            for (k = 0; k <= nframes; k++)
                memcpy(stream + k*(size_t)fsz, frame_hdr[j], 4);
            memcpy(tag, j ? "Info" : "Xing", 4);
            tag[7]  = 1; /* only the frame count is present */
            tag[11] = (uint8_t)nframes;
            memcpy(tag + 12, "LAME4.0", 7);
            tag[12 + 21] = 0x24; /* delay = 576, padding = 529 + 100 */
            tag[12 + 22] = 0x02;
            tag[12 + 23] = 0x75;

            ret = mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE);
            ASSERT(0 == ret);
            ASSERT(1 == ex.vbr_tag_found);
            ASSERT((uint64_t)fsz == ex.start_offset);
            ASSERT(samples == ex.samples);
            mp3dec_ex_close(&ex);

            ret = mp3dec_load_buf(&mp3d, stream, total, &track, 0, 0);
            ASSERT(0 == ret);
            ASSERT(samples == track.samples);
            free(track.buffer);
            free(stream);
        }
    }

    {
        /* Regression: VBR delay/padding exceeding total frame samples must saturate to 0
           instead of leaving the unsubtracted sample count intact. */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x90, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz, stereo */
        int fsz = hdr_frame_bytes(fh, 0);
        size_t total = 2 * (size_t)fsz;
        uint8_t *stream = (uint8_t *)malloc(total);
        mp3dec_file_info_t track;
        mp3dec_ex_t ex;
        ASSERT(NULL != stream);

        /* Case 1: 1 frame (1152 samples/ch), delay = 1000 + 529 = 1529 > 1152. */
        memset(stream, 0, total);
        memcpy(stream, fh, 4);
        memcpy(stream + fsz, fh, 4);
        memcpy(stream + 36, "Xing", 4);
        stream[36 + 7] = 1;
        stream[36 + 11] = 1;
        memcpy(stream + 36 + 12, "LAME4.0", 7);
        stream[36 + 12 + 21] = 0x3e; /* delay=1000 (0x3e8), padding=0 */
        stream[36 + 12 + 22] = 0x80;
        stream[36 + 12 + 23] = 0x00;

        ret = mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret && 1 == ex.vbr_tag_found && 0 == ex.samples);
        mp3dec_ex_close(&ex);

        ret = mp3dec_load_buf(&mp3d, stream, total, &track, 0, 0);
        ASSERT(0 == ret && 0 == track.samples && NULL == track.buffer);

        /* Case 2: 1 frame (1152 samples/ch), delay = 576 + 529 = 1105 (47 left), padding = 1000 - 529 = 471 > 47. */
        stream[36 + 12 + 21] = 0x24; /* delay=576 (0x240), padding=1000 (0x3e8) */
        stream[36 + 12 + 22] = 0x03;
        stream[36 + 12 + 23] = 0xe8;

        ret = mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE);
        ASSERT(0 == ret && 1 == ex.vbr_tag_found && 0 == ex.samples);
        mp3dec_ex_close(&ex);

        ret = mp3dec_load_buf(&mp3d, stream, total, &track, 0, 0);
        ASSERT(0 == ret && 0 == track.samples && NULL == track.buffer);
        free(stream);
    }

    {
        /* Regression: a stream whose VBR tag leaves nothing playable must not produce audio. */
        static const uint8_t fh[4] = { 0xff, 0xfb, 0x90, 0x00 }; /* MPEG-1 L3, 128 kbps, 44.1 kHz, stereo */
        int fsz = hdr_frame_bytes(fh, 0);
        size_t total = 2 * (size_t)fsz;
        uint8_t *stream = (uint8_t *)malloc(total);
        mp3dec_ex_t ex;
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        size_t r;
        int k;
        ASSERT(NULL != stream);
        memset(stream, 0, total);
        memcpy(stream, fh, 4);
        memcpy(stream + fsz, fh, 4);
        memcpy(stream + 36, "Xing", 4);
        stream[36 + 7] = 1; /* only the frame count is present */
        memcpy(stream + 36 + 12, "LAME4.0", 7);
        stream[36 + 12 + 21] = 0x24; /* delay = 576 + 529, padding = 1000 - 529 */
        stream[36 + 12 + 22] = 0x03;
        stream[36 + 12 + 23] = 0xe8;
        for (k = 0; k < 2; k++)
        {   /* 0: 1 frame, padding longer than what the delay leaves; 1: tag with 0 frames */
            stream[36 + 11] = k ? 0 : 1;
            ASSERT(0 == mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE));
            ASSERT(1 == ex.vbr_tag_found && 0 == ex.samples);
            r = mp3dec_ex_read(&ex, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
            ASSERT(0 == r); /* reported empty, so nothing may be read */
            mp3dec_ex_close(&ex);
            ASSERT(0 == mp3dec_ex_open_buf(&ex, stream, total, MP3D_SEEK_TO_SAMPLE));
            mp3dec_ex_seek(&ex, 1); /* forces a full scan; must not resurrect the raw frame count */
            ASSERT(0 == ex.samples);
            ASSERT(0 == mp3dec_ex_read(&ex, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME));
            mp3dec_ex_close(&ex);
        }
        free(stream);
    }

    {
        /* Regression: a failing io callback in the first mp3dec_ex_seek() must not leave
           buffer_consumed != buffer_samples. mp3dec_ex_read_frame() only decodes a fresh frame
           while the counters are equal, so (size_t)(buffer_samples - buffer_consumed) becomes a
           huge count and the memcpy in mp3dec_ex_read() runs past dec->buffer. Sweep every io
           operation the seek can fail in. */
        int fail_at;
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        for (fail_at = 0; fail_at < 12; fail_at++)
        {
            size_t r;
            io_num = 0;
            ret = mp3dec_ex_open_cb(&dec, &io, MP3D_SEEK_TO_SAMPLE | MP3D_DO_NOT_SCAN);
            ASSERT(0 == ret);
            ASSERT(!dec.indexes_built); /* the seek below is the one that builds the index */
            io_num = 0;
            r = mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME);
            ASSERT(MINIMP3_MAX_SAMPLES_PER_FRAME == r);
            ASSERT(dec.buffer_consumed == dec.buffer_samples);
            io_num = 0;
            fail_io_num = fail_at;
            mp3dec_ex_seek(&dec, MINIMP3_MAX_SAMPLES_PER_FRAME*2);
            fail_io_num = -1;
            /* whatever the seek returned, the buffered audio must stay consistent */
            ASSERT(dec.buffer_consumed <= dec.buffer_samples);
            mp3dec_ex_read(&dec, pcm, MINIMP3_MAX_SAMPLES_PER_FRAME); /* must stay inside dec->buffer */
            mp3dec_ex_close(&dec);
        }
    }

    {
        /* Regression: every row of the mixed-block scalefactor band table must hold
           exactly the bands L3_read_side_info() reports, because L3_reorder() walks a
           row up to its terminating zero. The 8 kHz (MPEG-2.5) row carried 11 short
           bands instead of 10 and only 48 of the 72 lines the long blocks keep, so a
           mixed 8 kHz frame reordered 24 floats past the end of a channel array. The
           extra floats stay inside mp3dec_scratch_t (they land in the other channel's
           array, or in the scalefactors), which is why sanitizers do not report it,
           but they are read back into the reordered lines, so such frames also sound
           wrong. */
        static const uint8_t mpeg1_side[17] = { 0, 0, 0, 0, 0, 0, 0x1a, 0, 0, 0, 0, 0, 0, 0x03, 0x40, 0, 0 };
        static const uint8_t mpeg2_side[9]  = { 0, 0, 0, 0, 0, 0x01, 0xa0, 0, 0 };
        static const struct { uint8_t b1, b2; int mpeg1; unsigned hz; } g_mixed_rates[] = {
            { 0xfb, 0x10, 1, 44100 }, { 0xfb, 0x14, 1, 48000 }, { 0xfb, 0x18, 1, 32000 },
            { 0xf3, 0x10, 0, 22050 }, { 0xf3, 0x14, 0, 24000 }, { 0xf3, 0x18, 0, 16000 },
            { 0xe3, 0x10, 0, 11025 }, { 0xe3, 0x14, 0, 12000 }, { 0xe3, 0x18, 0,  8000 }
        };
        /* one 8 kHz mono frame to decode for real: 576/8*8 = 72 bytes at 8 kbps */
        static const uint8_t frame[72] = { 0xff, 0xe3, 0x18, 0xc0, 0, 0, 0, 0, 0, 0x01, 0xa0, 0, 0 };
        mp3dec_t d;
        mp3dec_frame_info_t finfo;
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        bs_t bs;
        L3_gr_info_t gr[2];
        int k, n, sum, lines;

        for (k = 0; k < (int)(sizeof(g_mixed_rates)/sizeof(g_mixed_rates[0])); k++)
        {
            uint8_t hdr[4];
            const uint8_t *side;
            hdr[0] = 0xff; hdr[1] = g_mixed_rates[k].b1;
            hdr[2] = g_mixed_rates[k].b2; hdr[3] = 0xc0; /* mono */
            ASSERT(g_mixed_rates[k].hz == hdr_sample_rate_hz(hdr));
            /* side info: short block with mixed_block_flag=1, no main data */
            side = g_mixed_rates[k].mpeg1 ? mpeg1_side : mpeg2_side;
            memset(gr, 0, sizeof(gr));
            bs_init(&bs, side, g_mixed_rates[k].mpeg1 ? (int)sizeof(mpeg1_side) : (int)sizeof(mpeg2_side));
            ASSERT(0 == L3_read_side_info(&bs, gr, hdr));
            ASSERT(SHORT_BLOCK_TYPE == gr[0].block_type && 0 != gr[0].mixed_block_flag);
            ASSERT((g_mixed_rates[k].mpeg1 ? 8 : 6) == gr[0].n_long_sfb && 30 == gr[0].n_short_sfb);
            for (n = 0; gr[0].sfbtab[n]; n++) {}
            ASSERT((int)gr[0].n_long_sfb + (int)gr[0].n_short_sfb == n); /* 8 kHz row had 39 */
            /* the long bands must cover exactly the lines L3_decode() leaves to them,
               and the walk L3_reorder() does must stop exactly at the last line */
            lines = (int)(2 << (HDR_GET_MY_SAMPLE_RATE(hdr) == 2))*18;
            for (n = 0, sum = 0; n < (int)gr[0].n_long_sfb; n++)
                sum += gr[0].sfbtab[n];
            ASSERT(lines == sum); /* 8 kHz row covered only 48 of the 72 lines */
            for (n = gr[0].n_long_sfb; gr[0].sfbtab[n]; n += 3)
                lines += 3*gr[0].sfbtab[n];
            ASSERT(576 == lines); /* 8 kHz row reached 600 */
        }

        ASSERT(576 == hdr_frame_samples(frame));
        ASSERT(2 == HDR_GET_MY_SAMPLE_RATE(frame)); /* the 8 kHz row of the tables */
        ASSERT((int)sizeof(frame) == hdr_frame_bytes(frame, 0) + hdr_padding(frame));
        mp3dec_init(&d);
        ASSERT(576 == mp3dec_decode_frame(&d, frame, (int)sizeof(frame), pcm, &finfo));
        ASSERT(1 == finfo.channels && 8000 == finfo.hz);
    }

    fclose((FILE*)io.read_data);
    printf("passed\n");
    return 0;
}

#ifdef LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size)
{
    decode_file(Data, Size, 0, 0, 0, 0);
    return 0;
}
#else

#if defined(__arm__) || defined(__aarch64__) || defined(__PPC__)
int main2(int argc, char *argv[]);
int main2(int argc, char *argv[])
#else
int main(int argc, char *argv[])
#endif
{
    int i, ref_size, do_self_test = 0;
    char *ref_file_name;
    char *output_file_name;
    char *input_file_name;
    FILE *file_out = NULL;
    FILE *file_ref;
    unsigned char *buf_ref;
#ifndef MINIMP3_NO_WAV
    char *ext;
#endif
    for(i = 1; i < argc; i++)
    {
        if (argv[i][0] != '-')
            break;
        switch (argv[i][1])
        {
        case 'm': i++; if (i < argc) mode = atoi(argv[i]); break;
        case 's': i++; if (i < argc) position = atoi(argv[i]); break;
        case 'p': i++; if (i < argc) portion  = atoi(argv[i]); break;
        case 'e': i++; if (i < argc) fail_io_num = atoi(argv[i]); break;
#ifdef MINIMP3_TEST
        case 'f': i++; if (i < argc) fail_malloc_num = atoi(argv[i]); break;
#endif
        case 'b': seek_to_byte = 1; break;
        case 't': do_self_test = 1; break;
        default:
            printf("error: unrecognized option\n");
            return 1;
        }
    }
    ref_file_name    = (argc > (i + 1)) ? argv[i + 1] : NULL;
    output_file_name = (argc > (i + 2)) ? argv[i + 2] : NULL;
    if (output_file_name)
    {
        file_out = fopen(output_file_name, "wb");
#ifndef MINIMP3_NO_WAV
        ext = strrchr(output_file_name, '.');
        if (ext && !strcasecmp(ext + 1, "wav"))
            wave_out = 1;
#endif
    }
    file_ref = ref_file_name ? fopen(ref_file_name, "rb") : NULL;
    buf_ref = preload(file_ref, &ref_size);
    if (file_ref)
        fclose(file_ref);
#ifdef __AFL_HAVE_MANUAL_CONTROL
    __AFL_INIT();
    while (__AFL_LOOP(1000)) {
#endif
    input_file_name  = (argc > i) ? argv[i] : NULL;
    if (!input_file_name)
    {
        printf("error: no file names given\n");
        return 1;
    }
    if (do_self_test)
        return self_test(input_file_name);
    decode_file(input_file_name, buf_ref, ref_size, file_out);
#ifdef __AFL_HAVE_MANUAL_CONTROL
    }
#endif
    if (buf_ref)
        free(buf_ref);
    if (file_out)
        fclose(file_out);
    return 0;
}

#if defined(__arm__) || defined(__aarch64__) || defined(__PPC__)
static const char *g_files[] = {
    "vectors/ILL2_center2.bit",
    "vectors/ILL2_dual.bit",
    "vectors/ILL2_dynx22.bit",
    "vectors/ILL2_dynx31.bit",
    "vectors/ILL2_dynx32.bit",
    "vectors/ILL2_ext_switching.bit",
    "vectors/ILL2_layer1.bit",
    "vectors/ILL2_layer3.bit",
    "vectors/ILL2_mono.bit",
    "vectors/ILL2_multilingual.bit",
    "vectors/ILL2_overalloc1.bit",
    "vectors/ILL2_overalloc2.bit",
    "vectors/ILL2_prediction.bit",
    "vectors/ILL2_samples.bit",
    "vectors/ILL2_scf63.bit",
    "vectors/ILL2_tca21.bit",
    "vectors/ILL2_tca30.bit",
    "vectors/ILL2_tca30_PC.bit",
    "vectors/ILL2_tca31_mtx0.bit",
    "vectors/ILL2_tca31_mtx2.bit",
    "vectors/ILL2_tca31_PC.bit",
    "vectors/ILL2_tca32_PC.bit",
    "vectors/ILL2_wrongcrc.bit",
    "vectors/ILL4_ext_id1.bit",
    "vectors/ILL4_sync.bit",
    "vectors/ILL4_wrongcrc.bit",
    "vectors/ILL4_wrong_length1.bit",
    "vectors/ILL4_wrong_length2.bit",
    "vectors/l1-fl1.bit",
    "vectors/l1-fl2.bit",
    "vectors/l1-fl3.bit",
    "vectors/l1-fl4.bit",
    "vectors/l1-fl5.bit",
    "vectors/l1-fl6.bit",
    "vectors/l1-fl7.bit",
    "vectors/l1-fl8.bit",
    "vectors/l2-fl10.bit",
    "vectors/l2-fl11.bit",
    "vectors/l2-fl12.bit",
    "vectors/l2-fl13.bit",
    "vectors/l2-fl14.bit",
    "vectors/l2-fl15.bit",
    "vectors/l2-fl16.bit",
    "vectors/l2-nonstandard-fl1_fl2_ff.bit",
    "vectors/l2-nonstandard-free_format.bit",
    "vectors/l2-nonstandard-test32-size.bit",
    "vectors/l2-test32.bit",
    "vectors/l3-compl.bit",
    "vectors/l3-he_32khz.bit",
    "vectors/l3-he_44khz.bit",
    "vectors/l3-he_48khz.bit",
    "vectors/l3-hecommon.bit",
    "vectors/l3-he_free.bit",
    "vectors/l3-he_mode.bit",
    "vectors/l3-nonstandard-big-iscf.bit",
    "vectors/l3-nonstandard-compl-sideinfo-bigvalues.bit",
    "vectors/l3-nonstandard-compl-sideinfo-blocktype.bit",
    "vectors/l3-nonstandard-compl-sideinfo-size.bit",
    "vectors/l3-nonstandard-sideinfo-size.bit",
    "vectors/l3-nonstandard-vbrtag-oob-read.bit",
    "vectors/l3-si.bit",
    "vectors/l3-si_block.bit",
    "vectors/l3-si_huff.bit",
    "vectors/l3-sin1k0db.bit",
    "vectors/l3-test45.bit",
    "vectors/l3-test46.bit",
    "vectors/M2L3_bitrate_16_all.bit",
    "vectors/M2L3_bitrate_22_all.bit",
    "vectors/M2L3_bitrate_24_all.bit",
    "vectors/M2L3_compl24.bit",
    "vectors/M2L3_noise.bit"
};
int main()
{
    size_t i;
    char buf[256];
    char *v[3];
    v[2] = buf;
    for (i = 0; i < sizeof(g_files)/sizeof(g_files[0]); i++)
    {
        int ret;
        const char *file = g_files[i];
        size_t len = strlen(file);
        strcpy(buf, file);
        buf[len - 3] = 'p';
        buf[len - 2] = 'c';
        buf[len - 1] = 'm';
        v[1] = (char*)file;
        printf("%s\n", file);
        ret = main2(3, v);
        if (ret)
            return ret;
    }
    return 0;
}
#endif
#endif
