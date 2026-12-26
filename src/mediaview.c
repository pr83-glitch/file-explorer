// mediaview.c - Quick Look plays videos and songs (included from app.c) through libmpv (loaded at run time: nothing
// to build against; without it Quick Look shows the thumbnail or icon as before). mpv decodes, plays the sound and
// keeps them in step; it draws each frame into memory (its software renderer) on a thread of ours at the size it's
// shown at, and the main thread puts the newest one on screen. Under the picture: play / pause, the time, a bar to
// seek, loop, mute and the volume (remembered). K plays / pauses, J / L and Shift+Left / Right seek, R loops, M mutes.
// Animated pictures (GIF, WebP, APNG with more than one frame) play the same way, looping, silent, without the bar.

#include <locale.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

enum { MV_NONE, MV_LOADING, MV_PLAYING, MV_FAILED };

typedef struct { int type; void *data; } MvParam; // mpv_render_param
typedef struct { int event_id; int error; u64 reply_userdata; void *data; } MvEvent; // mpv_event
typedef struct { const char *name; int format; void *data; } MvEventProp;            // mpv_event_property
typedef struct { i64 playlist_entry_id; } MvStartFile;                               // mpv_event_start_file
typedef struct { int reason; int error; i64 playlist_entry_id; i64 playlist_insert_id; int playlist_insert_num_entries; } MvEndFile;

static struct { // libmpv
    int loaded; // 0 not tried, 1 there, -1 missing
    void *(*create)(void);
    int (*initialize)(void *h);
    int (*set_option_string)(void *h, const char *name, const char *v);
    int (*set_property_async)(void *h, u64 reply_userdata, const char *name, int format, void *data);
    int (*get_property_async)(void *h, u64 reply_userdata, const char *name, int format);
    int (*observe_property)(void *h, u64 reply_userdata, const char *name, int format);
    int (*command_async)(void *h, u64 reply_userdata, const char **args);
    MvEvent *(*wait_event)(void *h, double timeout);
    void (*terminate_destroy)(void *h);
    int (*rc_create)(void **ctx, void *h, MvParam *params);
    void (*rc_set_update_callback)(void *ctx, void (*cb)(void *), void *d);
    uint64_t (*rc_update)(void *ctx);
    int (*rc_render)(void *ctx, MvParam *params);
    void (*rc_free)(void *ctx);
    void (*set_wakeup_callback)(void *h, void (*cb)(void *), void *d);
} g_mpl;

// Heap-owned player instance so teardown (pthread_join + rc_free + terminate_destroy) never blocks the UI thread.
typedef struct {
    void *mpv, *ctx;
    bool anim, shot;
    pthread_t thr;
    bool thr_started;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    bool quit, update, resize, drop_bufs, accept_frames;
    u32 frame_gen;
    int want_w, want_h;    // main -> thread: the size it's shown at (pixels)
    u8 *buf[2];
    size_t cap[2], stride[2];
    int bw[2], bh[2], front;
    bool fresh;            // thread -> main: a new frame in buf[front]
} MvPlayer;

static struct {
    int state;
    char path[PATH_MAX];
    MvPlayer *pl;
    u64 load_seq;          // incremented on every loadfile to filter stale replies
    bool cmd_done;         // loadfile command reply received for load_seq
    bool file_started;     // START_FILE received after cmd_done
    i64 active_eid;        // playlist_entry_id of the active file
    u64 idle_since;        // when player went idle (reaped after 30 s)
    bool loaded;           // the file is open (its tracks are known)
    bool video;            // it has a picture (a video, or a song's cover)
    bool anim;             // an animated picture: loops, no sound, no bar
    SDL_Texture *tex;
    int tw, th;
    bool has_frame;
    // observed mpv properties (updated asynchronously via mpv_wait_event)
    f64 pos, dur;
    bool paused, eof;
    i64 vw, vh;
    // the controls
    Rect r_video, r_play, r_bar, r_loop, r_mute, r_vol;
    int drag;              // 1 the seek bar, 2 the volume
    f64 drag_pos;
} g_mv;

static bool medv_lib(void) {
    if (g_mpl.loaded) return g_mpl.loaded > 0;
    g_mpl.loaded = -1;
    void *l = dlopen("libmpv.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!l) return false;
    *(void **)&g_mpl.create = dlsym(l, "mpv_create");
    *(void **)&g_mpl.initialize = dlsym(l, "mpv_initialize");
    *(void **)&g_mpl.set_option_string = dlsym(l, "mpv_set_option_string");
    *(void **)&g_mpl.set_property_async = dlsym(l, "mpv_set_property_async");
    *(void **)&g_mpl.get_property_async = dlsym(l, "mpv_get_property_async");
    *(void **)&g_mpl.observe_property = dlsym(l, "mpv_observe_property");
    *(void **)&g_mpl.command_async = dlsym(l, "mpv_command_async");
    *(void **)&g_mpl.wait_event = dlsym(l, "mpv_wait_event");
    *(void **)&g_mpl.terminate_destroy = dlsym(l, "mpv_terminate_destroy");
    *(void **)&g_mpl.rc_create = dlsym(l, "mpv_render_context_create");
    *(void **)&g_mpl.rc_set_update_callback = dlsym(l, "mpv_render_context_set_update_callback");
    *(void **)&g_mpl.rc_update = dlsym(l, "mpv_render_context_update");
    *(void **)&g_mpl.rc_render = dlsym(l, "mpv_render_context_render");
    *(void **)&g_mpl.rc_free = dlsym(l, "mpv_render_context_free");
    *(void **)&g_mpl.set_wakeup_callback = dlsym(l, "mpv_set_wakeup_callback");
    void **f = (void **)&g_mpl.create;
    for (size_t i = 0; i < (sizeof g_mpl - offsetof(__typeof__(g_mpl), create)) / sizeof(void *); i++)
        if (!f[i]) return false;
    g_mpl.loaded = 1;
    return true;
}

static bool mv_is_media(const char *path);

// An animated GIF / WebP / PNG (more than one frame): read from its header, not guessed from the name.
#define MV_SNIFF_MAX (8L << 20) // (a first frame bigger than this: taken as a still picture, not read further)

static bool mv_gif_skip_blocks(FILE *f) { // data sub-blocks, to the empty one
    for (int n; (n = fgetc(f)) > 0;)
        if (fseek(f, n, SEEK_CUR) || ftell(f) > MV_SNIFF_MAX) return false;
    return !feof(f);
}

static bool mv_is_animated(const char *path, const char *ext) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    u8 h[32] = {0};
    size_t n = fread(h, 1, sizeof h, f);
    bool anim = false;
    if (!strcmp(ext, "gif") && n >= 13 && !memcmp(h, "GIF8", 4)) { // count image descriptors until the second
        fseek(f, 13 + ((h[10] & 0x80) ? 3 * (2 << (h[10] & 7)) : 0), SEEK_SET);
        int frames = 0;
        for (int c; frames < 2 && (c = fgetc(f)) != EOF && c != 0x3B;) {
            if (c == 0x21) { if (fgetc(f) == EOF || !mv_gif_skip_blocks(f)) break; }
            else if (c == 0x2C) {
                u8 d[9];
                if (fread(d, 1, 9, f) != 9) break;
                if (d[8] & 0x80) fseek(f, 3 * (2 << (d[8] & 7)), SEEK_CUR);
                if (fgetc(f) == EOF || !mv_gif_skip_blocks(f)) break;
                frames++;
            } else break;
        }
        anim = frames >= 2;
    } else if (!strcmp(ext, "webp") && n >= 21 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "WEBPVP8X", 8)) {
        anim = (h[20] & 0x02) != 0; // (the extended header's animation flag)
    } else if ((!strcmp(ext, "png") || !strcmp(ext, "apng")) && n >= 8 && !memcmp(h, "\x89PNG", 4)) { // acTL before IDAT
        fseek(f, 8, SEEK_SET);
        for (int i = 0; i < 64; i++) {
            u8 c[8];
            if (fread(c, 1, 8, f) != 8) break;
            u32 len = (u32)c[0] << 24 | (u32)c[1] << 16 | (u32)c[2] << 8 | c[3];
            if (!memcmp(c + 4, "acTL", 4)) { anim = true; break; }
            if (!memcmp(c + 4, "IDAT", 4) || fseek(f, (long)len + 4, SEEK_CUR)) break;
        }
    }
    fclose(f);
    return anim;
}

// 0 not for the player, 1 a video or song, 2 an animated picture. Small ring cache avoids re-opening PNG/GIF/WebP
// headers on the main thread while stepping back and forth through image folders.
enum { MV_KIND_CACHE = 64 };
static struct { char path[PATH_MAX]; i64 mtime; int kind; } g_mv_kcache[MV_KIND_CACHE];
static int g_mv_knext;

static int mv_kind(const char *path, i64 mtime) {
    if (!path || !path[0]) return 0;
    for (int i = 0; i < MV_KIND_CACHE; i++) {
        if (g_mv_kcache[i].path[0] && g_mv_kcache[i].mtime == mtime && !strcmp(g_mv_kcache[i].path, path))
            return g_mv_kcache[i].kind;
    }
    int kind = 0;
    const char *dot = strrchr(path, '.');
    if (dot && !strchr(dot, '/')) {
        char ext[16];
        size_t n = 0;
        for (const char *c = dot + 1; *c && n < sizeof ext - 1; c++) ext[n++] = (char)tolower((unsigned char)*c);
        ext[n] = 0;
        if (!strcmp(ext, "gif") || !strcmp(ext, "webp") || !strcmp(ext, "png") || !strcmp(ext, "apng"))
            kind = !path_is_remote(path) && mv_is_animated(path, ext) ? 2 : 0;
        else if (mv_is_media(path))
            kind = 1;
    }
    int slot = g_mv_knext++ % MV_KIND_CACHE;
    snprintf(g_mv_kcache[slot].path, sizeof g_mv_kcache[slot].path, "%s", path);
    g_mv_kcache[slot].mtime = mtime;
    g_mv_kcache[slot].kind = kind;
    return kind;
}

static bool mv_is_media(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) return false;
    char ext[16];
    size_t n = 0;
    for (const char *c = dot + 1; *c && n < sizeof ext - 1; c++) ext[n++] = (char)tolower((unsigned char)*c);
    ext[n] = 0;
    static const char *const list[] = {"mp4", "mkv", "webm", "mov", "avi", "m4v", "wmv", "flv", "mpg", "mpeg", "m2ts", "mts", // (not .ts: TypeScript as often)
                                       "3gp", "ogv", "mp3", "flac", "ogg", "oga", "opus", "wav", "m4a", "aac", "wma", "aiff", "aif",
                                       "ape", "wv", "mka", "alac", NULL};
    for (int i = 0; list[i]; i++)
        if (!strcmp(ext, list[i])) return true;
    return false;
}

// --- the drawing thread -----------------------------------------------------------------------------------------

static void mv_update_cb(void *d) { // (mpv's thread: a new frame is due)
    MvPlayer *pl = d;
    pthread_mutex_lock(&pl->mtx);
    pl->update = true;
    pthread_cond_signal(&pl->cv);
    pthread_mutex_unlock(&pl->mtx);
}

static void mv_redraw(void *arg) { (void)arg; A.redraw = true; }

static void mv_wakeup_cb(void *d) { // (mpv's thread: an event is waiting, e.g. the file opened or failed)
    (void)d;
    main_post(mv_redraw, NULL);
}

static void *mv_thread(void *arg) {
    MvPlayer *pl = arg;
    for (;;) {
        pthread_mutex_lock(&pl->mtx);
        while (!pl->update && !pl->resize && !pl->drop_bufs && !pl->quit) pthread_cond_wait(&pl->cv, &pl->mtx);
        if (pl->quit) { pthread_mutex_unlock(&pl->mtx); break; }
        if (pl->drop_bufs) {
            pl->drop_bufs = false;
            for (int i = 0; i < 2; i++) { free(pl->buf[i]); pl->buf[i] = NULL; pl->cap[i] = 0; }
#ifdef __GLIBC__
            malloc_trim(0);
#endif
        }
        bool resize = pl->resize;
        bool accept = pl->accept_frames;
        u32 gen = pl->frame_gen;
        pl->update = pl->resize = false;
        int w = pl->want_w, h = pl->want_h, back = 1 - pl->front;
        pthread_mutex_unlock(&pl->mtx);
        uint64_t fl = g_mpl.rc_update(pl->ctx);
        if (!accept || (!(fl & 1) && !resize) || w <= 0 || h <= 0) continue;
        size_t stride = ((size_t)w * 4 + 63) & ~(size_t)63, need = stride * (size_t)h;
        if (pl->cap[back] < need) {
            free(pl->buf[back]);
            pl->buf[back] = aligned_alloc(64, (need + 63) & ~(size_t)63);
            pl->cap[back] = pl->buf[back] ? need : 0;
            if (!pl->buf[back]) continue;
        }
        int size[2] = {w, h};
        char fmt[] = "bgr0"; // (in memory B G R x: SDL's XRGB8888)
        MvParam p[] = {{17, size}, {18, fmt}, {19, &stride}, {20, pl->buf[back]}, {0, NULL}}; // SW_SIZE, _FORMAT, _STRIDE, _POINTER
        if (g_mpl.rc_render(pl->ctx, p) < 0) continue;
        pthread_mutex_lock(&pl->mtx);
        if (pl->accept_frames && pl->frame_gen == gen && !pl->quit) {
            pl->bw[back] = w, pl->bh[back] = h, pl->stride[back] = stride;
            pl->front = back;
            pl->fresh = true;
            pthread_mutex_unlock(&pl->mtx);
            main_post(mv_redraw, NULL); // (an animation's next frame: nothing else redraws)
        } else {
            pthread_mutex_unlock(&pl->mtx);
        }
    }
    return NULL;
}

// --- async property / command helpers ---------------------------------------------------------------------------

static void mv_set_str(void *h, const char *name, const char *val) {
    const char *s = val;
    g_mpl.set_property_async(h, 0, name, 1, (void *)&s); // MPV_FORMAT_STRING
}

static void mv_set_flag(void *h, const char *name, int val) {
    g_mpl.set_property_async(h, 0, name, 3, &val); // MPV_FORMAT_FLAG
}

static void mv_cmd_async(void *h, u64 seq, const char *a, const char *b, const char *c) {
    const char *cmd[] = {a, b, c, NULL};
    g_mpl.command_async(h, seq, cmd);
}

// --- player lifecycle & background reaping ----------------------------------------------------------------------

static atomic_int g_mv_reapers; // players still shutting down on a thread of their own

static void *mv_reap(void *arg) {
    MvPlayer *pl = arg;
    if (pl->thr_started) {
        pthread_mutex_lock(&pl->mtx);
        pl->quit = true;
        pthread_cond_signal(&pl->cv);
        pthread_mutex_unlock(&pl->mtx);
        pthread_join(pl->thr, NULL);
    }
    if (pl->ctx) g_mpl.rc_free(pl->ctx); // (before the player goes)
    if (pl->mpv) g_mpl.terminate_destroy(pl->mpv);
    for (int i = 0; i < 2; i++) free(pl->buf[i]);
    pthread_cond_destroy(&pl->cv);
    pthread_mutex_destroy(&pl->mtx);
    free(pl);
#ifdef __GLIBC__
    malloc_trim(0);
#endif
    atomic_fetch_sub(&g_mv_reapers, 1);
    return NULL;
}

static void mv_reap_player(MvPlayer *pl, bool wait) {
    if (!pl) return;
    atomic_fetch_add(&g_mv_reapers, 1);
    pthread_t t;
    if (!wait && !pthread_create(&t, NULL, mv_reap, pl)) pthread_detach(t);
    else mv_reap(pl);
}

static MvPlayer *mv_create_player(bool anim, const char *shot) {
    const char *loc = setlocale(LC_NUMERIC, NULL); // (libmpv refuses another number format)
    if (loc && strcmp(loc, "C")) setlocale(LC_NUMERIC, "C");
    MvPlayer *pl = xcalloc(1, sizeof *pl);
    pthread_mutex_init(&pl->mtx, NULL);
    pthread_cond_init(&pl->cv, NULL);
    pl->anim = anim;
    pl->shot = shot != NULL;
    if (!(pl->mpv = g_mpl.create())) { mv_reap_player(pl, true); return NULL; }
    void *h = pl->mpv;
    g_mpl.set_wakeup_callback(h, mv_wakeup_cb, NULL); // (wakes the window for each event: nothing else would)
    char vol[16];
    snprintf(vol, sizeof vol, "%d", CLAMP(A.ql_volume, 0, 100));
    g_mpl.set_option_string(h, "idle", "yes");
    g_mpl.set_option_string(h, "config", "no");
    g_mpl.set_option_string(h, "load-scripts", "no");
    g_mpl.set_option_string(h, "terminal", "no");
    g_mpl.set_option_string(h, "vo", "libmpv");
    g_mpl.set_option_string(h, "hwdec", anim ? "no" : "auto-copy-safe");
    g_mpl.set_option_string(h, "keep-open", "yes"); // (the end stays on screen, paused)
    g_mpl.set_option_string(h, "input-default-bindings", "no");
    g_mpl.set_option_string(h, "osc", "no");
    g_mpl.set_option_string(h, "ytdl", "no");
    g_mpl.set_option_string(h, "sub-auto", "no");
    g_mpl.set_option_string(h, "audio-file-auto", "no");
    g_mpl.set_option_string(h, "audio-display", "embedded-first"); // a song's cover as its picture
    g_mpl.set_option_string(h, "volume", vol);
    g_mpl.set_option_string(h, "mute", A.ql_mute ? "yes" : "no");
    if (anim) { // loops, silent
        g_mpl.set_option_string(h, "loop-playlist", "inf"); // (opens it again each time: animated WebP can't seek back)
        g_mpl.set_option_string(h, "audio", "no");
    } else {
        g_mpl.set_option_string(h, "loop-file", A.ql_loop ? "inf" : "no");
    }
    if (shot) {
        if (!anim) g_mpl.set_option_string(h, "start", shot); // (animated WebP can't seek)
        g_mpl.set_option_string(h, "pause", "yes");
        g_mpl.set_option_string(h, "ao", "null");
    }
    if (g_mpl.initialize(h) < 0) { mv_reap_player(pl, false); return NULL; }
    // Observe properties once so mv_poll() never blocks on synchronous mpv_get_property().
    g_mpl.observe_property(h, 1, "time-pos", 5);                // MPV_FORMAT_DOUBLE
    g_mpl.observe_property(h, 2, "duration", 5);                // MPV_FORMAT_DOUBLE
    g_mpl.observe_property(h, 3, "pause", 3);                   // MPV_FORMAT_FLAG
    g_mpl.observe_property(h, 4, "eof-reached", 3);             // MPV_FORMAT_FLAG
    g_mpl.observe_property(h, 5, "dwidth", 4);                  // MPV_FORMAT_INT64
    g_mpl.observe_property(h, 6, "dheight", 4);                 // MPV_FORMAT_INT64
    g_mpl.observe_property(h, 7, "current-tracks/video/id", 4); // MPV_FORMAT_INT64
    char api[] = "sw";
    MvParam cp[] = {{1, api}, {0, NULL}}; // MPV_RENDER_PARAM_API_TYPE
    if (g_mpl.rc_create(&pl->ctx, h, cp) < 0) { pl->ctx = NULL; mv_reap_player(pl, false); return NULL; }
    g_mpl.rc_set_update_callback(pl->ctx, mv_update_cb, pl);
    if (pthread_create(&pl->thr, NULL, mv_thread, pl)) {
        mv_reap_player(pl, false);
        return NULL;
    }
    pl->thr_started = true;
    pthread_setname_np(pl->thr, "fe-media");
    return pl;
}

static f32 medv_bar_h(void);

// Compute Quick Look's video box size from source dimensions (matches draw_quicklook) so frame 1 renders immediately.
static void mv_set_target_size(MvPlayer *pl, i64 vw, i64 vh) {
    if (!pl || vw <= 0 || vh <= 0) return;
    f32 m = roundf(S(36)), pad = roundf(S(18)), hh = roundf(S(56)), bar = medv_bar_h();
    f32 maxw = MAX(1.f, (f32)A.W - m * 2 - pad * 2);
    f32 maxh = MAX(1.f, (f32)A.H - m * 2 - hh - pad * 2 - bar);
    f32 sc = MIN(MIN(maxw / (f32)vw, maxh / (f32)vh), 1.f);
    int dw = MAX(1, (int)roundf((f32)vw * sc)), dh = MAX(1, (int)roundf((f32)vh * sc));
    pthread_mutex_lock(&pl->mtx);
    if (dw != pl->want_w || dh != pl->want_h) {
        pl->want_w = dw, pl->want_h = dh, pl->resize = true;
        pthread_cond_signal(&pl->cv);
    }
    pthread_mutex_unlock(&pl->mtx);
}

// Stop playback and drop GPU/RAM frame buffers immediately without blocking; keep mpv idle briefly for fast reopen.
static void medv_close(void) {
    if (g_mv.tex) { SDL_DestroyTexture(g_mv.tex); g_mv.tex = NULL; }
    g_mv.tw = g_mv.th = 0;
    g_mv.has_frame = false;
    g_mv.loaded = g_mv.video = g_mv.eof = g_mv.paused = false;
    g_mv.cmd_done = g_mv.file_started = false;
    g_mv.active_eid = 0;
    g_mv.pos = g_mv.dur = 0;
    g_mv.vw = g_mv.vh = 0;
    g_mv.drag = 0;
    g_mv.state = MV_NONE;
    g_mv.path[0] = 0;
    if (g_mv.pl) {
        MvPlayer *pl = g_mv.pl;
        pthread_mutex_lock(&pl->mtx);
        pl->frame_gen++;
        pl->accept_frames = false;
        pl->fresh = false;
        pl->drop_bufs = true;
        pl->want_w = pl->want_h = 0;
        pthread_cond_signal(&pl->cv);
        pthread_mutex_unlock(&pl->mtx);
        mv_cmd_async(pl->mpv, 0, "stop", NULL, NULL);
        g_mv.idle_since = now_ns();
    }
}

static void medv_shutdown(void) { // at exit: the player stops now, and the ones still stopping get a moment
    if (g_mv.tex) { SDL_DestroyTexture(g_mv.tex); g_mv.tex = NULL; }
    if (g_mv.pl) { MvPlayer *pl = g_mv.pl; g_mv.pl = NULL; mv_reap_player(pl, true); }
    g_mv.state = MV_NONE;
    g_mv.path[0] = 0;
    g_mv.idle_since = 0;
    for (int i = 0; i < 400 && atomic_load(&g_mv_reapers) > 0; i++) SDL_Delay(5);
}

static void mv_open(const char *path, bool anim) {
    const char *shot = A.screenshot ? getenv("FE_SHOT_MEDIA") : NULL; // visual checks: paused at this second
    bool need_shot = shot != NULL;
    // Reuse existing idle/active mpv instance when compatible (same anim/shot mode); else reap in background.
    if (g_mv.pl && (g_mv.pl->anim != anim || g_mv.pl->shot != need_shot)) {
        MvPlayer *old = g_mv.pl;
        g_mv.pl = NULL;
        mv_reap_player(old, false);
    }
    if (!g_mv.pl) g_mv.pl = mv_create_player(anim, shot);
    snprintf(g_mv.path, sizeof g_mv.path, "%s", path);
    g_mv.anim = anim;
    g_mv.idle_since = 0;
    g_mv.loaded = g_mv.video = g_mv.has_frame = g_mv.eof = false;
    g_mv.paused = need_shot;
    g_mv.pos = g_mv.dur = 0;
    g_mv.vw = g_mv.vh = 0;
    g_mv.drag = 0;
    g_mv.cmd_done = g_mv.file_started = false;
    g_mv.active_eid = 0;
    if (!g_mv.pl) { g_mv.state = MV_FAILED; return; }
    MvPlayer *pl = g_mv.pl;
    pthread_mutex_lock(&pl->mtx);
    pl->frame_gen++;
    pl->accept_frames = false;
    pl->fresh = false;
    pl->drop_bufs = false;
    pl->want_w = pl->want_h = 0;
    pthread_mutex_unlock(&pl->mtx);
    char vol[16];
    snprintf(vol, sizeof vol, "%d", CLAMP(A.ql_volume, 0, 100));
    mv_set_str(pl->mpv, "volume", vol);
    mv_set_str(pl->mpv, "mute", A.ql_mute ? "yes" : "no");
    if (!anim) mv_set_str(pl->mpv, "loop-file", A.ql_loop ? "inf" : "no");
    mv_set_flag(pl->mpv, "pause", need_shot ? 1 : 0);
    g_mv.load_seq++;
    mv_cmd_async(pl->mpv, g_mv.load_seq, "loadfile", path, "replace");
    g_mv.state = MV_LOADING;
}

// Each frame Quick Look is up: the player follows its file. True when it plays it.
static bool medv_sync(const char *path) {
    int kind = A.ql_on && path[0] ? mv_kind(path, A.pv_mtime) : 0;
    if (!kind || !medv_lib()) {
        if (g_mv.state != MV_NONE) medv_close();
        return false;
    }
    if (strcmp(path, g_mv.path) || g_mv.state == MV_NONE) mv_open(path, kind == 2);
    return g_mv.state == MV_LOADING || g_mv.state == MV_PLAYING;
}

static bool medv_active(void) { return A.ql_on && (g_mv.state == MV_LOADING || g_mv.state == MV_PLAYING) && !strcmp(g_mv.path, A.pv_path); }
static bool medv_busy(void) { return medv_active() && (!g_mv.loaded || (g_mv.video && !g_mv.has_frame)); }

// The picture's size (once known), for the card; false: none (yet).
static bool medv_dims(int *w, int *h) {
    if (!g_mv.video || g_mv.vw <= 0 || g_mv.vh <= 0) return false;
    *w = (int)g_mv.vw, *h = (int)g_mv.vh;
    return true;
}
static bool medv_audio_only(void) { return g_mv.loaded && !g_mv.video; }
static bool medv_anim(void) { return g_mv.anim; }
static f32 medv_bar_h(void) { return g_mv.anim ? 0.f : roundf(S(48)); }

static void mv_poll(void) { // non-blocking event drain (never calls synchronous mpv_get_property)
    if (!g_mv.pl || !g_mv.pl->mpv) return;
    MvPlayer *pl = g_mv.pl;
    for (;;) {
        MvEvent *ev = g_mpl.wait_event(pl->mpv, 0);
        if (!ev || ev->event_id == 0) break;
        if (ev->event_id == 5 && ev->reply_userdata == g_mv.load_seq) { // MPV_EVENT_COMMAND_REPLY
            if (ev->error < 0) {
                g_mv.state = MV_FAILED;
                main_post(mv_redraw, NULL);
                return;
            }
            g_mv.cmd_done = true;
        } else if (ev->event_id == 6 && g_mv.cmd_done) { // MPV_EVENT_START_FILE
            MvStartFile *sf = ev->data;
            g_mv.file_started = true;
            g_mv.active_eid = sf ? sf->playlist_entry_id : 0;
        } else if (ev->event_id == 8 && g_mv.file_started) { // MPV_EVENT_FILE_LOADED
            g_mv.loaded = true;
            g_mv.state = MV_PLAYING;
            pthread_mutex_lock(&pl->mtx);
            pl->accept_frames = true;
            pl->resize = true;
            pthread_cond_signal(&pl->cv);
            pthread_mutex_unlock(&pl->mtx);
            // Request current properties asynchronously: mpv_observe_property omits unchanged values
            // (e.g. switching between two 4K videos with identical dwidth/dheight and video track id).
            g_mpl.get_property_async(pl->mpv, 2, "duration", 5);
            g_mpl.get_property_async(pl->mpv, 3, "pause", 3);
            g_mpl.get_property_async(pl->mpv, 4, "eof-reached", 3);
            g_mpl.get_property_async(pl->mpv, 5, "dwidth", 4);
            g_mpl.get_property_async(pl->mpv, 6, "dheight", 4);
            g_mpl.get_property_async(pl->mpv, 7, "current-tracks/video/id", 4);
            if (g_mv.vw > 0 && g_mv.vh > 0) mv_set_target_size(pl, g_mv.vw, g_mv.vh);
        } else if (ev->event_id == 7 && ev->data) { // MPV_EVENT_END_FILE
            MvEndFile *ef = ev->data;
            if (ef->reason == 4 && g_mv.file_started && (!g_mv.active_eid || ef->playlist_entry_id == g_mv.active_eid)) {
                g_mv.state = MV_FAILED;
                main_post(mv_redraw, NULL);
                return;
            }
        } else if ((ev->event_id == 22 || ev->event_id == 3) && ev->data && g_mv.file_started) { // PROPERTY_CHANGE / GET_PROPERTY_REPLY
            MvEventProp *pr = ev->data;
            switch (ev->reply_userdata) {
            case 1: g_mv.pos = (pr->format == 5 && pr->data) ? *(f64 *)pr->data : 0; break;
            case 2: g_mv.dur = (pr->format == 5 && pr->data) ? *(f64 *)pr->data : 0; break;
            case 3: if (pr->format == 3 && pr->data) g_mv.paused = *(int *)pr->data != 0; break;
            case 4: g_mv.eof = (pr->format == 3 && pr->data) && *(int *)pr->data != 0; break;
            case 5:
                g_mv.vw = (pr->format == 4 && pr->data) ? *(i64 *)pr->data : 0;
                if (g_mv.vw > 0 && g_mv.vh > 0) { g_mv.video = true; mv_set_target_size(pl, g_mv.vw, g_mv.vh); }
                break;
            case 6:
                g_mv.vh = (pr->format == 4 && pr->data) ? *(i64 *)pr->data : 0;
                if (g_mv.vw > 0 && g_mv.vh > 0) { g_mv.video = true; mv_set_target_size(pl, g_mv.vw, g_mv.vh); }
                break;
            case 7:
                g_mv.video = (pr->format == 4 && pr->data && *(i64 *)pr->data > 0);
                break;
            }
        }
    }
}

// --- controls ---------------------------------------------------------------------------------------------------

static void mv_cmd(const char *a, const char *b, const char *c) {
    if (!g_mv.pl || !g_mv.pl->mpv) return;
    mv_cmd_async(g_mv.pl->mpv, 0, a, b, c);
    A.redraw = true;
}

static void mv_toggle(void) {
    if (!g_mv.pl || !g_mv.pl->mpv) return;
    if (g_mv.eof || (g_mv.dur > 0 && g_mv.pos >= g_mv.dur - 0.05)) {
        mv_cmd("seek", "0", "absolute");
        g_mv.paused = false;
        g_mv.eof = false;
        mv_set_flag(g_mv.pl->mpv, "pause", 0);
    } else {
        g_mv.paused = !g_mv.paused;
        mv_set_flag(g_mv.pl->mpv, "pause", g_mv.paused ? 1 : 0);
    }
    A.redraw = true;
}

static void mv_seek_rel(f64 s) {
    char b[32];
    snprintf(b, sizeof b, "%.1f", s);
    mv_cmd("seek", b, "relative+exact");
}

static void mv_seek_abs(f64 t, bool exact) {
    char b[32];
    snprintf(b, sizeof b, "%.3f", MAX(0.0, t));
    mv_cmd("seek", b, exact ? "absolute+exact" : "absolute+keyframes");
}

static void mv_set_volume(int v) {
    A.ql_volume = CLAMP(v, 0, 100);
    if (g_mv.pl && g_mv.pl->mpv) {
        char b[16];
        snprintf(b, sizeof b, "%d", A.ql_volume);
        mv_set_str(g_mv.pl->mpv, "volume", b);
        if (A.ql_mute && A.ql_volume > 0) { A.ql_mute = false; mv_set_str(g_mv.pl->mpv, "mute", "no"); }
    }
    A.settings_dirty = true;
    A.redraw = true;
}

static void mv_toggle_mute(void) {
    A.ql_mute = !A.ql_mute;
    if (g_mv.pl && g_mv.pl->mpv) mv_set_str(g_mv.pl->mpv, "mute", A.ql_mute ? "yes" : "no");
    A.settings_dirty = true;
    A.redraw = true;
}

static void mv_toggle_loop(void) {
    A.ql_loop = !A.ql_loop;
    if (g_mv.pl && g_mv.pl->mpv) {
        mv_set_str(g_mv.pl->mpv, "loop-file", A.ql_loop ? "inf" : "no");
        if (A.ql_loop && (g_mv.eof || (g_mv.dur > 0 && g_mv.pos >= g_mv.dur - 0.05))) {
            mv_cmd("seek", "0", "absolute");
            g_mv.paused = false;
            g_mv.eof = false;
            mv_set_flag(g_mv.pl->mpv, "pause", 0);
        }
    }
    A.settings_dirty = true;
    A.redraw = true;
}

static void mv_fmt_time(f64 t, char *out, size_t cap) {
    int s = (int)MAX(0.0, t), h = s / 3600, m = s / 60 % 60;
    if (h) snprintf(out, cap, "%d:%02d:%02d", h, m, s % 60);
    else snprintf(out, cap, "%d:%02d", m, s % 60);
}

static void mv_slider(Rect r, f32 frac, bool hot, Color fill) { // a thin track, its filled part and a knob
    f32 th = roundf(S(hot ? 6 : 4)), ty = roundf(r.y + (r.h - th) * 0.5f), fx = roundf(r.x + r.w * CLAMP(frac, 0.f, 1.f));
    draw_rrect(r.x, ty, r.w, th, th * 0.5f, C(COL_CONTROL));
    if (fx > r.x) draw_rrect(r.x, ty, fx - r.x, th, th * 0.5f, fill);
    if (hot) { f32 k = roundf(S(12)); draw_rrect(fx - k * 0.5f, roundf(r.y + (r.h - k) * 0.5f), k, k, k * 0.5f, C(COL_TEXT_STRONG)); }
}

// Show an already-cached preview thumbnail while mpv decodes the first video frame.
static bool mv_draw_placeholder_thumb(Rect v) {
    if (!A.pv || strcmp(A.pv->path, g_mv.path) != 0 || A.pv->kind != PV_IMAGE || !A.pv_tex || A.pv->w <= 0 || A.pv->h <= 0)
        return false;
    f32 sc = MIN(v.w / (f32)A.pv->w, v.h / (f32)A.pv->h);
    f32 dw = roundf((f32)A.pv->w * sc), dh = roundf((f32)A.pv->h * sc);
    SDL_FRect dst = {roundf(v.x + (v.w - dw) * 0.5f), roundf(v.y + (v.h - dh) * 0.5f), dw, dh};
    draw_flush();
    SDL_RenderTexture(A.ren, A.pv_tex, NULL, &dst);
    return true;
}

// The picture (or the song's icon) and the controls under it, in Quick Look's body b.
static void medv_draw(Rect b, f32 icon_x, f32 icon_y, f32 icon_s, const char *name) {
    if (g_mv.state == MV_NONE || !g_mv.pl) return;
    mv_poll();
    if (g_mv.state == MV_FAILED || !g_mv.pl) return;
    MvPlayer *pl = g_mv.pl;
    f32 bar = medv_bar_h();
    Rect v = {b.x, b.y, b.w, b.h - bar};
    g_mv.r_video = v;
    // the newest frame onto the texture
    pthread_mutex_lock(&pl->mtx);
    if (pl->fresh) {
        int f = pl->front, w = pl->bw[f], h = pl->bh[f];
        if (!g_mv.tex || g_mv.tw != w || g_mv.th != h) {
            if (g_mv.tex) SDL_DestroyTexture(g_mv.tex);
            g_mv.tex = SDL_CreateTexture(A.ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
            if (g_mv.tex) SDL_SetTextureScaleMode(g_mv.tex, SDL_SCALEMODE_LINEAR);
            g_mv.tw = w, g_mv.th = h;
        }
        if (g_mv.tex) { SDL_UpdateTexture(g_mv.tex, NULL, pl->buf[f], (int)pl->stride[f]); g_mv.has_frame = true; }
        pl->fresh = false;
    }
    pthread_mutex_unlock(&pl->mtx);
    // the picture, fitted in v; the thread draws it at that size
    if (g_mv.video && g_mv.vw > 0 && g_mv.vh > 0) {
        f32 sc = MIN(v.w / (f32)g_mv.vw, v.h / (f32)g_mv.vh);
        int dw = MAX(1, (int)roundf((f32)g_mv.vw * sc)), dh = MAX(1, (int)roundf((f32)g_mv.vh * sc));
        if (dw != pl->want_w || dh != pl->want_h) {
            pthread_mutex_lock(&pl->mtx);
            pl->want_w = dw, pl->want_h = dh, pl->resize = true;
            pthread_cond_signal(&pl->cv);
            pthread_mutex_unlock(&pl->mtx);
        }
        SDL_FRect dst = {roundf(v.x + (v.w - (f32)dw) * 0.5f), roundf(v.y + (v.h - (f32)dh) * 0.5f), (f32)dw, (f32)dh};
        if (g_mv.tex && g_mv.has_frame) {
            draw_rect(dst.x, dst.y, dst.w, dst.h, (Color){0, 0, 0, 1});
            draw_flush();
            SDL_RenderTexture(A.ren, g_mv.tex, NULL, &dst);
        } else if (!mv_draw_placeholder_thumb(v)) {
            draw_rect(dst.x, dst.y, dst.w, dst.h, (Color){0, 0, 0, 1});
        }
    } else if (!g_mv.loaded && mv_draw_placeholder_thumb(v)) {
        // cached thumbnail shown immediately while mpv opens the video
    } else { // a song without a cover (or not loaded yet with no thumbnail): its icon
        if (!draw_icon_for_name(icon_x, icon_y, icon_s, name, false)) draw_file_icon(icon_x, icon_y, icon_s, 0x8C8F99);
        if (!g_mv.loaded) {
            const char *t = "Loading\xE2\x80\xA6";
            draw_text(&A.font, roundf(v.x + (v.w - text_width(&A.font, t, (int)strlen(t))) * 0.5f), icon_y + icon_s + S(24), t, (int)strlen(t), C(COL_TEXT_DIM));
        }
    }

    if (g_mv.anim) { g_mv.r_play = g_mv.r_bar = g_mv.r_loop = g_mv.r_mute = g_mv.r_vol = (Rect){0}; return; } // (no bar: a click pauses it)

    // the controls: play / pause, time, seek bar, loop, mute, volume
    Font *fs = &A.font_small;
    f32 h = roundf(S(30)), y = roundf(v.y + v.h + (bar - h) * 0.5f + S(4)), x = b.x;
    g_mv.r_play = (Rect){x, y, h, h};
    bool hv = hand_if(A.mouse_in && in_rect(g_mv.r_play, A.mx, A.my));
    draw_rrect(x, y, h, h, h * 0.5f, C(hv ? COL_ACCENT_HOVER : COL_ACCENT));
    f32 is = roundf(S(14));
    if (g_mv.paused || g_mv.eof) draw_ui_icon(UI_PLAY, roundf(x + (h - is) * 0.5f + S(1)), roundf(y + (h - is) * 0.5f), is, C(COL_ON_ACCENT));
    else draw_ui_icon(UI_PAUSE, roundf(x + (h - is) * 0.5f), roundf(y + (h - is) * 0.5f), is, C(COL_ON_ACCENT));
    {
        const char *pt = (g_mv.paused || g_mv.eof) ? "Play (K)" : "Pause (K)";
        fit_tip_offer_box(g_mv.r_play.x, g_mv.r_play.y, h, h, pt, (int)strlen(pt));
    }
    x += h + S(12);
    char t1[32], t2[32], tt[72];
    f64 shown = g_mv.drag == 1 ? g_mv.drag_pos : g_mv.pos;
    mv_fmt_time(shown, t1, sizeof t1);
    mv_fmt_time(g_mv.dur, t2, sizeof t2);
    snprintf(tt, sizeof tt, "%s / %s", t1, t2);
    f32 tw = text_width(fs, "00:00:00 / 00:00:00", 19);
    draw_text(fs, x, text_y(fs, y, h), tt, (int)strlen(tt), C(COL_TEXT));
    x += roundf(tw * (g_mv.dur >= 3600 ? 1.f : 0.72f)) + S(12);
    f32 volw = roundf(S(90)), right = b.x + b.w;
    g_mv.r_vol = (Rect){right - volw, y, volw, h};
    g_mv.r_mute = (Rect){g_mv.r_vol.x - S(8) - h, y, h, h};
    g_mv.r_loop = (Rect){g_mv.r_mute.x - S(6) - h, y, h, h};
    g_mv.r_bar = (Rect){x, y, MAX(S(40), g_mv.r_loop.x - S(16) - x), h};
    bool bh = g_mv.drag == 1 || (A.mouse_in && in_rect(g_mv.r_bar, A.mx, A.my));
    hand_if(bh);
    mv_slider(g_mv.r_bar, g_mv.dur > 0 ? (f32)(shown / g_mv.dur) : 0.f, bh, C(COL_ACCENT));
    bool lh = hand_if(A.mouse_in && in_rect(g_mv.r_loop, A.mx, A.my));
    if (A.ql_loop) {
        draw_rrect(g_mv.r_loop.x, y, h, h, S(6), CA(COL_ACCENT, lh ? 0.30f : 0.20f));
        draw_rrect_outline(g_mv.r_loop.x, y, h, h, S(6), 1, CA(COL_ACCENT, 0.55f));
    } else if (lh) {
        draw_rrect(g_mv.r_loop.x, y, h, h, S(6), C(COL_CONTROL_HOVER));
    }
    f32 ss = roundf(S(18));
    draw_ui_icon(UI_REPEAT, roundf(g_mv.r_loop.x + (h - ss) * 0.5f), roundf(y + (h - ss) * 0.5f), ss, C(A.ql_loop ? COL_ACCENT : COL_TEXT));
    {
        const char *lt = A.ql_loop ? "Loop: On (R)" : "Loop: Off (R)";
        fit_tip_offer_box(g_mv.r_loop.x, g_mv.r_loop.y, h, h, lt, (int)strlen(lt));
    }
    bool mh = hand_if(A.mouse_in && in_rect(g_mv.r_mute, A.mx, A.my));
    if (mh) draw_rrect(g_mv.r_mute.x, y, h, h, S(6), C(COL_CONTROL_HOVER));
    int spk = A.ql_mute || !A.ql_volume ? UI_VOLUME_X : A.ql_volume < 34 ? UI_VOLUME : A.ql_volume < 67 ? UI_VOLUME_1 : UI_VOLUME_2;
    draw_ui_icon(spk, roundf(g_mv.r_mute.x + (h - ss) * 0.5f), roundf(y + (h - ss) * 0.5f), ss, C(COL_TEXT));
    {
        const char *mt = A.ql_mute ? "Unmute (M)" : "Mute (M)";
        fit_tip_offer_box(g_mv.r_mute.x, g_mv.r_mute.y, h, h, mt, (int)strlen(mt));
    }
    bool vh = g_mv.drag == 2 || (A.mouse_in && in_rect(g_mv.r_vol, A.mx, A.my));
    hand_if(vh);
    mv_slider(g_mv.r_vol, A.ql_mute ? 0.f : (f32)A.ql_volume / 100.f, vh, C(COL_TEXT2));
}

// While a video or song plays, redraw 10 times/sec for the progress bar; also reap an idle mpv handle after 30 s.
#define MV_IDLE_REAP_NS 30000000000ull
static u64 g_mv_tick_at;

static bool mv_ticking(void) { return medv_active() && g_mv.pl && !g_mv.anim && g_mv.loaded && !g_mv.paused && !g_mv.eof; }

static int medv_wait_ms(void) {
    u64 now = now_ns();
    int w = 0;
    if (mv_ticking()) w = g_mv_tick_at > now ? (int)((g_mv_tick_at - now) / 1000000) + 1 : 1;
    if (g_mv.pl && g_mv.state == MV_NONE && g_mv.idle_since) {
        u64 due = g_mv.idle_since + MV_IDLE_REAP_NS;
        int iw = due > now ? (int)((due - now) / 1000000) + 1 : 1;
        w = w > 0 ? MIN(w, iw) : iw;
    }
    return w;
}

static void medv_tick(void) {
    u64 now = now_ns();
    if (g_mv.pl && g_mv.state == MV_NONE && g_mv.idle_since && now >= g_mv.idle_since + MV_IDLE_REAP_NS) {
        MvPlayer *old = g_mv.pl;
        g_mv.pl = NULL;
        g_mv.idle_since = 0;
        mv_reap_player(old, false);
    }
    if (!mv_ticking()) { g_mv_tick_at = 0; return; }
    if (now >= g_mv_tick_at) { A.redraw = true; g_mv_tick_at = now + 100000000ull; }
}

// --- input (Quick Look hands these over first; true when the player took it) ------------------------------------

static bool medv_key(SDL_KeyboardEvent *k) {
    if (!medv_active() || !g_mv.pl) return false;
    bool shift = k->mod & SDL_KMOD_SHIFT;
    if (g_mv.anim) { if (k->key == SDLK_K) { mv_toggle(); return true; } return false; }
    switch (k->key) {
    case SDLK_K: mv_toggle(); return true;
    case SDLK_J: mv_seek_rel(-10); return true;
    case SDLK_L: mv_seek_rel(10); return true;
    case SDLK_M: mv_toggle_mute(); return true;
    case SDLK_R: if (!(k->mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI))) { mv_toggle_loop(); return true; } return false;
    case SDLK_LEFT: if (shift) { mv_seek_rel(-5); return true; } return false;
    case SDLK_RIGHT: if (shift) { mv_seek_rel(5); return true; } return false;
    default: return false;
    }
}

static f64 mv_bar_time(f32 x) { return g_mv.dur * (f64)CLAMP((x - g_mv.r_bar.x) / MAX(1.f, g_mv.r_bar.w), 0.f, 1.f); }
static int mv_vol_at(f32 x) { return (int)lroundf(CLAMP((x - g_mv.r_vol.x) / MAX(1.f, g_mv.r_vol.w), 0.f, 1.f) * 100.f); }

static bool medv_click(f32 x, f32 y, int button) {
    if (!medv_active() || !g_mv.pl || button != SDL_BUTTON_LEFT) return false;
    if (in_rect(g_mv.r_play, x, y)) mv_toggle();
    else if (in_rect(g_mv.r_bar, x, y) && g_mv.dur > 0) { g_mv.drag = 1; g_mv.drag_pos = mv_bar_time(x); mv_seek_abs(g_mv.drag_pos, false); }
    else if (in_rect(g_mv.r_loop, x, y)) mv_toggle_loop();
    else if (in_rect(g_mv.r_mute, x, y)) mv_toggle_mute();
    else if (in_rect(g_mv.r_vol, x, y)) { g_mv.drag = 2; mv_set_volume(mv_vol_at(x)); }
    else if (in_rect(g_mv.r_video, x, y) && g_mv.video) mv_toggle();
    else return false;
    A.redraw = true;
    return true;
}

static bool medv_motion(f32 x, f32 y) {
    (void)y;
    if (!g_mv.drag || !g_mv.pl) return false;
    if (g_mv.drag == 1) {
        f64 t = mv_bar_time(x);
        if (fabs(t - g_mv.drag_pos) > 0.05) { g_mv.drag_pos = t; mv_seek_abs(t, false); }
    } else mv_set_volume(mv_vol_at(x));
    A.redraw = true;
    return true;
}

static bool medv_up(void) {
    if (!g_mv.drag) return false;
    if (g_mv.drag == 1 && g_mv.pl) mv_seek_abs(g_mv.drag_pos, true); // (where it was let go, exactly)
    g_mv.drag = 0;
    A.redraw = true;
    return true;
}
