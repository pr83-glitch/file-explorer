// preview.c - inspector previews on a background thread: images (stb_image),
// thumbnails (own cache, freedesktop cache, installed thumbnailers), text, folders.

#define STB_IMAGE_IMPLEMENTATION
#define STBI_FAILURE_USERMSG
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "../third_party/stb_image.h"
#pragma GCC diagnostic pop

#include <sys/wait.h>
#include <pwd.h>
#include <grp.h>

extern char **environ;

// --- MD5 (RFC 1321), for freedesktop thumbnail names -----------------------

static void md5_hex(const void *data, size_t len, char out[33]) {
    static const u32 K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const u8 R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                             14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                             4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    u32 h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    size_t total = ((len + 8) / 64 + 1) * 64;
    u8 *msg = xcalloc(total, 1);
    memcpy(msg, data, len);
    msg[len] = 0x80;
    u64 bits = (u64)len * 8;
    memcpy(msg + total - 8, &bits, 8); // little-endian host
    for (size_t off = 0; off < total; off += 64) {
        u32 w[16];
        memcpy(w, msg + off, 64);
        u32 a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            u32 f, g;
            if (i < 16) { f = (b & c) | (~b & d); g = (u32)i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5u * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3u * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7u * i) % 16; }
            u32 tmp = d;
            d = c;
            c = b;
            u32 x = a + f + K[i] + w[g];
            b = b + ((x << R[i]) | (x >> (32 - R[i])));
            a = tmp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    }
    free(msg);
    const u8 *bytes = (const u8 *)h;
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", bytes[i]);
    out[32] = 0;
}

// --- requests / results ----------------------------------------------------

enum { PV_NONE, PV_IMAGE, PV_TEXT, PV_DIR, PV_INFO };

typedef struct {
    u32 gen;
    char path[PATH_MAX];
    i64 mtime;
    int max_px;       // longest side for decoded images
    int kind;
    // image
    u8 *rgba;
    int w, h;         // decoded (possibly downscaled)
    int src_w, src_h; // original dimensions (0 if unknown, e.g. from a thumbnail)
    bool from_thumb;
    // text
    char *text;       // UTF-8, up to ~64 KB
    bool binary;
    int want_line;    // contents search: show this line (0 = the top)
    int first_line;   // line number of the first line in text (a window further down a big file)
    // folder
    u32 n_dirs, n_files;
    bool truncated;
    char note[160];   // e.g. "No preview available"
} PreviewResult;

static void preview_result_free(PreviewResult *r) {
    if (!r) return;
    if (r->rgba) stbi_image_free(r->rgba);
    free(r->text);
    free(r);
}

static void preview_done_cb(void *arg); // app.c
static void ql_prefetch_done_cb(void *arg); // app.c

static struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    PreviewResult *pending; // latest request wins
    bool started;
} g_pv = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, false};

// --- helpers ---------------------------------------------------------------

static const char *path_ext_lower(const char *path, char *buf, size_t cap) {
    const char *base = path_basename(path);
    const char *dot = strrchr(base, '.');
    if (!dot || dot == base) { buf[0] = 0; return buf; }
    size_t i = 0;
    for (dot++; *dot && i + 1 < cap; dot++) buf[i++] = (char)ascii_lower((u8)*dot);
    buf[i] = 0;
    return buf;
}

static bool ext_in(const char *ext, const char *list) {
    char key[24];
    if (!ext[0] || strlen(ext) > 20) return false;
    snprintf(key, sizeof key, " %s ", ext);
    return strstr(list, key) != NULL;
}

#define STB_EXTS " png jpg jpeg jpe jfif gif bmp tga psd hdr pnm ppm pgm pic "
#define TEXT_EXTS " txt md markdown rst log csv tsv json jsonc yaml yml toml ini cfg conf c h cc cpp hpp cxx rs go py rb js mjs ts tsx jsx java kt swift cs php lua sh bash zsh fish ps1 sql html htm xml css scss less vue svelte zig nim hs ml ex exs erl clj lisp el vim diff patch gitignore env makefile cmake mk gradle properties tex bib srt vtt desktop service "

static bool preview_is_image_ext(const char *path) {
    char ext[24];
    path_ext_lower(path, ext, sizeof ext);
    return ext_in(ext, STB_EXTS) || !strcmp(ext, "svg");
}

// Box-filter downscale RGBA so the longest side is <= max_px.
static u8 *downscale(u8 *src, int w, int h, int max_px, int *ow, int *oh) {
    int f = 1;
    while ((w / f) > max_px || (h / f) > max_px) f++;
    if (f == 1) { *ow = w; *oh = h; return src; }
    int nw = w / f, nh = h / f;
    u8 *dst = malloc((size_t)nw * nh * 4);
    if (!dst) { *ow = w; *oh = h; return src; }
    for (int y = 0; y < nh; y++)
        for (int x = 0; x < nw; x++) {
            u32 acc[4] = {0, 0, 0, 0};
            for (int yy = 0; yy < f; yy++) {
                const u8 *row = src + ((size_t)(y * f + yy) * w + (size_t)x * f) * 4;
                for (int xx = 0; xx < f; xx++)
                    for (int c = 0; c < 4; c++) acc[c] += row[xx * 4 + c];
            }
            u8 *o = dst + ((size_t)y * nw + x) * 4;
            for (int c = 0; c < 4; c++) o[c] = (u8)(acc[c] / (u32)(f * f));
        }
    stbi_image_free(src);
    *ow = nw;
    *oh = nh;
    return dst;
}

// JPEGs decoded (optionally DCT-scaled to 1/2, 1/4 or 1/8) by libjpeg-turbo (loaded at run time: no build
// dependency; stb_image is used when it's missing).
static struct {
    void *(*init)(void);
    int (*header)(void *, const u8 *, unsigned long, int *, int *, int *, int *);
    int (*decode)(void *, const u8 *, unsigned long, u8 *, int, int, int, int, int);
    int (*destroy)(void *);
} g_tj;
static pthread_once_t g_tj_once = PTHREAD_ONCE_INIT;

static void tj_load(void) {
    void *l = getenv("FE_NO_TURBOJPEG") ? NULL : dlopen("libturbojpeg.so.0", RTLD_LAZY | RTLD_LOCAL); // (tests: stb only)
    if (!l) return;
    *(void **)&g_tj.init = dlsym(l, "tjInitDecompress");
    *(void **)&g_tj.header = dlsym(l, "tjDecompressHeader3");
    *(void **)&g_tj.decode = dlsym(l, "tjDecompress2");
    *(void **)&g_tj.destroy = dlsym(l, "tjDestroy");
    if (!g_tj.init || !g_tj.header || !g_tj.decode || !g_tj.destroy) memset(&g_tj, 0, sizeof g_tj);
}

// RGBA of the JPEG at path, shrunk by the DCT as far as its longest side stays >= target; NULL when it can't (no
// libjpeg-turbo, not a JPEG it reads, larger than max_pixels). *w, *h: decoded size; *src_w, *src_h (optional):
// original dimensions. (malloc'd, like stb's.)
static u8 *jpeg_decode_scaled_ex(const char *path, int target, i64 max_pixels, i64 max_bytes, bool fast,
                                 int *w, int *h, int *src_w, int *src_h) {
    pthread_once(&g_tj_once, tj_load);
    if (!g_tj.init) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    u8 *buf = NULL, *px = NULL;
    size_t got = 0;
    if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < max_bytes) {
        buf = xmalloc((size_t)st.st_size);
        while (got < (size_t)st.st_size) {
            ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    close(fd);
    void *tj = got ? g_tj.init() : NULL;
    int sw = 0, sh = 0, sub = 0, cs = 0;
    if (tj && g_tj.header(tj, buf, got, &sw, &sh, &sub, &cs) == 0 && sw > 0 && sh > 0) {
        if (src_w) *src_w = sw;
        if (src_h) *src_h = sh;
        if ((i64)sw * sh <= max_pixels) {
            int d = 8, l = MAX(sw, sh);
            while (d > 1 && (l + d - 1) / d < target) d /= 2;
            int dw = (sw + d - 1) / d, dh = (sh + d - 1) / d; // (TJSCALED: tjDecompress2 picks the factor that fits)
            px = malloc((size_t)dw * dh * 4);
            // TJPF_RGBA = 7; thumbnails use TJFLAG_FASTUPSAMPLE | TJFLAG_FASTDCT (256 | 2048)
            int flags = fast ? (256 | 2048) : 0;
            if (px && g_tj.decode(tj, buf, got, px, dw, dw * 4, dh, 7, flags) == 0) { *w = dw; *h = dh; }
            else { free(px); px = NULL; }
        }
    }
    if (tj) g_tj.destroy(tj);
    free(buf);
    return px;
}

static u8 *jpeg_decode_scaled(const char *path, int target, i64 max_pixels, int *w, int *h) {
    return jpeg_decode_scaled_ex(path, target, max_pixels, 80ll << 20, true, w, h, NULL, NULL);
}

static bool load_image(PreviewResult *r, const char *file) {
    int w = 0, h = 0, n = 0;
    u8 *px = stbi_load(file, &w, &h, &n, 4);
    if (!px) return false;
    r->rgba = downscale(px, w, h, r->max_px, &r->w, &r->h);
    r->kind = PV_IMAGE;
    return true;
}

static bool load_direct_image(PreviewResult *r, const char *file, const char *ext) {
    int w = 0, h = 0, n = 0;
    u8 *px = NULL;
    if (ext_in(ext, " jpg jpeg jpe jfif ")) {
        int sw = 0, sh = 0;
        px = jpeg_decode_scaled_ex(file, r->max_px, 120000000, 200ll << 20, false, &w, &h, &sw, &sh);
        if (px) { r->src_w = sw; r->src_h = sh; }
    }
    if (!px) {
        if (!stbi_info(file, &w, &h, &n)) return false;
        r->src_w = w;
        r->src_h = h;
        if ((i64)w * h > 120000000) return false;
        px = stbi_load(file, &w, &h, &n, 4);
        if (!px) return false;
    }
    r->rgba = downscale(px, w, h, r->max_px, &r->w, &r->h);
    r->kind = PV_IMAGE;
    return true;
}

// SVG drawn by nanosvg: after the thumbnailers (rsvg also draws text, filters and masks), so SVGs still get a
// picture where none is installed.
static bool load_svg_preview(PreviewResult *r, const char *file) {
    u8 *px = svg_preview_pixels(file, r->max_px, &r->w, &r->h, &r->src_w, &r->src_h);
    if (!px) return false;
    r->rgba = px;
    r->kind = PV_IMAGE;
    return true;
}

static bool newer_than(const char *a, i64 mtime) {
    struct stat st;
    return stat(a, &st) == 0 && st.st_size > 0 && st.st_mtime >= mtime;
}

// --- PNG writing (thumbnail cache, launcher icon) ------------------------------
// RGBA8 PNGs written directly (SDL's PNG writer is newer than the oldest SDL we support). Compressed with zlib when
// the system has it (loaded at run time: no build dependency), else stored deflate blocks.

static u32 png_crc_table[256];
static pthread_once_t g_png_once = PTHREAD_ONCE_INIT;
static int (*z_compress2)(u8 *, unsigned long *, const u8 *, unsigned long, int);
static unsigned long (*z_compress_bound)(unsigned long);

static void png_init(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        png_crc_table[i] = c;
    }
    void *z = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
    if (z) {
        *(void **)&z_compress2 = dlsym(z, "compress2");
        *(void **)&z_compress_bound = dlsym(z, "compressBound");
        if (!z_compress2 || !z_compress_bound) z_compress2 = NULL;
    }
}

static u32 png_crc32(u32 crc, const u8 *p, size_t n) {
    for (crc ^= 0xFFFFFFFFu; n--; p++) crc = png_crc_table[(crc ^ *p) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

static bool png_chunk(FILE *f, const char *type, const u8 *data, u32 n) {
    u8 len[4] = {(u8)(n >> 24), (u8)(n >> 16), (u8)(n >> 8), (u8)n};
    if (fwrite(len, 1, 4, f) != 4 || fwrite(type, 1, 4, f) != 4) return false;
    if (n && fwrite(data, 1, n, f) != n) return false;
    u32 c = png_crc32(png_crc32(0, (const u8 *)type, 4), data, n);
    u8 b[4] = {(u8)(c >> 24), (u8)(c >> 16), (u8)(c >> 8), (u8)c};
    return fwrite(b, 1, 4, f) == 4;
}

// dst written through a temporary file and renamed (readers never see half a file), with mode (less the umask).
// text: tEXt chunks as "key", "value" pairs, NULL-terminated (may be NULL). compress: zlib when available.
static bool png_write(const char *dst, const u8 *rgba, int w, int h, const char *const *text, bool compress, mode_t mode) {
    pthread_once(&g_png_once, png_init);
    size_t stride = (size_t)w * 4 + 1, raw_n = (size_t)h * stride;
    u8 *raw = xmalloc(raw_n); // per row a filter byte (0: none) followed by the RGBA pixels
    for (int y = 0; y < h; y++) {
        raw[(size_t)y * stride] = 0;
        memcpy(raw + (size_t)y * stride + 1, rgba + (size_t)y * w * 4, (size_t)w * 4);
    }
    u8 *idat = NULL;
    size_t off = 0;
    if (compress && z_compress2) {
        unsigned long zn = z_compress_bound((unsigned long)raw_n);
        idat = xmalloc(zn);
        if (z_compress2(idat, &zn, raw, (unsigned long)raw_n, 6) == 0) off = zn;
        else { free(idat); idat = NULL; }
    }
    if (!idat) {
        size_t nblocks = (raw_n + 65534) / 65535;
        idat = xmalloc(raw_n + nblocks * 5 + 8);
        idat[off++] = 0x78; // zlib header: deflate, 32K window
        idat[off++] = 0x01;
        for (size_t left = raw_n; left; ) {
            u32 blk = (u32)MIN(left, 65535);
            idat[off] = blk == left; // BFINAL on the last block, BTYPE=00 (stored)
            idat[off + 1] = blk & 0xFF;
            idat[off + 2] = (u8)(blk >> 8);
            idat[off + 3] = ~idat[off + 1];
            idat[off + 4] = ~idat[off + 2];
            off += 5;
            memcpy(idat + off, raw + raw_n - left, blk);
            off += blk;
            left -= blk;
        }
        u32 a = 1, b = 0; // adler32 of the uncompressed bytes
        for (size_t i = 0; i < raw_n; i++) {
            a = (a + raw[i]) % 65521;
            b = (b + a) % 65521;
        }
        idat[off++] = (u8)(b >> 8);
        idat[off++] = (u8)b;
        idat[off++] = (u8)(a >> 8);
        idat[off++] = (u8)a;
    }
    u8 ihdr[13] = {(u8)(w >> 24), (u8)(w >> 16), (u8)(w >> 8), (u8)w,
                   (u8)(h >> 24), (u8)(h >> 16), (u8)(h >> 8), (u8)h, 8, 6, 0, 0, 0};
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    char tmp[PATH_MAX + 80];
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", dst, (int)syscall(SYS_gettid)); // (thumbnail workers may write the same one)
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f && fd >= 0) close(fd);
    bool ok = f && fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13);
    for (int i = 0; ok && text && text[i] && text[i + 1]; i += 2) {
        char chunk[PATH_MAX * 3 + 64];
        size_t kl = strlen(text[i]), vl = strlen(text[i + 1]);
        if (kl + 1 + vl > sizeof chunk) continue;
        memcpy(chunk, text[i], kl + 1); // keyword, NUL, text
        memcpy(chunk + kl + 1, text[i + 1], vl);
        ok = png_chunk(f, "tEXt", (const u8 *)chunk, (u32)(kl + 1 + vl));
    }
    ok = ok && png_chunk(f, "IDAT", idat, (u32)off) && png_chunk(f, "IEND", NULL, 0);
    if (f) ok = fclose(f) == 0 && ok;
    free(raw);
    free(idat);
    if (!ok) { unlink(tmp); return false; }
    if (rename(tmp, dst) != 0) { unlink(tmp); return false; }
    return true;
}

// --- freedesktop thumbnailers ----------------------------------------------

typedef struct { char *exec; char *mimes; } Thumbnailer; // mimes: ";a/b;c/d;"
static Thumbnailer *g_tn;
static int g_ntn;

static void thumbnailers_load_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 12 || strcmp(e->d_name + l - 12, ".thumbnailer")) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char line[4096], exec[2048] = "", tryexec[1024] = "", mimes[4096] = "";
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (!strncmp(line, "Exec=", 5)) snprintf(exec, sizeof exec, "%s", line + 5);
            else if (!strncmp(line, "TryExec=", 8)) snprintf(tryexec, sizeof tryexec, "%s", line + 8);
            else if (!strncmp(line, "MimeType=", 9)) snprintf(mimes, sizeof mimes, ";%s;", line + 9);
        }
        fclose(f);
        if (!exec[0] || !mimes[0]) continue;
        if (tryexec[0]) { // skip thumbnailers whose program isn't installed
            char prog[PATH_MAX];
            bool found = false;
            if (tryexec[0] == '/') found = access(tryexec, X_OK) == 0;
            else {
                const char *pe = getenv("PATH");
                char pathv[4096];
                snprintf(pathv, sizeof pathv, "%s", pe ? pe : "/usr/bin");
                for (char *s = strtok(pathv, ":"); s && !found; s = strtok(NULL, ":")) {
                    snprintf(prog, sizeof prog, "%s/%s", s, tryexec);
                    found = access(prog, X_OK) == 0;
                }
            }
            if (!found) continue;
        }
        g_tn = xrealloc(g_tn, (size_t)(g_ntn + 1) * sizeof(Thumbnailer));
        g_tn[g_ntn].exec = strdup(exec);
        g_tn[g_ntn].mimes = strdup(mimes);
        g_ntn++;
    }
    closedir(d);
}

static const char *mime_for_ext(const char *ext) {
    static const struct { const char *ext, *mime; } map[] = {
        {"mp4", "video/mp4"}, {"m4v", "video/x-m4v"}, {"mkv", "video/x-matroska"}, {"webm", "video/webm"},
        {"avi", "video/x-msvideo"}, {"mov", "video/quicktime"}, {"wmv", "video/x-ms-wmv"}, {"flv", "video/x-flv"},
        {"mpg", "video/mpeg"}, {"mpeg", "video/mpeg"}, {"ts", "video/mp2t"}, {"3gp", "video/3gpp"},
        {"mp3", "audio/mpeg"}, {"flac", "audio/flac"}, {"m4a", "audio/mp4"}, {"ogg", "audio/ogg"}, {"opus", "audio/ogg"},
        {"pdf", "application/pdf"}, {"epub", "application/epub+zip"}, {"djvu", "image/vnd.djvu"},
        {"cbz", "application/vnd.comicbook+zip"}, {"cbr", "application/vnd.comicbook-rar"},
        {"webp", "image/webp"}, {"avif", "image/avif"}, {"heic", "image/heic"}, {"heif", "image/heif"},
        {"jxl", "image/jxl"}, {"svg", "image/svg+xml"}, {"svgz", "image/svg+xml-compressed"}, {"tif", "image/tiff"},
        {"tiff", "image/tiff"}, {"ico", "image/vnd.microsoft.icon"}, {"exr", "image/x-exr"}, {"qoi", "image/qoi"},
        {"odt", "application/vnd.oasis.opendocument.text"}, {"ods", "application/vnd.oasis.opendocument.spreadsheet"},
        {"odp", "application/vnd.oasis.opendocument.presentation"},
        {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {"exe", "application/x-ms-dos-executable"}, {"xopp", "application/x-xopp"},
    };
    for (size_t i = 0; i < ARRAY_COUNT(map); i++)
        if (!strcmp(ext, map[i].ext)) return map[i].mime;
    return NULL;
}

static const Thumbnailer *thumbnailer_for(const char *mime) {
    char key[256];
    snprintf(key, sizeof key, ";%s;", mime);
    for (int i = 0; i < g_ntn; i++)
        if (strstr(g_tn[i].mimes, key)) return &g_tn[i];
    return NULL;
}

// Run a thumbnailer with a timeout. Returns true if `out` was produced.
static bool run_thumbnailer(const Thumbnailer *t, const char *in, const char *uri, const char *out, int size) {
    char *argv[64];
    int argc = 0;
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", t->exec);
    char sz[16];
    snprintf(sz, sizeof sz, "%d", size);
    for (char *tok = strtok(buf, " \t"); tok && argc < 63; tok = strtok(NULL, " \t")) {
        if (!strcmp(tok, "%i")) argv[argc++] = (char *)in;
        else if (!strcmp(tok, "%u")) argv[argc++] = (char *)uri;
        else if (!strcmp(tok, "%o")) argv[argc++] = (char *)out;
        else if (!strcmp(tok, "%s")) argv[argc++] = sz;
        else argv[argc++] = tok;
    }
    argv[argc] = NULL;
    if (!argc) return false;
    unlink(out);
    pid_t pid;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    int rc = posix_spawnp(&pid, argv[0], &fa, spawn_attr(), argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc) return false;
    // SIGCHLD is ignored (children reap themselves), so poll until the pid is gone.
    for (int i = 0; i < 800; i++) {
        int st;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) break;
        if (i == 799) { kill(pid, SIGKILL); return false; }
        usleep(10000);
    }
    struct stat st;
    return stat(out, &st) == 0 && st.st_size > 0;
}

static void cache_dir(char *out, size_t cap) {
    const char *x = getenv("XDG_CACHE_HOME");
    if (x && x[0] == '/') snprintf(out, cap, "%s/file-explorer/thumbs", x);
    else snprintf(out, cap, "%s/.cache/file-explorer/thumbs", getenv("HOME") ? getenv("HOME") : "/tmp");
}

static bool try_thumbnail(PreviewResult *r, const char *path, i64 mtime, const char *ext) {
    char enc[PATH_MAX * 3], uri[PATH_MAX * 3 + 8], md5[33], dir[PATH_MAX], f[PATH_MAX + 64];
    url_encode_path(path, enc, sizeof enc);
    snprintf(uri, sizeof uri, "file://%s", enc);
    md5_hex(uri, strlen(uri), md5);
    // 1. our own cache
    cache_dir(dir, sizeof dir);
    snprintf(f, sizeof f, "%s/%s.png", dir, md5);
    if (newer_than(f, mtime) && load_image(r, f)) return true;
    // 2. thumbnails other apps already made
    const char *home = getenv("HOME");
    const char *sizes[] = {"xx-large", "x-large", "large", "normal"};
    for (size_t i = 0; i < ARRAY_COUNT(sizes) && home; i++) {
        char g[PATH_MAX + 96];
        const char *xc = getenv("XDG_CACHE_HOME");
        if (xc && xc[0] == '/') snprintf(g, sizeof g, "%s/thumbnails/%s/%s.png", xc, sizes[i], md5);
        else snprintf(g, sizeof g, "%s/.cache/thumbnails/%s/%s.png", home, sizes[i], md5);
        if (newer_than(g, mtime) && load_image(r, g)) return true;
    }
    // 3. run an installed thumbnailer
    const char *mime = mime_for_ext(ext);
    const Thumbnailer *t = mime ? thumbnailer_for(mime) : NULL;
    if (!t) return false;
    mkdir_p(dir, 0700);
    char tmp[PATH_MAX + 80];
    snprintf(tmp, sizeof tmp, "%s/.%s.tmp.png", dir, md5);
    if (!run_thumbnailer(t, path, uri, tmp, 512)) { unlink(tmp); return false; }
    rename(tmp, f);
    return load_image(r, f);
}

// --- worker ----------------------------------------------------------------

static void preview_build(PreviewResult *r) {
    struct stat st;
    if (stat(r->path, &st)) {
        r->kind = PV_INFO;
        snprintf(r->note, sizeof r->note, "%s", strerror(errno));
        return;
    }
    if (!r->mtime) r->mtime = st.st_mtime;
    if (S_ISDIR(st.st_mode)) {
        r->kind = PV_DIR;
        int fd = open(r->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) { snprintf(r->note, sizeof r->note, "%s", strerror(errno)); return; }
        char *buf = xmalloc(64 * 1024);
        for (;;) {
            long n = syscall(SYS_getdents64, fd, buf, 64 * 1024);
            if (n <= 0) break;
            for (long off = 0; off < n;) {
                struct linux_dirent64_ *d = (struct linux_dirent64_ *)(buf + off);
                off += d->d_reclen;
                if (is_dot_or_dotdot(d->d_name)) continue;
                if (d->d_type == DT_DIR) r->n_dirs++;
                else r->n_files++;
            }
            if (r->n_dirs + r->n_files > 1000000) { r->truncated = true; break; }
        }
        free(buf);
        close(fd);
        return;
    }
    char ext[24];
    path_ext_lower(r->path, ext, sizeof ext);
    if (ext_in(ext, STB_EXTS) && st.st_size < (200ll << 20)) {
        if (load_direct_image(r, r->path, ext)) return;
    }
    if (try_thumbnail(r, r->path, st.st_mtime, ext)) {
        r->from_thumb = true;
        return;
    }
    if (!strcmp(ext, "svg") && load_svg_preview(r, r->path)) return;
    // text: known extension, or small file without NUL bytes
    bool textish = ext_in(ext, TEXT_EXTS) || !ext[0] || st.st_size < (1 << 20);
    if (textish && S_ISREG(st.st_mode)) {
        int fd = open(r->path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            size_t cap = 64 * 1024;
            char *buf = xmalloc(cap + 1);
            off_t start = 0;
            r->first_line = 1;
            if (r->want_line > 40 && st.st_size > (off_t)cap) { // a line further down: start a little above it
                int target = r->want_line - 30, line = 1;
                for (off_t off = 0; line < target && off < (256 << 20);) {
                    ssize_t k = pread(fd, buf, cap, off);
                    if (k <= 0) break;
                    for (ssize_t i = 0; i < k; i++)
                        if (buf[i] == '\n' && ++line == target) { start = off + i + 1; break; }
                    off += k;
                }
                if (line == target) r->first_line = target;
                else start = 0;
            }
            ssize_t n = pread(fd, buf, cap, start);
            close(fd);
            if (n > 0) {
                bool bin = memchr(buf, 0, (size_t)n) != NULL;
                if (!bin) {
                    buf[n] = 0;
                    r->text = buf;
                    r->kind = PV_TEXT;
                    return;
                }
                r->binary = true;
            }
            free(buf);
        }
    }
    r->kind = PV_INFO;
    snprintf(r->note, sizeof r->note, "%s", r->binary ? "Binary file" : "No preview available");
}

static pthread_once_t g_tn_once = PTHREAD_ONCE_INIT;

static void thumbnailers_init(void) {
    char tdir[PATH_MAX];
    const char *xd = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (xd && xd[0] == '/') snprintf(tdir, sizeof tdir, "%s/thumbnailers", xd);
    else snprintf(tdir, sizeof tdir, "%s/.local/share/thumbnailers", home ? home : "/");
    thumbnailers_load_dir(tdir);
    char dirs[32][PATH_MAX];
    int n = xdg_dirs("XDG_DATA_DIRS", XDG_DATA_DEF, dirs, 32);
    for (int i = 0; i < n; i++) {
        snprintf(tdir, sizeof tdir, "%s/thumbnailers", dirs[i]);
        thumbnailers_load_dir(tdir);
    }
}

static void *preview_thread(void *arg) {
    (void)arg;
    pthread_once(&g_tn_once, thumbnailers_init);
    for (;;) {
        pthread_mutex_lock(&g_pv.mtx);
        while (!g_pv.pending) pthread_cond_wait(&g_pv.cv, &g_pv.mtx);
        PreviewResult *r = g_pv.pending;
        g_pv.pending = NULL;
        pthread_mutex_unlock(&g_pv.mtx);
        preview_build(r);
        main_post(preview_done_cb, r);
    }
    return NULL;
}

static void preview_request(u32 gen, const char *path, i64 mtime, int max_px, int line) {
    PreviewResult *r = xcalloc(1, sizeof *r);
    r->gen = gen;
    r->mtime = mtime;
    r->want_line = line;
    snprintf(r->path, sizeof r->path, "%s", path);
    r->max_px = max_px;
    pthread_mutex_lock(&g_pv.mtx);
    if (!g_pv.started) {
        g_pv.started = true;
        pthread_t t;
        pthread_create(&t, NULL, preview_thread, NULL);
        pthread_setname_np(t, "fe-preview");
        pthread_detach(t);
    }
    if (g_pv.pending) preview_result_free(g_pv.pending); // superseded before it started
    g_pv.pending = r;
    pthread_cond_signal(&g_pv.cv);
    pthread_mutex_unlock(&g_pv.mtx);
}

// --- Quick Look image neighbor prefetch (background workers) ----------------

typedef struct QlPfReq {
    u32 session;
    char path[PATH_MAX];
    i64 mtime;
    int max_px;
    struct QlPfReq *next;
} QlPfReq;

static struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    QlPfReq *head, *tail;
    int n;
    bool started;
    atomic_uint session;
} g_qlpf = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, false, 1};

static void *ql_prefetch_thread(void *arg) {
    (void)arg;
    thread_background_priority();
    for (;;) {
        pthread_mutex_lock(&g_qlpf.mtx);
        while (!g_qlpf.head) pthread_cond_wait(&g_qlpf.cv, &g_qlpf.mtx);
        QlPfReq *q = g_qlpf.head;
        g_qlpf.head = q->next;
        if (!g_qlpf.head) g_qlpf.tail = NULL;
        g_qlpf.n--;
        pthread_mutex_unlock(&g_qlpf.mtx);
        if (q->session != atomic_load(&g_qlpf.session)) { free(q); continue; }
        struct stat st;
        if (stat(q->path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size < (200ll << 20)) {
            char ext[24];
            path_ext_lower(q->path, ext, sizeof ext);
            PreviewResult *r = xcalloc(1, sizeof *r);
            r->gen = q->session;
            r->mtime = q->mtime ? q->mtime : st.st_mtime;
            r->max_px = q->max_px;
            snprintf(r->path, sizeof r->path, "%s", q->path);
            bool ok = false;
            if (ext_in(ext, STB_EXTS)) ok = load_direct_image(r, r->path, ext);
            else if (!strcmp(ext, "svg")) ok = load_svg_preview(r, r->path);
            if (ok && r->rgba && q->session == atomic_load(&g_qlpf.session)) {
                main_post(ql_prefetch_done_cb, r);
            } else {
                preview_result_free(r);
            }
        }
        free(q);
    }
    return NULL;
}

static void ql_prefetch_clear_queue(bool bump_session) {
    pthread_mutex_lock(&g_qlpf.mtx);
    if (bump_session) atomic_fetch_add(&g_qlpf.session, 1);
    QlPfReq *q = g_qlpf.head;
    g_qlpf.head = g_qlpf.tail = NULL;
    g_qlpf.n = 0;
    pthread_mutex_unlock(&g_qlpf.mtx);
    while (q) { QlPfReq *nx = q->next; free(q); q = nx; }
}

static void ql_prefetch_add(const char *path, i64 mtime, int max_px) {
    QlPfReq *q = xcalloc(1, sizeof *q);
    q->session = atomic_load(&g_qlpf.session);
    q->mtime = mtime;
    q->max_px = max_px;
    snprintf(q->path, sizeof q->path, "%s", path);
    pthread_mutex_lock(&g_qlpf.mtx);
    if (!g_qlpf.started) {
        g_qlpf.started = true;
        for (int i = 0; i < 2; i++) {
            pthread_t t;
            pthread_create(&t, NULL, ql_prefetch_thread, NULL);
            pthread_setname_np(t, "fe-qlpre");
            pthread_detach(t);
        }
    }
    if (g_qlpf.n < 8) {
        if (g_qlpf.tail) g_qlpf.tail->next = q;
        else g_qlpf.head = q;
        g_qlpf.tail = q;
        g_qlpf.n++;
        pthread_cond_signal(&g_qlpf.cv);
        q = NULL;
    }
    pthread_mutex_unlock(&g_qlpf.mtx);
    free(q);
}

// --- grid thumbnails: small worker pool, newest requests first --------------

typedef struct ThumbReq {
    char path[PATH_MAX];
    i64 mtime;
    int px;
    u8 *rgba;
    int w, h;
    struct ThumbReq *next;
} ThumbReq;

static void thumb_done_cb(void *arg); // app.c

static struct {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    ThumbReq *head; // LIFO: the latest requests are the visible ones
    int n;
    bool started;
} g_tq = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, 0, false};

static bool thumb_capable(const char *name) {
    char ext[24];
    path_ext_lower(name, ext, sizeof ext);
    return ext_in(ext, STB_EXTS) || mime_for_ext(ext) != NULL;
}

// The shared freedesktop thumbnail cache: its size folders (the longest side of what they hold), and where a size's
// thumbnail of uri lives.
static const struct { const char *dir; int px; } g_fd_sizes[] = {{"normal", 128}, {"large", 256}, {"x-large", 512}, {"xx-large", 1024}};

static void fd_thumb_dir(char *out, size_t cap, const char *size_dir) {
    const char *xc = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    if (xc && xc[0] == '/') snprintf(out, cap, "%s/thumbnails/%s", xc, size_dir);
    else snprintf(out, cap, "%s/.cache/thumbnails/%s", home ? home : "/tmp", size_dir);
}

// For a thumbnail drawn at px: shrinks by a whole factor, but not below px - up to 1.5x px stays (the GPU scales it
// down smoothly), where downscale's "at most px" could halve a 256 px picture for a 200 px cell and blur it.
static u8 *downscale_thumb(u8 *src, int w, int h, int px, int *ow, int *oh) {
    int l = MAX(w, h), f = MAX(1, (int)ceil(l / (1.5 * px)));
    return downscale(src, w, h, (l + f - 1) / f, ow, oh);
}

static bool load_thumb_png(PreviewResult *r, const char *file, int px) {
    int w = 0, h = 0, n = 0;
    u8 *p = stbi_load(file, &w, &h, &n, 4);
    if (!p) return false;
    r->rgba = downscale_thumb(p, w, h, px, &r->w, &r->h);
    r->kind = PV_IMAGE;
    return true;
}

// A picture's grid thumbnail. Pictures the app decodes itself (stb_image): first the shared cache, at a size no
// smaller than asked (never blurrier than decoding); else the original, and when that was big (a photo: slow to
// decode), its thumbnail goes into the shared cache (freedesktop spec: Thumb::URI / Thumb::MTime), so the next time -
// and other file managers - find it there.
static bool thumb_picture(ThumbReq *r, PreviewResult *out, i64 mtime) {
    char enc[PATH_MAX * 3], uri[PATH_MAX * 3 + 8], md5[33], dir[PATH_MAX], f[PATH_MAX + 64];
    url_encode_path(r->path, enc, sizeof enc);
    snprintf(uri, sizeof uri, "file://%s", enc);
    md5_hex(uri, strlen(uri), md5);
    int b = 0;
    while (b + 1 < (int)ARRAY_COUNT(g_fd_sizes) && g_fd_sizes[b].px < r->px) b++;
    for (int i = b; i < (int)ARRAY_COUNT(g_fd_sizes); i++) {
        fd_thumb_dir(dir, sizeof dir, g_fd_sizes[i].dir);
        snprintf(f, sizeof f, "%s/%s.png", dir, md5);
        if (newer_than(f, mtime) && load_thumb_png(out, f, r->px)) return true;
    }
    int w = 0, h = 0, n = 0, bp = g_fd_sizes[b].px;
    char ext[24];
    path_ext_lower(r->path, ext, sizeof ext);
    u8 *px = ext_in(ext, " jpg jpeg jpe jfif ") ? jpeg_decode_scaled(r->path, bp, 60000000, &w, &h) : NULL;
    if (!px) {
        if (!stbi_info(r->path, &w, &h, &n) || (i64)w * h > 60000000) return false;
        px = stbi_load(r->path, &w, &h, &n, 4);
        if (!px) return false;
    }
    fd_thumb_dir(dir, sizeof dir, g_fd_sizes[b].dir);
    bool in_cache = !strncmp(r->path, dir, strlen(dir) - strlen(g_fd_sizes[b].dir)); // (never thumbnails of thumbnails)
    if ((i64)w * h > 4ll * bp * bp && !in_cache) {
        int cw, ch;
        px = downscale(px, w, h, bp, &cw, &ch); // (frees the original when it shrinks)
        w = cw;
        h = ch;
        char mt[32];
        snprintf(mt, sizeof mt, "%lld", (long long)mtime);
        const char *text[] = {"Thumb::URI", uri, "Thumb::MTime", mt, "Software", "File Explorer", NULL};
        snprintf(f, sizeof f, "%s/%s.png", dir, md5);
        if (mkdir_p(dir, 0700) == 0) png_write(f, px, w, h, text, true, 0600);
    }
    out->rgba = downscale_thumb(px, w, h, r->px, &out->w, &out->h);
    out->kind = PV_IMAGE;
    return true;
}

static void thumb_build(ThumbReq *r) {
    char ext[24];
    path_ext_lower(r->path, ext, sizeof ext);
    PreviewResult tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.max_px = r->px;
    struct stat st;
    bool ok = false;
    if (stat(r->path, &st) == 0) {
        if (ext_in(ext, STB_EXTS) && st.st_size < (80ll << 20)) ok = thumb_picture(r, &tmp, st.st_mtime);
        if (!ok) ok = try_thumbnail(&tmp, r->path, st.st_mtime, ext);
        if (!ok && !strcmp(ext, "svg")) ok = load_svg_preview(&tmp, r->path);
    }
    if (ok && tmp.rgba) {
        r->rgba = tmp.rgba;
        r->w = tmp.w;
        r->h = tmp.h;
    }
}

static void *thumb_thread(void *arg) {
    (void)arg;
    thread_background_priority();
    pthread_once(&g_tn_once, thumbnailers_init); // shared with the preview thread
    for (;;) {
        pthread_mutex_lock(&g_tq.mtx);
        while (!g_tq.head) pthread_cond_wait(&g_tq.cv, &g_tq.mtx);
        ThumbReq *r = g_tq.head;
        g_tq.head = r->next;
        g_tq.n--;
        pthread_mutex_unlock(&g_tq.mtx);
        thumb_build(r);
        main_post(thumb_done_cb, r);
    }
    return NULL;
}

static void thumb_request(const char *path, i64 mtime, int px) {
    ThumbReq *r = xcalloc(1, sizeof *r);
    snprintf(r->path, sizeof r->path, "%s", path);
    r->mtime = mtime;
    r->px = px;
    pthread_mutex_lock(&g_tq.mtx);
    if (!g_tq.started) {
        g_tq.started = true;
        int n = CLAMP(g_nworkers / 2, 2, 6); // (photos decode for tens of ms each; at background priority)
        for (int i = 0; i < n; i++) {
            pthread_t t;
            pthread_create(&t, NULL, thumb_thread, NULL);
            pthread_setname_np(t, "fe-thumb");
            pthread_detach(t);
        }
    }
    r->next = g_tq.head;
    g_tq.head = r;
    g_tq.n++;
    if (g_tq.n > 600) { // drop the oldest (no longer visible) requests; report them as failed-free
        ThumbReq *q = g_tq.head;
        for (int i = 0; i < 400 && q; i++) q = q->next;
        if (q) {
            ThumbReq *rest = q->next;
            q->next = NULL;
            while (rest) {
                ThumbReq *nx = rest->next;
                g_tq.n--;
                main_post(thumb_done_cb, rest); // unbuilt: the UI forgets the pending slot
                rest = nx;
            }
        }
    }
    pthread_cond_signal(&g_tq.cv);
    pthread_mutex_unlock(&g_tq.mtx);
}
