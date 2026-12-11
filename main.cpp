// cs2-esp — external ESP for the native Linux CS2 client.
//
// Reads game memory through /proc/<pid>/mem, projects entity origins with the
// game's view matrix and paints boxes into a click-through ARGB X11 overlay.
// A compositor is required for the transparency, and the process must run as
// the same user as the game.
//
// Offsets are per game build: see offsets.hpp and the README.

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "offsets.hpp"

// ---------------------------------------------------------------- process ---

struct Process {
    pid_t pid = 0;
    int mem = -1;
    uintptr_t base = 0;
    char module[64] = {};

    bool read(uintptr_t addr, void* dst, size_t n) const {
        uint8_t* p = static_cast<uint8_t*>(dst);
        while (n) {
            size_t left = 4096 - (addr & 4095);   // do not cross a page: a short read is a failed read
            size_t chunk = n < left ? n : left;
            if (pread(mem, p, chunk, static_cast<off_t>(addr)) != static_cast<ssize_t>(chunk))
                return false;
            p += chunk; addr += chunk; n -= chunk;
        }
        return true;
    }

    template <class T>
    bool rd(uintptr_t addr, T& out) const { return read(addr, &out, sizeof(T)); }

    template <class T>
    T rd(uintptr_t addr) const { T v{}; read(addr, &v, sizeof(T)); return v; }
};

static bool find_pid(const char* name, pid_t& out) {
    DIR* d = opendir("/proc");
    if (!d) return false;
    bool found = false;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[sizeof(e->d_name) + 16], comm[64] = {};
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = ::read(fd, comm, sizeof comm - 1);
        close(fd);
        if (n <= 0) continue;
        comm[strcspn(comm, "\n")] = 0;
        if (strcmp(comm, name) == 0) { out = static_cast<pid_t>(atoi(e->d_name)); found = true; }
    }
    closedir(d);
    return found;
}

static bool module_base(pid_t pid, const char* want, uintptr_t& base) {
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/maps", pid);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    bool ok = false;
    base = UINTPTR_MAX;
    while (fgets(line, sizeof line, f)) {
        const char* slash = strrchr(line, '/');
        if (!slash) continue;
        char leaf[256];
        snprintf(leaf, sizeof leaf, "%s", slash + 1);
        leaf[strcspn(leaf, "\n")] = 0;
        if (strcmp(leaf, want) != 0) continue;
        uintptr_t lo = strtoul(line, nullptr, 16);
        if (lo < base) { base = lo; ok = true; }
    }
    fclose(f);
    return ok;
}

// ------------------------------------------------------------------ memory ---

struct Vec3 { float x, y, z; };

struct Player {
    uintptr_t ent;
    Vec3 origin;
    int  hp, team;
};

// Coordinates outside these bounds are a stale or wrong read, not a player.
static bool plausible(const Vec3& o) {
    return std::fabs(o.x) < 20000.f && std::fabs(o.y) < 20000.f && o.z > -2000.f && o.z < 5000.f;
}

static bool read_origin(const Process& p, uintptr_t ent, Vec3& out) {
    uintptr_t node = p.rd<uintptr_t>(ent + off::m_pGameSceneNode);
    if (node < 0x10000) return false;
    return p.rd(node + off::m_vecAbsOrigin, out) && plausible(out);
}

// Walk the entity list, keep alive pawns that are not on the local team.
// Chunk walk is a few thousand preads, so callers run it at ~30 Hz only.
static void enumerate(const Process& p, std::vector<Player>& out, int& local_team) {
    out.clear();
    local_team = 0;
    uintptr_t ctrl = p.rd<uintptr_t>(p.base + off::local_player_controller);
    if (ctrl > 0x10000) local_team = p.rd<int>(ctrl + off::m_iTeamNum);

    uintptr_t list = p.rd<uintptr_t>(p.base + off::entity_list);
    if (!list) return;
    for (int c = 0; c <= off::max_index / off::chunk_size; ++c) {
        uintptr_t chunk = p.rd<uintptr_t>(list + off::chunk_array + sizeof(uintptr_t) * c);
        if (!chunk) continue;
        for (int s = 0; s < off::chunk_size; ++s) {
            uintptr_t ent = p.rd<uintptr_t>(chunk + off::chunk_stride * s);
            if (ent < 0x10000) continue;
            int hp = p.rd<int>(ent + off::m_iHealth);
            if (hp <= 0 || hp > 100) continue;
            int team = p.rd<int>(ent + off::m_iTeamNum);
            if (team != 2 && team != 3) continue;
            if (team == local_team) continue;
            Vec3 org;
            if (!read_origin(p, ent, org)) continue;
            out.push_back({ent, org, hp, team});
        }
    }
}

// ---------------------------------------------------------------- overlay ---

struct Overlay {
    Display* dpy = nullptr;
    Window   win = 0;
    Pixmap   buf = 0;
    GC       gc = nullptr;
    int      w = 0, h = 0;
    bool     mapped = false;

    bool create(Display* d, int width, int height) {
        dpy = d; w = width; h = height;
        XVisualInfo vi;
        if (!XMatchVisualInfo(dpy, DefaultScreen(dpy), 32, TrueColor, &vi)) {
            fprintf(stderr, "no 32-bit ARGB visual — is a compositor running?\n");
            return false;
        }
        XSetWindowAttributes a{};
        a.override_redirect = True;              // unmanaged: stays on top of the game
        a.background_pixel  = 0;                 // fully transparent
        a.colormap          = XCreateColormap(dpy, DefaultRootWindow(dpy), vi.visual, AllocNone);
        a.border_pixel      = 0;
        win = XCreateWindow(dpy, DefaultRootWindow(dpy), 0, 0, w, h, 0, vi.depth, InputOutput,
                            vi.visual, CWOverrideRedirect | CWBackPixel | CWColormap | CWBorderPixel, &a);
        XShapeCombineRectangles(dpy, win, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted); // click-through
        Atom state = XInternAtom(dpy, "_NET_WM_STATE", False), above = XInternAtom(dpy, "_NET_WM_STATE_ABOVE", False);
        XChangeProperty(dpy, win, state, XA_ATOM, 32, PropModeReplace, (unsigned char*)&above, 1);
        XMapRaised(dpy, win);
        mapped = true;
        buf = XCreatePixmap(dpy, win, w, h, 32);
        gc  = XCreateGC(dpy, buf, 0, nullptr);
        XSetForeground(dpy, gc, 0);
        XFillRectangle(dpy, buf, gc, 0, 0, w, h);
        return true;
    }

    void move(int x, int y, int width, int height) {
        XMoveResizeWindow(dpy, win, x, y, width, height);
        if (width != w || height != h) {
            w = width; h = height;
            XFreePixmap(dpy, buf);
            buf = XCreatePixmap(dpy, win, w, h, 32);
            XSetForeground(dpy, gc, 0);
            XFillRectangle(dpy, buf, gc, 0, 0, w, h);
        }
    }

    void clear() { XSetForeground(dpy, gc, 0); XFillRectangle(dpy, buf, gc, 0, 0, w, h); }

    void rect(int x, int y, int rw, int rh, unsigned argb) {
        if (rw <= 0 || rh <= 0) return;
        XSetForeground(dpy, gc, argb);
        XFillRectangle(dpy, buf, gc, x, y, rw, rh);
    }

    void frame() { XCopyArea(dpy, buf, win, gc, 0, 0, w, h, 0, 0); XFlush(dpy); }

    // Unmap while the game is not focused: an override-redirect window would
    // otherwise stay over whichever workspace the user switched to.
    void show(bool on) {
        if (on == mapped) return;
        mapped = on;
        if (on) XMapRaised(dpy, win); else XUnmapWindow(dpy, win);
        XFlush(dpy);
    }
};

// Game window geometry, so the boxes line up when the game is not at 0,0.
struct Rect { int x = 0, y = 0, w = 0, h = 0; };

static bool pid_of_window(Display* d, Window w, pid_t& out) {
    Atom type = None; int fmt = 0; unsigned long n = 0, after = 0; unsigned char* data = nullptr;
    Atom prop = XInternAtom(d, "_NET_WM_PID", False);
    if (XGetWindowProperty(d, w, prop, 0, 1, False, XA_CARDINAL, &type, &fmt, &n, &after, &data) != Success || !data)
        return false;
    if (fmt == 32 && n == 1) { out = static_cast<pid_t>(reinterpret_cast<unsigned long*>(data)[0]); XFree(data); return true; }
    XFree(data);
    return false;
}

static bool find_game_window(Display* d, pid_t pid, Window& out) {
    Window root = DefaultRootWindow(d), parent, *kids = nullptr;
    unsigned n = 0;
    if (!XQueryTree(d, root, &root, &parent, &kids, &n)) return false;
    bool found = false;
    long best = 0;
    for (unsigned i = 0; i < n; ++i) {
        pid_t p = 0;
        if (!pid_of_window(d, kids[i], p) || p != pid) continue;
        XWindowAttributes at;
        if (!XGetWindowAttributes(d, kids[i], &at) || at.map_state != IsViewable) continue;
        if (at.width * at.height > best) { best = at.width * at.height; out = kids[i]; found = true; }
    }
    if (kids) XFree(kids);
    return found;
}

static void window_geometry(Display* d, Window w, Rect& r) {
    XWindowAttributes at;
    if (!XGetWindowAttributes(d, w, &at)) return;
    Window child;
    int ax = 0, ay = 0;
    if (XTranslateCoordinates(d, w, DefaultRootWindow(d), 0, 0, &ax, &ay, &child)) { r.x = ax; r.y = ay; }
    r.w = at.width; r.h = at.height;
}

// True only while the game window is on screen and has the keyboard focus, so the
// overlay never hangs over the desktop or another workspace.
static bool game_active(Display* d, Window w) {
    if (!w) return false;
    XWindowAttributes at;
    if (!XGetWindowAttributes(d, w, &at) || at.map_state != IsViewable) return false;
    Window focus = 0;
    int revert = 0;
    XGetInputFocus(d, &focus, &revert);
    if (focus == PointerRoot || focus == None) return false;
    if (focus == w) return true;
    // Focus may sit on a child of the game window; walk up to the root once.
    for (int i = 0; i < 32 && focus; ++i) {
        Window root = 0, parent = 0, *kids = nullptr;
        unsigned n = 0;
        if (!XQueryTree(d, focus, &root, &parent, &kids, &n)) return false;
        if (kids) XFree(kids);
        if (parent == root) return false;
        if (parent == w) return true;
        focus = parent;
    }
    return false;
}

// --------------------------------------------------------------- rendering ---

static bool w2s(const float m[16], const Vec3& p, float sw, float sh, float& ox, float& oy) {
    float w = m[12] * p.x + m[13] * p.y + m[14] * p.z + m[15];
    if (w < 0.01f) return false;
    float x = m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3];
    float y = m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7];
    ox = sw * 0.5f + (x / w) * sw * 0.5f;
    oy = sh * 0.5f - (y / w) * sh * 0.5f;
    return true;
}

static constexpr float kPlayerHeight = 72.0f; // units, head is ~72 above feet

// ------------------------------------------------------------------- main ---

// --selftest: checks the parts that do not need the game — page-safe reads and
// the world-to-screen math.
static int self_test() {
    int fails = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++fails; }
        else printf("ok   %s\n", what);
    };

    long page = sysconf(_SC_PAGESIZE);
    char* two = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    Process self;
    self.pid = getpid();
    self.mem = open("/proc/self/mem", O_RDONLY);
    check(self.mem >= 0, "open /proc/self/mem");
    if (self.mem >= 0 && two != MAP_FAILED) {
        memset(two, 0xAB, 2 * page);
        char* cross = two + page - 4;             // 8 bytes straddle the page boundary
        for (int i = 0; i < 8; ++i) cross[i] = static_cast<char>('a' + i);
        char got[8] = {};
        check(self.read(reinterpret_cast<uintptr_t>(cross), got, 8), "read across page boundary");
        check(memcmp(got, "abcdefgh", 8) == 0, "page-crossing data intact");
        uint32_t far = 0;
        check(!self.read(0x10, &far, sizeof far), "unmapped read rejected");
    }

    float m[16] = {1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1};
    float x = 0, y = 0;
    check(w2s(m, {0, 0, 0}, 1920, 1080, x, y) && fabsf(x - 960) < 0.01f && fabsf(y - 540) < 0.01f,
          "w2s: point at eye level maps to screen centre");
    float m2[16] = {1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, -1, -1};
    check(!w2s(m2, {0, 0, 5}, 1920, 1080, x, y), "w2s: point behind camera is rejected");

    if (self.mem >= 0) close(self.mem);
    if (fails) printf("%d failure(s)\n", fails);
    else printf("all tests passed\n");
    return fails ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "--selftest") == 0) return self_test();

    if (!off::entity_list || !off::local_player_controller || !off::view_matrix ||
        !off::m_iHealth || !off::m_iTeamNum || !off::m_pGameSceneNode || !off::m_vecAbsOrigin) {
        fprintf(stderr, "offsets.hpp is incomplete: fill it from a dump of this CS2 build first.\n");
        return 1;
    }

    Process game;
    if (!find_pid(getenv("ESP_PROC") ? getenv("ESP_PROC") : "cs2", game.pid)) {
        fprintf(stderr, "cs2 process not found\n");
        return 1;
    }
    const char* mods[] = {"libclient.so", "client.so"};
    const char* want = getenv("ESP_MODULE");
    bool have_mod = false;
    if (want) { snprintf(game.module, sizeof game.module, "%s", want); have_mod = module_base(game.pid, want, game.base); }
    for (const char* m : mods) {
        if (have_mod) break;
        snprintf(game.module, sizeof game.module, "%s", m);
        have_mod = module_base(game.pid, m, game.base);
    }
    char mempath[64];
    snprintf(mempath, sizeof mempath, "/proc/%d/mem", game.pid);
    game.mem = open(mempath, O_RDONLY);
    if (game.mem < 0 || !have_mod) {
        fprintf(stderr, "cannot read pid %d / module %s: %s\n", game.pid, game.module, strerror(errno));
        fprintf(stderr, "same user as the game and kernel.yama.ptrace_scope=0 required\n");
        return 1;
    }
    printf("pid %d, %s @ %#lx\n", game.pid, game.module, (unsigned long)game.base);

    Display* dpy = XOpenDisplay(nullptr);
    if (!dpy) { fprintf(stderr, "no X display\n"); return 1; }

    Window game_win = 0;
    Rect geo;
    find_game_window(dpy, game.pid, game_win);
    if (game_win) window_geometry(dpy, game_win, geo);
    else { geo.w = DisplayWidth(dpy, 0); geo.h = DisplayHeight(dpy, 0); }
    if (!geo.w) { geo.w = DisplayWidth(dpy, 0); geo.h = DisplayHeight(dpy, 0); }

    Overlay ov;
    if (!ov.create(dpy, geo.w, geo.h)) return 1;

    bool debug = getenv("ESP_DEBUG") != nullptr;
    timespec next{};
    clock_gettime(CLOCK_MONOTONIC, &next);
    int ticks = 0, drawn = 0, local_team = 0;
    bool active = false;
    std::vector<Player> players;
    players.reserve(64);

    for (;;) {
        if (++ticks % 16 == 0) {                      // focus/window state: ~15 Hz
            if (ticks % 64 == 0) {                    // window may appear, move or resize: ~4 Hz
                if (!find_game_window(dpy, game.pid, game_win)) game_win = 0;
                if (game_win) window_geometry(dpy, game_win, geo);
                else { geo.x = geo.y = 0; geo.w = DisplayWidth(dpy, 0); geo.h = DisplayHeight(dpy, 0); }
                ov.move(geo.x, geo.y, geo.w, geo.h);
            }
            active = game_active(dpy, game_win);
        }
        ov.show(active);

        if (!active) {                                // keep the sleep path in both branches
            if (debug && ticks % 480 == 0) printf("game not focused, overlay hidden\n");
        } else {
            if (ticks % 8 == 0) enumerate(game, players, local_team); // few thousand reads: ~30 Hz

            float mat[16];
            ov.clear();
            drawn = 0;
            if (game.rd(game.base + off::view_matrix, mat)) {
                for (Player& pl : players) {
                    if (!read_origin(game, pl.ent, pl.origin)) continue;
                    float fx, fy, hx, hy;
                    Vec3 head{pl.origin.x, pl.origin.y, pl.origin.z + kPlayerHeight};
                    if (!w2s(mat, pl.origin, (float)geo.w, (float)geo.h, fx, fy)) continue;
                    if (!w2s(mat, head, (float)geo.w, (float)geo.h, hx, hy)) continue;
                    float height = fy - hy;
                    if (height < 4.f || height > geo.h * 2.f) continue;
                    float width = height * 0.45f;
                    int x = (int)(hx - width * 0.5f), y = (int)hy;
                    int w = (int)width, h = (int)height;
                    unsigned color = pl.team == 3 ? 0xFF4A9EFF : 0xFFFF9E4A;
                    // outline: four thin rects
                    ov.rect(x, y, w, 1, color);
                    ov.rect(x, y + h - 1, w, 1, color);
                    ov.rect(x, y, 1, h, color);
                    ov.rect(x + w - 1, y, 1, h, color);
                    // health bar on the left
                    int bar = h * pl.hp / 100;
                    ov.rect(x - 4, y, 2, h, 0x80000000);
                    ov.rect(x - 4, y + h - bar, 2, bar, 0xFF3CFF64);
                    ++drawn;
                }
            }
            ov.frame();

            if (debug && ticks % 480 == 0)
                printf("players %zu, drawn %d, local_team %d\n", players.size(), drawn, local_team);
        }

        next.tv_nsec += 4'000'000; // ~250 Hz
        if (next.tv_nsec >= 1'000'000'000) { next.tv_nsec -= 1'000'000'000; ++next.tv_sec; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
    }
}
