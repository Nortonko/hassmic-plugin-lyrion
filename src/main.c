/*
 * Lyrion Music Server player for hassmic: SlimProto as Squeezelite speaks it, so that Lyrion (formerly Logitech Media
 * Server) lists the Echo among its players, plays to it, groups it with its other players and sets its volume.  Ported
 * from hassmic's lyrion.c (echo-dot-assist PR "Lyrion Music Server player", tried there on an Echo Dot 2 with Lyrion
 * 9.1.1), its output and its ties to the core now the plugin API's (docs/plugins.md 4.11).
 *
 *   finding    the owner's "Lyrion server", else Lyrion's own discovery on the plugin's search socket (net.discover,
 *              UDP 3483: "e" + TLVs asked, "E" + TLVs back; Slim::Networking::Discovery).  What answers is proposed for
 *              the server row; the owner's click writes it and hassmic starts the plugin again
 *   control    TCP 3483 to that server (net.server).  HELO as Squeezelite (device 12), the player's id a MAC made of
 *              the Echo's node name, its name the Echo's (or what Lyrion renamed it to: storage "name"); strm, audg,
 *              setd, cont, codc in; STAT, RESP, DSCO, SETD, META out.  A server silent for 35 s is gone
 *   stream     each strm 's' an HTTP request Lyrion wrote for us, to itself (net.server, its web port) or, for a radio
 *              it has us fetch directly, to the station (net.internet).  Read on the loop (hm_watch) into a buffer of
 *              the stream's bytes, ICY metadata taken out (META); decoded on a thread of its own: FLAC (dr_flac), MP3
 *              (minimp3), PCM (raw, WAV, AIFF), what Lyrion transcodes all else to (HELO's "flc,pcm,mp3"), into a
 *              queue of s16 stereo at the track's rate, the next track behind the current one (gapless: Lyrion sends
 *              it once STMd said this one is decoded)
 *   output     the queue into the music stream (hm_music_open at the track's rate; music_writable).  Autostart, or STMl
 *              and a wait for strm 'u' (a group starts together) at a time in our jiffies; strm 'p'/'a' with a time
 *              write silence or skip music (how Lyrion keeps a group in step: it compares the play points each STAT's
 *              elapsed time gives, AccuratePlayPoints).  Elapsed time as heard: music_pos says what reached the speaker
 *   volume     Lyrion's gain (audg, 16.16) back to its 0..100 (volume.h) as the Echo's volume (audio.volume) once it
 *              stays put for 500 ms; its fades (pause, stop, skip: 50 ms steps down to 0 and the volume back) and its
 *              mute only on this stream.  The Echo's volume goes to Lyrion by its JSON-RPC, as the action button,
 *              "stop", Home Assistant's media player and the skips do (music_cmd): SlimProto has no way for a
 *              Squeezelite to say them.  On a new link the Echo's volume goes first: Lyrion keeps the last one it set
 *              per player, which would otherwise change the Echo's every time it connects
 *
 * One thread is the SDK's loop (every hm_* call is made there); the decoder is the second.  The decoders: dr_flac
 * (public domain / MIT-0), minimp3 (CC0).  0BSD (LICENSE); sdk/ is hassmic's, MIT (sdk/LICENSE).
 */
#include "hassmic_plugin.h"
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "volume.h"
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_CRC                          /* hassmic's own build has it so: a stream's CRC Lyrion's TCP already has */
#include "dr_flac.h"
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

#define SLIM_PORT 3483
#define WEB_PORT 9000                           /* Lyrion's web page and JSON-RPC, unless the owner gives another */
#define CH 2
#define FRAME (2 * CH)
#define CHUNK_FRAMES 2048                       /* decoded per chunk: ~46 ms at 44.1 kHz */
#define Q_MAX (2u << 20)                        /* decoded PCM held: ~12 s at 44.1 kHz; the decoder waits */
#define CB_SIZE (512u << 10)                    /* the stream's bytes not decoded yet; the socket waits (TCP holds Lyrion back) */
#define LINK_SILENT_MS 35000                    /* Squeezelite's: Lyrion sends every 5 s */
#define VOL_SETTLE_MS 500
#define RPC_SLOTS 6

static int trace;                               /* the setting "Log every message": what came and went, for a bug report */
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) { char b[400]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a); hm_log("%s", b); }

static uint32_t jiffies(void)                   /* SlimProto's clock: ms, wrapping, ours alone */
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000);
}
static long long mono_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put16(uint8_t *p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* ---------------------------------------------------------------- the loop's state */

static int have_server, web_port;               /* the owner's rows: a server entered; its web port, 0 for 9000 */
static uint8_t mac[6]; static char mac_s[18], model[80];

enum { L_SEARCHING, L_CONNECTING, L_UP };
static int lstate = L_SEARCHING, slim = -1, again;
static uint32_t srv_addr;                       /* the server's IPv4 (network order), once linked */
static long long next_try, last_rx, link_at, last_stmt;
static uint8_t rx[65536 + 2]; static size_t rx_len;

static int disc_h = -1, disc_fd = -1; static long long last_search; static char proposed[INET_ADDRSTRLEN];

/* What Lyrion is asked by JSON-RPC: one request at a time, a queue behind it; a volume replaces the one waiting */
static char rpcq[RPC_SLOTS][96]; static int rpc_n, rpc_fd = -1; static long long rpc_at;

/* Volume: see the top.  fade_q16 is a gain on this stream alone, against the volume Lyrion and the Echo agree on */
static int echo_vol = -1, lms_vol = -1, vol_first, vol_fixed, vol_pending = -1, fade_q16 = 65536;
static long long vol_pending_at; static uint32_t vol_gain;

/* ---------------------------------------------------------------- shared with the decoder (lk) */

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;

static uint8_t *cb; static size_t cb_head, cb_len; static int cb_eof, cb_abort;      /* the stream's bytes */
struct chunk { struct chunk *next; int gen; unsigned rate; float gain; size_t frames, off; int16_t pcm[]; };
static struct chunk *qh, *qt; static size_t qbytes;                                 /* decoded */
static int dec_gen, dec_done, dec_ok, dec_running; static pthread_t dec_thread;

/* ---------------------------------------------------------------- the stream (the loop's) */

static struct {
    int gen, fd;                                /* strm 's' counted; the HTTP connection, -1 */
    int autostart, cont, head_done, body, paused_read, done, dsco;
    unsigned metaint, to_meta, meta_left; char meta[16 * 255 + 1]; size_t meta_len;
    unsigned long long bytes;
    char fmt, size, rate, chans, endian;
    float gain;                                 /* the track's replay gain: strm's 16.16, 1 without */
    char head[4096]; size_t head_len;
    int stmd_said;
} st = { .fd = -1 };

/* ---------------------------------------------------------------- the output (the loop's) */

enum { O_STOPPED, O_BUFFER, O_WAIT, O_START_AT, O_RUNNING, O_PAUSED };
static struct {
    int state; uint32_t start_at; long long pause_frames, skip_frames;
    int threshold;                              /* strm's output_threshold: tenths of a second before an autostart */
    int fd; unsigned rate;                      /* the music stream, -1; its rate */
    int cur_gen; unsigned cur_rate;             /* the track the output writes */
    unsigned long long filled, written;         /* frames into obuf / into the stream since it opened */
    long long track_start;                      /* the stream's frame where the current track began; -1 none */
    int stms_due, stml_sent, stmo_sent, end_due; long long end_at;   /* end_at: the stream's frame the music ends at */
    unsigned long long pos; long long pos_at;   /* music_pos: frames at the speaker, and when */
    int said;                                   /* the last hm_music_state */
    unsigned want_rate; long long want_at;      /* a stream at this rate is due: hassmic still plays out the last one */
    long long idle_since;                       /* stopped with the stream open: closed after a while */
    uint8_t obuf[16384]; size_t olen, ooff;
    float fade;                                 /* fade_q16 as last written, glided to over a chunk */
    char title[96];
} out = { .fd = -1, .track_start = -1, .fade = 1 };

/* ---------------------------------------------------------------- sending to Lyrion */

static int send_all(int fd, const void *p, size_t n)        /* a non-blocking socket: a second for the rest */
{
    const uint8_t *b = p;
    while (n) {
        ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
        if (w > 0) { b += w; n -= (size_t)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            struct pollfd p2 = { .fd = fd, .events = POLLOUT };
            if (poll(&p2, 1, 1000) <= 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static void link_down(const char *why);
static void pump(void);
static void http_readable_pump(void *ctx, int fd);

static void send_pkt(const char op[4], const void *a, size_t an, const void *b, size_t bn)
{
    uint8_t m[8 + 4096]; size_t n = 8 + an + bn;
    if (slim < 0 || n > sizeof m) return;
    memcpy(m, op, 4); put32(m + 4, (uint32_t)(an + bn));
    if (an) memcpy(m + 8, a, an);
    if (bn) memcpy(m + 8 + an, b, bn);
    if (send_all(slim, m, n)) link_down("could not send");
}

/* the track's position as heard: frames that reached the speaker since it began, in ms */
static long long elapsed_ms(void)
{
    if (out.track_start < 0 || !out.cur_rate || out.fd < 0) return 0;
    long long f = (long long)out.pos - out.track_start;
    if (out.state == O_RUNNING && out.pos_at) f += (mono_us() - out.pos_at) * (long long)out.cur_rate / 1000000;
    long long cap = (long long)out.written - out.track_start;
    if (f > cap) f = cap;
    return f < 0 ? 0 : f * 1000 / out.cur_rate;
}

/* STAT (Slim::Networking::Slimproto _stat_handler): 53 bytes */
static void send_stat(const char ev[4], const uint8_t *server_ts)
{
    uint8_t s[53] = { 0 }; long long ms = elapsed_ms();
    pthread_mutex_lock(&lk); size_t cl = cb_len, qb = qbytes; pthread_mutex_unlock(&lk);
    if (trace && memcmp(ev, "STMt", 4)) say("> %.4s", ev);
    memcpy(s, ev, 4);
    put32(s + 7, CB_SIZE); put32(s + 11, (uint32_t)cl);
    put32(s + 15, (uint32_t)(st.bytes >> 32)); put32(s + 19, (uint32_t)st.bytes);
    put16(s + 23, 0xffff);
    put32(s + 25, jiffies());
    put32(s + 29, Q_MAX); put32(s + 33, (uint32_t)(qb < Q_MAX ? qb : Q_MAX));
    put32(s + 37, (uint32_t)(ms / 1000));
    put32(s + 43, (uint32_t)ms);
    if (server_ts) memcpy(s + 47, server_ts, 4);
    send_pkt("STAT", s, sizeof s, NULL, 0);
}

static void name_get(char *o, size_t n)
{
    size_t l = 0;
    if (hm_store_get("name", o, n - 1, &l) == 0 && l) { o[l < n - 1 ? l : n - 1] = 0; return; }
    snprintf(o, n, "%s", hm_info()->name[0] ? hm_info()->name : "Echo");
}

static void send_name(void) { char n[96]; uint8_t id = 0; name_get(n, sizeof n); send_pkt("SETD", &id, 1, n, strlen(n) + 1); }

static void send_helo(void)
{
    char cap[320];
    int cl = snprintf(cap, sizeof cap, "Model=squeezelite,AccuratePlayPoints=1,HasDigitalOut=1,Firmware=hassmic-plugin,ModelName=%s,MaxSampleRate=48000,flc,pcm,mp3", model);
    uint8_t h[36] = { 0 };
    h[0] = 12;                                  /* SqueezePlay's id, as Squeezelite: Slim::Player::SqueezePlay */
    memcpy(h + 2, mac, 6);
    put16(h + 24, again ? 0x4000 : 0);
    send_pkt("HELO", h, sizeof h, cap, (size_t)(cl < (int)sizeof cap ? cl : (int)sizeof cap - 1));
}

/* ---------------------------------------------------------------- JSON-RPC: the Echo's controls and volume to Lyrion */

static void rpc(const char *cmd)
{
    if (lstate != L_UP) return;
    if (!strncmp(cmd, "[\"mixer\",\"volume\"", 17))             /* a volume replaces the one still waiting */
        for (int i = 0; i < rpc_n; i++) if (!strncmp(rpcq[i], "[\"mixer\",\"volume\"", 17)) { snprintf(rpcq[i], sizeof rpcq[0], "%s", cmd); return; }
    if (rpc_n < RPC_SLOTS) snprintf(rpcq[rpc_n++], sizeof rpcq[0], "%s", cmd);
}

static void rpc_readable(void *ctx, int fd)
{
    char a[256]; ssize_t n = recv(fd, a, sizeof a - 1, 0); int code = 0;
    (void)ctx;
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0) { a[n] = 0; sscanf(a, "HTTP/%*s %d", &code); }
    if (n > 0 && code != 200) say("Lyrion refused a request (%d)%s", code, code == 401 ? ": it asks for a password, which this player cannot give" : "");
    hm_unwatch(fd); close(fd); rpc_fd = -1;
}

static int web_entry(int port) { return web_port && port == web_port ? 1 : 0; }  /* net.server: 0 [3483, 9000], 1 the owner's web port */

static void rpc_pump(void)
{
    if (!rpc_n || rpc_fd >= 0 || lstate != L_UP) return;
    if (rpc_fd < 0 && rpc_at && mono_us() - rpc_at > 5000000) rpc_at = 0;
    char cmd[sizeof rpcq[0]], body[256], req[512]; int why = 0, port = web_port ? web_port : WEB_PORT;
    snprintf(cmd, sizeof cmd, "%s", rpcq[0]); memmove(rpcq[0], rpcq[1], sizeof rpcq[0] * (size_t)--rpc_n);
    int bl = snprintf(body, sizeof body, "{\"id\":1,\"method\":\"slim.request\",\"params\":[\"%s\",%s]}", mac_s, cmd);
    int rl = snprintf(req, sizeof req, "POST /jsonrpc.js HTTP/1.0\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n%s", bl, body);
    int fd = hm_connect(web_entry(port), port, &why);
    if (fd < 0) { say("%s not sent: no connection to Lyrion's web port %d (%d)", cmd, port, why); return; }
    if (send_all(fd, req, (size_t)rl)) { close(fd); say("%s not sent", cmd); return; }
    rpc_fd = fd; rpc_at = mono_us();
    hm_watch(fd, rpc_readable);
    if (trace) say("sent %s", cmd);
}

static void echo_volume_to_lyrion(int percent)
{
    if (vol_fixed || vol_first || percent < 0 || percent == lms_vol) return;
    char c[48]; snprintf(c, sizeof c, "[\"mixer\",\"volume\",\"%d\"]", percent);
    lms_vol = percent;                          /* what it will say back: no second round */
    rpc(c);
}

/* ---------------------------------------------------------------- the decoder thread: the stream's bytes into PCM */

struct dec_args { int gen; char fmt, size, rate, chans, endian; float gain; };

static size_t cread(void *o, size_t n)          /* the stream's bytes as they come: 0 at the end, or when told to stop */
{
    pthread_mutex_lock(&lk);
    while (!cb_len && !cb_eof && !cb_abort) pthread_cond_wait(&cv, &lk);
    size_t k = 0;
    if (!cb_abort) {
        k = n < cb_len ? n : cb_len;
        for (size_t i = 0; i < k; i++) ((uint8_t *)o)[i] = cb[(cb_head + i) % CB_SIZE];
        cb_head = (cb_head + k) % CB_SIZE; cb_len -= k;
    }
    pthread_mutex_unlock(&lk);
    return k;
}
static size_t cread_full(void *o, size_t n) { size_t g = 0, k; while (g < n && (k = cread((uint8_t *)o + g, n - g))) g += k; return g; }

static int push(int gen, unsigned rate, float gain, const int16_t *pcm, size_t frames)  /* -1: stop */
{
    if (!frames) return 0;
    struct chunk *c = malloc(sizeof *c + frames * FRAME);
    if (!c) return -1;
    c->next = NULL; c->gen = gen; c->rate = rate; c->gain = gain; c->frames = frames; c->off = 0;
    memcpy(c->pcm, pcm, frames * FRAME);
    pthread_mutex_lock(&lk);
    while (qbytes + frames * FRAME > Q_MAX && !cb_abort) pthread_cond_wait(&cv, &lk);
    if (cb_abort) { pthread_mutex_unlock(&lk); free(c); return -1; }
    if (qt) qt->next = c; else qh = c;
    qt = c; qbytes += frames * FRAME;
    pthread_mutex_unlock(&lk);
    return 0;
}

static void to_stereo(const int16_t *in, int ch, size_t n, int16_t *o)
{
    for (size_t i = 0; i < n; i++) { o[2 * i] = in[i * (size_t)ch]; o[2 * i + 1] = in[i * (size_t)ch + (ch > 1)]; }
}

/* dr_flac reads what decode_flac put in front first (a STREAMINFO it made), then the stream */
struct flac_in { uint8_t pre[64]; size_t pre_len, pre_pos; };
static size_t flac_read_cb(void *u, void *o, size_t n)
{
    struct flac_in *f = u; size_t k = 0;
    if (f->pre_pos < f->pre_len) { k = f->pre_len - f->pre_pos < n ? f->pre_len - f->pre_pos : n; memcpy(o, f->pre + f->pre_pos, k); f->pre_pos += k; }
    return k + (k < n ? cread((uint8_t *)o + k, n - k) : 0);
}
static drflac_bool32 flac_seek_cb(void *u, int off, drflac_seek_origin o)
{
    uint8_t skip[256];
    if (o != DRFLAC_SEEK_CUR || off < 0) return DRFLAC_FALSE;          /* forward only: an ID3 tag */
    while (off > 0) { size_t t = off < (int)sizeof skip ? (size_t)off : sizeof skip; if (flac_read_cb(u, skip, t) != t) return DRFLAC_FALSE; off -= (int)t; }
    return DRFLAC_TRUE;
}

/* A stream Lyrion starts in the middle of a file (a seek; a resume after the whole track had come) begins at a frame,
 * without "fLaC" and STREAMINFO, which dr_flac's relaxed open gave up on (Lyrion 9.2.0, lyrion.c 2026-11-17).  The
 * first frame's header has what STREAMINFO would (rate, channels, bits): one is made of it and put in front */
static int flac_streaminfo(const uint8_t h[4], uint8_t *o)
{
    static const unsigned rates[16] = { 0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000 };
    static const int sizes[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    if (h[0] != 0xff || (h[1] & 0xfe) != 0xf8) return -1;
    unsigned rate = rates[h[2] & 15]; int ca = h[3] >> 4, ch = ca < 8 ? ca + 1 : ca <= 10 ? 2 : 0, bits = sizes[(h[3] >> 1) & 7];
    if (!rate || !ch || !bits) return -1;
    memcpy(o, "fLaC", 4);
    o[4] = 0x80; o[5] = 0; o[6] = 0; o[7] = 34;
    uint8_t *b = o + 8; memset(b, 0, 34);
    put16(b, 16); put16(b + 2, 65535);
    b[10] = (uint8_t)(rate >> 12); b[11] = (uint8_t)(rate >> 4);
    b[12] = (uint8_t)((rate & 15) << 4 | (ch - 1) << 1 | (bits - 1) >> 4); b[13] = (uint8_t)(((bits - 1) & 15) << 4);
    return 42;
}

static void dsay(const char *what);             /* the decoder's lines go through the loop: hm_log is the loop's */

static int decode_flac(const struct dec_args *a)
{
    struct flac_in in = { .pre_len = 0 };
    if (cread_full(in.pre, 4) != 4) return -1;
    if (memcmp(in.pre, "fLaC", 4) && memcmp(in.pre, "ID3", 3)) {
        uint8_t h[4]; int k; memcpy(h, in.pre, 4);
        if ((k = flac_streaminfo(h, in.pre)) < 0) { dsay("not a FLAC stream"); return -1; }
        memcpy(in.pre + k, h, 4); in.pre_len = (size_t)k + 4;
    } else in.pre_len = 4;
    drflac *f = drflac_open(flac_read_cb, flac_seek_cb, NULL, &in, NULL);
    if (!f) { dsay("not a FLAC stream"); return -1; }
    char l[96]; snprintf(l, sizeof l, "FLAC, %u Hz, %d channels, %d bits%s", f->sampleRate, f->channels, f->bitsPerSample, in.pre_len > 4 ? ", from the middle" : ""); dsay(l);
    int ch = f->channels, r = 0; unsigned rate = f->sampleRate;
    int16_t *pcm = malloc((size_t)CHUNK_FRAMES * (size_t)ch * 2), *o = malloc((size_t)CHUNK_FRAMES * FRAME);
    for (drflac_uint64 n; pcm && o && (n = drflac_read_pcm_frames_s16(f, CHUNK_FRAMES, pcm)) > 0; ) {
        to_stereo(pcm, ch, (size_t)n, o);
        if (push(a->gen, rate, a->gain, o, (size_t)n)) { r = -1; break; }
    }
    free(pcm); free(o); drflac_close(f);
    return r;
}

static int decode_mp3(const struct dec_args *a)
{
    struct { mp3dec_t dec; mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME]; int16_t o[MINIMP3_MAX_SAMPLES_PER_FRAME]; uint8_t buf[32768]; } *m = malloc(sizeof *m);
    size_t have = 0; int eof = 0, said = 0;
    if (!m) return -1;
    mp3dec_init(&m->dec);
    for (;;) {
        if (!eof && have < 16384) { size_t g = cread(m->buf + have, sizeof m->buf - have); if (!g) eof = 1; have += g; }
        if (!have) break;
        mp3dec_frame_info_t info; int n = mp3dec_decode_frame(&m->dec, m->buf, (int)have, m->pcm, &info);
        if (!info.frame_bytes) { if (eof) break; if (have == sizeof m->buf) have = 0; continue; }
        memmove(m->buf, m->buf + info.frame_bytes, have - (size_t)info.frame_bytes); have -= (size_t)info.frame_bytes;
        if (n <= 0) continue;
        if (!said++) { char l[80]; snprintf(l, sizeof l, "MP3, %d Hz, %d channels, %d kbit/s", info.hz, info.channels, info.bitrate_kbps); dsay(l); }
        to_stereo(m->pcm, info.channels, (size_t)n, m->o);
        if (push(a->gen, (unsigned)info.hz, a->gain, m->o, (size_t)n)) { free(m); return -1; }
    }
    free(m);
    return said ? 0 : -1;
}

static const unsigned pcm_rates[] = { 11025, 22050, 32000, 44100, 48000, 8000, 12000, 16000, 24000, 96000, 88200, 176400, 192000 };

static int pcm_header(unsigned *rate, int *ch, int *bits, int *big, int *unsign)    /* WAV or AIFF, for strm's '?' */
{
    uint8_t h[12], c[8], b[40];
    if (cread_full(h, 12) != 12) return -1;
    int aiff = !memcmp(h, "FORM", 4) && (!memcmp(h + 8, "AIFF", 4) || !memcmp(h + 8, "AIFC", 4));
    if (!aiff && (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))) return -1;
    for (;;) {
        if (cread_full(c, 8) != 8) return -1;
        uint32_t len = aiff ? get32(c + 4) : (uint32_t)c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24;
        if (!aiff && !memcmp(c, "fmt ", 4) && len >= 16 && len <= sizeof b) {
            if (cread_full(b, len) != len) return -1;
            *ch = b[2] | b[3] << 8; *rate = (unsigned)(b[4] | b[5] << 8 | b[6] << 16 | (unsigned)b[7] << 24); *bits = b[14] | b[15] << 8;
            *big = 0; *unsign = *bits == 8;
            if (len & 1) cread_full(b, 1);
        } else if (aiff && !memcmp(c, "COMM", 4) && len >= 18 && len <= sizeof b) {
            if (cread_full(b, len) != len) return -1;
            *ch = b[0] << 8 | b[1]; *bits = b[6] << 8 | b[7];
            int e = ((b[8] & 0x7f) << 8 | b[9]) - 16383 - 63; unsigned long long m = 0;
            for (int i = 0; i < 8; i++) m = m << 8 | b[10 + i];
            *rate = (unsigned)llround(ldexp((double)m, e)); *big = 1; *unsign = 0;
            if (len & 1) cread_full(b, 1);
        } else if (!aiff && !memcmp(c, "data", 4)) return 0;
        else if (aiff && !memcmp(c, "SSND", 4)) { if (cread_full(b, 8) != 8) return -1; for (uint32_t k = get32(b); k; k--) if (cread_full(b, 1) != 1) return -1; return 0; }
        else for (uint32_t k = len + (len & 1); k; ) { size_t t = k < sizeof b ? k : sizeof b; if (cread_full(b, t) != t) return -1; k -= (uint32_t)t; }
    }
}

static int decode_pcm(const struct dec_args *a)
{
    unsigned rate = 0; int ch = 0, bits = 0, big = 0, unsign = 0;
    if (a->size == '?' || a->rate == '?' || a->chans == '?') {
        if (pcm_header(&rate, &ch, &bits, &big, &unsign)) { dsay("PCM without a WAV or AIFF header"); return -1; }
    } else {
        static const int sizes[] = { 8, 16, 24, 32 };
        int si = a->size - '0', ri = a->rate - '0';
        if (si < 0 || si > 3 || ri < 0 || ri >= (int)(sizeof pcm_rates / sizeof *pcm_rates)) return -1;
        bits = sizes[si]; rate = pcm_rates[ri]; ch = a->chans - '0'; big = a->endian == '0';
    }
    if (ch < 1 || ch > 8 || (bits != 8 && bits != 16 && bits != 24 && bits != 32) || rate < 8000 || rate > 384000) return -1;
    char l[64]; snprintf(l, sizeof l, "PCM, %u Hz, %d channels, %d bits", rate, ch, bits); dsay(l);
    int bps = bits / 8, fb = bps * ch, r = 0; size_t have = 0;
    uint8_t *in = malloc((size_t)CHUNK_FRAMES * (size_t)fb); int16_t *mono = malloc((size_t)CHUNK_FRAMES * (size_t)ch * 2), *o = malloc((size_t)CHUNK_FRAMES * FRAME);
    while (in && mono && o) {
        size_t g = cread(in + have, (size_t)CHUNK_FRAMES * (size_t)fb - have);
        have += g;
        size_t n = have / (size_t)fb;
        if (!n) { if (!g) break; continue; }
        for (size_t i = 0; i < n * (size_t)ch; i++) {
            const uint8_t *p = in + i * (size_t)bps;
            int v = bps == 1 ? (unsign ? (p[0] - 128) : (int8_t)p[0]) << 8
                  : big ? (int16_t)(p[0] << 8 | p[1]) : (int16_t)(p[bps - 1] << 8 | p[bps - 2]);
            mono[i] = (int16_t)v;
        }
        to_stereo(mono, ch, n, o);
        if (push(a->gen, rate, a->gain, o, n)) { r = -1; break; }
        memmove(in, in + n * (size_t)fb, have - n * (size_t)fb); have -= n * (size_t)fb;
        if (!g) break;
    }
    free(in); free(mono); free(o);
    return r;
}

static char dlines[4][96]; static int dline_n;          /* lk: the decoder's lines, for the loop to log */
static void dsay(const char *what)
{
    pthread_mutex_lock(&lk);
    if (dline_n < 4) snprintf(dlines[dline_n++], sizeof dlines[0], "%s", what);
    pthread_mutex_unlock(&lk);
}

static void *decoder(void *p)
{
    struct dec_args a = *(struct dec_args *)p; free(p);
    int r = a.fmt == 'f' ? decode_flac(&a) : a.fmt == 'm' ? decode_mp3(&a) : a.fmt == 'p' ? decode_pcm(&a) : -1;
    if (a.fmt != 'f' && a.fmt != 'm' && a.fmt != 'p') { char l[48]; snprintf(l, sizeof l, "format '%c' not supported", a.fmt); dsay(l); }
    pthread_mutex_lock(&lk);
    if (dec_gen == a.gen && !cb_abort) { dec_done = 1; dec_ok = r == 0; }
    pthread_mutex_unlock(&lk);
    return NULL;
}

/* the decoder told to end and waited for; the stream's bytes dropped */
static void decoder_stop(void)
{
    if (!dec_running) return;
    pthread_mutex_lock(&lk); cb_abort = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&lk);
    pthread_join(dec_thread, NULL);
    dec_running = 0;
    pthread_mutex_lock(&lk); cb_abort = 0; cb_head = cb_len = 0; cb_eof = 0; pthread_mutex_unlock(&lk);
}

static void decoder_start(void)
{
    struct dec_args *a = malloc(sizeof *a);
    if (!a) return;
    *a = (struct dec_args){ st.gen, st.fmt, st.size, st.rate, st.chans, st.endian, st.gain };
    pthread_mutex_lock(&lk); dec_gen = st.gen; dec_done = 0; dec_ok = 0; pthread_mutex_unlock(&lk);
    if (pthread_create(&dec_thread, NULL, decoder, a)) { free(a); say("no decoder thread"); pthread_mutex_lock(&lk); dec_done = 1; pthread_mutex_unlock(&lk); return; }
    dec_running = 1;
}

/* ---------------------------------------------------------------- the stream: HTTP on the loop */

static void http_readable(void *ctx, int fd);

static void stream_close(int reason, int tell)
{
    if (st.fd >= 0) { hm_unwatch(st.fd); close(st.fd); st.fd = -1; }
    pthread_mutex_lock(&lk); cb_eof = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&lk);
    if (!st.done && tell) { uint8_t why = (uint8_t)reason; send_pkt("DSCO", &why, 1, NULL, 0); if (trace) say("> DSCO %d", reason); }
    st.done = 1;
}

static void stream_stop(void)                   /* 'q', 'f', a new strm 's', the link gone: the stream and its decoder */
{
    if (st.fd >= 0) { hm_unwatch(st.fd); close(st.fd); st.fd = -1; }
    st.done = 1;
    decoder_stop();
}

static void body_start(void)                    /* the header is in, and for a direct stream Lyrion said cont */
{
    st.body = 1; st.to_meta = st.metaint; st.meta_left = 0; st.meta_len = 0;
    decoder_start();
}

/* the body's bytes into the buffer, ICY metadata taken out (every metaint bytes: a length byte, then 16 x that) */
static void body_bytes(const uint8_t *p, size_t n)
{
    while (n) {
        if (st.metaint && st.meta_left) {
            size_t t = n < st.meta_left ? n : st.meta_left;
            if (st.meta_len + t < sizeof st.meta) { memcpy(st.meta + st.meta_len, p, t); st.meta_len += t; }
            p += t; n -= t; st.meta_left -= (unsigned)t;
            if (!st.meta_left) {
                st.meta[st.meta_len] = 0;
                size_t l = strlen(st.meta);
                if (l) { send_pkt("META", st.meta, l, NULL, 0);
                         char *t0 = strstr(st.meta, "StreamTitle='");
                         if (t0) { t0 += 13; char *e = strstr(t0, "';"); snprintf(out.title, sizeof out.title, "%.*s", e ? (int)(e - t0) : (int)strlen(t0), t0); out.said = -1; } }
                st.to_meta = st.metaint;
            }
            continue;
        }
        if (st.metaint && !st.to_meta) { st.meta_left = (unsigned)*p * 16; st.meta_len = 0; p++; n--; if (!st.meta_left) st.to_meta = st.metaint; continue; }
        size_t t = n;
        if (st.metaint && t > st.to_meta) t = st.to_meta;
        pthread_mutex_lock(&lk);
        for (size_t i = 0; i < t; i++) cb[(cb_head + cb_len + i) % CB_SIZE] = p[i];
        cb_len += t; pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&lk);
        p += t; n -= t;
        if (st.metaint) st.to_meta -= (unsigned)t;
    }
}

static void http_readable(void *ctx, int fd)
{
    uint8_t b[16384]; (void)ctx;
    pthread_mutex_lock(&lk); size_t room = CB_SIZE - cb_len; pthread_mutex_unlock(&lk);
    if (st.head_done && room < sizeof b + 16 * 256) { hm_unwatch(fd); st.paused_read = 1; return; }    /* full: the decoder first */
    ssize_t n = recv(fd, b, st.head_done ? sizeof b : 1, 0);    /* the header a byte at a time: the body is not ours before cont */
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) { stream_close(n < 0 ? 2 : 0, 1); return; }
    st.bytes += (unsigned long long)n;
    if (!st.head_done) {
        if (st.head_len < sizeof st.head - 1) st.head[st.head_len++] = (char)b[0];
        if (st.head_len >= 4 && !memcmp(st.head + st.head_len - 4, "\r\n\r\n", 4)) {
            st.head_done = 1;
            send_pkt("RESP", st.head, st.head_len, NULL, 0);      /* Lyrion reads the status, a direct stream's type and interval */
            if (trace) say("answer %.*s", (int)strcspn(st.head, "\r"), st.head);
            if (st.autostart >= 2 && !st.cont) { hm_unwatch(fd); st.paused_read = 1; }
            else body_start();
        } else if (st.head_len == sizeof st.head - 1) stream_close(2, 1);
        return;
    }
    body_bytes(b, (size_t)n);
}

static void http_readable_pump(void *ctx, int fd) { http_readable(ctx, fd); pump(); }

/* strm 's': the HTTP request Lyrion wrote, to itself or to the station it names */
static void stream_start(const uint8_t *p, size_t n)
{
    char ip[INET_ADDRSTRLEN]; struct in_addr a; int why = 0, fd, port = p[18] << 8 | p[19];
    memcpy(&a.s_addr, p + 20, 4);
    if (!a.s_addr) a.s_addr = srv_addr;
    inet_ntop(AF_INET, &a, ip, sizeof ip);
    stream_stop();
    st.gen++; st.done = 0; st.cont = 0; st.head_done = 0; st.head_len = 0; st.body = 0; st.paused_read = 0; st.metaint = 0; st.bytes = 0; st.stmd_said = 0;
    st.autostart = p[1] - '0'; st.fmt = (char)p[2]; st.size = (char)p[3]; st.rate = (char)p[4]; st.chans = (char)p[5]; st.endian = (char)p[6];
    uint32_t g = get32(p + 14); st.gain = g ? (float)g / 65536 : 1;
    out.threshold = p[12];
    pthread_mutex_lock(&lk); cb_head = cb_len = 0; cb_eof = 0; pthread_mutex_unlock(&lk);
    if (out.state == O_STOPPED) { out.state = st.autostart & 1 ? O_BUFFER : O_WAIT; out.stml_sent = 0; }
    say("track %d, %c, autostart %c, from %s:%d", st.gen, p[2], p[1], a.s_addr == srv_addr ? "Lyrion" : ip, port);
    send_stat("STMf", NULL);                    /* as Squeezelite: the last one flushed */
    if (a.s_addr == srv_addr && (port == SLIM_PORT || port == WEB_PORT || (web_port && port == web_port)))
        fd = hm_connect(web_entry(port), port, &why);          /* Lyrion itself: the owner's server */
    else fd = hm_connect_internet(0, ip, port, &why);           /* a station Lyrion has us fetch directly */
    if (fd < 0) {
        say("no connection to %s:%d (%d)%s", ip, port, why, a.s_addr == srv_addr ? "" : ": a station on the local network is not reachable from a plugin");
        st.done = 0; pthread_mutex_lock(&lk); dec_gen = st.gen; dec_done = 1; dec_ok = 0; pthread_mutex_unlock(&lk);
        stream_close(3, 1);
        return;
    }
    st.fd = fd;
    if (send_all(fd, p + 24, n - 24)) { stream_close(1, 1); return; }
    hm_watch(fd, http_readable_pump);
    send_stat("STMc", NULL);
}

/* ---------------------------------------------------------------- the output */

static void queue_free(int keep_gen)            /* lk: every chunk, or those after keep_gen's */
{
    struct chunk **pp = &qh, *c; qt = NULL;
    while ((c = *pp)) {
        if (keep_gen >= 0 && c->gen <= keep_gen) { qt = c; pp = &c->next; continue; }
        *pp = c->next; qbytes -= c->frames * FRAME; free(c);
    }
    pthread_cond_broadcast(&cv);
}

static void music_say(void)                     /* hm_music_state when what the player does changed */
{
    int s = out.fd < 0 ? HM_MUSIC_STOPPED : out.state == O_RUNNING || out.state == O_START_AT ? HM_MUSIC_PLAYING
          : out.state == O_STOPPED ? HM_MUSIC_STOPPED : HM_MUSIC_PAUSED;
    if (s == out.said) return;
    out.said = s;
    hm_music_state(s, out.title[0] ? out.title : "Lyrion", "Lyrion Music Server");
}

static void output_close(void)
{
    if (out.fd >= 0) { hm_music_close(); out.fd = -1; }
    out.olen = out.ooff = 0; out.track_start = -1; out.pos = 0; out.pos_at = 0; out.filled = out.written = 0; out.want_rate = 0;
    music_say();
}

/* a stream at RATE: the open one if it is at that rate, else a new one once hassmic has played out the last (it says
 * BUSY until then: tried again from pump).  0 open, 1 waiting for it, -1 refused */
static int output_need(unsigned rate)
{
    int why = 0;
    if (out.fd >= 0 && out.rate == rate) return 0;
    int closed = out.fd >= 0;
    if (closed) { hm_music_close(); out.fd = -1; }
    out.olen = out.ooff = 0; out.pos = 0; out.pos_at = 0; out.filled = out.written = 0; out.track_start = -1;
    out.fd = hm_music_open(rate, CH, &why);
    /* the one just closed plays out what it holds (its 32 kB: under 200 ms) before hassmic takes another: a short wait
     * here rather than a second's (pump's retry comes with the tick while no stream is open) */
    for (int k = 0; closed && out.fd < 0 && why == HM_ERR_BUSY && k < 12; k++) {
        struct timespec ts = { 0, 30000000 }; nanosleep(&ts, NULL);
        out.fd = hm_music_open(rate, CH, &why);
    }
    if (out.fd < 0 && why == HM_ERR_BUSY) { out.want_rate = rate; out.want_at = mono_us(); return 1; }
    out.want_rate = 0;
    if (out.fd < 0) { say("no music stream at %u Hz (%d)", rate, why); return -1; }
    out.rate = rate; out.said = -1;
    return 0;
}

static void flush_all(void)                     /* 'q', the link gone */
{
    stream_stop();
    pthread_mutex_lock(&lk); queue_free(-1); pthread_mutex_unlock(&lk);
    out.state = O_STOPPED; out.pause_frames = out.skip_frames = 0; out.end_due = 0; out.stms_due = 0; out.title[0] = 0;
    output_close();
}

/* obuf from the queue: one chunk's frames (a new track's first marks where it begins), or silence; with the replay
 * gain and Lyrion's fade glided over it.  0: nothing to give */
static int fill(void)
{
    int16_t *o = (int16_t *)out.obuf; size_t cap = sizeof out.obuf / FRAME, n = 0;
    float to = (float)fade_q16 / 65536, from = out.fade, gain = 1;
    if (out.state == O_START_AT) {
        long long depth = (long long)out.filled - ((long long)out.pos + (out.pos_at ? (mono_us() - out.pos_at) * (long long)out.rate / 1000000 : 0));
        long long need = (long long)(int32_t)(out.start_at - jiffies()) * out.rate / 1000 - (depth > 0 ? depth : 0);
        if (need <= 0 || need > 10LL * out.rate) { out.state = O_RUNNING; out.said = -1; }
        else { n = (size_t)need < cap ? (size_t)need : cap; memset(o, 0, n * FRAME); goto done; }
    }
    if (out.pause_frames > 0) { n = (size_t)out.pause_frames < cap ? (size_t)out.pause_frames : cap; memset(o, 0, n * FRAME); out.pause_frames -= (long long)n; goto done; }
    pthread_mutex_lock(&lk);
    while (out.skip_frames > 0 && qh) {         /* a group's sync: so much music skipped */
        size_t t = qh->frames - qh->off; if ((long long)t > out.skip_frames) t = (size_t)out.skip_frames;
        qh->off += t; out.skip_frames -= (long long)t;
        if (qh->off == qh->frames) { struct chunk *d = qh; qh = d->next; if (!qh) qt = NULL; qbytes -= d->frames * FRAME; free(d); pthread_cond_broadcast(&cv); }
    }
    struct chunk *c = qh;
    if (c && c->rate != out.rate) { pthread_mutex_unlock(&lk); return -2; }    /* the next track's rate: a new stream */
    if (c) {
        out.end_due = 0;
        if (c->gen != out.cur_gen) {            /* a new track's first frames */
            out.cur_gen = c->gen; out.cur_rate = c->rate; out.track_start = (long long)out.filled; out.stms_due = 1; out.stmo_sent = 0;
        }
        n = c->frames - c->off < cap ? c->frames - c->off : cap;
        memcpy(o, c->pcm + c->off * CH, n * FRAME); gain = c->gain;
        c->off += n;
        if (c->off == c->frames) { qh = c->next; if (!qh) qt = NULL; qbytes -= c->frames * FRAME; free(c); pthread_cond_broadcast(&cv); }
    }
    int done_all = !qh && dec_done && st.done;
    pthread_mutex_unlock(&lk);
    if (!n) {                                   /* nothing decoded: the end, or the stream is late (STMo): silence meanwhile */
        if (done_all && !out.end_due) { out.end_due = 1; out.end_at = (long long)out.filled; }
        else if (!done_all && !out.stmo_sent && out.track_start >= 0) { out.stmo_sent = 1; send_stat("STMo", NULL); }
        n = out.rate / 50; memset(o, 0, n * FRAME);
    }
done:
    if (from != 1 || to != 1 || gain != 1)
        for (size_t i = 0; i < n; i++) {
            float g = (from + (to - from) * (float)(i + 1) / (float)n) * gain;
            for (int k = 0; k < CH; k++) { float v = o[i * CH + k] * g; o[i * CH + k] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
        }
    out.fade = to;
    out.olen = n * FRAME; out.ooff = 0; out.filled += n;
    return 1;
}

static void on_writable(void *ctx, int fd)
{
    (void)ctx;
    for (int round = 0; round < 64; round++) {
        if (out.ooff == out.olen) {
            if (out.state != O_RUNNING && out.state != O_START_AT) return;
            int r = fill();                     /* (after the music's end: silence, while the rest plays out) */
            if (r == -2) {                      /* a track at another rate: once this one has played, a stream at its rate */
                pthread_mutex_lock(&lk); unsigned rate = qh ? qh->rate : out.rate; pthread_mutex_unlock(&lk);
                if (output_need(rate) < 0) { out.state = O_STOPPED; music_say(); }
                return;
            }
        }
        ssize_t w = write(fd, out.obuf + out.ooff, out.olen - out.ooff);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            say("the music stream ended (%s)", strerror(errno));       /* another plugin took the speaker */
            out.fd = -1; hm_music_close(); out.state = O_PAUSED; music_say();
            rpc("[\"pause\",\"1\"]");
            return;
        }
        out.ooff += (size_t)w;
        out.written = out.filled - (out.olen - out.ooff) / FRAME;
    }
}

static void on_pos(void *ctx, uint64_t frames, uint64_t at_us, uint32_t queued_us)
{
    (void)ctx; (void)queued_us;
    out.pos = frames; out.pos_at = (long long)at_us;
}

/* ready to start: enough of the track decoded (strm's output threshold, 200 ms at least), or all of it */
static int ready(void)
{
    pthread_mutex_lock(&lk);
    size_t f = 0; unsigned rate = qh ? qh->rate : 44100;
    for (struct chunk *c = qh; c; c = c->next) f += c->frames - c->off;
    int all = dec_done, any = qh != NULL;
    pthread_mutex_unlock(&lk);
    size_t need = (size_t)out.threshold * rate / 10;
    if (need < rate / 5) need = rate / 5;
    return any && (f >= need || all || st.done);
}

/* ---------------------------------------------------------------- volume */

static void fade_set(uint32_t g, int vol) { double f = vol > 0 ? (double)g / lyrion_gain16(vol) : g ? 1 : 0; fade_q16 = (int)lround((f > 1 ? 1 : f) * 65536); }

static void audg(const uint8_t *p, size_t n)
{
    if (n < 18) return;
    uint32_t l = get32(p + 10), r = get32(p + 14), g = l > r ? l : r, ol = get32(p), orr = get32(p + 4), old = ol > orr ? ol : orr;
    if (!p[8]) {                                /* "Volume control: fixed": the Echo keeps its own */
        if (!vol_fixed) say("volume fixed in Lyrion: the Echo keeps its own");
        vol_fixed = 1; fade_q16 = 65536; vol_first = 0; vol_pending = -1;
        return;
    }
    vol_fixed = 0; vol_gain = g;
    if (!g) { fade_q16 = 0; vol_pending = -1; return; }                  /* muted, or the end of a fade */
    int v = lyrion_volume_of_gain(g, old);
    if (vol_first) {                            /* the link's first: the Echo's volume to Lyrion instead */
        vol_first = 0;
        if (echo_vol >= 0 && v != echo_vol) { say("Lyrion had volume %d, the Echo's %d goes to it", v, echo_vol); echo_volume_to_lyrion(echo_vol); }
        else lms_vol = v;
        fade_set(g, echo_vol >= 0 ? echo_vol : v);
        return;
    }
    fade_set(g, lms_vol > 0 ? lms_vol : v);
    if (v != lms_vol) { vol_pending = v; vol_pending_at = mono_us(); } else vol_pending = -1;
}

static void vol_settle(void)                    /* a volume of Lyrion's that stayed put is the Echo's */
{
    if (vol_pending < 0 || mono_us() - vol_pending_at < VOL_SETTLE_MS * 1000LL) return;
    int v = vol_pending; vol_pending = -1; lms_vol = v;
    if (v != echo_vol && hm_volume_set(v) == 0) echo_vol = v;
    fade_set(vol_gain, v);
}

static void on_volume(void *ctx, int percent)
{
    (void)ctx;
    if (percent == echo_vol) return;
    echo_vol = percent;
    if (lstate == L_UP) echo_volume_to_lyrion(percent);
}

/* ---------------------------------------------------------------- what Lyrion says */

static void strm(const uint8_t *p, size_t n)
{
    if (n < 24) return;
    uint32_t arg = get32(p + 14);
    unsigned rate = out.cur_rate ? out.cur_rate : out.rate ? out.rate : 44100;
    switch (p[0]) {
    case 't': send_stat("STMt", p + 14); break;
    case 'q': flush_all(); send_stat("STMf", NULL); break;
    case 'f': {                                 /* the stream, and of the queue what has not begun: a next track taken back */
        int streaming = st.fd >= 0 || (dec_running && !dec_done), had = 0;
        stream_stop();
        int playing = out.state == O_RUNNING || out.state == O_PAUSED || out.state == O_START_AT;
        pthread_mutex_lock(&lk);
        for (struct chunk *c = qh; c; c = c->next) if (!playing || c->gen != out.cur_gen) had = 1;
        queue_free(playing ? out.cur_gen : -1);
        pthread_mutex_unlock(&lk);
        if (!playing) { out.state = O_STOPPED; output_close(); }
        if (streaming || had) send_stat("STMf", NULL);
        break;
    }
    case 'p':
        if (arg) out.pause_frames += (long long)arg * rate / 1000;          /* a group's sync: so much silence */
        else if (out.state != O_STOPPED) { out.state = O_PAUSED; music_say(); }
        if (!arg) send_stat("STMp", NULL);
        break;
    case 'a': out.skip_frames += (long long)arg * rate / 1000; break;
    case 'u': {
        int any; pthread_mutex_lock(&lk); any = qh != NULL; pthread_mutex_unlock(&lk);
        if (out.state != O_STOPPED || any) {
            out.state = arg ? O_START_AT : O_RUNNING; out.start_at = arg;
            unsigned r = out.fd >= 0 ? out.rate : 44100; pthread_mutex_lock(&lk); if (qh) r = qh->rate; pthread_mutex_unlock(&lk);
            if (output_need(r) < 0) out.state = O_STOPPED;
            music_say();
        }
        send_stat("STMr", NULL);
        break;
    }
    case 's': if (n - 24 >= 4096) say("request too long"); else stream_start(p, n); break;
    default: say("strm '%c' not known", p[0]);
    }
}

static void process(const uint8_t *m, size_t n)
{
    const uint8_t *p = m + 4; size_t pn = n - 4;
    if (trace && !(!memcmp(m, "strm", 4) && pn && p[0] == 't')) {
        if (!memcmp(m, "strm", 4) && pn >= 24) say("< strm %c autostart %c format %c arg %u", p[0], p[1], p[2], get32(p + 14));
        else say("< %.4s (%zu bytes)", (const char *)m, pn);
    }
    if (!memcmp(m, "strm", 4)) strm(p, pn);
    else if (!memcmp(m, "audg", 4)) audg(p, pn);
    else if (!memcmp(m, "aude", 4) && pn >= 2) { if (!p[0] && !p[1]) say("switched off in Lyrion"); }
    else if (!memcmp(m, "setd", 4) && pn >= 1 && p[0] == 0) {
        if (pn > 1) {                           /* renamed in Lyrion: kept, and said back */
            char name[96], cur[96]; size_t l = strnlen((const char *)p + 1, pn - 1);
            if (l >= sizeof name) l = sizeof name - 1;
            memcpy(name, p + 1, l); name[l] = 0; name_get(cur, sizeof cur);
            if (l && strcmp(name, cur)) { int why = 0; hm_store_put("name", name, l, &why); say("named \"%s\" in Lyrion", name); }
        }
        send_name();
    } else if (!memcmp(m, "serv", 4)) say("Lyrion asked to move to another server: this player goes only to the server entered on its card");
    else if (!memcmp(m, "cont", 4) && pn >= 4) {
        st.metaint = get32(p); st.cont = 1;
        if (st.fd >= 0 && st.head_done && !st.body) { body_start(); if (st.paused_read) { st.paused_read = 0; hm_watch(st.fd, http_readable_pump); } }
    } else if (!memcmp(m, "codc", 4) && pn >= 5) { st.fmt = (char)p[0]; st.size = (char)p[1]; st.rate = (char)p[2]; st.chans = (char)p[3]; st.endian = (char)p[4]; }
}

/* ---------------------------------------------------------------- the link */

static void slim_readable(void *ctx, int fd)
{
    (void)ctx;
    ssize_t n = recv(fd, rx + rx_len, sizeof rx - rx_len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    if (n <= 0) { link_down("closed by Lyrion"); return; }
    rx_len += (size_t)n; last_rx = mono_us();
    size_t at = 0;
    while (rx_len - at >= 2) {
        size_t l = (size_t)rx[at] << 8 | rx[at + 1];
        if (l < 4) { link_down("a message it could not read"); return; }
        if (rx_len - at - 2 < l) break;
        process(rx + at + 2, l);
        if (slim < 0) return;                   /* (the link went meanwhile) */
        at += 2 + l;
    }
    memmove(rx, rx + at, rx_len - at); rx_len -= at;
    pump();
}

static void link_down(const char *why)
{
    if (slim < 0) return;
    say("link lost: %s", why);
    hm_unwatch(slim); close(slim); slim = -1; rx_len = 0;
    if (rpc_fd >= 0) { hm_unwatch(rpc_fd); close(rpc_fd); rpc_fd = -1; }
    rpc_n = 0;
    flush_all();
    lstate = L_CONNECTING; again = 1; next_try = mono_us() + 3000000;
}

static void link_try(void)
{
    int why = 0;
    lstate = L_CONNECTING;
    int fd = hm_connect(0, SLIM_PORT, &why);
    if (fd < 0) {
        next_try = mono_us() + 10000000;
        if (!again) say("Lyrion does not answer on port %d (%d): trying again every 10 s", SLIM_PORT, why);
        again = 1;
        return;
    }
    struct sockaddr_in pa; socklen_t pl = sizeof pa;
    if (!getpeername(fd, (struct sockaddr *)&pa, &pl) && pa.sin_family == AF_INET) srv_addr = pa.sin_addr.s_addr;
    slim = fd; lstate = L_UP; last_rx = link_at = mono_us(); rx_len = 0;
    vol_first = 1; lms_vol = -1; vol_pending = -1; fade_q16 = 65536;
    char ip[INET_ADDRSTRLEN]; struct in_addr a = { srv_addr }; inet_ntop(AF_INET, &a, ip, sizeof ip);
    say("player %s linked to Lyrion at %s%s", mac_s, ip, again ? " again" : "");
    hm_watch(fd, slim_readable);
    send_helo();
}

/* ---------------------------------------------------------------- the search: Lyrion's discovery, proposed */

static void disc_readable(void *ctx, int fd)
{
    uint8_t r[1500]; struct sockaddr_in from; socklen_t fl = sizeof from; (void)ctx;
    ssize_t k = recvfrom(fd, r, sizeof r, 0, (struct sockaddr *)&from, &fl);
    if (k < 1 || r[0] != 'E') return;
    char ip[INET_ADDRSTRLEN], name[64] = "", ver[24] = "", v[256];
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    for (ssize_t i = 1; i + 5 <= k; ) {
        size_t l = r[i + 4];
        if (i + 5 + (ssize_t)l > k) break;
        memcpy(v, r + i + 5, l); v[l] = 0;
        if (!memcmp(r + i, "NAME", 4)) snprintf(name, sizeof name, "%.63s", v);
        else if (!memcmp(r + i, "VERS", 4)) snprintf(ver, sizeof ver, "%.23s", v);
        else if (!memcmp(r + i, "IPAD", 4)) { struct in_addr a; if (inet_pton(AF_INET, v, &a) == 1 && a.s_addr) inet_ntop(AF_INET, &a, ip, sizeof ip); }
        i += 5 + (ssize_t)l;
    }
    if (!strcmp(ip, proposed)) return;
    int rc = hm_propose("server", ip);
    say("found Lyrion \"%s\" %s at %s%s", name, ver, ip, rc == 0 ? ": proposed on this plugin's card, take it there" : "");
    if (rc == 0) snprintf(proposed, sizeof proposed, "%s", ip);
}

static void search(void)
{
    static const char ask[] = "eIPAD\0NAME\0JSON\0VERS\0";
    int why = 0, port = 0;
    if (disc_h < 0) {
        disc_fd = hm_udp_open(HM_CAP_NET_DISCOVER, 0, &disc_h, &port, &why);
        if (disc_fd < 0) { say("no search socket (%d)", why); disc_h = -1; return; }
        hm_watch(disc_fd, disc_readable);
        say("no Lyrion server entered: looking for one on the network");
    }
    hm_broadcast(disc_h, ask, sizeof ask - 1);
    last_search = mono_us();
}

/* ---------------------------------------------------------------- the loop's own work */

static void pump(void)
{
    long long now = mono_us();
    /* the decoder's lines, its end (STMd, or STMn: Lyrion goes on to the next) */
    char lines[4][96]; int nl, done, ok;
    pthread_mutex_lock(&lk);
    nl = dline_n; memcpy(lines, dlines, sizeof lines); dline_n = 0;
    done = dec_done && dec_gen == st.gen; ok = dec_ok;
    size_t room = CB_SIZE - cb_len;
    pthread_mutex_unlock(&lk);
    for (int i = 0; i < nl; i++) say("%s", lines[i]);
    if (done && !st.stmd_said && lstate == L_UP) { st.stmd_said = 1; send_stat(ok ? "STMd" : "STMn", NULL); }
    if (st.paused_read && st.fd >= 0 && st.body && room >= CB_SIZE / 2) { st.paused_read = 0; hm_watch(st.fd, http_readable_pump); }

    if (out.state == O_BUFFER || out.state == O_WAIT) {
        int any; pthread_mutex_lock(&lk); any = qh != NULL; pthread_mutex_unlock(&lk);
        if (!any && done && st.done) out.state = O_STOPPED;             /* nothing came (STMn said so) */
        else if (ready()) {
            if (out.state == O_BUFFER) {
                unsigned r; pthread_mutex_lock(&lk); r = qh->rate; pthread_mutex_unlock(&lk);
                out.state = output_need(r) < 0 ? O_STOPPED : O_RUNNING;
            } else if (!out.stml_sent) { out.stml_sent = 1; send_stat("STMl", NULL); }
        }
    }
    if (out.stms_due && out.fd >= 0 && out.track_start >= 0 && (long long)out.pos > out.track_start) { out.stms_due = 0; send_stat("STMs", NULL); }
    if (out.end_due && out.fd >= 0 && (long long)out.pos >= out.end_at) {  /* played out: Lyrion's next, or the end */
        out.end_due = 0; out.state = O_STOPPED; out.idle_since = now; send_stat("STMu", NULL);
    }
    /* the stream kept open a while once stopped, for the next track at its rate; a new one hassmic was still busy for */
    if (out.fd >= 0 && out.state == O_STOPPED && now - out.idle_since > 5000000) output_close();
    if (out.want_rate && out.fd < 0 && now - out.want_at >= 100000 && (out.state == O_RUNNING || out.state == O_START_AT)) {
        if (output_need(out.want_rate) < 0) out.state = O_STOPPED;
    } else if (out.want_rate && out.state != O_RUNNING && out.state != O_START_AT) out.want_rate = 0;
    if (out.state == O_RUNNING && lstate == L_UP && now - last_stmt >= 1000000) { last_stmt = now; send_stat("STMt", NULL); }
    music_say();
    vol_settle();
    if (vol_first && lstate == L_UP && now - link_at > 3000000) { vol_first = 0; echo_volume_to_lyrion(echo_vol); }    /* no audg came */
    if (rpc_fd >= 0 && now - rpc_at > 5000000) { hm_unwatch(rpc_fd); close(rpc_fd); rpc_fd = -1; }
    rpc_pump();
}

static void on_tick(void *ctx)
{
    (void)ctx;
    long long now = mono_us();
    if (!have_server) { if (now - last_search >= 5000000) search(); return; }
    if (slim < 0 && now >= next_try) link_try();
    if (slim >= 0 && now - last_rx > LINK_SILENT_MS * 1000LL) link_down("nothing from Lyrion for 35 s");
    pump();
}

/* music_cmd: what the Echo asks of this player (the button, "stop", another source, Home Assistant) goes to Lyrion,
 * which answers with strm; meanwhile the player says it at once, since hassmic drops what it writes anyway */
static void on_cmd(void *ctx, int cmd, int why)
{
    (void)ctx; (void)why;
    switch (cmd) {
    case HM_MCMD_PAUSE: if (out.state == O_RUNNING || out.state == O_START_AT) { out.state = O_PAUSED; music_say(); } rpc("[\"pause\",\"1\"]"); break;
    case HM_MCMD_RESUME: rpc("[\"pause\",\"0\"]"); break;
    case HM_MCMD_STOP: rpc("[\"stop\"]"); break;
    case HM_MCMD_NEXT: rpc("[\"playlist\",\"index\",\"+1\"]"); break;
    case HM_MCMD_PREVIOUS: rpc("[\"playlist\",\"index\",\"-1\"]"); break;
    }
    pump();
}

static void on_writable_pump(void *ctx, int fd) { on_writable(ctx, fd); }
static void on_pos_pump(void *ctx, uint64_t f, uint64_t at, uint32_t q) { on_pos(ctx, f, at, q); pump(); }

static void on_config(void *ctx, const struct hm_setting *s, int n)
{
    (void)ctx;
    have_server = 0; web_port = 0; trace = 0;
    for (int i = 0; i < n; i++) {
        if (!strcmp(s[i].name, "server")) have_server = s[i].value[0] != 0;
        else if (!strcmp(s[i].name, "web_port")) web_port = atoi(s[i].value);
        else if (!strcmp(s[i].name, "trace")) trace = !strcmp(s[i].value, "1");
    }
    if (web_port < 1 || web_port > 65535) web_port = 0;
}

/* the player's id: a MAC made of the Echo's node name, locally administered (Lyrion keys a player's settings by it,
 * and it stays the same across this plugin's updates and reinstalls) */
static void on_ready(void *ctx)
{
    const struct hm_info *i = hm_info(); uint32_t h = 2166136261u, h2 = 0x811c9dc5u ^ 0x5a5a5a5au;
    (void)ctx;
    for (const char *p = i->node[0] ? i->node : i->name; *p; p++) { h = (h ^ (uint8_t)*p) * 16777619u; h2 = (h2 ^ (uint8_t)*p) * 16777619u; }
    mac[0] = 0x02; mac[1] = (uint8_t)(h2 >> 8); put32(mac + 2, h);
    snprintf(mac_s, sizeof mac_s, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(model, sizeof model, "%s (hassmic)", i->model[0] ? i->model : "Echo");            /* no comma: HELO's list is split at commas */
    for (char *c = model; *c; c++) if (*c == ',' || *c == '=') *c = ' ';
    if (have_server) say("player %s: linking to the server entered", mac_s);
}

static void on_stop(void *ctx) { (void)ctx; flush_all(); if (slim >= 0) { hm_unwatch(slim); close(slim); slim = -1; } }

int main(void)
{
    static const struct hm_callbacks c = { .config = on_config, .ready = on_ready, .tick = on_tick, .stop = on_stop,
                                           .music_writable = on_writable_pump, .music_pos = on_pos_pump, .music_cmd = on_cmd,
                                           .volume = on_volume };
    cb = malloc(CB_SIZE);
    if (!cb) return 1;
    return hm_run(&c, NULL) ? 1 : 0;
}
