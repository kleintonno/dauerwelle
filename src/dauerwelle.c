/*
 * Dauerwelle – ein einfacher Musikplayer mit Wellenform für Retro-Handhelds.
 *
 * Gedacht für lange WAV-Dateien (DJ-Mixe, Aufnahmen): die Musik wird beim
 * Abspielen direkt von der Karte gelesen, nie komplett in den Speicher.
 * Die Wellenform wird beim ersten Öffnen einmal im Hintergrund berechnet
 * und als kleine Datei zwischengespeichert.
 *
 * Nur SDL2-Funktionen bis Version 2.0.10 verwenden (ältestes SDL auf den Geräten).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <SDL.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include "stb_truetype.h"
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#define DW_VERSION "0.2.1"
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ------------------------------------------------------------------ Log */

static void dw_log(const char *fmt, ...) {
    va_list ap;
    printf("[%8.2f] ", SDL_GetTicks() / 1000.0);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static long rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long kb = -1;
    if (!f) return -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "VmRSS:", 6)) { kb = strtol(line + 6, NULL, 10); break; }
    fclose(f);
    return kb;
}

static const char *env_or(const char *k, const char *d) {
    const char *v = getenv(k);
    return (v && *v) ? v : d;
}

/* -------------------------------------------------------------- Decoder */

enum { K_NONE, K_WAV, K_MP3, K_FLAC, K_OGG };

typedef struct {
    int kind;
    drwav wav;
    drmp3 mp3;
    drflac *flac;
    stb_vorbis *ogg;
    unsigned rate, ch;
    uint64_t frames;
    drmp3_seek_point *seekpts;
    int16_t *tmp;
    size_t tmpcap; /* in Samples */
} Dec;

static const char *ext_of(const char *p) {
    const char *d = strrchr(p, '.'), *s = strrchr(p, '/');
    return (d && (!s || d > s)) ? d + 1 : "";
}

static int kind_of(const char *p) {
    const char *e = ext_of(p);
    if (!strcasecmp(e, "wav") || !strcasecmp(e, "wave") || !strcasecmp(e, "aif") || !strcasecmp(e, "aiff"))
        return K_WAV;
    if (!strcasecmp(e, "mp3")) return K_MP3;
    if (!strcasecmp(e, "flac")) return K_FLAC;
    if (!strcasecmp(e, "ogg") || !strcasecmp(e, "oga")) return K_OGG;
    return K_NONE;
}

static void dec_close(Dec *d) {
    if (d->kind == K_WAV) drwav_uninit(&d->wav);
    else if (d->kind == K_MP3) drmp3_uninit(&d->mp3);
    else if (d->kind == K_FLAC && d->flac) drflac_close(d->flac);
    else if (d->kind == K_OGG && d->ogg) stb_vorbis_close(d->ogg);
    free(d->seekpts);
    free(d->tmp);
    memset(d, 0, sizeof *d);
}

/* full: bei MP3 Länge ermitteln und Sprungtabelle bauen (liest die Datei einmal). */
static int dec_open(Dec *d, const char *path, int full) {
    memset(d, 0, sizeof *d);
    d->kind = kind_of(path);
    switch (d->kind) {
    case K_WAV:
        if (!drwav_init_file(&d->wav, path, NULL)) { d->kind = K_NONE; return 0; }
        d->rate = d->wav.sampleRate; d->ch = d->wav.channels; d->frames = d->wav.totalPCMFrameCount;
        break;
    case K_FLAC:
        d->flac = drflac_open_file(path, NULL);
        if (!d->flac) { d->kind = K_NONE; return 0; }
        d->rate = d->flac->sampleRate; d->ch = d->flac->channels; d->frames = d->flac->totalPCMFrameCount;
        break;
    case K_OGG: {
        int err = 0;
        d->ogg = stb_vorbis_open_filename(path, &err, NULL);
        if (!d->ogg) { d->kind = K_NONE; return 0; }
        stb_vorbis_info vi = stb_vorbis_get_info(d->ogg);
        d->rate = vi.sample_rate; d->ch = (unsigned)vi.channels;
        d->frames = stb_vorbis_stream_length_in_samples(d->ogg);
        break;
    }
    case K_MP3:
        if (!drmp3_init_file(&d->mp3, path, NULL)) { d->kind = K_NONE; return 0; }
        d->rate = d->mp3.sampleRate; d->ch = d->mp3.channels;
        if (full) {
            drmp3_uint64 mf = 0, pf = 0;
            if (drmp3_get_mp3_and_pcm_frame_count(&d->mp3, &mf, &pf)) d->frames = pf;
            drmp3_uint32 n = (drmp3_uint32)(mf / 38 + 1); /* etwa ein Sprungpunkt pro Sekunde */
            if (n > 20000) n = 20000;
            d->seekpts = malloc(sizeof(drmp3_seek_point) * n);
            if (d->seekpts && drmp3_calculate_seek_points(&d->mp3, &n, d->seekpts))
                drmp3_bind_seek_table(&d->mp3, n, d->seekpts);
            drmp3_seek_to_pcm_frame(&d->mp3, 0);
        }
        break;
    default:
        return 0;
    }
    if (!d->rate || !d->ch) { dec_close(d); return 0; }
    if (full && !d->frames) { /* ohne Länge gehen Zeitanzeige und Spulen nicht */
        dw_log("Länge unbekannt, wird nicht abgespielt: %s", path);
        dec_close(d);
        return 0;
    }
    return 1;
}

static uint64_t dec_read_raw(Dec *d, uint64_t n, int16_t *out) {
    switch (d->kind) {
    case K_WAV: return drwav_read_pcm_frames_s16(&d->wav, n, out);
    case K_MP3: return drmp3_read_pcm_frames_s16(&d->mp3, n, out);
    case K_FLAC: return drflac_read_pcm_frames_s16(d->flac, n, out);
    case K_OGG: return (uint64_t)stb_vorbis_get_samples_short_interleaved(d->ogg, (int)d->ch, out, (int)(n * d->ch));
    }
    return 0;
}

/* Liest n Frames als 16-Bit-Stereo (Mono wird verdoppelt, Mehrkanal auf L/R gekürzt). */
static uint64_t dec_read_stereo(Dec *d, uint64_t n, int16_t *out) {
    if (d->ch == 2) return dec_read_raw(d, n, out);
    size_t need = (size_t)n * d->ch;
    if (need > d->tmpcap) {
        free(d->tmp);
        d->tmp = malloc(need * sizeof(int16_t));
        d->tmpcap = d->tmp ? need : 0;
        if (!d->tmp) return 0;
    }
    uint64_t got = dec_read_raw(d, n, d->tmp);
    for (uint64_t i = 0; i < got; i++) {
        if (d->ch == 1) { out[2 * i] = out[2 * i + 1] = d->tmp[i]; }
        else { out[2 * i] = d->tmp[i * d->ch]; out[2 * i + 1] = d->tmp[i * d->ch + 1]; }
    }
    return got;
}

static int dec_seek(Dec *d, uint64_t f) {
    switch (d->kind) {
    case K_WAV: return drwav_seek_to_pcm_frame(&d->wav, f);
    case K_MP3: return drmp3_seek_to_pcm_frame(&d->mp3, f);
    case K_FLAC: return drflac_seek_to_pcm_frame(d->flac, f);
    case K_OGG: return stb_vorbis_seek(d->ogg, (unsigned)f);
    }
    return 0;
}

/* --------------------------------------------------------------- Player */

#define READ_CHUNK 4096

typedef struct {
    SDL_mutex *mx;   /* Ringpuffer und Positionen */
    SDL_mutex *dmx;  /* Decoder (nur ein Thread zur Zeit) */
    SDL_Thread *th;
    SDL_atomic_t quit;
    Dec dec;
    int open;
    char path[PATH_MAX];
    int16_t *ring;
    uint32_t cap, rd, wr, cnt; /* in Frames */
    uint64_t pos;               /* nächster ausgegebener Frame */
    int64_t seek_req;           /* -1 = keiner */
    int64_t loop_a, loop_b;     /* A-B-Schleife in Frames, -1 = aus */
    uint64_t dpos;              /* nächster Frame des Decoders (nur Decoder-Thread) */
    int eof, ended;
    Uint64 cb_tick;
    uint32_t underruns;
    SDL_AudioDeviceID dev;
    int dev_rate;
    int paused;
} Player;

static Player P;

static void audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    int16_t *o = (int16_t *)stream;
    uint32_t n = (uint32_t)len / 4;
    SDL_LockMutex(P.mx);
    if (!P.ring || !P.cap) {
        memset(stream, 0, (size_t)len);
        SDL_UnlockMutex(P.mx);
        return;
    }
    uint32_t take = n < P.cnt ? n : P.cnt;
    uint32_t first = take;
    if (P.rd + first > P.cap) first = P.cap - P.rd;
    memcpy(o, P.ring + 2 * P.rd, first * 4);
    if (take > first) memcpy(o + 2 * first, P.ring, (take - first) * 4);
    P.rd = (P.rd + take) % P.cap;
    P.cnt -= take;
    P.pos += take;
    /* In der Schleife schreibt der Decoder nach B wieder ab A: die Position läuft mit zurück. */
    while (P.loop_b > P.loop_a && P.loop_a >= 0 && (int64_t)P.pos >= P.loop_b) P.pos -= (uint64_t)(P.loop_b - P.loop_a);
    if (take < n) {
        memset(o + 2 * take, 0, (n - take) * 4);
        if (P.open && P.eof && P.cnt == 0 && P.seek_req < 0) P.ended = 1;
        else if (P.open && P.seek_req < 0) P.underruns++;
    }
    P.cb_tick = SDL_GetPerformanceCounter();
    SDL_UnlockMutex(P.mx);
}

static int decoder_thread(void *u) {
    (void)u;
    static int16_t buf[READ_CHUNK * 2];
    while (!SDL_AtomicGet(&P.quit)) {
        SDL_LockMutex(P.dmx);
        if (!P.open) { SDL_UnlockMutex(P.dmx); SDL_Delay(10); continue; }
        SDL_LockMutex(P.mx);
        int64_t seek = P.seek_req;
        if (seek >= 0) {
            P.seek_req = -1;
            P.cnt = P.rd = P.wr = 0;
            P.pos = (uint64_t)seek;
            P.eof = P.ended = 0;
        }
        if (seek >= 0) P.dpos = (uint64_t)seek;
        uint32_t space = P.cap - P.cnt;
        int eof = P.eof;
        int64_t la = P.loop_a, lb = P.loop_b;
        SDL_UnlockMutex(P.mx);
        if (seek >= 0 && !dec_seek(&P.dec, (uint64_t)seek)) {
            dw_log("Sprung auf Frame %lld fehlgeschlagen", (long long)seek);
            SDL_LockMutex(P.mx); P.eof = 1; SDL_UnlockMutex(P.mx);
            eof = 1;
        }
        if (eof || space < READ_CHUNK) { SDL_UnlockMutex(P.dmx); SDL_Delay(8); continue; }
        uint64_t want = READ_CHUNK;
        if (lb > la && la >= 0) {
            if ((int64_t)P.dpos >= lb) { /* Ende der Schleife: nahtlos zurück zu A */
                if (dec_seek(&P.dec, (uint64_t)la)) P.dpos = (uint64_t)la;
                else { SDL_LockMutex(P.mx); P.eof = 1; SDL_UnlockMutex(P.mx); }
                SDL_UnlockMutex(P.dmx);
                continue;
            }
            if ((int64_t)(P.dpos + want) > lb) want = (uint64_t)(lb - (int64_t)P.dpos);
        }
        uint64_t got = dec_read_stereo(&P.dec, want, buf);
        SDL_LockMutex(P.mx);
        if (P.seek_req < 0) { /* sonst sind die Daten veraltet */
            for (uint64_t i = 0; i < got;) {
                uint32_t room = P.cap - P.wr;
                uint32_t k = (uint32_t)((got - i) < room ? (got - i) : room);
                memcpy(P.ring + 2 * P.wr, buf + 2 * i, k * 4);
                P.wr = (P.wr + k) % P.cap;
                i += k;
            }
            P.cnt += (uint32_t)got;
            P.dpos += got;
            if (got < want) P.eof = 1;
        }
        SDL_UnlockMutex(P.mx);
        SDL_UnlockMutex(P.dmx);
    }
    return 0;
}

static int open_audio(int rate) {
    if (P.dev && P.dev_rate == rate) return 1;
    if (P.dev) SDL_CloseAudioDevice(P.dev);
    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = rate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 2048;
    want.callback = audio_cb;
    P.dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!P.dev) { dw_log("Audiogerät lässt sich nicht öffnen: %s", SDL_GetError()); P.dev_rate = 0; return 0; }
    P.dev_rate = rate;
    dw_log("Audio offen: %d Hz, %d Kanäle, Puffer %d (Treiber %s)", have.freq, have.channels, have.samples,
           SDL_GetCurrentAudioDriver());
    return 1;
}

static double player_rate(void) { return P.open ? (double)P.dec.rate : 44100.0; }
static double player_len(void) { return P.open ? (double)P.dec.frames / P.dec.rate : 0; }

static double player_pos(void) {
    if (!P.open) return 0;
    SDL_LockMutex(P.mx);
    double f = (double)P.pos;
    Uint64 t = P.cb_tick;
    int moving = !P.paused && P.cnt > 0;
    SDL_UnlockMutex(P.mx);
    if (moving && t) {
        double dt = (double)(SDL_GetPerformanceCounter() - t) / SDL_GetPerformanceFrequency();
        if (dt > 0.1) dt = 0.1;
        f += dt * P.dec.rate;
        if (P.loop_b > P.loop_a && P.loop_a >= 0 && f >= (double)P.loop_b) f -= (double)(P.loop_b - P.loop_a);
    }
    double len = player_len();
    double s = f / P.dec.rate;
    return s > len ? len : s;
}

static int player_loop_on(void) { return P.loop_a >= 0 && P.loop_b > P.loop_a; }

static void player_seek(double sec) {
    if (!P.open) return;
    double len = player_len();
    if (sec > len - 0.05) sec = len - 0.05;
    if (sec < 0) sec = 0;
    SDL_LockMutex(P.mx);
    int64_t f = (int64_t)(sec * P.dec.rate);
    if (P.loop_b > P.loop_a && P.loop_a >= 0 && (f < P.loop_a || f >= P.loop_b)) P.loop_a = P.loop_b = -1; /* raus aus der Schleife */
    P.seek_req = f;
    P.ended = 0;
    SDL_UnlockMutex(P.mx);
}

/* Schleife setzen (a < b, Sekunden) oder mit a < 0 beenden. Leert den Puffer, damit nichts Altes nachläuft. */
static void player_set_loop(double a, double b) {
    if (!P.open) return;
    double pos = player_pos();
    SDL_LockMutex(P.mx);
    if (a >= 0 && b > a) {
        P.loop_a = (int64_t)(a * P.dec.rate);
        P.loop_b = (int64_t)(b * P.dec.rate);
        P.seek_req = (pos >= a && pos < b) ? (int64_t)(pos * P.dec.rate) : P.loop_a;
        dw_log("Schleife Frames %lld–%lld", (long long)P.loop_a, (long long)P.loop_b);
    } else {
        P.loop_a = P.loop_b = -1;
        P.seek_req = (int64_t)(pos * P.dec.rate);
    }
    P.ended = 0;
    SDL_UnlockMutex(P.mx);
}

static void player_set_paused(int p) {
    SDL_LockMutex(P.mx); /* die Scanner lesen P.paused unter dieser Sperre */
    P.paused = p;
    SDL_UnlockMutex(P.mx);
    if (P.dev) SDL_PauseAudioDevice(P.dev, p);
}

static int player_open(const char *path, double start) {
    SDL_LockMutex(P.dmx);
    player_set_paused(1); /* alten Titel sofort verstummen lassen, auch wenn der neue nicht aufgeht */
    SDL_LockMutex(P.mx);
    P.open = 0;
    P.cnt = P.rd = P.wr = 0;
    P.eof = P.ended = 0;
    P.seek_req = -1;
    P.loop_a = P.loop_b = -1;
    SDL_UnlockMutex(P.mx);
    dec_close(&P.dec);
    P.path[0] = 0;
    Uint32 t0 = SDL_GetTicks();
    if (!dec_open(&P.dec, path, 1)) {
        SDL_UnlockMutex(P.dmx);
        dw_log("Kann nicht öffnen: %s", path);
        return 0;
    }
    dw_log("Geöffnet in %u ms: %s (%u Hz, %u Kanäle, %.1f min, Typ %d)", SDL_GetTicks() - t0, path, P.dec.rate,
           P.dec.ch, P.dec.frames / (double)P.dec.rate / 60.0, P.dec.kind);
    player_set_paused(1);
    if (!open_audio((int)P.dec.rate)) { dec_close(&P.dec); SDL_UnlockMutex(P.dmx); return 0; }
    uint32_t cap = P.dec.rate * 10; /* 10 s Vorrat, falls die Karte kurz langsam ist */
    if (cap != P.cap) {
        free(P.ring);
        P.ring = malloc((size_t)cap * 4);
        P.cap = P.ring ? cap : 0;
    }
    snprintf(P.path, sizeof P.path, "%s", path);
    SDL_LockMutex(P.mx);
    P.cnt = P.rd = P.wr = 0;
    P.pos = 0;
    P.eof = P.ended = 0;
    P.seek_req = start > 0 ? (int64_t)(start * P.dec.rate) : 0;
    P.underruns = 0;
    P.cb_tick = 0;
    P.open = P.ring != NULL;
    SDL_UnlockMutex(P.mx);
    SDL_UnlockMutex(P.dmx);
    return P.open;
}

/* ------------------------------------------------------------ Wellenform */

#define WF_MAGIC 0x3257504cu /* "LPW2": Spitze, RMS und drei Frequenzbänder je 10 ms */

typedef struct {
    SDL_Thread *th;
    SDL_atomic_t cancel, ready, maxpeak;
    uint8_t *peak, *rms, *band; /* band: je Block drei Werte (tief, mittel, hoch) */
    uint32_t nblocks, cap, bs;  /* Blöcke, Platz in den Feldern, Frames pro Block */
    unsigned rate;
    uint64_t frames;
    long long fsize, mtime;
    char path[PATH_MAX], cache[PATH_MAX];
    int complete;
    Uint32 t0;
} Wave;

static Wave WF;
static char g_data[PATH_MAX];
static SDL_atomic_t g_wf_busy; /* 1, solange die Wellenform des laufenden Titels berechnet wird */

static uint64_t fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ull;
    while (*s) { h ^= (unsigned char)*s++; h *= 1099511628211ull; }
    return h;
}

typedef struct {
    uint32_t magic, bs, nblocks, rate;
    uint64_t frames;
    int64_t fsize, mtime;
} WfHeader;

static void wf_cache_name(const char *path, char *out, size_t n) {
    snprintf(out, n, "%s/wave/%016llx.lpw", g_data, (unsigned long long)fnv1a(path));
}

static int wf_cache_load(Wave *w) {
    FILE *f = fopen(w->cache, "rb");
    WfHeader h;
    if (!f) return 0;
    /* Länge nur ungefähr vergleichen: bei MP3 zählen Vorab-Scan und Player oft einen MP3-Frame verschieden */
    int ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == WF_MAGIC && h.bs == w->bs && h.rate == w->rate &&
             h.fsize == w->fsize && h.mtime == w->mtime &&
             (h.nblocks > w->nblocks ? h.nblocks - w->nblocks : w->nblocks - h.nblocks) <= 300;
    if (ok) {
        uint32_t nb = h.nblocks < w->nblocks ? h.nblocks : w->nblocks;
        ok = fread(w->peak, 1, nb, f) == nb && fseek(f, (long)(h.nblocks - nb), SEEK_CUR) == 0 &&
             fread(w->rms, 1, nb, f) == nb && fseek(f, (long)(h.nblocks - nb), SEEK_CUR) == 0 &&
             fread(w->band, 3, nb, f) == nb;
    }
    fclose(f);
    if (ok) {
        int mx = 0;
        for (uint32_t i = 0; i < w->nblocks; i++) if (w->peak[i] > mx) mx = w->peak[i];
        SDL_AtomicSet(&w->maxpeak, mx);
    }
    return ok;
}

/* suffix: eigener Name der Zwischendatei je Scanner, damit sich zwei Scans nie in die Quere kommen */
static void wf_cache_save(Wave *w, const char *suffix) {
    char tmp[PATH_MAX + 16];
    snprintf(tmp, sizeof tmp, "%s%s", w->cache, suffix);
    FILE *f = fopen(tmp, "wb");
    if (!f) { dw_log("Wellenform-Cache nicht schreibbar: %s (%s)", tmp, strerror(errno)); return; }
    WfHeader h = { WF_MAGIC, w->bs, w->nblocks, w->rate, w->frames, w->fsize, w->mtime };
    int ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(w->peak, 1, w->nblocks, f) == w->nblocks &&
             fwrite(w->rms, 1, w->nblocks, f) == w->nblocks && fwrite(w->band, 3, w->nblocks, f) == w->nblocks;
    ok = (fclose(f) == 0) && ok;
    if (ok) rename(tmp, w->cache);
    else remove(tmp);
}

/* Platz für need Blöcke schaffen (nur beim Scan mit unbekannter Länge nötig). */
static int wf_reserve(Wave *w, uint32_t need) {
    if (need <= w->cap) return 1;
    uint32_t nc = w->cap ? w->cap : 65536;
    while (nc < need) nc *= 2;
    uint8_t *p = realloc(w->peak, nc);
    if (!p) return 0;
    w->peak = p;
    uint8_t *r = realloc(w->rms, nc);
    if (!r) return 0;
    w->rms = r;
    uint8_t *b = realloc(w->band, (size_t)nc * 3);
    if (!b) return 0;
    w->band = b;
    w->cap = nc;
    return 1;
}

static uint8_t to8(double v) { return v >= 255 ? 255 : v <= 0 ? 0 : (uint8_t)v; }

/* Ist gerade etwas wichtiger als ein Scan? Das Abspielen immer, beim Vorab-Scan auch der laufende Titel. */
static int scan_should_wait(int prescan) {
    SDL_LockMutex(P.mx);
    int starving = P.open && !P.paused && P.seek_req < 0 && !P.eof && P.cnt < P.cap / 2;
    SDL_UnlockMutex(P.mx);
    return starving || (prescan && SDL_AtomicGet(&g_wf_busy));
}

typedef int (*StopFn)(void *);

/*
 * Liest die Datei einmal ganz und füllt je 10 ms: Spitze, RMS und die Stärke von Bass (< 200 Hz),
 * Mitten und Höhen (> 2 kHz) über zwei einfache Tiefpässe. grow: Länge unbekannt, Felder wachsen mit.
 * Liefert die Zahl der Blöcke, oder -1 bei Abbruch/Speichermangel.
 */
static long wf_scan(Wave *w, Dec *d, int grow, int prescan, StopFn stop, void *ctx, uint32_t *waits) {
    const uint32_t CH = 65536;
    int16_t *buf = malloc((size_t)CH * 4);
    if (!buf) return -1;
    const double PI2 = 6.283185307179586;
    double alo = 1 - exp(-PI2 * 200.0 / w->rate), ahi = 1 - exp(-PI2 * 2000.0 / w->rate);
    double f1 = 0, f2 = 0, sq = 0, sl = 0, sm = 0, sh = 0;
    double k = 255.0 / 32767.0;
    uint32_t b = 0, inblk = 0, pk = 0, mx = 0;
    uint64_t total = 0;
    int ok = 1, full = 0;
    while (!full) {
        if (stop(ctx)) { ok = 0; break; }
        while (scan_should_wait(prescan) && !stop(ctx)) { (*waits)++; SDL_Delay(10); }
        uint64_t got = dec_read_stereo(d, CH, buf);
        if (!got) break;
        total += got;
        for (uint64_t i = 0; i < got; i++) {
            double m = (buf[2 * i] + buf[2 * i + 1]) * 0.5;
            f1 += alo * (m - f1);
            f2 += ahi * (m - f2);
            double lo = f1, mid = f2 - f1, hi = m - f2;
            sl += lo * lo; sm += mid * mid; sh += hi * hi; sq += m * m;
            uint32_t a = (uint32_t)(m < 0 ? -m : m);
            if (a > pk) pk = a;
            if (++inblk == w->bs) {
                if (grow && !wf_reserve(w, b + 1)) { ok = 0; full = 1; break; }
                w->peak[b] = to8(pk * k);
                w->rms[b] = to8(sqrt(sq / inblk) * k);
                w->band[3 * b] = to8(sqrt(sl / inblk) * k);
                w->band[3 * b + 1] = to8(sqrt(sm / inblk) * k * 2);
                w->band[3 * b + 2] = to8(sqrt(sh / inblk) * k * 4);
                if (w->peak[b] > mx) mx = w->peak[b];
                b++;
                inblk = 0; pk = 0; sq = sl = sm = sh = 0;
                if (!grow && b >= w->nblocks) { full = 1; break; }
            }
        }
        if (!grow) {
            SDL_AtomicSet(&w->maxpeak, (int)mx);
            SDL_AtomicSet(&w->ready, (int)b);
        }
    }
    if (ok && inblk && (grow ? wf_reserve(w, b + 1) : b < w->nblocks)) { /* angefangener letzter Block */
        w->peak[b] = to8(pk * k);
        w->rms[b] = to8(sqrt(sq / inblk) * k);
        w->band[3 * b] = to8(sqrt(sl / inblk) * k);
        w->band[3 * b + 1] = to8(sqrt(sm / inblk) * k * 2);
        w->band[3 * b + 2] = to8(sqrt(sh / inblk) * k * 4);
        b++;
    }
    free(buf);
    if (grow) {
        w->nblocks = b;
        w->frames = total;
    } else {
        SDL_AtomicSet(&w->ready, (int)b);
    }
    return ok ? (long)b : -1;
}

static int wf_stop_fn(void *ctx) { return SDL_AtomicGet(&((Wave *)ctx)->cancel); }

static int wf_thread(void *u) {
    Wave *w = u;
    Dec d;
    uint32_t waits = 0;
    if (!dec_open(&d, w->path, 0)) {
        dw_log("Wellenform: kann nicht öffnen");
        SDL_AtomicSet(&g_wf_busy, 0);
        return 0;
    }
    long b = wf_scan(w, &d, 0, 0, wf_stop_fn, w, &waits);
    dec_close(&d);
    if (!SDL_AtomicGet(&w->cancel)) {
        /* bei MP3 kann die geschätzte Länge minimal abweichen (Toleranz 3 s) */
        uint32_t got = (uint32_t)SDL_AtomicGet(&w->ready);
        int whole = b >= 0 && (uint32_t)b + 300 >= w->nblocks;
        for (uint32_t i = got; i < w->nblocks; i++) w->peak[i] = w->rms[i] = w->band[3 * i] = w->band[3 * i + 1] = w->band[3 * i + 2] = 0;
        SDL_AtomicSet(&w->ready, (int)w->nblocks);
        if (whole) wf_cache_save(w, ".tmp");
        w->complete = 1;
        if (whole)
            dw_log("Wellenform fertig: %ld Blöcke in %.1f s (%u× für das Abspielen gewartet)", b,
                   (SDL_GetTicks() - w->t0) / 1000.0, waits);
        else
            dw_log("Wellenform unvollständig (%u von %u Blöcken, Lesefehler?) – nicht gespeichert", got, w->nblocks);
    }
    SDL_AtomicSet(&g_wf_busy, 0);
    return 0;
}

static void wf_stop(void) {
    if (WF.th) {
        SDL_AtomicSet(&WF.cancel, 1);
        SDL_WaitThread(WF.th, NULL);
        WF.th = NULL;
    }
    SDL_AtomicSet(&g_wf_busy, 0);
    free(WF.peak);
    free(WF.rms);
    free(WF.band);
    WF.peak = WF.rms = WF.band = NULL;
    WF.nblocks = WF.cap = 0;
    SDL_AtomicSet(&WF.ready, 0);
    SDL_AtomicSet(&WF.maxpeak, 0);
    WF.complete = 0;
}

static int g_wf_gen;

static void wf_start(const char *path, unsigned rate, uint64_t frames) {
    wf_stop();
    g_wf_gen++;
    struct stat st;
    if (stat(path, &st) != 0 || !rate || !frames) return;
    snprintf(WF.path, sizeof WF.path, "%s", path);
    WF.rate = rate;
    WF.frames = frames;
    WF.bs = rate / 100; /* 10 ms */
    if (WF.bs < 1) WF.bs = 1;
    WF.nblocks = WF.cap = (uint32_t)((frames + WF.bs - 1) / WF.bs);
    WF.fsize = (long long)st.st_size;
    WF.mtime = (long long)st.st_mtime;
    WF.peak = calloc(WF.nblocks, 1);
    WF.rms = calloc(WF.nblocks, 1);
    WF.band = calloc(WF.nblocks, 3);
    if (!WF.peak || !WF.rms || !WF.band) { wf_stop(); return; }
    wf_cache_name(path, WF.cache, sizeof WF.cache);
    SDL_AtomicSet(&WF.cancel, 0);
    if (wf_cache_load(&WF)) {
        SDL_AtomicSet(&WF.ready, (int)WF.nblocks);
        WF.complete = 1;
        dw_log("Wellenform aus Cache: %s", WF.cache);
        return;
    }
    WF.t0 = SDL_GetTicks();
    SDL_AtomicSet(&g_wf_busy, 1);
    WF.th = SDL_CreateThread(wf_thread, "wellenform", &WF);
    if (!WF.th) SDL_AtomicSet(&g_wf_busy, 0);
}

/* ------------------------------------------------------ Ordnerinhalt */

static int name_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

/* Alle abspielbaren Dateien eines Ordners, sortiert wie in der Liste. */
static int folder_files(const char *dir, char ***out) {
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || kind_of(e->d_name) == K_NONE) continue;
        char p[PATH_MAX];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st) || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **nv = realloc(*out, sizeof **out * cap);
            if (!nv) break;
            *out = nv;
        }
        (*out)[n++] = strdup(e->d_name);
    }
    closedir(d);
    if (n) qsort(*out, n, sizeof **out, name_cmp);
    return n;
}

static void free_files(char **v, int n) {
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

/* ------------------------------------------------------ Vorab-Scan */

/* Berechnet im Hintergrund die Wellenformen aller Dateien im gerade geöffneten Ordner. */
static SDL_mutex *g_psmx;
static char g_ps_dir[PATH_MAX], g_ps_skip[PATH_MAX];
static int g_ps_gen;
static SDL_atomic_t g_ps_quit, g_ps_done, g_ps_on;
static SDL_Thread *g_ps_th;

static void prescan_set_dir(const char *dir) {
    if (!g_psmx) return;
    SDL_LockMutex(g_psmx);
    snprintf(g_ps_dir, sizeof g_ps_dir, "%s", dir);
    g_ps_gen++;
    SDL_UnlockMutex(g_psmx);
}

static void prescan_set_skip(const char *path) {
    if (!g_psmx) return;
    SDL_LockMutex(g_psmx);
    snprintf(g_ps_skip, sizeof g_ps_skip, "%s", path);
    SDL_UnlockMutex(g_psmx);
}

typedef struct { int gen; } PsCtx;

static int ps_stop(void *c) {
    if (SDL_AtomicGet(&g_ps_quit) || !SDL_AtomicGet(&g_ps_on)) return 1;
    SDL_LockMutex(g_psmx);
    int g = g_ps_gen;
    SDL_UnlockMutex(g_psmx);
    return g != ((PsCtx *)c)->gen;
}

static int cache_fresh(const char *path, const struct stat *st) {
    char c[PATH_MAX];
    WfHeader h;
    wf_cache_name(path, c, sizeof c);
    FILE *f = fopen(c, "rb");
    if (!f) return 0;
    int ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == WF_MAGIC && h.fsize == (int64_t)st->st_size &&
             h.mtime == (int64_t)st->st_mtime;
    fclose(f);
    return ok;
}

static int prescan_file(const char *p, const struct stat *st, PsCtx *ctx) {
    Dec d;
    if (!dec_open(&d, p, 0)) return 0;
    Wave w;
    memset(&w, 0, sizeof w);
    snprintf(w.path, sizeof w.path, "%s", p);
    wf_cache_name(p, w.cache, sizeof w.cache);
    w.rate = d.rate;
    w.bs = d.rate / 100 ? d.rate / 100 : 1;
    w.fsize = (long long)st->st_size;
    w.mtime = (long long)st->st_mtime;
    int grow = d.frames == 0; /* MP3: Länge erst nach dem Lesen bekannt */
    if (!grow) {
        w.frames = d.frames;
        w.nblocks = w.cap = (uint32_t)((d.frames + w.bs - 1) / w.bs);
        w.peak = calloc(w.nblocks, 1);
        w.rms = calloc(w.nblocks, 1);
        w.band = calloc(w.nblocks, 3);
        if (!w.peak || !w.rms || !w.band) { free(w.peak); free(w.rms); free(w.band); dec_close(&d); return 0; }
    }
    uint32_t waits = 0;
    Uint32 t0 = SDL_GetTicks();
    long b = wf_scan(&w, &d, grow, 1, ps_stop, ctx, &waits);
    dec_close(&d);
    int ok = b > 0 && (grow || (uint32_t)b + 300 >= w.nblocks);
    if (ok) {
        wf_cache_save(&w, ".vorab.tmp");
        SDL_AtomicAdd(&g_ps_done, 1);
        dw_log("Vorab-Scan: %s in %.1f s", p, (SDL_GetTicks() - t0) / 1000.0);
    }
    free(w.peak);
    free(w.rms);
    free(w.band);
    return ok;
}

static int prescan_thread(void *u) {
    (void)u;
    int done_gen = -1;
    while (!SDL_AtomicGet(&g_ps_quit)) {
        char dir[PATH_MAX];
        SDL_LockMutex(g_psmx);
        int gen = g_ps_gen;
        snprintf(dir, sizeof dir, "%s", g_ps_dir);
        SDL_UnlockMutex(g_psmx);
        if (gen == done_gen || !SDL_AtomicGet(&g_ps_on) || !*dir) { SDL_Delay(250); continue; }
        PsCtx ctx = { gen };
        char **files;
        int n = folder_files(dir, &files), finished = 1;
        for (int i = 0; i < n; i++) {
            if (ps_stop(&ctx)) { finished = 0; break; }
            char p[PATH_MAX];
            struct stat st;
            snprintf(p, sizeof p, "%s/%s", dir, files[i]);
            if (stat(p, &st) || cache_fresh(p, &st)) continue;
            SDL_LockMutex(g_psmx);
            int skip = !strcmp(p, g_ps_skip); /* den laufenden Titel scannt schon der Player */
            SDL_UnlockMutex(g_psmx);
            if (skip) continue;
            while (SDL_AtomicGet(&g_wf_busy) && !ps_stop(&ctx)) SDL_Delay(100);
            if (!prescan_file(p, &st, &ctx) && ps_stop(&ctx)) { finished = 0; break; }
        }
        free_files(files, n);
        if (finished) done_gen = gen;
    }
    return 0;
}

/* ------------------------------------------------------ Gemerkte Stellen */

typedef struct { char *path; double sec; } Resume;
static Resume *g_res;
static int g_nres;

static char g_resfile[PATH_MAX];

static void resume_load(void) {
    FILE *f = fopen(g_resfile, "r");
    char line[PATH_MAX + 64];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        char *p = tab + 1;
        p[strcspn(p, "\r\n")] = 0;
        Resume *n = realloc(g_res, sizeof *g_res * (g_nres + 1));
        if (!n) break;
        g_res = n;
        g_res[g_nres].sec = atof(line);
        g_res[g_nres].path = strdup(p);
        g_nres++;
    }
    fclose(f);
}

static void resume_save(void) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_resfile);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_nres; i++)
        if (g_res[i].sec > 0) fprintf(f, "%.2f\t%s\n", g_res[i].sec, g_res[i].path);
    if (fclose(f) == 0) rename(tmp, g_resfile);
}

static double resume_get(const char *path) {
    for (int i = 0; i < g_nres; i++)
        if (!strcmp(g_res[i].path, path)) return g_res[i].sec;
    return 0;
}

static void resume_set(const char *path, double sec) {
    for (int i = 0; i < g_nres; i++)
        if (!strcmp(g_res[i].path, path)) {
            if (fabs(g_res[i].sec - sec) < 0.5) return;
            g_res[i].sec = sec;
            resume_save();
            return;
        }
    if (sec <= 0) return;
    Resume *n = realloc(g_res, sizeof *g_res * (g_nres + 1));
    if (!n) return;
    g_res = n;
    g_res[g_nres].path = strdup(path);
    g_res[g_nres].sec = sec;
    g_nres++;
    resume_save();
}

static void remember_position(void) {
    if (!P.open) return;
    double pos = player_pos(), len = player_len();
    resume_set(P.path, (pos < 5 || pos > len - 10) ? 0 : pos);
}

/* ---------------------------------------------------------- Einstellungen */

static const int SCREEN_OFF_SEC[] = { 0, 30, 60, 300 };
#define N_SCREEN_OFF ((int)(sizeof SCREEN_OFF_SEC / sizeof *SCREEN_OFF_SEC))
enum { END_STOP, END_NEXT, END_FOLDER, END_TRACK, N_END };

typedef struct {
    int screen_off;   /* Index in SCREEN_OFF_SEC */
    int end_mode;     /* END_… */
    int resume_start; /* beim Start den zuletzt gehörten Titel öffnen */
    int prescan;      /* Wellenformen des Ordners vorab berechnen */
    int color_wave;   /* Wellenform nach Frequenzen färben */
    int clock;        /* Uhrzeit anzeigen */
    int autostart;    /* beim Einschalten der Konsole starten (liest autostart.sh) */
    char last[PATH_MAX];
} Settings;

static Settings CFG = { 3, END_NEXT, 1, 1, 0, 1, 1, "" }; /* Bildschirm aus erst nach 5 min: sonst wirkt das Gerät für Laien ausgeschaltet */
static char g_cfgfile[PATH_MAX];

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void cfg_save(void) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_cfgfile);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "bildschirm_aus=%d\nam_ende=%d\nbeim_start_weiter=%d\nvorab_scan=%d\nfarbige_wellenform=%d\nuhrzeit=%d\nautostart=%d\nzuletzt=%s\n",
            CFG.screen_off, CFG.end_mode, CFG.resume_start, CFG.prescan, CFG.color_wave, CFG.clock, CFG.autostart, CFG.last);
    if (fclose(f) == 0) rename(tmp, g_cfgfile);
    else remove(tmp);
}

static void cfg_load(void) {
    FILE *f = fopen(g_cfgfile, "r");
    char line[PATH_MAX + 64];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        int n = atoi(v);
        if (!strcmp(k, "bildschirm_aus")) CFG.screen_off = clampi(n, 0, N_SCREEN_OFF - 1);
        else if (!strcmp(k, "am_ende")) CFG.end_mode = clampi(n, 0, N_END - 1);
        else if (!strcmp(k, "beim_start_weiter")) CFG.resume_start = n != 0;
        else if (!strcmp(k, "vorab_scan")) CFG.prescan = n != 0;
        else if (!strcmp(k, "farbige_wellenform")) CFG.color_wave = n != 0;
        else if (!strcmp(k, "uhrzeit")) CFG.clock = n != 0;
        else if (!strcmp(k, "autostart")) CFG.autostart = n != 0;
        else if (!strcmp(k, "zuletzt")) snprintf(CFG.last, sizeof CFG.last, "%s", v);
        /* unbekannte Schlüssel ignorieren */
    }
    fclose(f);
}

/* ------------------------------------------------------------ Lesezeichen */

#define MAXMARKS 64
typedef struct {
    char *path;
    int n;
    double t[MAXMARKS];
} Marks;

static Marks *g_marks;
static int g_nmarks;
static char g_marksfile[PATH_MAX];

static void marks_save(void) {
    char tmp[PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_marksfile);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_nmarks; i++) {
        if (!g_marks[i].n) continue;
        for (int j = 0; j < g_marks[i].n; j++) fprintf(f, "%s%.2f", j ? "," : "", g_marks[i].t[j]);
        fprintf(f, "\t%s\n", g_marks[i].path);
    }
    if (fclose(f) == 0) rename(tmp, g_marksfile);
    else remove(tmp);
}

static Marks *marks_for(const char *path, int create) {
    for (int i = 0; i < g_nmarks; i++)
        if (!strcmp(g_marks[i].path, path)) return &g_marks[i];
    if (!create) return NULL;
    Marks *n = realloc(g_marks, sizeof *g_marks * (g_nmarks + 1));
    if (!n) return NULL;
    g_marks = n;
    Marks *m = &g_marks[g_nmarks++];
    memset(m, 0, sizeof *m);
    m->path = strdup(path);
    return m;
}

static int dbl_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* Zeile: "12.50,300.00<TAB>/pfad/zur/datei.wav" */
static void marks_load(void) {
    FILE *f = fopen(g_marksfile, "r");
    char line[PATH_MAX + 2048];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        Marks *m = marks_for(tab + 1, 1);
        if (!m) break;
        for (char *tok = strtok(line, ","); tok && m->n < MAXMARKS; tok = strtok(NULL, ",")) m->t[m->n++] = atof(tok);
        qsort(m->t, m->n, sizeof *m->t, dbl_cmp);
    }
    fclose(f);
}

static Marks *cur_marks(void) { return P.open ? marks_for(P.path, 0) : NULL; }

/* Lesezeichen innerhalb von 2 s um pos, sonst -1. */
static int mark_near(double pos) {
    Marks *m = cur_marks();
    for (int i = 0; m && i < m->n; i++)
        if (fabs(m->t[i] - pos) < 2) return i;
    return -1;
}

/* Setzt ein Lesezeichen oder entfernt das nahe. 1 = gesetzt, 0 = entfernt, -1 = voll. */
static int mark_toggle(double pos) {
    int i = mark_near(pos);
    Marks *m = marks_for(P.path, 1);
    if (!m) return -1;
    if (i >= 0) {
        memmove(&m->t[i], &m->t[i + 1], sizeof *m->t * (m->n - i - 1));
        m->n--;
        marks_save();
        return 0;
    }
    if (m->n >= MAXMARKS) return -1;
    m->t[m->n++] = pos;
    qsort(m->t, m->n, sizeof *m->t, dbl_cmp);
    marks_save();
    return 1;
}

/* ------------------------------------------------------------------ CUE */

/* Trackliste eines Mixes aus einer .cue-Datei mit gleichem Namen (z. B. mix.wav + mix.cue). */
typedef struct {
    double t;
    char title[256];
} Cue;

static Cue *g_cue;
static int g_ncue;

static unsigned char *read_file(const char *path, size_t *len);

static int utf8_valid(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = s[i];
        size_t k = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        if (!k || i + k > n) return 0;
        for (size_t j = 1; j < k; j++)
            if ((s[i + j] & 0xC0) != 0x80) return 0;
        i += k;
    }
    return 1;
}

/* Windows-1252/Latin-1 nach UTF-8 (viele CUE-Dateien kommen aus Windows-Programmen). */
static char *cp1252_to_utf8(const unsigned char *s, size_t n) {
    static const unsigned short hi[32] = { 0x20AC, '?', 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
                                           0x2039, 0x0152, '?', 0x017D, '?', '?', 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
                                           0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, '?', 0x017E, 0x0178 };
    char *o = malloc(n * 3 + 1), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i++) {
        unsigned c = s[i];
        if (c >= 0x80 && c < 0xA0) c = hi[c - 0x80];
        if (c < 0x80) *q++ = (char)c;
        else if (c < 0x800) { *q++ = (char)(0xC0 | (c >> 6)); *q++ = (char)(0x80 | (c & 0x3F)); }
        else { *q++ = (char)(0xE0 | (c >> 12)); *q++ = (char)(0x80 | ((c >> 6) & 0x3F)); *q++ = (char)(0x80 | (c & 0x3F)); }
    }
    *q = 0;
    return o;
}

static void base_noext(const char *file, char *out, size_t n) {
    const char *sl = strrchr(file, '/'), *bs = strrchr(file, '\\');
    if (bs && (!sl || bs > sl)) sl = bs;
    snprintf(out, n, "%s", sl ? sl + 1 : file);
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
}

/* Wert nach einem Schlüsselwort: "in Anführungszeichen" oder der Rest der Zeile. */
static void cue_value(const char *s, char *out, size_t n) {
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '"') {
        const char *e = strchr(s + 1, '"');
        size_t l = e ? (size_t)(e - s - 1) : strlen(s + 1);
        snprintf(out, n, "%.*s", (int)l, s + 1);
    } else {
        snprintf(out, n, "%s", s);
        size_t l = strlen(out);
        while (l && (out[l - 1] == ' ' || out[l - 1] == '\t')) out[--l] = 0;
    }
}

/* need_file: die Datei muss in einer FILE-Zeile genannt sein (wenn der CUE-Name nicht passt). */
static int cue_parse(const char *cuepath, const char *want, int need_file) {
    size_t n;
    unsigned char *raw = read_file(cuepath, &n);
    if (!raw) return 0;
    if (n > (1 << 20)) { free(raw); return 0; }
    unsigned char *start = raw;
    if (n >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) { start += 3; n -= 3; }
    char *txt;
    if (utf8_valid(start, n)) {
        txt = malloc(n + 1);
        if (txt) { memcpy(txt, start, n); txt[n] = 0; }
    } else {
        txt = cp1252_to_utf8(start, n);
    }
    free(raw);
    if (!txt) return 0;
    int nfiles = 0;
    for (char *l = txt; (l = strstr(l, "FILE ")); l += 5) nfiles++;
    int ours = !need_file && nfiles <= 1;
    typedef struct { double t; char title[200], perf[120]; } Tr;
    Tr *tr = NULL;
    int ntr = 0;
    char *save = NULL;
    for (char *line = strtok_r(txt, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        char v[256];
        if (!strncasecmp(line, "FILE ", 5)) {
            if (!ours || nfiles > 1 || need_file) {
                char b[256];
                cue_value(line + 5, v, sizeof v);
                /* Endung abschneiden: im CUE steht oft .mp3, obwohl die Datei eine .wav ist */
                char *q = strrchr(v, '"');
                if (q) *q = 0;
                char *sp = strrchr(v, ' '); /* FILE "x.wav" WAVE: Typ ist schon entfernt, bei FILE x.wav WAVE nicht */
                if (sp && v[0] != '"' && (!strcasecmp(sp + 1, "WAVE") || !strcasecmp(sp + 1, "MP3") || !strcasecmp(sp + 1, "BINARY")))
                    *sp = 0;
                base_noext(v, b, sizeof b);
                ours = !strcasecmp(b, want);
            }
            continue;
        }
        if (!ours) continue;
        if (!strncasecmp(line, "TRACK ", 6)) {
            Tr *nt = realloc(tr, sizeof *tr * (ntr + 1));
            if (!nt) break;
            tr = nt;
            memset(&tr[ntr], 0, sizeof *tr);
            tr[ntr].t = -1;
            ntr++;
        } else if (ntr && !strncasecmp(line, "TITLE ", 6)) {
            cue_value(line + 6, tr[ntr - 1].title, sizeof tr[ntr - 1].title);
        } else if (ntr && !strncasecmp(line, "PERFORMER ", 10)) {
            cue_value(line + 10, tr[ntr - 1].perf, sizeof tr[ntr - 1].perf);
        } else if (ntr && !strncasecmp(line, "INDEX 01 ", 9)) {
            int mm = 0, ss = 0, ff = 0;
            if (sscanf(line + 9, "%d:%d:%d", &mm, &ss, &ff) == 3) tr[ntr - 1].t = mm * 60 + ss + ff / 75.0;
        }
    }
    free(txt);
    int got = 0;
    for (int i = 0; i < ntr; i++) {
        if (tr[i].t < 0) continue;
        Cue *nc = realloc(g_cue, sizeof *g_cue * (g_ncue + 1));
        if (!nc) break;
        g_cue = nc;
        Cue *c = &g_cue[g_ncue++];
        c->t = tr[i].t;
        if (*tr[i].perf && *tr[i].title) snprintf(c->title, sizeof c->title, "%s – %s", tr[i].perf, tr[i].title);
        else if (*tr[i].title) snprintf(c->title, sizeof c->title, "%s", tr[i].title);
        else snprintf(c->title, sizeof c->title, "Titel %d", i + 1);
        got++;
    }
    free(tr);
    if (g_ncue > 1) qsort(g_cue, g_ncue, sizeof *g_cue, dbl_cmp); /* t steht vorne in Cue */
    return got;
}

static void cue_load(const char *audio) {
    free(g_cue);
    g_cue = NULL;
    g_ncue = 0;
    char dir[PATH_MAX], want[256];
    snprintf(dir, sizeof dir, "%s", audio);
    char *sl = strrchr(dir, '/');
    if (!sl) return;
    *sl = 0;
    base_noext(audio, want, sizeof want);
    for (int pass = 0; pass < 2 && !g_ncue; pass++) {
        DIR *d = opendir(dir);
        if (!d) return;
        struct dirent *e;
        while (!g_ncue && (e = readdir(d))) {
            if (strcasecmp(ext_of(e->d_name), "cue")) continue;
            char b[256], p[PATH_MAX];
            base_noext(e->d_name, b, sizeof b);
            int same = !strcasecmp(b, want);
            if ((pass == 0) != same) continue;
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            if (cue_parse(p, want, pass == 1)) dw_log("Trackliste: %d Titel aus %s", g_ncue, p);
        }
        closedir(d);
    }
}

/* Index des Titels, der bei pos läuft, sonst -1. */
static int cue_index(double pos) {
    int k = -1;
    for (int i = 0; i < g_ncue; i++)
        if (g_cue[i].t <= pos + 0.05) k = i;
    return k;
}

/* ---------------------------------------------------------------- Schrift */

enum { F_SMALL, F_MED, F_TITLE, F_TIME, NFONTS };
/* Zusätzliche Zeichen außerhalb Latin-1: – — ‘ ’ ‚ “ ” „ … € • */
static const int EXTRA_CP[] = { 0x2013, 0x2014, 0x2018, 0x2019, 0x201A, 0x201C, 0x201D, 0x201E, 0x2026, 0x20AC, 0x2022 };
#define NEXTRA ((int)(sizeof EXTRA_CP / sizeof *EXTRA_CP))
#define FIRST_CP 32
#define NUM_CP 224 /* 32..255: ASCII + Latin-1 (Umlaute, ß) */

typedef struct {
    stbtt_packedchar ch[NUM_CP];
    stbtt_packedchar ex[16];
    float px, ascent;
} Font;

static Font g_font[NFONTS];
static SDL_Texture *g_atlas;
static int g_atlas_w = 1024, g_atlas_h = 1024;
static SDL_Renderer *R;
static int W, H;
static float S = 1; /* Maßstab gegenüber 640x480 */

static unsigned char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = n > 0 ? malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (len) *len = b ? (size_t)n : 0;
    return b;
}

static unsigned char *find_font(const char *name) {
    const char *dirs[] = { env_or("DW_FONT_DIR", "."), "/usr/share/fonts/noto", "/usr/share/fonts/truetype/noto" };
    char p[PATH_MAX];
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(p, sizeof p, "%s/%s", dirs[i], name);
        unsigned char *b = read_file(p, NULL);
        if (b) return b;
    }
    dw_log("Schrift %s nicht gefunden", name);
    return NULL;
}

static int fonts_init(void) {
    static unsigned char *reg, *bold;
    reg = find_font("NotoSans-Regular.ttf");
    bold = find_font("NotoSans-Bold.ttf");
    if (!reg) return 0;
    if (!bold) bold = reg;
    const float sizes[NFONTS] = { 15, 19, 24, 38 };
    unsigned char *const files[NFONTS] = { reg, reg, bold, bold };
    for (;;) {
        unsigned char *pix = calloc((size_t)g_atlas_w * g_atlas_h, 1);
        stbtt_pack_context pc;
        int ok = pix && stbtt_PackBegin(&pc, pix, g_atlas_w, g_atlas_h, 0, 1, NULL);
        if (ok) {
            stbtt_PackSetOversampling(&pc, 1, 1);
            for (int i = 0; i < NFONTS && ok; i++) {
                float px = sizes[i] * S;
                stbtt_pack_range rg[2];
                memset(rg, 0, sizeof rg);
                rg[0].font_size = px;
                rg[0].first_unicode_codepoint_in_range = FIRST_CP;
                rg[0].num_chars = NUM_CP;
                rg[0].chardata_for_range = g_font[i].ch;
                rg[1].font_size = px;
                rg[1].array_of_unicode_codepoints = (int *)EXTRA_CP;
                rg[1].num_chars = NEXTRA;
                rg[1].chardata_for_range = g_font[i].ex;
                ok = stbtt_PackFontRanges(&pc, files[i], 0, rg, 2);
                stbtt_fontinfo fi;
                stbtt_InitFont(&fi, files[i], 0);
                int asc, desc, gap;
                stbtt_GetFontVMetrics(&fi, &asc, &desc, &gap);
                g_font[i].px = px;
                g_font[i].ascent = asc * stbtt_ScaleForPixelHeight(&fi, px);
            }
            stbtt_PackEnd(&pc);
        }
        if (ok) {
            SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, g_atlas_w, g_atlas_h, 32, SDL_PIXELFORMAT_RGBA32);
            for (int y = 0; y < g_atlas_h; y++) {
                Uint32 *row = (Uint32 *)((Uint8 *)s->pixels + y * s->pitch);
                for (int x = 0; x < g_atlas_w; x++)
                    row[x] = SDL_MapRGBA(s->format, 255, 255, 255, pix[y * g_atlas_w + x]);
            }
            g_atlas = SDL_CreateTextureFromSurface(R, s);
            SDL_FreeSurface(s);
            free(pix);
            if (g_atlas) SDL_SetTextureBlendMode(g_atlas, SDL_BLENDMODE_BLEND);
            return g_atlas != NULL;
        }
        free(pix);
        if (g_atlas_w >= 4096) return 0;
        g_atlas_w *= 2;
        g_atlas_h *= 2;
    }
}

typedef struct { Uint8 r, g, b, a; } Col;
static const Col C_BG = { 20, 22, 29, 255 }, C_PANEL = { 30, 33, 44, 255 }, C_TEXT = { 236, 238, 243, 255 },
                 C_MUTE = { 140, 146, 163, 255 }, C_BLUE = { 91, 140, 255, 255 }, C_BLUE2 = { 54, 82, 150, 255 },
                 C_ORANGE = { 255, 138, 60, 255 }, C_ORANGE2 = { 150, 80, 36, 255 }, C_SEL = { 44, 60, 102, 255 },
                 C_LINE = { 52, 56, 72, 255 }, C_WHITE = { 255, 255, 255, 255 };

static void set_col(Col c) { SDL_SetRenderDrawColor(R, c.r, c.g, c.b, c.a); }

static void fill(float x, float y, float w, float h, Col c) {
    SDL_Rect r = { (int)x, (int)y, (int)ceilf(w), (int)ceilf(h) };
    set_col(c);
    SDL_RenderFillRect(R, &r);
}

/* Dreieck mit Spitze nach dir: 0 links, 1 rechts, 2 oben, 3 unten (zeilenweise gefüllt). */
static void tri(float x, float y, float w, float h, int dir, Col c) {
    set_col(c);
    if (dir <= 1) {
        for (int i = 0; i < (int)w; i++) {
            float f = (dir == 1) ? 1.0f - (float)i / w : (float)i / w;
            float hh = h * f;
            SDL_Rect r = { (int)x + i, (int)(y + (h - hh) / 2), 1, (int)ceilf(hh) };
            SDL_RenderFillRect(R, &r);
        }
    } else {
        for (int i = 0; i < (int)h; i++) {
            float f = (dir == 2) ? (float)i / h : 1.0f - (float)i / h;
            float ww = w * f;
            SDL_Rect r = { (int)(x + (w - ww) / 2), (int)y + i, (int)ceilf(ww), 1 };
            SDL_RenderFillRect(R, &r);
        }
    }
}

/* UTF-8 -> Codepoint; \x01..\x04 sind Pfeil-Symbole (◀ ▶ ▲ ▼). */
static int next_cp(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    int c = *p;
    if (!c) return 0;
    if (c < 0x80) { *s += 1; return c; }
    if ((c & 0xE0) == 0xC0 && p[1]) { *s += 2; return ((c & 0x1F) << 6) | (p[1] & 0x3F); }
    if ((c & 0xF0) == 0xE0 && p[1] && p[2]) { *s += 3; return ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); }
    if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { *s += 4; return '?'; }
    *s += 1;
    return '?';
}

/* Liefert die Glyphendaten eines Zeichens (unbekannte Zeichen werden zu '?'). */
static const stbtt_packedchar *glyph(int f, int cp, const stbtt_packedchar **base, int *idx) {
    if (cp >= FIRST_CP && cp < FIRST_CP + NUM_CP) { *base = g_font[f].ch; *idx = cp - FIRST_CP; return &g_font[f].ch[*idx]; }
    for (int i = 0; i < NEXTRA; i++)
        if (EXTRA_CP[i] == cp) { *base = g_font[f].ex; *idx = i; return &g_font[f].ex[i]; }
    *base = g_font[f].ch; *idx = '?' - FIRST_CP;
    return &g_font[f].ch[*idx];
}

static float glyph_adv(int f, int cp) {
    if (cp >= 1 && cp <= 4) return g_font[f].px * 0.8f;
    const stbtt_packedchar *b;
    int i;
    return glyph(f, cp, &b, &i)->xadvance;
}

static float text_w(int f, const char *s) {
    float w = 0;
    int cp;
    while ((cp = next_cp(&s))) w += glyph_adv(f, cp);
    return w;
}

static float draw_glyph(int f, float x, float y, int cp, Col c) {
    if (cp >= 1 && cp <= 4) {
        float sz = g_font[f].px * 0.62f;
        float ty = y + g_font[f].ascent - g_font[f].px * 0.36f - sz / 2;
        int dir = cp == 1 ? 0 : cp == 2 ? 1 : cp == 3 ? 2 : 3;
        tri(x + g_font[f].px * 0.08f, ty, sz, sz, dir, c);
        return glyph_adv(f, cp);
    }
    const stbtt_packedchar *base;
    int idx;
    glyph(f, cp, &base, &idx);
    stbtt_aligned_quad q;
    float px = x, py = y + g_font[f].ascent;
    stbtt_GetPackedQuad(base, g_atlas_w, g_atlas_h, idx, &px, &py, &q, 0);
    SDL_Rect src = { (int)(q.s0 * g_atlas_w + .5f), (int)(q.t0 * g_atlas_h + .5f), (int)((q.s1 - q.s0) * g_atlas_w + .5f),
                     (int)((q.t1 - q.t0) * g_atlas_h + .5f) };
    SDL_Rect dst = { (int)floorf(q.x0 + .5f), (int)floorf(q.y0 + .5f), src.w, src.h };
    if (src.w > 0 && src.h > 0) SDL_RenderCopy(R, g_atlas, &src, &dst);
    return px - x;
}

/* Zeichnet Text (y = Oberkante). maxw > 0 kürzt mit "…". Liefert die Breite. */
static float text(int f, float x, float y, const char *s, Col c, float maxw) {
    SDL_SetTextureColorMod(g_atlas, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(g_atlas, c.a);
    float full = text_w(f, s);
    float lim = (maxw > 0 && full > maxw) ? maxw - glyph_adv(f, 0x2026) : 1e9f;
    float x0 = x;
    int cp;
    while ((cp = next_cp(&s))) {
        float a = glyph_adv(f, cp);
        if (x + a - x0 > lim) { x += draw_glyph(f, x, y, 0x2026, c); break; }
        x += draw_glyph(f, x, y, cp, c);
    }
    return x - x0;
}

static void text_right(int f, float xr, float y, const char *s, Col c) { text(f, xr - text_w(f, s), y, s, c, 0); }

static void fmt_time(char *b, size_t n, double s, int neg) {
    if (s < 0) s = 0;
    long t = (long)s;
    if (t >= 3600) snprintf(b, n, "%s%ld:%02ld:%02ld", neg ? "-" : "", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(b, n, "%s%ld:%02ld", neg ? "-" : "", t / 60, t % 60);
}

/* ---------------------------------------------------------------- Liste */

typedef struct {
    char name[256];
    int dir, kind;
    double dur; /* -2 = noch nicht ermittelt, -1 = unbekannt */
} Entry;

static Entry *g_ent;
static int g_nent, g_sel, g_top;
static char g_root[PATH_MAX], g_dir[PATH_MAX];

static int ent_cmp(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (!strcmp(x->name, "..")) return -1;
    if (!strcmp(y->name, "..")) return 1;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

static void list_load(const char *dir, const char *select_name) {
    snprintf(g_dir, sizeof g_dir, "%s", dir);
    prescan_set_dir(dir);
    free(g_ent);
    g_ent = NULL;
    g_nent = g_sel = g_top = 0;
    int cap = 0;
    DIR *d = opendir(dir);
    if (strcmp(g_dir, g_root)) {
        cap = 16;
        g_ent = calloc(cap, sizeof *g_ent);
        strcpy(g_ent[0].name, "..");
        g_ent[0].dir = 1;
        g_nent = 1;
    }
    if (!d) { dw_log("Ordner nicht lesbar: %s (%s)", dir, strerror(errno)); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[PATH_MAX];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (stat(p, &st)) continue;
        int isdir = S_ISDIR(st.st_mode), k = isdir ? K_NONE : kind_of(e->d_name);
        if (!isdir && k == K_NONE) continue;
        if (g_nent == cap) {
            cap = cap ? cap * 2 : 64;
            Entry *n = realloc(g_ent, sizeof *g_ent * cap);
            if (!n) break;
            g_ent = n;
        }
        Entry *x = &g_ent[g_nent++];
        snprintf(x->name, sizeof x->name, "%s", e->d_name);
        x->dir = isdir;
        x->kind = k;
        x->dur = -2;
    }
    closedir(d);
    qsort(g_ent, g_nent, sizeof *g_ent, ent_cmp);
    if (select_name)
        for (int i = 0; i < g_nent; i++)
            if (!strcmp(g_ent[i].name, select_name)) g_sel = i;
}

static void entry_path(const Entry *e, char *out, size_t n) { snprintf(out, n, "%s/%s", g_dir, e->name); }

static double entry_duration(Entry *e) {
    if (e->dur > -2) return e->dur;
    e->dur = -1;
    char p[PATH_MAX];
    entry_path(e, p, sizeof p);
    if (e->kind == K_WAV || e->kind == K_FLAC || e->kind == K_OGG) {
        Dec d;
        if (dec_open(&d, p, 0)) {
            e->dur = (double)d.frames / d.rate;
            dec_close(&d);
        }
    } else if (e->kind == K_MP3) { /* MP3: nur wenn die Wellenform schon einmal berechnet wurde */
        char c[PATH_MAX];
        wf_cache_name(p, c, sizeof c);
        FILE *f = fopen(c, "rb");
        WfHeader h;
        if (f) {
            if (fread(&h, sizeof h, 1, f) == 1 && h.magic == WF_MAGIC && h.rate) e->dur = (double)h.frames / h.rate;
            fclose(f);
        }
    }
    return e->dur;
}

static void display_name(const char *file, char *out, size_t n) {
    snprintf(out, n, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot && dot != out && kind_of(file) != K_NONE) *dot = 0;
    for (char *c = out; *c; c++) if (*c == '_') *c = ' ';
}

/* ------------------------------------------------------------- Bedienung */

enum { B_UP, B_DOWN, B_LEFT, B_RIGHT, B_OK, B_L1, B_R1, B_L2, B_R2, B_START, B_SELECT, NBTN };

static int g_held[NBTN], g_swallow[NBTN];
static Uint32 g_next_rep[NBTN];
static float g_stick_x;
static int g_quit;
static int g_pad_debug;

enum { V_LIST, V_PLAYER };
static int g_view = V_LIST;
static const int ZOOMS[] = { 10, 30, 60, 180, 600 };
static int g_zoom = 1;
static char g_msg[256];
static Uint32 g_msg_until;

/* Bildschirm aus: schwarz und kaum Rechenarbeit, der nächste Tastendruck weckt nur. */
static int g_dark;
static Uint32 g_last_input;

enum { M_NONE, M_PLAYER, M_SETTINGS };
static int g_menu, g_msel;
static double g_loop_pending = -1; /* Schleifen-Anfang gesetzt, Ende fehlt noch */

static void message(const char *m) {
    snprintf(g_msg, sizeof g_msg, "%s", m);
    g_msg_until = SDL_GetTicks() + 3000;
}

static void draw_list(void);

/* Sofort ein Bild zeigen, bevor etwas Langsames passiert (z. B. lange MP3 öffnen). */
static void busy(const char *msg) {
    if (g_dark) return; /* bei dunklem Bildschirm nicht aufblitzen */
    set_col(C_BG);
    SDL_RenderClear(R);
    if (g_view == V_LIST) draw_list();
    float w = text_w(F_MED, msg) + 40 * S, h = 50 * S;
    fill((W - w) / 2, (H - h) / 2, w, h, C_SEL);
    text(F_MED, (W - w) / 2 + 20 * S, (H - h) / 2 + (h - g_font[F_MED].px * 1.36f) / 2, msg, C_WHITE, 0);
    SDL_RenderPresent(R);
}

/* Öffnet einen Titel mit allem, was dazugehört (Wellenform, Trackliste, zuletzt gehört). */
static int start_track(const char *path, double start, int play) {
    remember_position();
    if (kind_of(path) == K_MP3) busy("MP3 wird geöffnet …");
    if (!player_open(path, start)) { message("Diese Datei lässt sich nicht abspielen."); return 0; }
    wf_start(path, P.dec.rate, P.dec.frames);
    cue_load(path);
    g_loop_pending = -1;
    prescan_set_skip(path);
    snprintf(CFG.last, sizeof CFG.last, "%s", path);
    cfg_save();
    player_set_paused(!play);
    g_last_input = SDL_GetTicks();
    return 1;
}

static void open_entry(Entry *e) {
    char p[PATH_MAX];
    if (e->dir) {
        if (!strcmp(e->name, "..")) {
            char from[256];
            const char *sl = strrchr(g_dir, '/');
            snprintf(from, sizeof from, "%s", sl ? sl + 1 : "");
            char up[PATH_MAX];
            snprintf(up, sizeof up, "%s", g_dir);
            char *s = strrchr(up, '/');
            if (s && s != up) *s = 0;
            list_load(up, from);
        } else {
            entry_path(e, p, sizeof p);
            list_load(p, NULL);
        }
        return;
    }
    entry_path(e, p, sizeof p);
    if (P.open && !strcmp(p, P.path)) { g_view = V_PLAYER; return; }
    if (!start_track(p, resume_get(p), 1)) return;
    e->dur = player_len();
    g_view = V_PLAYER;
}

/* Titel zu Ende: je nach Einstellung anhalten, weiter, Ordner oder Titel wiederholen. */
static void track_ended(void) {
    resume_set(P.path, 0);
    if (CFG.end_mode == END_TRACK) {
        player_seek(0);
        dw_log("Titel wird wiederholt");
        return;
    }
    if (CFG.end_mode == END_NEXT || CFG.end_mode == END_FOLDER) {
        char dir[PATH_MAX], cur[256], next[PATH_MAX] = "";
        snprintf(dir, sizeof dir, "%s", P.path);
        char *sl = strrchr(dir, '/');
        if (sl) {
            *sl = 0;
            snprintf(cur, sizeof cur, "%s", sl + 1);
            char **v;
            int n = folder_files(dir, &v), idx = -1;
            for (int i = 0; i < n; i++)
                if (!strcmp(v[i], cur)) idx = i;
            int ni = idx + 1;
            if (ni >= n) ni = CFG.end_mode == END_FOLDER ? 0 : -1;
            if (ni >= 0 && n > 0) snprintf(next, sizeof next, "%s/%s", dir, v[ni]);
            free_files(v, n);
        }
        if (*next && !strcmp(next, P.path)) { player_seek(0); return; }
        if (*next) {
            dw_log("Weiter mit %s", next);
            if (start_track(next, 0, 1)) return;
        }
    }
    player_set_paused(1);
    g_dark = 0;
    dw_log("Ende erreicht");
}

/* Sprungmarken: Titelanfänge aus der Trackliste und eigene Lesezeichen. */
static int marker_times(double *out, int max) {
    int n = 0;
    for (int i = 0; i < g_ncue && n < max; i++) out[n++] = g_cue[i].t;
    Marks *m = cur_marks();
    for (int i = 0; m && i < m->n && n < max; i++) out[n++] = m->t[i];
    qsort(out, n, sizeof *out, dbl_cmp);
    return n;
}

/* L1/R1: zum vorigen/nächsten Titel bzw. Lesezeichen, ohne Marken eine Minute. */
static void jump_marker(int dir) {
    double t[1024 + MAXMARKS];
    int n = marker_times(t, (int)(sizeof t / sizeof *t));
    double pos = player_pos();
    if (!n) { player_seek(pos + 60 * dir); return; }
    if (dir < 0) {
        /* wie beim CD-Spieler: erst zum Anfang des laufenden Stücks, kurz danach zum vorigen */
        double best = 0;
        for (int i = 0; i < n; i++)
            if (t[i] <= pos - 3) best = t[i];
        player_seek(best);
    } else {
        for (int i = 0; i < n; i++)
            if (t[i] > pos + 0.5) { player_seek(t[i]); return; }
        player_seek(pos + 60);
    }
}

/* ------------------------------------------------------------------ Menü */

enum { MI_MARK, MI_LOOP, MI_SETTINGS, MI_QUIT, MI_CLOSE, N_MI };
enum { SI_SCREEN, SI_END, SI_RESUME, SI_AUTOSTART, SI_PRESCAN, SI_COLOR, SI_CLOCK, SI_QUIT, SI_BACK, N_SI };

static void player_menu_label(int id, char *out, size_t n) {
    char t[32];
    double pos = player_pos();
    switch (id) {
    case MI_MARK:
        fmt_time(t, sizeof t, pos, 0);
        if (mark_near(pos) >= 0) snprintf(out, n, "Lesezeichen hier entfernen");
        else snprintf(out, n, "Lesezeichen setzen (bei %s)", t);
        break;
    case MI_LOOP:
        if (player_loop_on()) snprintf(out, n, "Schleife beenden");
        else if (g_loop_pending >= 0) snprintf(out, n, "Schleife: Ende hier setzen");
        else snprintf(out, n, "Schleife: Anfang hier setzen");
        break;
    case MI_SETTINGS: snprintf(out, n, "Einstellungen"); break;
    case MI_QUIT: snprintf(out, n, "Dauerwelle beenden"); break;
    default: snprintf(out, n, "Schließen"); break;
    }
}

static const char *setting_name(int id) {
    static const char *names[N_SI] = { "Bildschirm aus beim Abspielen", "Am Ende eines Titels", "Beim Start weiterhören",
                                       "Autostart beim Einschalten",
                                       "Wellenformen vorab berechnen", "Farbige Wellenform", "Uhrzeit anzeigen",
                                       "Dauerwelle beenden", "Zurück" };
    return names[id];
}

static const char *setting_value(int id) {
    static const char *off[] = { "nie", "nach 30 s", "nach 1 min", "nach 5 min" };
    static const char *end[] = { "anhalten", "nächster Titel", "Ordner wiederholen", "Titel wiederholen" };
    switch (id) {
    case SI_SCREEN: return off[CFG.screen_off];
    case SI_END: return end[CFG.end_mode];
    case SI_RESUME: return CFG.resume_start ? "an" : "aus";
    case SI_AUTOSTART: return CFG.autostart ? "an" : "aus";
    case SI_PRESCAN: return CFG.prescan ? "an" : "aus";
    case SI_COLOR: return CFG.color_wave ? "an" : "aus";
    case SI_CLOCK: return CFG.clock ? "an" : "aus";
    }
    return "";
}

static void setting_change(int id, int d) {
    switch (id) {
    case SI_SCREEN: CFG.screen_off = (CFG.screen_off + d + N_SCREEN_OFF) % N_SCREEN_OFF; break;
    case SI_END: CFG.end_mode = (CFG.end_mode + d + N_END) % N_END; break;
    case SI_RESUME: CFG.resume_start = !CFG.resume_start; break;
    case SI_AUTOSTART: CFG.autostart = !CFG.autostart; break;
    case SI_PRESCAN: CFG.prescan = !CFG.prescan; SDL_AtomicSet(&g_ps_on, CFG.prescan); break;
    case SI_COLOR: CFG.color_wave = !CFG.color_wave; break;
    case SI_CLOCK: CFG.clock = !CFG.clock; break;
    default: return;
    }
    dw_log("Einstellung: %s = %s", setting_name(id), setting_value(id));
    cfg_save();
}

static void loop_action(void) {
    double pos = player_pos();
    char a[32], b[32], m[128];
    if (player_loop_on()) {
        player_set_loop(-1, 0);
        message("Schleife beendet");
    } else if (g_loop_pending < 0) {
        g_loop_pending = pos;
        message("Anfang gesetzt – im Menü das Ende setzen");
    } else if (fabs(pos - g_loop_pending) < 0.5) {
        message("Schleife zu kurz – etwas weiter laufen lassen");
        return;
    } else {
        double x = fmin(pos, g_loop_pending), y = fmax(pos, g_loop_pending);
        player_set_loop(x, y);
        g_loop_pending = -1;
        fmt_time(a, sizeof a, x, 0);
        fmt_time(b, sizeof b, y, 0);
        snprintf(m, sizeof m, "Schleife %s – %s", a, b);
        message(m);
        dw_log("%s", m);
    }
}

static void menu_activate(void) {
    if (g_menu == M_PLAYER) {
        switch (g_msel) {
        case MI_MARK: {
            int r = mark_toggle(player_pos());
            message(r > 0 ? "Lesezeichen gesetzt" : r == 0 ? "Lesezeichen entfernt" : "Zu viele Lesezeichen");
            g_menu = M_NONE;
            break;
        }
        case MI_LOOP: loop_action(); g_menu = M_NONE; break;
        case MI_SETTINGS: g_menu = M_SETTINGS; g_msel = 0; break;
        case MI_QUIT: g_quit = 1; break;
        default: g_menu = M_NONE; break;
        }
        return;
    }
    if (g_msel == SI_QUIT) g_quit = 1;
    else if (g_msel == SI_BACK) g_menu = M_NONE;
    else setting_change(g_msel, 1);
}

static void menu_press(int b) {
    int n = g_menu == M_PLAYER ? N_MI : N_SI;
    switch (b) {
    case B_UP: g_msel = (g_msel + n - 1) % n; break;
    case B_DOWN: g_msel = (g_msel + 1) % n; break;
    case B_LEFT: case B_RIGHT:
        if (g_menu == M_SETTINGS) setting_change(g_msel, b == B_RIGHT ? 1 : -1);
        break;
    case B_OK: menu_activate(); break;
    case B_START: g_menu = M_NONE; break;
    }
}

static void select_released(void) {
    if (g_menu) { g_menu = M_NONE; return; }
    g_menu = (g_view == V_PLAYER && P.open) ? M_PLAYER : M_SETTINGS;
    g_msel = 0;
}

static void press(int b) {
    if (g_pad_debug) dw_log("Taste %d", b);
    if (b == B_START && g_held[B_SELECT]) { g_quit = 1; return; }
    if (b == B_SELECT && g_held[B_START]) { g_quit = 1; return; }
    if (g_menu) { menu_press(b); return; }
    if (g_view == V_LIST) {
        int vis = (int)((H - 64 * S - 34 * S) / (34 * S));
        if (vis < 1) vis = 1;
        switch (b) {
        case B_UP: if (g_sel > 0) g_sel--; else g_sel = g_nent - 1; break;
        case B_DOWN: if (g_sel < g_nent - 1) g_sel++; else g_sel = 0; break;
        case B_L1: g_sel -= vis; if (g_sel < 0) g_sel = 0; break;
        case B_R1: g_sel += vis; if (g_sel >= g_nent) g_sel = g_nent - 1; break;
        case B_OK: case B_RIGHT: if (g_nent > 0 && g_sel >= 0) open_entry(&g_ent[g_sel]); break;
        case B_LEFT:
            if (g_nent > 0 && !strcmp(g_ent[0].name, "..")) open_entry(&g_ent[0]);
            break;
        case B_START: if (P.open) g_view = V_PLAYER; break;
        }
        if (g_sel < 0) g_sel = 0;
        return;
    }
    switch (b) {
    case B_OK:
        if (P.ended) { player_seek(0); player_set_paused(0); }
        else { player_set_paused(!P.paused); if (P.paused) remember_position(); }
        break;
    case B_LEFT: player_seek(player_pos() - 10); break;
    case B_RIGHT: player_seek(player_pos() + 10); break;
    case B_L1: jump_marker(-1); break;
    case B_R1: jump_marker(1); break;
    case B_L2: player_seek(player_pos() - 600); break;
    case B_R2: player_seek(player_pos() + 600); break;
    case B_UP: if (g_zoom > 0) g_zoom--; break;
    case B_DOWN: if (g_zoom < (int)(sizeof ZOOMS / sizeof *ZOOMS) - 1) g_zoom++; break;
    case B_START: remember_position(); g_view = V_LIST; break;
    }
}

static void wake(void) {
    g_dark = 0;
    g_last_input = SDL_GetTicks();
    dw_log("Bildschirm an");
}

static void btn(int b, int down) {
    if (b < 0) return;
    if (down) g_last_input = SDL_GetTicks();
    if (down && g_dark) { /* nur aufwecken, nicht auch noch pausieren */
        wake();
        g_swallow[b] = 1;
        return;
    }
    if (down && !g_held[b] && !g_swallow[b]) {
        g_held[b] = 1;
        g_next_rep[b] = SDL_GetTicks() + 380;
        press(b);
    } else if (!down) {
        int was = g_held[b];
        g_held[b] = 0;
        if (g_swallow[b]) { g_swallow[b] = 0; return; }
        if (b == B_SELECT && was && !g_quit) select_released();
    }
}

static void key_repeats(void) {
    Uint32 now = SDL_GetTicks();
    static const int rep[] = { B_UP, B_DOWN, B_LEFT, B_RIGHT, B_L1, B_R1 };
    for (size_t i = 0; i < sizeof rep / sizeof *rep; i++) {
        int b = rep[i];
        if (g_held[b] && now >= g_next_rep[b]) {
            g_next_rep[b] = now + (g_view == V_LIST ? 70 : 140);
            press(b);
        }
    }
}

static int map_cbutton(int b) {
    switch (b) {
    case SDL_CONTROLLER_BUTTON_A: case SDL_CONTROLLER_BUTTON_B: case SDL_CONTROLLER_BUTTON_X:
    case SDL_CONTROLLER_BUTTON_Y: return B_OK; /* alle vier Knöpfe: egal wie das Gerät sie benennt */
    case SDL_CONTROLLER_BUTTON_DPAD_UP: return B_UP;
    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return B_DOWN;
    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return B_LEFT;
    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return B_RIGHT;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return B_L1;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return B_R1;
    case SDL_CONTROLLER_BUTTON_START: return B_START;
    case SDL_CONTROLLER_BUTTON_BACK: return B_SELECT;
    case SDL_CONTROLLER_BUTTON_GUIDE: return B_SELECT;
    }
    return -1;
}

static int map_key(SDL_Keycode k) {
    switch (k) {
    case SDLK_UP: return B_UP;
    case SDLK_DOWN: return B_DOWN;
    case SDLK_LEFT: return B_LEFT;
    case SDLK_RIGHT: return B_RIGHT;
    case SDLK_RETURN: case SDLK_SPACE: case SDLK_KP_ENTER: return B_OK;
    case SDLK_PAGEUP: return B_L1;
    case SDLK_PAGEDOWN: return B_R1;
    case SDLK_HOME: return B_L2;
    case SDLK_END: return B_R2;
    case SDLK_ESCAPE: case SDLK_TAB: return B_START;
    case SDLK_BACKSPACE: case SDLK_m: return B_SELECT;
    }
    return -1;
}

/* Rohe Joystick-Belegung, falls SDL keine Controller-Zuordnung kennt (über pad.conf änderbar). */
static int g_raw_map[32];

static void raw_map_init(void) {
    for (int i = 0; i < 32; i++) g_raw_map[i] = B_OK;
    static const struct { const char *env; int b; } m[] = {
        { "DW_BTN_L1", B_L1 }, { "DW_BTN_R1", B_R1 }, { "DW_BTN_L2", B_L2 }, { "DW_BTN_R2", B_R2 },
        { "DW_BTN_START", B_START }, { "DW_BTN_SELECT", B_SELECT }, { "DW_BTN_UP", B_UP },
        { "DW_BTN_DOWN", B_DOWN }, { "DW_BTN_LEFT", B_LEFT }, { "DW_BTN_RIGHT", B_RIGHT },
    };
    for (size_t i = 0; i < sizeof m / sizeof *m; i++) {
        const char *v = getenv(m[i].env);
        if (v && *v) {
            int n = atoi(v);
            if (n >= 0 && n < 32) g_raw_map[n] = m[i].b;
        }
    }
}

static SDL_GameController *g_pad;
static SDL_Joystick *g_joy;

static void open_pads(void) {
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (SDL_IsGameController(i)) {
            if (g_pad) continue;
            g_pad = SDL_GameControllerOpen(i);
            if (g_pad) {
                char *map = SDL_GameControllerMapping(g_pad);
                char guid[64];
                SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof guid);
                dw_log("Controller: %s (GUID %s)", SDL_GameControllerName(g_pad), guid);
                dw_log("Zuordnung: %s", map ? map : "-");
                SDL_free(map);
            }
        } else if (!g_joy && !g_pad) {
            g_joy = SDL_JoystickOpen(i);
            if (g_joy)
                dw_log("Joystick ohne Zuordnung: %s (%d Tasten, %d Achsen, %d Hats) – rohe Belegung aktiv",
                       SDL_JoystickName(g_joy), SDL_JoystickNumButtons(g_joy), SDL_JoystickNumAxes(g_joy),
                       SDL_JoystickNumHats(g_joy));
        }
    }
}

static void release_all(void) {
    for (int b = 0; b < NBTN; b++) g_held[b] = 0;
    g_stick_x = 0;
}

/* Controller abgezogen oder neu erkannt: alten Griff schließen, damit ein neuer geöffnet werden kann. */
static void pad_removed(SDL_JoystickID id) {
    if (g_pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad)) == id) {
        dw_log("Controller getrennt");
        SDL_GameControllerClose(g_pad);
        g_pad = NULL;
    }
    if (g_joy && SDL_JoystickInstanceID(g_joy) == id) {
        dw_log("Joystick getrennt");
        SDL_JoystickClose(g_joy);
        g_joy = NULL;
    }
    release_all();
    open_pads();
}

static void handle_event(SDL_Event *e) {
    static int l2, r2, hat;
    switch (e->type) {
    case SDL_QUIT: g_quit = 1; break;
    case SDL_KEYDOWN:
        if (e->key.repeat) break;
        if (e->key.keysym.sym == SDLK_q) { g_quit = 1; break; }
        btn(map_key(e->key.keysym.sym), 1);
        break;
    case SDL_KEYUP: btn(map_key(e->key.keysym.sym), 0); break;
    case SDL_CONTROLLERDEVICEADDED: open_pads(); break;
    case SDL_CONTROLLERDEVICEREMOVED:
    case SDL_JOYDEVICEREMOVED: pad_removed(e->cdevice.which); break;
    case SDL_CONTROLLERBUTTONDOWN:
        if (g_pad_debug) dw_log("Controller-Taste %d", e->cbutton.button);
        btn(map_cbutton(e->cbutton.button), 1);
        break;
    case SDL_CONTROLLERBUTTONUP: btn(map_cbutton(e->cbutton.button), 0); break;
    case SDL_CONTROLLERAXISMOTION: {
        int v = e->caxis.value;
        if (e->caxis.axis == SDL_CONTROLLER_AXIS_LEFTX) g_stick_x = v / 32767.0f;
        else if (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
            int d = v > 16000;
            if (d != l2) btn(B_L2, l2 = d);
        } else if (e->caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
            int d = v > 16000;
            if (d != r2) btn(B_R2, r2 = d);
        }
        break;
    }
    case SDL_JOYDEVICEADDED: open_pads(); break;
    case SDL_JOYBUTTONDOWN:
        if (g_pad) break;
        dw_log("Joystick-Taste %d", e->jbutton.button);
        if (e->jbutton.button < 32) btn(g_raw_map[e->jbutton.button], 1);
        break;
    case SDL_JOYBUTTONUP:
        if (g_pad) break;
        if (e->jbutton.button < 32) btn(g_raw_map[e->jbutton.button], 0);
        break;
    case SDL_JOYHATMOTION:
        if (g_pad) break;
        {
            int v = e->jhat.value;
            int bits[4] = { SDL_HAT_UP, SDL_HAT_DOWN, SDL_HAT_LEFT, SDL_HAT_RIGHT };
            for (int i = 0; i < 4; i++)
                if ((v & bits[i]) != (hat & bits[i])) btn(B_UP + i, (v & bits[i]) != 0);
            hat = v;
        }
        break;
    case SDL_JOYAXISMOTION:
        if (!g_pad && e->jaxis.axis == 0) g_stick_x = e->jaxis.value / 32767.0f;
        break;
    }
}

/* Testskript: DW_SCRIPT="30:DOWN,40:OK,90:START" drückt Tasten in bestimmten Bildern. */
static void run_script(long frame) {
    static const char *names[NBTN] = { "UP", "DOWN", "LEFT", "RIGHT", "OK", "L1", "R1", "L2", "R2", "START", "SELECT" };
    const char *sc = getenv("DW_SCRIPT");
    if (!sc) return;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", sc);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char *colon = strchr(tok, ':');
        if (!colon || atol(tok) != frame) continue;
        for (int b = 0; b < NBTN; b++)
            if (!strcmp(colon + 1, names[b])) {
                dw_log("Skript: %s", names[b]);
                btn(b, 1);
                btn(b, 0);
            }
    }
}

/* Linker Stick: stufenloses Spulen, bis 2 Minuten pro Sekunde. */
static void stick_scrub(void) {
    static Uint32 last;
    static double acc;
    Uint32 now = SDL_GetTicks();
    float a = fabsf(g_stick_x);
    if (a >= 0.3f) {
        g_last_input = now;
        if (g_dark) wake();
    }
    if (g_view != V_PLAYER || !P.open || g_menu || a < 0.3f) { last = now; acc = 0; return; }
    float v = (a - 0.3f) / 0.7f;
    double speed = 4 + 116.0 * v * v;
    acc += (g_stick_x < 0 ? -speed : speed) * (now - last) / 1000.0;
    last = now;
    static Uint32 last_seek;
    if (now - last_seek >= 120 && fabs(acc) > 0.05) {
        player_seek(player_pos() + acc);
        acc = 0;
        last_seek = now;
    }
}

/* -------------------------------------------------------------- Zeichnen */

static void hint_bar(const char *s) {
    float h = 30 * S;
    fill(0, H - h, W, h, C_PANEL);
    text(F_SMALL, 14 * S, H - h + (h - g_font[F_SMALL].px * 1.36f) / 2, s, C_MUTE, W - 28 * S);
}

static const Col C_CUE = { 255, 206, 84, 255 }, C_MARK = { 96, 214, 140, 255 }, C_LOOP = { 110, 215, 255, 255 },
                 C_RED = { 240, 84, 84, 255 };

static void fill_blend(float x, float y, float w, float h, Col c) {
    SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_BLEND);
    fill(x, y, w, h, c);
    SDL_SetRenderDrawBlendMode(R, SDL_BLENDMODE_NONE);
}

/* ------------------------------------------------------- Akku und Uhrzeit */

static int g_bat_pct = -1;
static SDL_PowerState g_bat_state = SDL_POWERSTATE_UNKNOWN;
static Uint32 g_bat_next;

static void status_poll(void) {
    Uint32 now = SDL_GetTicks();
    if (g_bat_next && now < g_bat_next) return;
    g_bat_next = now + 30000; /* alle 30 s reicht */
    int pct = -1;
    g_bat_state = SDL_GetPowerInfo(NULL, &pct);
    g_bat_pct = pct;
}

/* Zeichnet Uhrzeit und Akku rechtsbündig bei xr; liefert die belegte Breite. */
static float draw_status(float xr, float y) {
    float x = xr;
    int bat = g_bat_pct >= 0 && g_bat_state != SDL_POWERSTATE_NO_BATTERY && g_bat_state != SDL_POWERSTATE_UNKNOWN;
    if (bat) {
        char t[16];
        snprintf(t, sizeof t, "%d %%", g_bat_pct);
        float tw = text_w(F_SMALL, t);
        x -= tw;
        text(F_SMALL, x, y, t, C_MUTE, 0);
        float bw = 22 * S, bh = 11 * S, by = y + (g_font[F_SMALL].px * 1.36f - bh) / 2;
        x -= bw + 8 * S;
        int charging = g_bat_state == SDL_POWERSTATE_CHARGING || g_bat_state == SDL_POWERSTATE_CHARGED;
        Col c = charging ? C_MARK : g_bat_pct <= 15 ? C_RED : C_MUTE;
        fill(x, by, bw, 1 * S, C_MUTE);
        fill(x, by + bh - 1 * S, bw, 1 * S, C_MUTE);
        fill(x, by, 1 * S, bh, C_MUTE);
        fill(x + bw - 1 * S, by, 1 * S, bh, C_MUTE);
        fill(x + bw, by + bh * 0.3f, 2 * S, bh * 0.4f, C_MUTE);
        fill(x + 2 * S, by + 2 * S, (bw - 4 * S) * (g_bat_pct > 100 ? 100 : g_bat_pct) / 100.0f, bh - 4 * S, c);
    }
    if (CFG.clock) {
        time_t now = time(NULL);
        struct tm tm;
        /* ohne Netz und Pufferbatterie stimmt die Uhr oft nicht: nur ein plausibles Datum anzeigen */
        if (localtime_r(&now, &tm) && tm.tm_year + 1900 >= 2025) {
            char t[16];
            strftime(t, sizeof t, "%H:%M", &tm);
            if (bat) x -= 14 * S;
            x -= text_w(F_SMALL, t);
            text(F_SMALL, x, y, t, C_MUTE, 0);
        }
    }
    return xr - x;
}

/* ---------------------------------------------------------------- Liste */

static void draw_list(void) {
    float pad = 16 * S;
    text(F_TITLE, pad, 14 * S, "Musik", C_TEXT, 0);
    float sw = draw_status(W - pad, 22 * S);
    const char *rel = g_dir + strlen(g_root);
    if (*rel == '/') rel++;
    float rx = pad + text_w(F_TITLE, "Musik") + 14 * S;
    if (*rel) text(F_SMALL, rx, 22 * S, rel, C_MUTE, W - rx - pad - sw - 16 * S);
    float y0 = 64 * S, rh = 34 * S;
    int vis = (int)((H - y0 - 34 * S) / rh);
    if (vis < 1) vis = 1;
    if (g_sel < g_top) g_top = g_sel;
    if (g_sel >= g_top + vis) g_top = g_sel - vis + 1;
    if (g_nent == 0 || (g_nent == 1 && !strcmp(g_ent[0].name, ".."))) {
        text(F_MED, pad, y0 + 30 * S, "Keine Musik gefunden.", C_TEXT, 0);
        text(F_SMALL, pad, y0 + 62 * S, "WAV-, MP3-, FLAC- oder OGG-Dateien in den Ordner »music« legen.", C_MUTE,
             W - 2 * pad);
    }
    for (int i = g_top; i < g_nent && i < g_top + vis; i++) {
        Entry *e = &g_ent[i];
        float y = y0 + (i - g_top) * rh;
        if (i == g_sel) fill(pad * 0.5f, y, W - pad, rh - 2 * S, C_SEL);
        float ty = y + (rh - g_font[F_MED].px * 1.36f) / 2 - 1 * S;
        char name[300], right[64] = "";
        char p[PATH_MAX];
        float ix = pad;
        if (e->dir) {
            Col c = C_MUTE;
            fill(ix, y + rh * 0.32f, 18 * S, 12 * S, c);
            fill(ix, y + rh * 0.26f, 8 * S, 4 * S, c);
            snprintf(name, sizeof name, "%s", strcmp(e->name, "..") ? e->name : "Zurück");
        } else {
            entry_path(e, p, sizeof p);
            int playing = P.open && !strcmp(p, P.path);
            if (playing) tri(ix + 2 * S, y + rh * 0.3f, 12 * S, 13 * S, 1, C_ORANGE);
            else fill(ix + 6 * S, y + rh * 0.42f, 6 * S, 6 * S, C_BLUE2);
            display_name(e->name, name, sizeof name);
            double d = entry_duration(e);
            double r = resume_get(p);
            char t[32];
            if (r > 0) { fmt_time(t, sizeof t, r, 0); snprintf(right, sizeof right, "bei %s", t); }
            if (d > 0) {
                fmt_time(t, sizeof t, d, 0);
                size_t l = strlen(right);
                snprintf(right + l, sizeof right - l, "%s%s", l ? "  ·  " : "", t);
            }
        }
        float rw = *right ? text_w(F_SMALL, right) + 12 * S : 0;
        text(F_MED, ix + 28 * S, ty, name, i == g_sel ? C_WHITE : C_TEXT, W - ix - 28 * S - pad - rw);
        if (*right) text_right(F_SMALL, W - pad, y + (rh - g_font[F_SMALL].px * 1.36f) / 2, right, C_MUTE);
    }
    if (g_nent > vis) { /* Bildlaufleiste */
        float th = (H - y0 - 34 * S) - 4 * S;
        float bh = th * vis / g_nent, by = y0 + th * g_top / g_nent;
        fill(W - 5 * S, by, 3 * S, bh, C_LINE);
    }
    hint_bar(P.open ? "\x03\x04 Auswählen     A Abspielen     \x01 Zurück     START Player     SELECT Menü"
                    : "\x03\x04 Auswählen     A Abspielen     \x01 Zurück     SELECT Menü");
    text_right(F_SMALL, W - 14 * S, H - 30 * S + (30 * S - g_font[F_SMALL].px * 1.36f) / 2, "Dauerwelle", C_BLUE2);
}

/* --------------------------------------------------------------- Player */

/* Übersicht: Spitzenwert je Spalte, neu berechnet wenn sich etwas geändert hat. */
static uint8_t *g_ov_p, *g_ov_r, *g_ov_b;
static int g_ov_w, g_ov_ready = -1, g_ov_gen = -1;

static void overview_update(int w) {
    int ready = SDL_AtomicGet(&WF.ready);
    if (w == g_ov_w && ready == g_ov_ready && g_ov_gen == g_wf_gen) return;
    if (w != g_ov_w) {
        free(g_ov_p); free(g_ov_r); free(g_ov_b);
        g_ov_p = calloc(w, 1); g_ov_r = calloc(w, 1); g_ov_b = calloc(w, 3);
        g_ov_w = g_ov_p && g_ov_r && g_ov_b ? w : 0;
    }
    g_ov_ready = ready;
    g_ov_gen = g_wf_gen;
    if (!g_ov_w) return;
    for (int x = 0; x < g_ov_w; x++) {
        uint64_t b0 = (uint64_t)WF.nblocks * x / g_ov_w, b1 = (uint64_t)WF.nblocks * (x + 1) / g_ov_w;
        if (b1 <= b0) b1 = b0 + 1;
        uint8_t p = 0, r = 0, bl = 0, bm = 0, bh = 0;
        for (uint64_t b = b0; b < b1 && b < (uint64_t)ready; b++) {
            if (WF.peak[b] > p) p = WF.peak[b];
            if (WF.rms[b] > r) r = WF.rms[b];
            if (WF.band[3 * b] > bl) bl = WF.band[3 * b];
            if (WF.band[3 * b + 1] > bm) bm = WF.band[3 * b + 1];
            if (WF.band[3 * b + 2] > bh) bh = WF.band[3 * b + 2];
        }
        g_ov_p[x] = p;
        g_ov_r[x] = r;
        g_ov_b[3 * x] = bl; g_ov_b[3 * x + 1] = bm; g_ov_b[3 * x + 2] = bh;
    }
}

static float wave_gain(void) {
    int mx = SDL_AtomicGet(&WF.maxpeak);
    if (mx < 8) return 1;
    float g = 245.0f / mx;
    return g > 4 ? 4 : g;
}

/* Farbe aus den Frequenzbändern: anteilig gemischt aus Bass (rot), Mitten (grün) und Höhen (blau). */
static Col band_col(int lo, int mi, int hi, int past, int strong) {
    float l = (float)lo * lo, m = (float)mi * mi, h = (float)hi * hi, sum = l + m + h; /* Energie statt Amplitude */
    if (sum < 1) { l = m = h = 1; sum = 3; }
    l /= sum; m /= sum; h /= sum;
    float r = 255 * l + 70 * m + 60 * h, g = 70 * l + 225 * m + 130 * h, b = 50 * l + 80 * m + 255 * h;
    float k = (strong ? 1.0f : 0.55f) * (past ? 0.42f : 1.0f);
    Col c = { (Uint8)fminf(255, r * k), (Uint8)fminf(255, g * k), (Uint8)fminf(255, b * k), 255 };
    return c;
}

#define MAXCOLS 4096
static SDL_Rect g_rc[4][MAXCOLS];

/* Spalte zeichnen: farbig sofort, sonst gesammelt für vier große Füllaufrufe. */
static void wave_col(int x, float mid, float hp, float hr, int past, int colored, const uint8_t *band, int *n, int extra) {
    SDL_Rect a = { x, (int)(mid - hp), 1, (int)(2 * hp) + extra }, c = { x, (int)(mid - hr), 1, (int)(2 * hr) + extra };
    if (colored) {
        set_col(band_col(band[0], band[1], band[2], past, 0));
        SDL_RenderFillRect(R, &a);
        if (hr >= 1) { set_col(band_col(band[0], band[1], band[2], past, 1)); SDL_RenderFillRect(R, &c); }
        return;
    }
    g_rc[past ? 0 : 2][n[past ? 0 : 2]++] = a;
    if (hr >= 1) g_rc[past ? 1 : 3][n[past ? 1 : 3]++] = c;
}

static void wave_flush(int *n) {
    set_col(C_ORANGE2); SDL_RenderFillRects(R, g_rc[0], n[0]);
    set_col(C_ORANGE); SDL_RenderFillRects(R, g_rc[1], n[1]);
    set_col(C_BLUE2); SDL_RenderFillRects(R, g_rc[2], n[2]);
    set_col(C_BLUE); SDL_RenderFillRects(R, g_rc[3], n[3]);
}

/* Marken in einem Zeitfenster: Schleife (Fläche), Titelanfänge (gelb), Lesezeichen (grün). */
static void draw_marks(double t0, double pxs, float x0, float x1, float y0, float y1, int big) {
    double rate = player_rate();
    if (player_loop_on() || g_loop_pending >= 0) {
        double a = player_loop_on() ? P.loop_a / rate : g_loop_pending, b = player_loop_on() ? P.loop_b / rate : -1;
        float xa = (float)(x0 + (a - t0) * pxs);
        if (b >= 0) {
            float xb = (float)(x0 + (b - t0) * pxs);
            float l = fmaxf(xa, x0), r = fminf(xb, x1);
            if (r > l) fill_blend(l, y0, r - l, y1 - y0, (Col){ C_LOOP.r, C_LOOP.g, C_LOOP.b, 40 });
            if (xb >= x0 && xb <= x1) fill(xb, y0, 1 * S, y1 - y0, C_LOOP);
        }
        if (xa >= x0 && xa <= x1) fill(xa, y0, 1 * S, y1 - y0, C_LOOP);
    }
    for (int i = 0; i < g_ncue; i++) {
        float x = (float)(x0 + (g_cue[i].t - t0) * pxs);
        if (x < x0 || x > x1) continue;
        if (big) {
            fill(x, y0, 1 * S, y1 - y0, C_CUE);
            char t[8];
            snprintf(t, sizeof t, "%d", i + 1);
            text(F_SMALL, x + 3 * S, y0 + 2 * S, t, C_CUE, 0);
        } else {
            fill(x, y1 - 7 * S, 1 * S, 7 * S, C_CUE);
        }
    }
    Marks *m = cur_marks();
    for (int i = 0; m && i < m->n; i++) {
        float x = (float)(x0 + (m->t[i] - t0) * pxs);
        if (x < x0 || x > x1) continue;
        if (big) fill(x, y0, 1 * S, y1 - y0, C_MARK);
        tri(x - 5 * S, y0 - (big ? 0 : 9 * S), 11 * S, 8 * S, 3, C_MARK);
    }
}

static void draw_player(void) {
    float pad = 16 * S;
    char t[64];
    double pos = player_pos(), len = player_len();
    int ci = cue_index(pos);
    /* Kopf */
    char line1[300] = "", name[300] = "";
    if (P.open) {
        const char *sl = strrchr(P.path, '/');
        display_name(sl ? sl + 1 : P.path, name, sizeof name);
        size_t rl = strlen(g_root);
        if (sl && !strncmp(P.path, g_root, rl)) {
            const char *start = P.path + rl;
            if (*start == '/') start++;
            if (start < sl) snprintf(line1, sizeof line1, "%.*s", (int)(sl - start), start);
        }
        if (ci >= 0) { /* mit Trackliste: oben der Mix, groß das laufende Stück */
            snprintf(line1, sizeof line1, "%s  ·  Titel %d von %d", name, ci + 1, g_ncue);
            snprintf(name, sizeof name, "%s", g_cue[ci].title);
        }
    }
    float sw = draw_status(W - pad, 10 * S);
    text(F_SMALL, pad, 10 * S, *line1 ? line1 : "Musik", C_MUTE, W - 2 * pad - sw - 16 * S);
    text(F_TITLE, pad, 28 * S, *name ? name : "Kein Titel geladen", C_TEXT, W - 2 * pad);

    /* große, mitlaufende Wellenform */
    float wy0 = 76 * S, wy1 = 290 * S, mid = (wy0 + wy1) / 2, half = (wy1 - wy0) / 2 - 4 * S;
    fill(0, wy0, W, wy1 - wy0, C_PANEL);
    int ready = SDL_AtomicGet(&WF.ready);
    float gain = wave_gain();
    double zs = ZOOMS[g_zoom];
    double pps = W / zs; /* Pixel pro Sekunde */
    double bps = WF.bs ? (double)WF.rate / WF.bs : 100; /* Blöcke pro Sekunde */
    int colored = CFG.color_wave && WF.band;
    /* Sekundenraster */
    int step = zs <= 10 ? 1 : zs <= 30 ? 5 : zs <= 60 ? 10 : zs <= 180 ? 30 : 60;
    set_col(C_LINE);
    for (long s = (long)((pos - zs / 2) / step) * step; s <= pos + zs / 2; s += step) {
        if (s < 0) continue;
        int x = (int)(W / 2 + (s - pos) * pps);
        SDL_RenderDrawLine(R, x, (int)wy0, x, (int)wy1);
    }
    int n[4] = { 0, 0, 0, 0 };
    int cols = W < MAXCOLS ? W : MAXCOLS;
    for (int x = 0; x < cols && WF.peak; x++) {
        double t0 = pos + (x - W / 2.0) / pps, t1 = t0 + 1 / pps;
        if (t1 <= 0 || t0 >= len) continue;
        long b0 = (long)(t0 * bps), b1 = (long)(t1 * bps);
        if (b1 <= b0) b1 = b0 + 1;
        if (b0 < 0) b0 = 0;
        if (b1 > ready) b1 = ready;
        if (b0 >= b1) continue;
        uint8_t p = 0, r = 0, bd[3] = { 0, 0, 0 };
        for (long b = b0; b < b1; b++) {
            if (WF.peak[b] > p) p = WF.peak[b];
            if (WF.rms[b] > r) r = WF.rms[b];
            if (colored)
                for (int k = 0; k < 3; k++)
                    if (WF.band[3 * b + k] > bd[k]) bd[k] = WF.band[3 * b + k];
        }
        float hp = p / 255.0f * half * gain, hr = r / 255.0f * half * gain * 1.15f;
        if (hp > half) hp = half;
        if (hr > hp) hr = hp;
        if (hp < 1) hp = 1;
        wave_col(x, mid, hp, hr, x < W / 2, colored, bd, n, 0);
    }
    if (!colored) wave_flush(n);
    draw_marks(pos - W / 2.0 / pps, pps, 0, W, wy0, wy1, 1);
    fill(W / 2 - 1 * S, wy0, 2 * S, wy1 - wy0, C_WHITE);
    snprintf(t, sizeof t, "%d s", ZOOMS[g_zoom]);
    text_right(F_SMALL, W - 8 * S, wy0 + 4 * S, t, C_MUTE);
    if (P.open && ready == 0 && !WF.complete) text(F_SMALL, 8 * S, wy0 + 4 * S, "Wellenform wird erstellt …", C_MUTE, 0);

    /* Zeiten und Zustand */
    float ty = 300 * S;
    fmt_time(t, sizeof t, pos, 0);
    text(F_TIME, pad, ty, t, C_TEXT, 0);
    fmt_time(t, sizeof t, len - pos, 1);
    text_right(F_TIME, W - pad, ty, t, C_MUTE);
    float ic = 30 * S, ix = W / 2 - ic / 2, iy = ty + 8 * S;
    if (P.ended) {
        text(F_MED, W / 2 - text_w(F_MED, "Ende") / 2, ty + 10 * S, "Ende", C_MUTE, 0);
    } else if (P.paused || !P.open) {
        tri(ix + 4 * S, iy, ic - 4 * S, ic, 1, C_TEXT);
    } else {
        fill(ix + 3 * S, iy, 8 * S, ic, C_ORANGE);
        fill(ix + ic - 11 * S, iy, 8 * S, ic, C_ORANGE);
    }

    /* Übersicht über den ganzen Track */
    float oy0 = 362 * S, oy1 = 420 * S, om = (oy0 + oy1) / 2, oh = (oy1 - oy0) / 2;
    int ox0 = (int)pad, ow = (int)(W - 2 * pad);
    fill(ox0, oy0, ow, oy1 - oy0, C_PANEL);
    if (WF.peak && ow > 0) {
        overview_update(ow);
        int px = len > 0 ? (int)(ow * pos / len) : 0;
        int m[4] = { 0, 0, 0, 0 };
        int lim = ow < MAXCOLS ? ow : MAXCOLS;
        for (int x = 0; x < lim && g_ov_w; x++) {
            float hp = g_ov_p[x] / 255.0f * oh * gain, hr = g_ov_r[x] / 255.0f * oh * gain * 1.15f;
            if (hp > oh) hp = oh;
            if (hr > hp) hr = hp;
            wave_col(ox0 + x, om, hp, hr, x < px, colored, g_ov_b + 3 * x, m, 1);
        }
        if (!colored) wave_flush(m);
        if (len > 0) draw_marks(0, ow / len, ox0, ox0 + ow, oy0, oy1, 0);
        fill(ox0 + px - 1 * S, oy0 - 4 * S, 2 * S, oy1 - oy0 + 8 * S, C_WHITE);
    }
    char info[200] = "";
    if (P.open && !WF.complete && WF.nblocks) {
        snprintf(info, sizeof info, "Wellenform wird erstellt … %d %%", (int)(100.0 * SDL_AtomicGet(&WF.ready) / WF.nblocks));
    } else if (P.open) {
        fmt_time(t, sizeof t, len, 0);
        snprintf(info, sizeof info, "Länge %s", t);
    }
    if (P.open && (player_loop_on() || g_loop_pending >= 0)) {
        char a[32], b[32];
        size_t l = strlen(info);
        if (player_loop_on()) {
            fmt_time(a, sizeof a, P.loop_a / player_rate(), 0);
            fmt_time(b, sizeof b, P.loop_b / player_rate(), 0);
            snprintf(info + l, sizeof info - l, "     Schleife %s – %s", a, b);
        } else {
            fmt_time(a, sizeof a, g_loop_pending, 0);
            snprintf(info + l, sizeof info - l, "     Schleife ab %s – Ende im Menü setzen", a);
        }
    }
    text(F_SMALL, pad, oy1 + 4 * S, info, C_MUTE, W - 2 * pad);
    Marks *mk = cur_marks();
    char hb[200];
    snprintf(hb, sizeof hb, "A %s     \x01\x02 10 s     L1 R1 %s     \x03\x04 Zoom     SELECT Menü     START Liste",
             (P.paused || P.ended) ? "Abspielen" : "Pause", g_ncue ? "Titel" : (mk && mk->n) ? "Marke" : "1 min");
    hint_bar(hb);
}

/* ------------------------------------------------------------------ Menü */

static void draw_menu(void) {
    if (!g_menu) return;
    fill_blend(0, 0, W, H, (Col){ 0, 0, 0, 160 });
    int n = g_menu == M_PLAYER ? N_MI : N_SI;
    float rh = 34 * S, mw = fminf(500 * S, W - 40 * S), mh = 54 * S + n * rh + 10 * S;
    float mx = (W - mw) / 2, my = (H - 30 * S - mh) / 2;
    fill(mx, my, mw, mh, C_PANEL);
    fill(mx, my, mw, 2 * S, C_BLUE);
    text(F_TITLE, mx + 18 * S, my + 12 * S, g_menu == M_PLAYER ? "Menü" : "Einstellungen", C_TEXT, 0);
    for (int i = 0; i < n; i++) {
        float y = my + 54 * S + i * rh;
        int sel = i == g_msel;
        if (sel) fill(mx + 8 * S, y, mw - 16 * S, rh - 2 * S, C_SEL);
        float ty = y + (rh - g_font[F_MED].px * 1.36f) / 2 - 1 * S;
        char label[128];
        const char *value = "";
        if (g_menu == M_PLAYER) player_menu_label(i, label, sizeof label);
        else { snprintf(label, sizeof label, "%s", setting_name(i)); value = setting_value(i); }
        text(F_MED, mx + 20 * S, ty, label, sel ? C_WHITE : C_TEXT, mw - 40 * S - (*value ? 190 * S : 0));
        if (*value) {
            float vy = y + (rh - g_font[F_SMALL].px * 1.36f) / 2;
            if (sel) {
                float vx = mx + mw - 20 * S;
                text_right(F_SMALL, vx, vy, "\x02", C_BLUE);
                vx -= text_w(F_SMALL, "\x02") + 4 * S;
                text_right(F_SMALL, vx, vy, value, C_WHITE);
                vx -= text_w(F_SMALL, value) + 4 * S;
                text_right(F_SMALL, vx, vy, "\x01", C_BLUE);
            } else {
                text_right(F_SMALL, mx + mw - 20 * S, vy, value, C_MUTE);
            }
        }
    }
    hint_bar(g_menu == M_SETTINGS ? "\x03\x04 Auswählen     \x01\x02 Ändern     A OK     SELECT Schließen"
                                  : "\x03\x04 Auswählen     A OK     SELECT Schließen");
}

static void draw_message(void) {
    if (!g_msg[0] || SDL_GetTicks() > g_msg_until || g_menu) return;
    float w = text_w(F_MED, g_msg) + 32 * S, h = 44 * S;
    float x = (W - w) / 2, y = H / 2 - h / 2;
    fill(x, y, w, h, C_SEL);
    text(F_MED, x + 16 * S, y + (h - g_font[F_MED].px * 1.36f) / 2, g_msg, C_WHITE, 0);
}

static void screenshot(const char *path) {
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, W, H, 32, SDL_PIXELFORMAT_ARGB8888);
    if (s && SDL_RenderReadPixels(R, NULL, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) == 0) {
        SDL_SaveBMP(s, path);
        dw_log("Bildschirmfoto: %s", path);
    }
    if (s) SDL_FreeSurface(s);
}

/* ------------------------------------------------------------------ main */

static void mkdirs(const char *p) {
    char b[PATH_MAX];
    snprintf(b, sizeof b, "%s", p);
    for (char *c = b + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(b, 0755); *c = '/'; }
    mkdir(b, 0755);
}

int main(int argc, char **argv) {
    SDL_version cv, lv;
    SDL_VERSION(&cv);
    SDL_GetVersion(&lv);
    dw_log("Dauerwelle %s – SDL gebaut %d.%d.%d, geladen %d.%d.%d", DW_VERSION, cv.major, cv.minor, cv.patch, lv.major,
           lv.minor, lv.patch);

    const char *music = argc > 1 ? argv[1] : env_or("DW_MUSIC", "/roms/music");
    char real[PATH_MAX];
    if (!realpath(music, real)) snprintf(real, sizeof real, "%s", music);
    snprintf(g_root, sizeof g_root, "%s", real);
    snprintf(g_data, sizeof g_data, "%s", env_or("DW_DATA", "./data"));
    char wd[PATH_MAX];
    snprintf(wd, sizeof wd, "%s/wave", g_data);
    mkdirs(wd);
    snprintf(g_resfile, sizeof g_resfile, "%s/positions.txt", g_data);
    snprintf(g_cfgfile, sizeof g_cfgfile, "%s/einstellungen.txt", g_data);
    snprintf(g_marksfile, sizeof g_marksfile, "%s/lesezeichen.txt", g_data);
    resume_load();
    cfg_load();
    marks_load();
    raw_map_init();
    g_pad_debug = getenv("DW_PAD_DEBUG") != NULL;
    dw_log("Musikordner %s, Daten %s, %d gemerkte Stellen, %d Dateien mit Lesezeichen", g_root, g_data, g_nres, g_nmarks);

    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) != 0) {
        dw_log("SDL_Init fehlgeschlagen: %s", SDL_GetError());
        return 1;
    }
    const char *dbfile = getenv("DW_CONTROLLER_DB");
    if (dbfile) dw_log("%d Controller-Zuordnungen aus %s", SDL_GameControllerAddMappingsFromFile(dbfile), dbfile);

    SDL_DisplayMode dm;
    int ww = 640, wh = 480;
    Uint32 wflags = SDL_WINDOW_SHOWN;
    const char *win = getenv("DW_WINDOW");
    if (win && sscanf(win, "%dx%d", &ww, &wh) == 2) {
        /* Fenster zum Testen am Rechner */
    } else {
        if (SDL_GetCurrentDisplayMode(0, &dm) == 0) { ww = dm.w; wh = dm.h; }
        wflags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    }
    SDL_Window *wnd = SDL_CreateWindow("Dauerwelle", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww, wh, wflags);
    if (!wnd) { dw_log("Fenster fehlgeschlagen: %s", SDL_GetError()); return 1; }
    R = SDL_CreateRenderer(wnd, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!R) R = SDL_CreateRenderer(wnd, -1, 0);
    if (!R) { dw_log("Renderer fehlgeschlagen: %s", SDL_GetError()); return 1; }
    SDL_RendererInfo ri;
    SDL_GetRendererInfo(R, &ri);
    SDL_GetRendererOutputSize(R, &W, &H);
    S = fminf(W / 640.0f, H / 480.0f);
    dw_log("Video %s, Renderer %s, Bild %dx%d, Maßstab %.2f", SDL_GetCurrentVideoDriver(), ri.name, W, H, S);
    SDL_ShowCursor(SDL_DISABLE);
    if (!fonts_init()) { dw_log("Schrift konnte nicht geladen werden"); return 1; }
    status_poll();
    if (g_bat_pct >= 0) dw_log("Akku %d %% (Zustand %d)", g_bat_pct, (int)g_bat_state);

    P.mx = SDL_CreateMutex();
    P.dmx = SDL_CreateMutex();
    P.seek_req = -1;
    P.loop_a = P.loop_b = -1;
    P.paused = 1;
    P.th = SDL_CreateThread(decoder_thread, "decoder", NULL);
    g_psmx = SDL_CreateMutex();
    SDL_AtomicSet(&g_ps_on, CFG.prescan);
    g_ps_th = SDL_CreateThread(prescan_thread, "vorab", NULL);
    open_pads();

    list_load(g_root, NULL);
    dw_log("%d Einträge im Musikordner", g_nent);

    const char *autoplay = getenv("DW_AUTOPLAY");
    if (autoplay) {
        char ap[PATH_MAX];
        if (!realpath(autoplay, ap)) snprintf(ap, sizeof ap, "%s", autoplay);
        double start = getenv("DW_SEEK") ? atof(getenv("DW_SEEK")) : resume_get(ap);
        if (start_track(ap, start, getenv("DW_PAUSED") == NULL)) g_view = V_PLAYER;
    } else if (CFG.resume_start && CFG.last[0]) {
        /* da weitermachen, wo zuletzt aufgehört wurde (pausiert) */
        struct stat st;
        size_t rl = strlen(g_root);
        if (!stat(CFG.last, &st) && S_ISREG(st.st_mode) && !strncmp(CFG.last, g_root, rl) && CFG.last[rl] == '/') {
            char dir[PATH_MAX];
            snprintf(dir, sizeof dir, "%s", CFG.last);
            char *sl = strrchr(dir, '/');
            *sl = 0;
            list_load(dir, sl + 1);
            char last[PATH_MAX];
            snprintf(last, sizeof last, "%s", CFG.last);
            if (start_track(last, resume_get(last), 0)) {
                g_view = V_PLAYER;
                dw_log("Weiter mit dem zuletzt gehörten Titel");
            }
        }
    }
    if (getenv("DW_ZOOM")) g_zoom = atoi(getenv("DW_ZOOM")) % (int)(sizeof ZOOMS / sizeof *ZOOMS);
    if (getenv("DW_VIEW_LIST")) g_view = V_LIST;
    if (getenv("DW_COLOR")) CFG.color_wave = atoi(getenv("DW_COLOR")) != 0;
    const char *shot = getenv("DW_SHOT");
    int shot_frame = atoi(env_or("DW_SHOT_FRAME", "45"));
    int exit_after = atoi(env_or("DW_EXIT_FRAME", "0"));
    const char *off_env = getenv("DW_SCREEN_OFF"); /* Sekunden, zum Testen */

    Uint32 last_save = SDL_GetTicks(), last_log = SDL_GetTicks();
    g_last_input = SDL_GetTicks();
    int ps_seen = 0;
    long frame = 0;
    while (!g_quit) {
        Uint32 fs = SDL_GetTicks();
        SDL_Event e;
        while (SDL_PollEvent(&e)) handle_event(&e);
        key_repeats();
        stick_scrub();
        run_script(frame);
        if (P.open && P.ended && !P.paused) track_ended();
        if (P.open && !P.paused && fs - last_save > 10000) { remember_position(); last_save = fs; }
        if (P.open && fs - last_log > 30000) {
            dw_log("Stand: %.1f s von %.1f s, Aussetzer %u, Speicher %ld kB, Akku %d %%", player_pos(), player_len(),
                   P.underruns, rss_kb(), g_bat_pct);
            last_log = fs;
        }
        int ps = SDL_AtomicGet(&g_ps_done);
        if (ps != ps_seen) { /* neue Wellenformen im Cache: MP3-Längen jetzt bekannt */
            ps_seen = ps;
            for (int i = 0; i < g_nent; i++)
                if (g_ent[i].dur == -1) g_ent[i].dur = -2;
        }
        status_poll();
        int off = off_env ? atoi(off_env) : SCREEN_OFF_SEC[CFG.screen_off];
        Uint32 now = SDL_GetTicks(); /* nicht fs: start_track kann g_last_input eben erst gesetzt haben */
        if (!g_dark && off > 0 && P.open && !P.paused && !g_menu && (Sint32)(now - g_last_input) > off * 1000) {
            g_dark = 1;
            dw_log("Bildschirm aus");
        }
        if (g_dark && (!P.open || P.paused)) wake();
        set_col(C_BG);
        if (g_dark) {
            SDL_SetRenderDrawColor(R, 0, 0, 0, 255);
            SDL_RenderClear(R);
        } else {
            SDL_RenderClear(R);
            if (g_view == V_LIST) draw_list();
            else draw_player();
            draw_menu();
            draw_message();
        }
        frame++;
        if (shot && frame == shot_frame) screenshot(shot);
        if (exit_after && frame >= exit_after) g_quit = 1;
        SDL_RenderPresent(R);
        Uint32 used = SDL_GetTicks() - fs, period = g_dark ? 500 : 33; /* dunkel: 2 Bilder pro Sekunde */
        if (used < period) SDL_Delay(period - used);
    }

    remember_position();
    dw_log("Beenden bei %.1f s – Aussetzer %u, Speicher %ld kB", player_pos(), P.underruns, rss_kb());
    SDL_AtomicSet(&g_ps_quit, 1);
    SDL_WaitThread(g_ps_th, NULL);
    SDL_AtomicSet(&P.quit, 1);
    SDL_WaitThread(P.th, NULL);
    wf_stop();
    if (P.dev) SDL_CloseAudioDevice(P.dev);
    dec_close(&P.dec);
    SDL_Quit();
    return 0;
}
