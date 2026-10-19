// einkbridge — rm2fb-compatible IPC bridge for chiappa
//
// Creates a shared framebuffer (954x1696 RGB565) at /dev/shm/swtfb and a
// Unix socket at /tmp/swtfb.ipc.  Clients (e.g. KOReader) write pixels into
// the shared memory then send an swtfb_update message on the socket.  The
// bridge reads the dirty region, converts it to a QImage, and renders it
// through the epaper QPA → SWTCON → e-ink panel.
//
// Protocol (matches rm2fb / reMarkable 2 swtfb):
//   socket : /tmp/swtfb.ipc  (SOCK_STREAM, server)
//   shm    : /dev/shm/swtfb  (954 * 1696 * 2 bytes, RGB565)
//   msg    : struct swtfb_update { rect{top,left,width,height}; waveform; flags; }
//   flags  : SWTFB_FLAG_ACK → the bridge replies one byte once the rect has
//            been copied out of the shm (the client may then overwrite it)

#include <QGuiApplication>
#include <QQuickView>
#include <QQuickItem>
#include <QQuickImageProvider>
#include <QQmlContext>
#include <QQmlProperty>
#include <QObject>
#include <QSocketNotifier>
#include <QThread>
#include <QImage>
#include <algorithm>
#include <mutex>
#include <vector>

#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>

// ── panel geometry ──────────────────────────────────────────────────────────
// REQUIRED: SWTFB_WIDTH / SWTFB_HEIGHT env vars (panel size in pixels; e.g.
// 954 and 1696 for the reMarkable Paper Pro Move). No compiled-in default —
// all rm2fb clients (shim, show, fill) share the same convention; set them
// identically for every process on the bus.
static int env_dim(const char *name) {
    const char *v = getenv(name);
    int n = v ? atoi(v) : 0;
    if (n <= 0) {
        fprintf(stderr,
                "einkbridge: %s is unset/invalid — set SWTFB_WIDTH and "
                "SWTFB_HEIGHT to the panel size in pixels (e.g. 954 and 1696 "
                "for the reMarkable Paper Pro Move)\n", name);
        exit(2);
    }
    return n;
}
static const int W = env_dim("SWTFB_WIDTH");
static const int H = env_dim("SWTFB_HEIGHT");
static const size_t SHM_SIZE = (size_t)W * H * 2; // RGB565

// ── IPC paths ────────────────────────────────────────────────────────────────
static constexpr const char *SOCKET_PATH = "/tmp/swtfb.ipc";
static constexpr const char *SHM_PATH    = "/dev/shm/swtfb";

// ── wire protocol ────────────────────────────────────────────────────────────
struct swtfb_rect   { uint32_t top, left, width, height; };
struct swtfb_update { swtfb_rect region; uint32_t waveform; uint32_t flags; };
static constexpr uint32_t SWTFB_FLAG_ACK = 1u << 31;

// ── shared state ─────────────────────────────────────────────────────────────
// pread(), never mmap: a client shrinking the file would SIGBUS a mapping.
static int           g_shm_fd = -1;
static std::mutex    g_mutex;
static QImage        g_frame(W, H, QImage::Format_RGB16);

static void read_shm(uint8_t *dst, size_t len, off_t off) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(g_shm_fd, dst + got, len - got, off + (off_t)got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        got += (size_t)n;
    }
}

// ── update notifier ──────────────────────────────────────────────────────────
// The socket thread bumps `seq`/`waveform` properties on the QML root item
// (queued into the GUI thread) once per received update; the QML Image binds
// its source URL to seq, so the provider is re-queried exactly once per
// update.  No timer — the process sleeps between client updates.
// (Properties are declared in QML; no moc'd QObject needed.)
static QQuickItem *g_qml_root = nullptr;
static int g_seq = 0;

// ── Image provider ────────────────────────────────────────────────────────────
class FramebufferProvider : public QQuickImageProvider {
public:
    FramebufferProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &, QSize *sz, const QSize &) override {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (sz) *sz = g_frame.size();
        return g_frame.copy();
    }
};

// ── Socket listener thread ────────────────────────────────────────────────────
struct Client {
    int fd;
    uint8_t buf[sizeof(swtfb_update)]; // a message may arrive in pieces
    size_t have;
};

class SocketThread : public QThread {
public:
    int server_fd = -1;
    int wake_fd = -1; // eventfd: stop() wakes run() so it can return

    bool setup() {
        unlink(SOCKET_PATH);
        server_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (server_fd < 0) { perror("socket"); return false; }
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
        mode_t old = umask(0111);
        int rc = bind(server_fd, (sockaddr *)&addr, sizeof(addr));
        umask(old);
        if (rc < 0) { perror("bind"); return false; }
        listen(server_fd, 8);
        wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (wake_fd < 0) { perror("eventfd"); return false; }
        return true;
    }

    void stop() {
        uint64_t one = 1;
        if (wake_fd >= 0 && write(wake_fd, &one, sizeof(one)) < 0) {}
    }

    void run() override {
        fprintf(stderr, "[bridge] socket listening on %s\n", SOCKET_PATH);
        // Multi-client: poll the listen fd plus every connected client. A
        // single-accept loop starves later clients — the app (KoReader) holds
        // its connection for life, so a one-shot client (chiappa-eink-show
        // drawing a lifecycle screen) would connect fine into the backlog but
        // never be read.
        std::vector<pollfd> fds;
        std::vector<Client> clients; // clients[i] ↔ fds[i + 2]
        fds.push_back({server_fd, POLLIN, 0});
        fds.push_back({wake_fd, POLLIN, 0});
        while (true) {
            if (poll(fds.data(), fds.size(), -1) < 0) {
                if (errno == EINTR) continue;
                perror("poll");
                break;
            }
            if (fds[1].revents & POLLIN) break;
            if (fds[0].revents & POLLIN) {
                int c = accept4(server_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (c >= 0) {
                    fds.push_back({c, POLLIN, 0});
                    clients.push_back({c, {}, 0});
                } else if (errno != EAGAIN && errno != EINTR) {
                    perror("accept");
                }
            }
            // Service every readable client; drop the closed ones.
            for (size_t i = 2; i < fds.size();) {
                if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) &&
                    !serviceClient(clients[i - 2])) {
                    close(fds[i].fd);
                    fds.erase(fds.begin() + i);
                    clients.erase(clients.begin() + (i - 2));
                    continue;
                }
                ++i;
            }
        }
        for (auto &c : clients) close(c.fd);
    }

    bool serviceClient(Client &c) {
        for (int budget = 64; budget > 0; --budget) {
            ssize_t n = recv(c.fd, c.buf + c.have, sizeof(c.buf) - c.have, 0);
            if (n == 0) return false;
            if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
            c.have += (size_t)n;
            if (c.have < sizeof(c.buf)) continue;
            swtfb_update msg;
            memcpy(&msg, c.buf, sizeof(msg));
            c.have = 0;
            applyUpdate(msg);
            if (msg.flags & SWTFB_FLAG_ACK) {
                char ack = 0;
                if (send(c.fd, &ack, 1, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) {}
            }
        }
        return true;
    }

    void applyUpdate(const swtfb_update &msg) {
        // Clamp rect to screen bounds
        uint32_t top  = std::min(msg.region.top,    (uint32_t)(H - 1));
        uint32_t left = std::min(msg.region.left,   (uint32_t)(W - 1));
        uint32_t rw   = std::min(msg.region.width,  (uint32_t)(W - left));
        uint32_t rh   = std::min(msg.region.height, (uint32_t)(H - top));
        if (rw == 0 || rh == 0) { applyFullFrame(); return; }

        {
            std::lock_guard<std::mutex> lk(g_mutex);
            for (uint32_t y = 0; y < rh; ++y)
                read_shm(g_frame.scanLine(top + y) + left * 2, (size_t)rw * 2,
                         ((off_t)(top + y) * W + left) * 2);
        }
        notify(msg.waveform);
    }

    void applyFullFrame() {
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            for (int y = 0; y < H; ++y)
                read_shm(g_frame.scanLine(y), (size_t)W * 2, (off_t)y * W * 2);
        }
        notify(2 /* GC16 */);
    }

    void notify(uint32_t waveform) {
        // Hop into the GUI thread; triggers exactly one QML repaint.
        QMetaObject::invokeMethod(qApp, [waveform]() {
            if (!g_qml_root) return;
            QQmlProperty::write(g_qml_root, "waveform", (int)waveform);
            QQmlProperty::write(g_qml_root, "seq", ++g_seq);
        }, Qt::QueuedConnection);
    }
};

static int g_sigpipe[2] = {-1, -1};
static void on_term(int) {
    char c = 0;
    if (write(g_sigpipe[1], &c, 1) < 0) {}
}

static int create_shm() {
    for (int attempt = 0; attempt < 3; ++attempt) {
        unlink(SHM_PATH);
        int fd = open(SHM_PATH, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd >= 0) return fd;
        if (errno != EEXIST) break;
    }
    return -1;
}

// ── main ──────────────────────────────────────────────────────────────────────
int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);

    g_shm_fd = create_shm();
    if (g_shm_fd < 0) { perror("create shm"); return 1; }
    if (ftruncate(g_shm_fd, (off_t)SHM_SIZE) < 0) { perror("ftruncate"); return 1; }
    // World-writable so unprivileged clients (KOReader etc.) can write pixels.
    fchmod(g_shm_fd, 0666);

    // Clear the frame to white (0xFFFF in RGB565)
    {
        std::vector<uint8_t> white(SHM_SIZE, 0xFF);
        if (pwrite(g_shm_fd, white.data(), SHM_SIZE, 0) != (ssize_t)SHM_SIZE) {
            perror("init shm"); return 1;
        }
    }
    g_frame.fill(Qt::white);

    fprintf(stderr, "[bridge] shm ready at %s (%zu bytes, %dx%d RGB565)\n",
            SHM_PATH, SHM_SIZE, W, H);

    QGuiApplication app(argc, argv);

    if (pipe2(g_sigpipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        struct sigaction sa{};
        sa.sa_handler = on_term;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGINT, &sa, nullptr);
        auto *sn = new QSocketNotifier(g_sigpipe[0], QSocketNotifier::Read, &app);
        QObject::connect(sn, &QSocketNotifier::activated, &app, []() { QCoreApplication::quit(); });
    }

    auto *provider = new FramebufferProvider();

    auto *sockThread = new SocketThread();

    // QML view
    QQuickView view;
    view.engine()->addImageProvider("framebuffer", provider);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.resize(W, H);

    const char *qml = (argc > 1) ? argv[1] : "/opt/eink/bridge.qml";
    view.setSource(QUrl::fromLocalFile(qml));
    if (view.status() == QQuickView::Error) {
        for (const auto &e : view.errors())
            fprintf(stderr, "[bridge] QML error: %s\n", qPrintable(e.toString()));
        return 2;
    }
    view.show();
    g_qml_root = view.rootObject();
    // Bind the socket only now, with the render path up: the socket file IS
    // the readiness signal clients gate on ([ -S /tmp/swtfb.ipc ]). Binding
    // earlier made clients connect and queue updates seconds before the
    // engine could render them — a splash drawn into that window is
    // overwritten unseen the moment rendering starts.
    if (!sockThread->setup()) return 1;
    QObject::connect(&app, &QCoreApplication::aboutToQuit, [sockThread]() { sockThread->stop(); });
    sockThread->start();

    fprintf(stderr, "[bridge] running — clients connect to %s\n", SOCKET_PATH);
    int rc = app.exec();
    sockThread->stop();
    sockThread->wait();
    g_qml_root = nullptr;
    return rc;
}
