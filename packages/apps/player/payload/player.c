/*  player.c -- NexOS media player (M-064)
 *
 *  WHAT IT PLAYS
 *  -------------
 *  NV2: a private container this repo defines in two places, on purpose --
 *  tools/media/make_demo_media.py writes it, this file reads it, and there
 *  is no third definition to drift.  Header (32 bytes) carries geometry,
 *  fps, frame count, the PCM size and the total QOI size; then a frame-size
 *  table, the QOI blobs, and the PCM track.
 *
 *  WHY QOI
 *  -------
 *  No libav, no libc, 698 KiB of SFS left.  A QOI decoder is ~80 lines of C
 *  with no tables, and flat-gradient animation lands at 1.3 KiB per 320x180
 *  frame -- which is what makes a 2.5 s clip fit in the space budget.
 *
 *  THE PACE
 *  --------
 *  NEX_SYS_AUDIO_PLAY blocks until the HD Audio ring drains the chunk (the
 *  kernel has no IRQ path, so hda64 polls LPIB).  Feeding exactly one frame
 *  interval per frame therefore paces the whole player: 4410 stereo frames
 *  = 100 ms = one 10 fps frame.  With no codec the call answers -ENODEV and
 *  the player falls back to counting scheduler ticks.
 *
 *  READING
 *  -------
 *  FS_OP READ moves at most 8 KiB per call (the kernel staging buffer), so
 *  everything goes through read_file(), which walks the file in 8 KiB
 *  chunks using the byte offset that M-064 added to the READ op.
 */
#include "nexgfx.h"
#include "nexui.h"
#include "nexfont_cjk.h"

/* ---- MP3 (M-065) ------------------------------------------------------
 * A 3-minute song is ~26 MiB of PCM, which no volume here can hold decoded,
 * so the MP3 has to be decoded WHERE IT PLAYS: this payload streams the
 * compressed file off the data volume through the 8 KiB READ window and
 * decodes it frame by frame with minimp3 (single header, public domain,
 * vendored next to this file).  The decode scratch buffer is function-local
 * static inside the header because the payload stack is one page.
 *
 * The environment is -ffreestanding -fno-builtin -nostdlib, so the four
 * libc calls minimp3 makes are provided below as plain loops.  They must
 * NOT be static: the linker resolves minimp3's calls to these exact names. */
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

void *memcpy(void *d, const void *s, unsigned long n){
    unsigned char *dd = (unsigned char*)d; const unsigned char *ss = s;
    while (n--) *dd++ = *ss++;
    return d;
}
void *memset(void *d, int c, unsigned long n){
    unsigned char *dd = (unsigned char*)d;
    while (n--) *dd++ = (unsigned char)c;
    return d;
}
void *memmove(void *d, const void *s, unsigned long n){
    unsigned char *dd = (unsigned char*)d; const unsigned char *ss = s;
    if (dd < ss){ while (n--) *dd++ = *ss++; }
    else { dd += n; ss += n; while (n--) *--dd = *--ss; }
    return d;
}
int memcmp(const void *a, const void *b, unsigned long n){
    const unsigned char *pa = a, *pb = b;
    for (; n; n--, pa++, pb++)
        if (*pa != *pb) return *pa < *pb ? -1 : 1;
    return 0;
}

/* nexgfx.h carries i64/u64 only; the container fields are 32/16-bit. */
typedef unsigned int   u32;
typedef unsigned short u16;

#define W_W 520
#define W_H 360

#define VX 100
#define VY 46
#define VW 320
#define VH 180

#define ID_PLAY   1
#define ID_RESTART 2

static unsigned frame[W_H][W_W];
static Gfx      g = { (unsigned*)frame, W_W, W_H };
static UiInput  ui;
static i64      pwin = 0;

/* ---- the media library ----------------------------------------------
 * The player scans the ROOT of every mounted volume (FAT32 first: that is
 * where the user drops a song, then MKFS, then SFS) and collects everything
 * that ends in .nv2 or .mp3.  The largest entry opens first -- on a media
 * disk holding both the repo's test sample and a real song, the song is
 * the one the user wants -- and TAB cycles through the rest. */
enum { MK_NONE = 0, MK_NV2, MK_MP3 };
typedef struct {
    int      vol;
    char     name[24];
    int      kind;
    unsigned size;
} MediaItem;
#define MEDIA_MAX 8
static MediaItem media[MEDIA_MAX];
static int       media_n = 0;
static int       media_cur = -1;
static int       media_vol = 0;            /* volume the current clip reads from */

/* ---- the clip (NV2) -------------------------------------------------- */
static char      clip_name[40];
static int       clip_ok = 0;
static int       clip_kind = MK_NONE;
static int       vw, vh, vfps, nframes, pcm_bytes, frame_bytes;
static int       data_off, pcm_off;
static unsigned  fsz[160];
static unsigned char qoi[8192];
static unsigned char rgb[VW * VH * 3];

/* ---- MP3 stream state ------------------------------------------------ */
static mp3dec_t        dec;
static unsigned char   mp3_in[16384];      /* contiguous decode window */
static int             in_len, in_pos;     /* bytes buffered / consumed */
static unsigned        file_off;           /* next offset to read from the volume */
static unsigned        media_size;         /* compressed size of the current file */
static unsigned        frames_done;        /* stereo frames the ring accepted */
static unsigned        frames_total;       /* estimate, from the first frame's bitrate */
static int             mp3_hz = 0, mp3_ch = 0, mp3_kbps = 0;
static unsigned        media_secs = 0;     /* duration estimate, whole seconds */
static short           mp3_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];

/* One push carries AUDIO_PUSH_FRAMES video frames of PCM.  The desktop
 * compositor costs ~200 ms a frame here (measured, see gui_legacy), so the
 * player is only sliced 3-4 times a second; a single 100 ms slice per push
 * would therefore deliver ~40% of real time and the sound would stutter.
 * Three frames (300 ms) of PCM per push keeps the codec fed continuously and
 * the picture advances to the last frame that push covers. */
#define AUDIO_PUSH_FRAMES 3
static short     pcmbuf[4410 * 2 * AUDIO_PUSH_FRAMES];
static int       pcm_frames = 0;      /* stereo frames currently in pcmbuf */
static int       pcm_ready_for = -1;  /* video frame the buffer holds, -1 = none */

static int audio_state = -1;   /* -1 not probed, 1 codec, 0 none */
static int playing = 0;
static int cur = 0;
static int frame_shown = -1;
static int tick_wait = 0;
static int err_code = 0;

static u32 le32(const unsigned char* p){
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* log helpers: the acceptance test greps these lines, so they carry the
 * numbers on ONE line like the file manager's log_two() -- a split
 * "fps=10" / "frames=25" pair reads like two unrelated events. */
static void log_num(const char* tag, int v){
    char b[16];
    char* e = gfx_dec(b + sizeof(b), (unsigned)(v < 0 ? -v : v));
    put(tag);
    if (v < 0) put("-");
    put(e); put("\n");
}
static void log_two(const char* t1, int a, const char* t2, int b){
    char b1[16], b2[16];
    char* e1 = gfx_dec(b1 + sizeof(b1), (unsigned)(a < 0 ? -a : a));
    char* e2 = gfx_dec(b2 + sizeof(b2), (unsigned)(b < 0 ? -b : b));
    put(t1);
    if (a < 0) put("-");
    put(e1);
    put(t2);
    if (b < 0) put("-");
    put(e2);
    put("\n");
}
static u16 le16(const unsigned char* p){
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

/* read `len` bytes at byte offset `off`, walking the 8 KiB READ cap */
static int read_file(int off, void* dst, int len){
    unsigned char* d = (unsigned char*)dst;
    int got = 0;
    while (got < len){
        int chunk = len - got;
        if (chunk > 8192) chunk = 8192;
        int r = fs_read_off(media_vol, clip_name, off + got, d + got, chunk);
        if (r <= 0) return got > 0 ? got : r;
        got += r;
        if (r < chunk) break;                 /* short read = end of file */
    }
    return got;
}

/* The FAT32 reader hands out 8.3 SHORT names in UPPER CASE ("SONG.MP3"),
 * so the suffix test must be case-insensitive or the whole media library
 * is invisible. */
static int str_ends_with_nv2(const char* s){
    int n = ui_text_len(s);
    if (n < 4) return 0;
    char a = s[n - 3] | 0x20, b = s[n - 2] | 0x20, c = s[n - 1] | 0x20;
    return s[n - 4] == '.' && a == 'n' && b == 'v' && c == '2';
}

static int str_ends_with_mp3(const char* s){
    int n = ui_text_len(s);
    if (n < 4) return 0;
    char a = s[n - 3] | 0x20, b = s[n - 2] | 0x20, c = s[n - 1] | 0x20;
    return s[n - 4] == '.' && a == 'm' && b == 'p' && c == '3';
}

static void copy_name(const char* s){
    int i = 0;
    for (; s[i] && i < (int)sizeof(clip_name) - 1; i++) clip_name[i] = s[i];
    clip_name[i] = 0;
}

/* Collect playable entries from every mounted volume.  FAT32 first (that is
 * the "media disk"), then MKFS, then SFS -- within a volume, LIST order. */
static void scan_media(void){
    static const int vols[3] = { NEX_FSV_FAT32, NEX_FSV_MKFS, NEX_FSV_SFS };
    media_n = 0;
    media_cur = -1;
    for (int v = 0; v < 3; v++){
        NexFileInfo info[64];
        int n = fs_list_at(vols[v], "/", info, 64);
        if (n <= 0) continue;
        for (int i = 0; i < n && media_n < MEDIA_MAX; i++){
            if (info[i].flags & NEX_FILEF_DIR) continue;
            int kind = MK_NONE;
            if (str_ends_with_nv2(info[i].name)) kind = MK_NV2;
            else if (str_ends_with_mp3(info[i].name)) kind = MK_MP3;
            if (kind == MK_NONE) continue;
            media[media_n].vol  = vols[v];
            media[media_n].kind = kind;
            media[media_n].size = info[i].size;
            int j = 0;
            for (; info[i].name[j] && j < 23; j++) media[media_n].name[j] = info[i].name[j];
            media[media_n].name[j] = 0;
            media_n++;
        }
    }
    /* The largest entry is the one a human put there on purpose. */
    if (media_n > 0){
        media_cur = 0;
        for (int i = 1; i < media_n; i++)
            if (media[i].size > media[media_cur].size) media_cur = i;
    }
}

/* Find the first .nv2 on the current volume and read enough of it to play. */
static int load_nv2(void){

    unsigned char h[32];
    int got = read_file(0, h, 32);
    if (got != 32) return -3;
    if (!(h[0] == 'N' && h[1] == 'V' && h[2] == '2' && h[3] == 0)) return -4;

    vw          = (int)le16(h + 4);
    vh          = (int)le16(h + 6);
    vfps        = (int)le16(h + 8);
    nframes     = (int)le16(h + 10);
    pcm_bytes   = (int)le32(h + 12);
    frame_bytes = (int)le32(h + 16);
    if (vw <= 0 || vh <= 0 || vw > VW || vh > VH) return -5;
    if (nframes <= 0 || nframes > (int)(sizeof(fsz)/sizeof(fsz[0]))) return -6;

    data_off = 32 + nframes * 4;
    pcm_off  = data_off + frame_bytes;

    unsigned char ft[160 * 4];
    got = read_file(32, ft, nframes * 4);
    if (got != nframes * 4) return -7;
    for (int i = 0; i < nframes; i++)
        fsz[i] = le32(ft + i * 4);

    clip_ok = 1;
    clip_kind = MK_NV2;
    put("[PLAYER] clip "); put(clip_name);
    log_two(" w=", vw, " h=", vh);
    log_two(" fps=", vfps, " frames=", nframes);
    log_two(" pcm=", pcm_bytes, " qoi=", frame_bytes);
    /* the frame table is the one structure both sides must agree on: print
     * the first two entries and the derived offsets, so a decode failure can
     * be told apart from a table that was read at the wrong byte. */
    log_two("[PLAYER] fsz0=", (int)fsz[0], " fsz1=",
            nframes > 1 ? (int)fsz[1] : -1);
    log_two("[PLAYER] data_off=", data_off, " pcm_off=", pcm_off);
    return 0;
}

/* ---- MP3 streaming (minimp3) ----------------------------------------- *
 * The file never fits in memory as PCM, and the kernel hands out 8 KiB per
 * READ, so the compressed stream flows through mp3_in[]: refill from the
 * volume whenever the window gets thin, decode one frame per call (minimp3
 * tells us how many bytes it consumed via info.frame_bytes), accumulate the
 * stereo samples in pcmbuf and push them to the codec in 4410-frame (100 ms)
 * chunks -- the same chunk size the NV2 path uses, so the kernel's
 * re-programming-per-chunk HDA code is exercised at the same rate. */

static int mp3_acc = 0;               /* stereo frames sitting in pcmbuf */
static int mp3_probe_done = 0;        /* one-shot PCM level diagnostic printed */
static int mp3_probe_peak = 0, mp3_probe_frames = 0;

static void mp3_fill(void){
    while (in_len - in_pos < 8192 && file_off < media_size){
        int space = (int)sizeof(mp3_in) - in_len;
        if (space <= 0) break;
        int want = space > 8192 ? 8192 : space;
        int got = read_file((int)file_off, mp3_in + in_len, want);
        if (got <= 0) break;
        in_len += got;
        file_off += (unsigned)got;
        if (got < want) break;        /* short read = end of file */
    }
}

/* Drain pcmbuf into the codec in <=4410-frame chunks (partial pushes are
 * allowed -- the kernel programs one HDA buffer per accepted call).  Returns
 * frames the ring accepted; the refused tail stays at the front of pcmbuf. */
static int mp3_push_acc(void){
    int consumed = 0, accepted = 0;
    while (mp3_acc - consumed > 0){
        int n = mp3_acc - consumed;
        if (n > 4410) n = 4410;
        int rc = audio_play(pcmbuf + consumed * 2, n);
        if (rc == -11) break;                 /* ring full -- retry next slice */
        if (rc < 0){
            put("[PLAYER] audio unavailable rc="); log_num("", rc);
            audio_state = 0;
            break;
        }
        consumed += rc;
        accepted += rc;
        if (rc < n) break;
    }
    if (consumed > 0){
        int rest = mp3_acc - consumed;
        if (rest > 0)
            memmove(pcmbuf, pcmbuf + consumed * 2,
                    (unsigned)rest * 2 * sizeof(short));
        mp3_acc = rest;
        frames_done += (unsigned)accepted;
        if (accepted > 0 && audio_state <= 0) audio_state = 1;
    }
    return accepted;
}

static void mp3_restart(void){
    mp3dec_init(&dec);
    in_len = in_pos = 0;
    file_off = 0;
    frames_done = 0;
    mp3_acc = 0;
    mp3_hz = 0; mp3_ch = 0; mp3_kbps = 0;
    media_secs = 0;
    frames_total = 0;
}

/* Jump ~5 s forward.  minimp3 re-syncs by scanning for the next frame
 * header, so a mid-stream entry point is safe; the decoder state has to be
 * rebuilt because the bit reservoir references data we are about to drop. */
static void mp3_seek_ahead(void){
    unsigned target = frames_done + 44100 * 5;
    unsigned bps = mp3_kbps ? (unsigned)mp3_kbps * 1000u / 8u : 16000u;
    unsigned off = target / 44100u * bps;
    if (off > media_size) off = media_size;
    file_off = off;
    in_len = in_pos = 0;
    mp3_acc = 0;
    frames_done = target;
    mp3dec_init(&dec);
    mp3_hz = 0; mp3_ch = 0; mp3_kbps = 0;
    media_secs = 0;
    log_two("[PLAYER] seek to frame=", (int)target, " off=", (int)off);
}

static int mp3_open(void){
    mp3_restart();
    media_size = media[media_cur].size;
    /* First-frame probe: minimp3 skips the ID3 tag itself while hunting for
     * the first header, so "start decoding at byte 0" is correct here. */
    mp3_fill();
    mp3dec_frame_info_t info;
    int ns = mp3dec_decode_frame(&dec, mp3_in, in_len, mp3_pcm, &info);
    if (info.frame_bytes > 0){
        in_pos += info.frame_bytes;
        if (ns > 0){
            mp3_hz = info.hz; mp3_ch = info.channels; mp3_kbps = info.bitrate_kbps;
            media_secs = (unsigned)((unsigned long long)media_size * 8u /
                                    ((unsigned)mp3_kbps * 1000u));
            frames_total = media_secs * 44100u;
        }
    }
    clip_ok = 1;
    clip_kind = MK_MP3;
    put("[PLAYER] clip "); put(clip_name);
    log_two(" bytes=", (int)media_size, " hz=", mp3_hz);
    log_two(" ch=", mp3_ch, " kbps=", mp3_kbps);
    log_two(" secs=", (int)media_secs, " probe_ns=", ns);
    return 0;
}

/* One slice of MP3 playback.  Decode a bounded number of frames so a slice
 * stays short, stop as soon as the ring is full, and keep the decode window
 * compacted so the reservoir bytes always sit at mp3_in[0]. */
static void mp3_decode_tick(void){
    if (!playing || !clip_ok || clip_kind != MK_MP3) return;
    mp3dec_frame_info_t info;
    /* PUSH FIRST.  push used to live only inside the decode loop: once the
     * accumulator filled up while the ring was busy, the guard below stopped
     * decoding and the kernel never saw another audio_play attempt -- so its
     * liveness guard (40 stalls => replace buffer) never fired and playback
     * deadlocked forever.  Found on QEMU hda-output, whose DMA does not
     * advance after the boot self-test chunk. */
    if (mp3_acc > 0) mp3_push_acc();
    mp3_fill();

    int guard = 16;                        /* frames this slice may decode */
    while (guard-- > 0){
        /* pcmbuf holds 13230 stereo frames and one frame decodes at most
         * 1152; decoding past that would overflow the accumulator. */
        if (mp3_acc > (int)(sizeof(pcmbuf) / sizeof(pcmbuf[0]) / 2) - 1152)
            break;
        int avail = in_len - in_pos;
        int eof = (file_off >= media_size);
        if (eof && avail < 4){
            /* the whole compressed stream is consumed: flush the tail and
             * loop back to the start of the track */
            if (mp3_acc > 0) mp3_push_acc();
            mp3_restart();
            mp3_fill();
            continue;
        }
        if (avail < 16 && !eof) return;    /* refill happens next slice */
        int ns = mp3dec_decode_frame(&dec, mp3_in + in_pos, avail, mp3_pcm, &info);
        int fb = info.frame_bytes;
        if (fb <= 0){                      /* garbage / need more bytes */
            if (eof) { in_pos = in_len; continue; }
            in_pos += 1;
            continue;
        }
        in_pos += fb;
        if (ns > 0){
            if (mp3_hz == 0){
                mp3_hz = info.hz; mp3_ch = info.channels; mp3_kbps = info.bitrate_kbps;
                media_secs = (unsigned)((unsigned long long)media_size * 8u /
                                        ((unsigned)(mp3_kbps ? mp3_kbps : 128) * 1000u));
                frames_total = media_secs * 44100u;
                log_two("[PLAYER] mp3 hz=", mp3_hz, " ch=", mp3_ch);
                log_two(" kbps=", mp3_kbps, " secs=", (int)media_secs);
                if (mp3_hz != 44100)
                    put("[PLAYER] WARN sample rate differs from the 44.1k codec\n");
            }
            /* deinterleave->accumulate, mono duplicated to stereo */
            if (mp3_ch == 1){
                for (int i = 0; i < ns; i++){
                    pcmbuf[(mp3_acc + i) * 2]     = mp3_pcm[i];
                    pcmbuf[(mp3_acc + i) * 2 + 1] = mp3_pcm[i];
                }
            } else {
                for (int i = 0; i < ns * 2; i++)
                    pcmbuf[mp3_acc * 2 + i] = mp3_pcm[i];
            }
            /* one-shot PCM level probe: accumulate the peak across the first
             * 24 decoded frames (the first MPEG frame is often silence due to
             * bit-reservoir priming, so a single-frame probe gives a false 0). */
            if (!mp3_probe_done && ns > 0){
                for (int i = 0; i < ns * 2; i++){
                    int v = mp3_pcm[i]; if (v < 0) v = -v; if (v > mp3_probe_peak) mp3_probe_peak = v;
                }
                if (++mp3_probe_frames >= 24){
                    put("[PLAYER] PCM probe peak="); log_num("", mp3_probe_peak);
                    put(" frames="); log_num("", mp3_probe_frames);
                    put(" ns="); log_num("", ns);
                    put(" ch="); log_num("", info.channels); put("\n");
                    mp3_probe_done = 1;
                }
            }
            mp3_acc += ns;
            if (mp3_acc >= 4410 && mp3_push_acc() == 0) break;   /* ring full */
        }
    }
    if (in_pos > 0){
        memmove(mp3_in, mp3_in + in_pos, (unsigned)(in_len - in_pos));
        in_len -= in_pos;
        in_pos = 0;
    }
}

/* Open whichever entry the scan picked.  Resets every per-clip variable so a
 * TAB switch cannot inherit the previous clip's offsets or decoder state. */
static int load_media(void){
    if (media_cur < 0 || media_cur >= media_n) return -1;
    MediaItem* m = &media[media_cur];
    media_vol = m->vol;
    copy_name(m->name);
    clip_ok = 0;
    clip_kind = MK_NONE;
    playing = 0;
    frame_shown = -1;
    cur = 0;
    pcm_frames = 0;
    pcm_ready_for = -1;
    mp3_acc = 0;
    in_len = in_pos = 0;
    file_off = 0;
    frames_done = 0;
    media_size = m->size;
    mp3_hz = 0; mp3_ch = 0; mp3_kbps = 0;
    media_secs = 0;
    frames_total = 0;
    int rc = (m->kind == MK_MP3) ? mp3_open() : load_nv2();
    if (rc != 0){
        put("[PLAYER] load rc="); log_num("", rc);
        clip_ok = 0;
        clip_kind = MK_NONE;
    }
    return rc;
}

/* ---- QOI decode (spec ops: RUN / INDEX / DIFF / LUMA / RGB / RGBA) --- */
static int qoi_decode(const unsigned char* src, int len,
                      unsigned char* dst, int* ow, int* oh){
    if (len < 22) return -1;
    if (!(src[0] == 'q' && src[1] == 'o' && src[2] == 'i' && src[3] == 'f'))
        return -2;
    int w = (int)(((u32)src[4] << 24) | ((u32)src[5] << 16) |
                  ((u32)src[6] << 8) | (u32)src[7]);
    int h = (int)(((u32)src[8] << 24) | ((u32)src[9] << 16) |
                  ((u32)src[10] << 8) | (u32)src[11]);
    if (w <= 0 || h <= 0) return -3;
    *ow = w; *oh = h;

    unsigned char idx[64 * 4];
    for (int i = 0; i < 64 * 4; i++) idx[i] = 0;

    int r = 0, gg = 0, b = 0, a = 255;
    int p = 14, run = 0;
    int npix = w * h;
    for (int i = 0; i < npix; i++){
        if (run > 0){
            run--;
        } else {
            if (p >= len) return -4;
            unsigned char b1 = src[p++];
            if (b1 == 0xFE){
                if (p + 3 > len) return -4;
                r = src[p++]; gg = src[p++]; b = src[p++];
            } else if (b1 == 0xFF){
                if (p + 4 > len) return -4;
                r = src[p++]; gg = src[p++]; b = src[p++]; a = src[p++];
            } else if ((b1 & 0xC0) == 0x00){
                int k = (int)b1 * 4;
                r = idx[k]; gg = idx[k + 1]; b = idx[k + 2]; a = idx[k + 3];
            } else if ((b1 & 0xC0) == 0x40){
                r += ((b1 >> 4) & 3) - 2;
                gg += ((b1 >> 2) & 3) - 2;
                b += (b1 & 3) - 2;
            } else if ((b1 & 0xC0) == 0x80){
                if (p >= len) return -4;
                int b2 = src[p++];
                int dg = (int)(b1 & 0x3F) - 32;
                r += dg + ((b2 >> 4) & 0xF) - 8;
                gg += dg;
                b += dg + (b2 & 0xF) - 8;
            } else {
                run = (int)(b1 & 0x3F);
            }
            /* index update uses the CURRENT pixel (QOI spec 4.3) */
            int hi = ((r * 3 + gg * 5 + b * 7 + a * 11) & 63) * 4;
            idx[hi] = (unsigned char)r;
            idx[hi + 1] = (unsigned char)gg;
            idx[hi + 2] = (unsigned char)b;
            idx[hi + 3] = (unsigned char)a;
        }
        dst[i * 3]     = (unsigned char)r;
        dst[i * 3 + 1] = (unsigned char)gg;
        dst[i * 3 + 2] = (unsigned char)b;
    }
    return 0;
}

static int show_frame(int i){
    if (!clip_ok || i < 0 || i >= nframes) return -1;
    int off = data_off;
    for (int k = 0; k < i; k++) off += (int)fsz[k];
    if ((int)fsz[i] > (int)sizeof(qoi)) return -2;
    int got = read_file(off, qoi, (int)fsz[i]);
    if (got <= 0) return -3;
    if (got != (int)fsz[i]){
        log_two("[PLAYER] short read off=", off, " got=", got);
        return -3;
    }
    int w2 = 0, h2 = 0;
    int rc = qoi_decode(qoi, got, rgb, &w2, &h2);
    if (rc != 0){
        log_two("[PLAYER] qoi fail rc=", rc, " len=", got);
        return -4;
    }
    if (w2 != vw || h2 != vh) return -5;

    for (int y = 0; y < vh; y++){
        unsigned* row = g.px + (unsigned)(VY + y) * W_W + VX;
        const unsigned char* s = rgb + y * vw * 3;
        for (int x = 0; x < vw; x++){
            row[x] = ((unsigned)s[0] << 16) | ((unsigned)s[1] << 8) | s[2];
            s += 3;
        }
    }
    frame_shown = i;
    return 0;
}

/* Load `count` video frames' worth of PCM starting at video frame `base`.
 * 0 on success.  Wraps at the end of the clip, so it can be called with the
 * last frame of a loop. */
static int load_pcm(int base, int count){
    if (audio_state == 0 || pcm_bytes <= 0 || nframes <= 0) return -1;
    int per = pcm_bytes / nframes;             /* bytes per video frame */
    if (per <= 0) return -1;
    if (count < 1) count = 1;
    if (count * (per / 4) > (int)(sizeof(pcmbuf) / sizeof(pcmbuf[0]))) return -1;
    int total = 0;
    for (int k = 0; k < count; k++){
        int fr = (base + k) % nframes;
        int off = pcm_off + fr * per;
        if (read_file(off, (unsigned char*)pcmbuf + k * per, per) != per) return -1;
        total += per;
    }
    pcm_frames = total / 4;                    /* 2 ch * 2 bytes */
    return (pcm_frames > 0 && pcm_frames <= 16384) ? 0 : -1;
}

/* Hand the loaded slice to the codec.
 *   > 0 accepted, 0 ring busy (retry later), < 0 no device. */
static int push_pcm(void){
    int rc = audio_play(pcmbuf, pcm_frames);
    if (rc == -11) return 0;                   /* EAGAIN: ring full, not fatal */
    if (rc < 0){
        put("[PLAYER] audio unavailable rc="); log_num("", rc);
        audio_state = 0;
        return -1;
    }
    return rc;
}

/* ---- drawing -------------------------------------------------------- */
static void fmt_mmss(char* b, unsigned frames){
    unsigned s = frames / 44100u;
    b[0] = (char)('0' + s / 600 % 10);
    b[1] = (char)('0' + s / 60 % 10);
    b[2] = ':';
    b[3] = (char)('0' + s % 60 / 10);
    b[4] = (char)('0' + s % 60);
    b[5] = 0;
}

static void paint_chrome(void){
    gfx_fill(&g, 0, 0, W_W, W_H, 0x11161E);

    /* info strip: [n/N] name -- TAB walks the library */
    gfx_fill(&g, 0, 0, W_W, 26, 0x1A2330);
    if (media_n <= 0){
        gfx_text_u(&g, 10, 5, "没有找到可播放的媒体", 0xE8EEF6);
    } else {
        char tag[8];
        tag[0] = '[';
        tag[1] = (char)('0' + media_cur + 1);
        tag[2] = '/';
        tag[3] = (char)('0' + media_n);
        tag[4] = ']';
        tag[5] = ' ';
        tag[6] = 0;
        gfx_text_u(&g, 10, 5, tag, 0x5AC8FF);
        gfx_text_u(&g, 52, 5, clip_name, 0xE8EEF6);
    }

    /* video plate + border */
    gfx_fill(&g, VX - 2, VY - 2, VW + 4, VH + 4, 0x000000);
    gfx_fill(&g, VX - 1, VY - 1, VW + 2, VH + 2, 0x2A3648);

    /* progress + controls */
    gfx_fill(&g, VX, VY + VH + 12, VW, 8, 0x1A2330);

    if (!clip_ok){
        gfx_text_u(&g, VX + 20, VY + 70, "没有可播放的媒体文件", 0xC05050);
        gfx_text_u12(&g, VX + 20, VY + 96, "把 .mp3 或 .nv2 放进数据盘的 FAT32 卷", 0x8090A0);
    }
}

static void paint_progress(void){
    int pct = 0;
    if (clip_kind == MK_MP3){
        if (frames_total > 0) pct = (int)(frames_done * 100u / frames_total);
    } else if (nframes > 0){
        pct = (frame_shown + 1) * 100 / nframes;
    }
    gfx_fill(&g, VX, VY + VH + 12, VW, 8, 0x1A2330);
    int w = VW * pct / 100;
    if (w > 0) gfx_fill(&g, VX, VY + VH + 12, w, 8, 0x5AC8FF);
}

static void paint_status(void){
    char b[8];
    gfx_fill(&g, 10, 300, W_W - 20, 46, 0x1A2330);

    int y = 306;
    gfx_text_u12(&g, 16, y, playing ? "正在播放" : "已暂停", 0x8FD6A0);
    y += 18;
    if (clip_ok && clip_kind == MK_MP3){
        /* 01:23 / 02:32 -- the ring's accept count IS media time */
        char t1[8], t2[8];
        fmt_mmss(t1, frames_done);
        fmt_mmss(t2, frames_total);
        gfx_text_u12(&g, 16, y, t1, 0xE8EEF6);
        gfx_text_u12(&g, 52, y, " / ", 0x8090A0);
        gfx_text_u12(&g, 70, y, t2, 0x8090A0);
        if (mp3_hz != 44100 && mp3_hz != 0)
            gfx_text_u12(&g, 120, y, "非44.1k", 0xC08040);
    } else if (clip_ok){
        b[0] = '0' + (frame_shown + 1) / 10 % 10;
        b[1] = '0' + (frame_shown + 1) % 10;
        b[2] = 0;
        gfx_text_u12(&g, 16, y, "帧 ", 0x8090A0);
        gfx_text_u12(&g, 40, y, b, 0xE8EEF6);
        gfx_text_u12(&g, 70, y, " / ", 0x8090A0);
        b[0] = '0' + nframes / 10 % 10; b[1] = '0' + nframes % 10; b[2] = 0;
        gfx_text_u12(&g, 90, y, b, 0xE8EEF6);
    }
    gfx_text_u12(&g, 200, y,
                 audio_state > 0 ? "音频 已就绪" :
                 audio_state == 0 ? "音频 无设备" : "音频 检测中",
                 audio_state > 0 ? 0x8FD6A0 : 0xC08040);
}

static int commit_rect(int x, int y, int w, int h){
    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, pwin, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0) return (int)r;
    return (int)sys3(NEX_SYS_SURFACE_COMMIT, pwin, packed_xywh(x, y, w, h), 0);
}

static int commit_all(void){
    i64 r = sys3(NEX_SYS_SURFACE_ATTACH, pwin, (i64)frame,
                 (i64)((unsigned)W_H << 16 | (unsigned)W_W));
    if (r != 0) return (int)r;
    for (int y = 0; y < W_H; y += 40){
        int h = (W_H - y < 40) ? (W_H - y) : 40;
        r = sys3(NEX_SYS_SURFACE_COMMIT, pwin, packed_xywh(0, y, W_W, h), 0);
        if (r != 0) return (int)r;
    }
    return 0;
}

static void commit_video(void){
    // ONE rect for everything that changes per frame.  Four small commits
    // (video, progress, buttons, status) meant four damage rects and four
    // separate presents per frame, and the present path costs ~1 ms per rect
    // on top of the pixels -- measurable on a compositor that flips the
    // screen region by region.  Their union is 324x302 px, comfortably
    // smaller than the window.
    commit_rect(VX - 2, VY - 2, VW + 4, 346 - (VY - 2));
}

/* ---- interaction ---------------------------------------------------- */
/* The buttons belong to the FRAME, not to an input event.
 *
 * They used to be painted from the mouse handler, so a window that had never
 * been under the pointer showed no buttons at all -- the acceptance screenshot
 * caught exactly that: an empty band between the progress bar and the status
 * strip.  Painting and hit-testing in the same place is still correct because
 * ui_begin() clears down/up at the top of every tick. */
static void paint_buttons(void){
    if (!clip_ok) return;
    if (ui_button(&g, &ui, ID_PLAY, VX, 268, 96, 26,
                  playing ? "暂停" : "播放")){
        playing = !playing;
        tick_wait = 0;
        frame_hold(playing);
    }
    if (ui_button(&g, &ui, ID_RESTART, VX + 104, 268, 96, 26, "重播")){
        cur = 0;
        show_frame(0);
        playing = 1;
        frame_hold(1);
    }
}

static void key(char c){
    if (c == ' '){ playing = !playing; tick_wait = 0;
        frame_hold(playing);            /* idle desktop ticks us only 2x/s */
        return; }
    if (c == '\t'){                     /* next entry in the media library */
        if (media_n > 1){
            media_cur = (media_cur + 1) % media_n;
            int rc = load_media();
            paint_chrome();
            if (rc == 0){
                /* songs keep playing across a switch; a video stays paused */
                if (clip_kind == MK_MP3){ playing = 1; frame_hold(1); }
                else show_frame(0);
            }
            paint_progress();
            paint_status();
            commit_video();
        }
        return; }
    if (c == 'n' || c == 'N'){
        if (clip_kind == MK_MP3) mp3_seek_ahead();
        else show_frame((frame_shown + 1) % (nframes ? nframes : 1));
        return; }
    if (c == 'r' || c == 'R'){
        if (clip_kind == MK_MP3){ mp3_restart(); playing = 1; tick_wait = 0; frame_hold(1); }
        else { cur = 0; show_frame(0); }
        return; }
    if (c == 'q' || c == 'Q'){ frame_hold(0); proc_exit(0); return; }
}

static void drain(void){
    NexEv ev[8];
    int n = (int)sys3(NEX_SYS_EV_POLL, (i64)ev, 8, 0);
    for (int i = 0; i < n && i < 8; i++){
        ui_feed(&ui, &ev[i]);
        if (ev[i].type == NEX_EV_KEY_DOWN) key((char)ev[i].a);
    }
}

int player_main(void){
    unsigned ticks = 0;
    int sched = proc_scheduled(&ticks);

    if (!sched){
        put("PLAYER_RING3_WIN nexos.app.player\n");
        playing = 0; frame_shown = 0; tick_wait = 0;
        ui_input_init(&ui);
        pwin = sys3(NEX_SYS_WIN_CREATE, (i64)"媒体播放器",
                    (i64)((W_H << 16) | W_W), 0);
        if (pwin <= 0){ put("PLAYER_WIN_FAIL\n"); return 88; }
        scan_media();
        err_code = load_media();
        audio_state = -1;                /* the first real feed decides */
        if (err_code == 0 && clip_kind == MK_MP3){
            /* a song you dropped on the media disk starts playing at once */
            playing = 1;
            frame_hold(1);
        }
        paint_chrome();
        if (clip_ok) show_frame(0);
        paint_buttons();
        paint_progress();
        paint_status();
        if (commit_all() != 0){ put("PLAYER_COMMIT_FAIL\n"); return 89; }
        put("PLAYER_READY\n");
        return 87;
    }

    if (ticks == 0){
        put("PLAYER_RING3_WIN nexos.app.player\n");
        /* FIRST TICK ONLY.  player_main() is re-entered on every scheduler
         * slice, so state initialised above this branch would be wiped every
         * ~16 ms -- measured: the frame index and the playing flag were reset
         * to 0 on every tick, so playback advanced exactly one frame and
         * stopped.  Everything that must survive a slice lives here. */
        playing = 0;
        frame_shown = 0;
        tick_wait = 0;
        ui_input_init(&ui);
        pwin = sys3(NEX_SYS_WIN_CREATE, (i64)"媒体播放器",
                    (i64)((W_H << 16) | W_W), 0);
        if (pwin <= 0){ put("PLAYER_WIN_FAIL\n"); proc_exit(88); }
        scan_media();
        err_code = load_media();
        audio_state = 1;                 /* proven by the first feed */
        if (err_code == 0 && clip_kind == MK_MP3){
            playing = 1;
            frame_hold(1);
        }
        paint_chrome();
        if (clip_ok) show_frame(0);
        paint_buttons();
        paint_progress();
        paint_status();
        commit_all();
        put("PLAYER_READY\n");
        return 0;
    }

    ui_begin(&ui);          /* clear the previous tick's down/up edges */
    drain();

    if (clip_kind == MK_MP3){
        // MP3: the DECODER drives everything.  Each slice refills the
        // compressed stream window, decodes a bounded number of frames and
        // pushes the PCM; the codec ring's accept count is media time.
        mp3_decode_tick();
        paint_buttons();
        paint_progress();
        paint_status();
        commit_video();
        return 0;
    }

    if (playing && clip_ok && nframes > 0){
        // AUDIO CLOCK DRIVES THE PICTURE.
        //
        // The codec consumes 44.1 kHz in real time, so "how many chunks the
        // ring accepted" IS elapsed media time -- no wall clock needed (the
        // kernel only exposes a 1 s RTC).  Push as much as the ring takes and
        // show exactly the frames whose PCM went in, which keeps A/V locked
        // together no matter how often the scheduler slices this process.
        if (audio_state > 0){
            int nxt = (frame_shown + 1) % nframes;
            /* Load the PCM only after a push lands: retrying the read just to
             * be told "codec busy" wasted three FS syscalls and 53 KiB of
             * copying per slice. */
            if (pcm_ready_for != nxt && load_pcm(nxt, AUDIO_PUSH_FRAMES) != 0)
                pcm_ready_for = -1;
            else
                pcm_ready_for = nxt;
            if (pcm_ready_for == nxt && push_pcm() > 0){
                pcm_ready_for = -1;
                int shown = nxt;
                for (int k = 1; k < AUDIO_PUSH_FRAMES; k++) shown = (shown + 1) % nframes;
                show_frame(shown);
            }
        } else {
            /* no codec: pace one frame per slice */
            show_frame((frame_shown + 1) % nframes);
        }
        paint_buttons();
        paint_progress();
        paint_status();
        commit_video();
    } else {
        paint_buttons();
        paint_status();
        commit_video();
    }
    return 0;                            /* SYS_EXIT == yield */
}
