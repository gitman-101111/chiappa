/* einkbridge-fb-shim — LD_PRELOAD /dev/fb0 → einkbridge shim.
 *
 * Makes an mxcfb-fbdev app (KOReader's default reMarkable backend, and any
 * classic reMarkable-1/i.MX app) render through einkbridge without a real
 * framebuffer device. It intercepts:
 *
 *   open("/dev/fb0")            → an fd onto /dev/shm/swtfb (einkbridge's shared
 *                                 RGB565 buffer), so the app's mmap of the "fb"
 *                                 lands directly in the bridge buffer — zero-copy.
 *   mmap(fb fd)                 → recorded, so a bridge restart (new shm inode)
 *                                 can be re-mapped in place under the app.
 *   ioctl(FBIOGET_[VF]SCREENINFO) → report the panel, 16bpp RGB565.
 *   ioctl(MXCFB_SEND_UPDATE)    → translate the mxcfb update rect + waveform to
 *                                 einkbridge's 24-byte swtfb_update and send it on
 *                                 a persistent connection to /tmp/swtfb.ipc,
 *                                 waiting for the bridge to have copied the rect.
 *   ioctl(MXCFB_WAIT_FOR_UPDATE_COMPLETE) → wait for the panel refresh, via the
 *                                 EPD PMIC's refresh_count (SWTFB_REFRESH_COUNT).
 *
 * Everything else falls through to the real libc.
 *
 * Build:  cc -O2 -shared -fPIC -o einkbridge-fb-shim.so einkbridge-fb-shim.c -ldl -lpthread
 * Use:    LD_PRELOAD=/path/einkbridge-fb-shim.so <mxcfb app>
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Panel geometry: REQUIRED SWTFB_WIDTH/SWTFB_HEIGHT env vars (same
 * convention as einkbridge). No compiled-in default — a preloaded process
 * with them unset exits loudly rather than faking a wrong-sized fb. */
static int g_fb_w, g_fb_h;
__attribute__((constructor)) static void fb_dims_init(void) {
    const char *w = getenv("SWTFB_WIDTH"), *h = getenv("SWTFB_HEIGHT");
    g_fb_w = w ? atoi(w) : 0;
    g_fb_h = h ? atoi(h) : 0;
    if (g_fb_w <= 0 || g_fb_h <= 0) {
        fprintf(stderr,
                "einkbridge-fb-shim: SWTFB_WIDTH/SWTFB_HEIGHT unset/invalid — "
                "set them to the panel size in pixels (e.g. 954 and 1696 for "
                "the reMarkable Paper Pro Move)\n");
        _exit(2);
    }
}
#define FB_W g_fb_w
#define FB_H g_fb_h
#define FB_PATH "/dev/fb0"
#define SHM_PATH "/dev/shm/swtfb"
#define SOCK_PATH "/tmp/swtfb.ipc"

/* mxcfb (i.MX / reMarkable) — enough of the ABI to read an update request. */
typedef struct { uint32_t top, left, width, height; } mxcfb_rect;
typedef struct {
    mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int temp;
    unsigned int flags;
    int dither_mode;
    int quant_bit;
    /* alt_buffer_data tail intentionally omitted — we only read the head */
} mxcfb_update_data;
#define MXCFB_NR_SEND_UPDATE 0x2E
#define MXCFB_NR_WAIT_FOR_UPDATE_COMPLETE 0x2F
#define MXCFB_NR_WAIT_FOR_UPDATE_SUBMISSION 0x37

/* einkbridge wire protocol (matches einkbridge.cpp) */
typedef struct { uint32_t top, left, width, height; } swtfb_rect;
typedef struct { swtfb_rect region; uint32_t waveform; uint32_t flags; } swtfb_update;
#define SWTFB_FLAG_ACK (1u << 31)

/* mxcfb waveform_mode ids, as KOReader's ffi/mxcfb_remarkable_h.lua defines
 * them: 1=DU and 4=A2 are the fast 2-level ones. */
#define WAVEFORM_MODE_DU 1
#define WAVEFORM_MODE_A2 4

#define ACK_TIMEOUT_MS 500
#define REFRESH_START_MS 1000
#define REFRESH_DONE_MS 5000

static int (*real_ioctl)(int, unsigned long, ...);
static int (*real_open)(const char *, int, ...);
static int (*real_open64)(const char *, int, ...);
static int (*real_openat)(int, const char *, int, ...);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static void *(*real_mmap64)(void *, size_t, int, int, int, off64_t);

static int g_fbfd = -1; /* the fd we handed out for /dev/fb0 (a real /dev/shm/swtfb) */
static void *g_map;
static size_t g_map_len;
static int g_map_prot;
static int g_sock = -1;
static int g_ack = 1;
static int g_refresh_fd = -2;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static struct { uint32_t marker; unsigned started; int valid; } g_marks[8];
static unsigned g_mark_next;

__attribute__((constructor)) static void init_reals(void) {
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    real_open = dlsym(RTLD_NEXT, "open");
    real_open64 = dlsym(RTLD_NEXT, "open64");
    real_openat = dlsym(RTLD_NEXT, "openat");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_mmap64 = dlsym(RTLD_NEXT, "mmap64");
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ── refresh_count ("<started> <completed>", sysfs_notify'd) ─────────────── */

static int refresh_fd_locked(void) {
    if (g_refresh_fd == -2) {
        const char *p = getenv("SWTFB_REFRESH_COUNT");
        g_refresh_fd = (p && *p) ? real_open(p, O_RDONLY | O_CLOEXEC, 0) : -1;
    }
    return g_refresh_fd;
}

static int read_counts(int fd, unsigned *s, unsigned *c) {
    char b[64];
    ssize_t n = pread(fd, b, sizeof(b) - 1, 0);
    if (n <= 0) return -1;
    b[n] = 0;
    return sscanf(b, "%u %u", s, c) == 2 ? 0 : -1;
}

static void wait_refresh(int fd, int have_base, unsigned s0) {
    long long t0 = now_ms();
    for (;;) {
        unsigned s, c;
        if (read_counts(fd, &s, &c) < 0) return;
        int started = !have_base || (int)(s - s0) > 0;
        if (started && c == s) return;
        long long left = (started ? REFRESH_DONE_MS : REFRESH_START_MS) - (now_ms() - t0);
        if (left <= 0) return;
        struct pollfd p = {.fd = fd, .events = POLLPRI | POLLERR};
        poll(&p, 1, (int)left);
    }
}

/* ── connection to the bridge ────────────────────────────────────────────── */

static int send_all(int s, const void *buf, size_t len) {
    return send(s, buf, len, MSG_NOSIGNAL) == (ssize_t)len ? 0 : -1;
}

static void follow_shm_locked(void) {
    struct stat cur, now;
    if (g_fbfd < 0 || fstat(g_fbfd, &cur) < 0 || stat(SHM_PATH, &now) < 0) return;
    if (cur.st_ino == now.st_ino && cur.st_dev == now.st_dev) return;
    int nfd = real_open(SHM_PATH, O_RDWR | O_CLOEXEC, 0);
    if (nfd < 0) return;
    if (g_map) {
        size_t len = g_map_len < (size_t)now.st_size ? g_map_len : (size_t)now.st_size;
        if (pwrite(nfd, g_map, len, 0) < 0) {}
        if (real_mmap(g_map, g_map_len, g_map_prot, MAP_SHARED | MAP_FIXED, nfd, 0) == MAP_FAILED)
            perror("einkbridge-fb-shim: remap " SHM_PATH);
    }
    dup2(nfd, g_fbfd);
    close(nfd);
}

static int connect_locked(void) {
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strncpy(a.sun_path, SOCK_PATH, sizeof(a.sun_path) - 1);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
        close(s);
        return -1;
    }
    g_sock = s;
    g_ack = 1;
    return s;
}

static int ensure_sock_locked(void) {
    static int connected_before;
    if (g_sock >= 0) return g_sock;
    if (connect_locked() < 0) return -1;
    if (!connected_before) {
        connected_before = 1;
        return g_sock;
    }
    follow_shm_locked();
    swtfb_update full = {{0, 0, (uint32_t)FB_W, (uint32_t)FB_H}, 2, 0};
    if (send_all(g_sock, &full, sizeof(full)) < 0) {
        close(g_sock);
        g_sock = -1;
    }
    return g_sock;
}

static void wait_ack_locked(void) {
    struct pollfd p = {.fd = g_sock, .events = POLLIN};
    char b[16];
    if (poll(&p, 1, ACK_TIMEOUT_MS) <= 0) {
        g_ack = 0;
        return;
    }
    if (recv(g_sock, b, sizeof(b), MSG_DONTWAIT) <= 0) {
        close(g_sock);
        g_sock = -1;
    }
}

static void send_update_locked(swtfb_update s) {
    char stale[16];
    for (int attempt = 0; attempt < 2; attempt++) {
        int sk = ensure_sock_locked();
        if (sk < 0) return;
        while (recv(sk, stale, sizeof(stale), MSG_DONTWAIT) > 0) {}
        if (g_ack) s.flags |= SWTFB_FLAG_ACK;
        else s.flags &= ~SWTFB_FLAG_ACK;
        if (send_all(sk, &s, sizeof(s)) == 0) {
            if (g_ack) wait_ack_locked();
            return;
        }
        close(g_sock);
        g_sock = -1;
    }
}

/* ── interposed libc ─────────────────────────────────────────────────────── */

static int is_fb(const char *p) { return p && strcmp(p, FB_PATH) == 0; }

/* Redirect a /dev/fb0 open to the einkbridge shared buffer. */
static int fb_open(const char *real_path_ignored) {
    (void)real_path_ignored;
    int fd = real_open(SHM_PATH, O_RDWR, 0);
    if (fd >= 0) {
        pthread_mutex_lock(&g_lock);
        g_fbfd = fd;
        pthread_mutex_unlock(&g_lock);
    }
    return fd;
}

int open(const char *path, int flags, ...) {
    if (!real_open) init_reals();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (is_fb(path)) return fb_open(path);
    return real_open(path, flags, mode);
}

int open64(const char *path, int flags, ...) {
    if (!real_open64) init_reals();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (is_fb(path)) return fb_open(path);
    return real_open64(path, flags, mode);
}

int openat(int dirfd, const char *path, int flags, ...) {
    if (!real_openat) init_reals();
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, mode_t);
        va_end(ap);
    }
    if (is_fb(path)) return fb_open(path);
    return real_openat(dirfd, path, flags, mode);
}

static void fb_mmap_note(void *p, size_t len, int prot, int flags, int fd, off64_t off) {
    if (p != MAP_FAILED && off == 0 && (flags & MAP_SHARED)) {
        pthread_mutex_lock(&g_lock);
        if (fd >= 0 && fd == g_fbfd) {
            g_map = p;
            g_map_len = len;
            g_map_prot = prot;
        }
        pthread_mutex_unlock(&g_lock);
    }
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (!real_mmap) init_reals();
    void *p = real_mmap(addr, len, prot, flags, fd, off);
    fb_mmap_note(p, len, prot, flags, fd, off);
    return p;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off) {
    if (!real_mmap64) init_reals();
    void *p = real_mmap64 ? real_mmap64(addr, len, prot, flags, fd, off)
                          : real_mmap(addr, len, prot, flags, fd, (off_t)off);
    fb_mmap_note(p, len, prot, flags, fd, off);
    return p;
}

int ioctl(int fd, unsigned long req, ...) {
    if (!real_ioctl) init_reals();
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    int is_fb_fd;
    pthread_mutex_lock(&g_lock);
    is_fb_fd = (g_fbfd >= 0 && fd == g_fbfd);
    pthread_mutex_unlock(&g_lock);
    if (!is_fb_fd) return real_ioctl(fd, req, arg);

    switch (req) {
    case FBIOGET_VSCREENINFO: {
        struct fb_var_screeninfo *v = arg;
        memset(v, 0, sizeof(*v));
        v->xres = FB_W;
        v->yres = FB_H;
        v->xres_virtual = FB_W;
        v->yres_virtual = FB_H; /* single buffer — mmap size == shm size */
        v->bits_per_pixel = 16;
        v->grayscale = 0;
        v->red = (struct fb_bitfield){11, 5, 0};
        v->green = (struct fb_bitfield){5, 6, 0};
        v->blue = (struct fb_bitfield){0, 5, 0};
        return 0;
    }
    case FBIOGET_FSCREENINFO: {
        struct fb_fix_screeninfo *f = arg;
        memset(f, 0, sizeof(*f));
        strncpy(f->id, "swtfb", sizeof(f->id) - 1);
        f->smem_len = FB_W * FB_H * 2;
        f->line_length = FB_W * 2;
        f->type = FB_TYPE_PACKED_PIXELS;
        f->visual = FB_VISUAL_TRUECOLOR;
        return 0;
    }
    case FBIOPUT_VSCREENINFO:
        return 0;
    case FBIOPAN_DISPLAY:
    case FBIOBLANK:
        return 0;
    }

    if (((req >> 8) & 0xFF) != 'F') return real_ioctl(fd, req, arg);

    /* mxcfb ioctls: match by NUMBER, ignoring the encoded struct size.
       reMarkable's mxcfb_update_data is 72 B (it carries alt_buffer_data),
       so its MXCFB_SEND_UPDATE (0x4048462E) differs from a 44-B struct's
       (0x402C462E) — an exact-value case silently misses it. But
       update_region + waveform_mode sit at the same head offsets regardless
       of the tail, so dispatch on the number and read the head. */
    switch (req & 0xFF) {
    case MXCFB_NR_SEND_UPDATE: {
        mxcfb_update_data *u = arg;
        swtfb_update s;
        s.region.top = u->update_region.top;
        s.region.left = u->update_region.left;
        s.region.width = u->update_region.width;
        s.region.height = u->update_region.height;
        s.waveform = (u->waveform_mode == WAVEFORM_MODE_DU ||
                      u->waveform_mode == WAVEFORM_MODE_A2)
                         ? 1  /* DU — fast 2-level */
                         : 2; /* GC16 — grayscale/color */
        s.flags = 0;
        pthread_mutex_lock(&g_lock);
        int rfd = refresh_fd_locked();
        unsigned st, done;
        if (rfd >= 0 && read_counts(rfd, &st, &done) == 0) {
            g_marks[g_mark_next].marker = u->update_marker;
            g_marks[g_mark_next].started = st;
            g_marks[g_mark_next].valid = 1;
            g_mark_next = (g_mark_next + 1) % (sizeof(g_marks) / sizeof(g_marks[0]));
        }
        send_update_locked(s);
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    case MXCFB_NR_WAIT_FOR_UPDATE_COMPLETE: {
        uint32_t marker = arg ? *(uint32_t *)arg : 0;
        pthread_mutex_lock(&g_lock);
        int rfd = refresh_fd_locked();
        int have = 0;
        unsigned s0 = 0;
        for (unsigned i = 0; i < sizeof(g_marks) / sizeof(g_marks[0]); i++)
            if (g_marks[i].valid && g_marks[i].marker == marker) {
                have = 1;
                s0 = g_marks[i].started;
                g_marks[i].valid = 0;
            }
        pthread_mutex_unlock(&g_lock);
        if (rfd >= 0) wait_refresh(rfd, have, s0);
        return 0;
    }
    case MXCFB_NR_WAIT_FOR_UPDATE_SUBMISSION:
        return 0;
    }
    /* Getters get EINVAL, as from the real driver: KOReader's B288 probe
       relies on it. */
    if (_IOC_DIR(req) == _IOC_WRITE) return 0;
    errno = EINVAL;
    return -1;
}
