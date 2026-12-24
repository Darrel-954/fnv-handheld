// Android stand-in for the slice of SDL2 the Linux front end uses (host_linux_gfx.cpp, gfx_vk.cpp); on the include
// path only for FNV_TARGET=android (docs/android.md). The game runs in a process of its own without the Java runtime,
// so there is no SDL window: the "window" is an EGL surface owned here. Stage 1 (now): an offscreen pbuffer of the
// window size (frames are real GPU work on the device; FNV_GFX_SNAP writes them out). Stage 2: AHardwareBuffer-backed
// images handed to the app process for display. One controller, from the app (pad_reader); no audio device yet.
#pragma once
#include <stddef.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

typedef uint8_t Uint8;
typedef uint16_t Uint16;
typedef uint32_t Uint32;
typedef int16_t Sint16;
typedef uint64_t Uint64;
typedef int32_t SDL_JoystickID;
typedef Uint32 SDL_AudioDeviceID;
typedef void* SDL_GLContext;
typedef void (*SDL_AudioCallback)(void*, Uint8*, int);
struct SDL_AudioSpec { int freq; Uint16 format; Uint8 channels; Uint8 silence; Uint16 samples; Uint16 padding; Uint32 size; SDL_AudioCallback callback; void* userdata; };
struct SDL_Joystick;
struct SDL_GameController;
struct SDL_ControllerDeviceEvent { Uint32 type, timestamp; SDL_JoystickID which; };
union SDL_Event { Uint32 type; SDL_ControllerDeviceEvent cdevice; Uint8 pad[56]; };

enum { SDL_INIT_AUDIO = 0x10, SDL_INIT_VIDEO = 0x20, SDL_INIT_GAMECONTROLLER = 0x2000, SDL_INIT_EVENTS = 0x4000 };
enum { SDL_QUIT = 0x100, SDL_CONTROLLERDEVICEADDED = 0x653, SDL_CONTROLLERDEVICEREMOVED = 0x654 };
enum { SDL_WINDOW_FULLSCREEN_DESKTOP = 0x1001, SDL_WINDOW_OPENGL = 0x2, SDL_WINDOW_VULKAN = 0x10000000 };
#define SDL_WINDOWPOS_UNDEFINED 0x1FFF0000
#define SDL_DISABLE 0
#define AUDIO_F32SYS 0x8120
#define SDL_GAMECONTROLLERCONFIG_FILE "SDL_GAMECONTROLLERCONFIG_FILE"
enum SDL_GLattr { SDL_GL_DOUBLEBUFFER = 5, SDL_GL_DEPTH_SIZE = 6, SDL_GL_CONTEXT_MAJOR_VERSION = 17, SDL_GL_CONTEXT_MINOR_VERSION = 18,
                  SDL_GL_CONTEXT_PROFILE_MASK = 21 };
enum { SDL_GL_CONTEXT_PROFILE_ES = 4 };
enum SDL_GameControllerAxis { SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY,
                              SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_CONTROLLER_AXIS_TRIGGERRIGHT };
enum SDL_GameControllerButton { SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_Y,
                                SDL_CONTROLLER_BUTTON_BACK, SDL_CONTROLLER_BUTTON_GUIDE, SDL_CONTROLLER_BUTTON_START,
                                SDL_CONTROLLER_BUTTON_LEFTSTICK, SDL_CONTROLLER_BUTTON_RIGHTSTICK, SDL_CONTROLLER_BUTTON_LEFTSHOULDER,
                                SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SDL_CONTROLLER_BUTTON_DPAD_UP, SDL_CONTROLLER_BUTTON_DPAD_DOWN,
                                SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT };

struct SDL_Window { int w, h; EGLSurface surf; };
// the display's modes from the app: FNV_DISPLAY="WxH@Hz,..." (the first = the current mode)
struct SDL_DisplayMode { Uint32 format; int w, h, refresh_rate; void* driverdata; };
inline int SDL_GetDisplayMode(int display, int i, SDL_DisplayMode* m)
{
    const char* p = getenv("FNV_DISPLAY");
    if (display != 0 || !p) return -1;
    for (int k = 0; *p; ++k)
    {
        int w = 0, h = 0; float hz = 0;
        if (sscanf(p, "%dx%d@%f", &w, &h, &hz) < 2) return -1;
        if (k == i) { *m = {0, w, h, (int)(hz + 0.5f), nullptr}; return 0; }
        p = strchr(p, ',');
        if (!p) return -1;
        ++p;
    }
    return -1;
}
inline int SDL_GetNumDisplayModes(int display)
{
    SDL_DisplayMode m;
    int n = 0;
    while (SDL_GetDisplayMode(display, n, &m) == 0) ++n;
    return n;
}
inline int SDL_GetDesktopDisplayMode(int display, SDL_DisplayMode* m) { return SDL_GetDisplayMode(display, 0, m); }
namespace android_sdl
{
inline EGLDisplay dpy = EGL_NO_DISPLAY;
inline EGLConfig cfg;
inline const char* err = "";
inline int gl_major = 3, gl_minor = 0;
inline bool init_egl()
{
    if (dpy != EGL_NO_DISPLAY) return true;
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (!eglInitialize(dpy, nullptr, nullptr)) { err = "eglInitialize failed"; dpy = EGL_NO_DISPLAY; return false; }
    const EGLint ca[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8,
                         EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &n) || !n) { err = "no ES3 pbuffer config"; return false; }
    return true;
}
}
inline int SDL_Init(Uint32) { return 0; }
inline int SDL_InitSubSystem(Uint32 f) { return (f & SDL_INIT_AUDIO) ? -1 : 0; }   // no audio device yet
inline const char* SDL_GetError() { return android_sdl::err; }
inline const char* SDL_GetCurrentVideoDriver() { return "android-egl-offscreen"; }
inline const char* SDL_GetCurrentAudioDriver() { return "none"; }
inline int SDL_ShowCursor(int) { return 0; }
inline int SDL_GL_SetAttribute(SDL_GLattr a, int v)
{
    if (a == SDL_GL_CONTEXT_MAJOR_VERSION) android_sdl::gl_major = v;
    if (a == SDL_GL_CONTEXT_MINOR_VERSION) android_sdl::gl_minor = v;
    return 0;
}
inline SDL_Window* SDL_CreateWindow(const char*, int, int, int w, int h, Uint32 flags)
{
    if (flags & SDL_WINDOW_VULKAN) return new SDL_Window{w, h, EGL_NO_SURFACE};   // Vulkan: just the size (frames: gfx_vk.cpp)
    if (!android_sdl::init_egl()) return nullptr;
    const EGLint pa[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE};
    EGLSurface s = eglCreatePbufferSurface(android_sdl::dpy, android_sdl::cfg, pa);
    if (s == EGL_NO_SURFACE) { android_sdl::err = "eglCreatePbufferSurface failed"; return nullptr; }
    return new SDL_Window{w, h, s};
}
inline void SDL_DestroyWindow(SDL_Window* w) { if (w) { if (w->surf != EGL_NO_SURFACE) eglDestroySurface(android_sdl::dpy, w->surf); delete w; } }
inline SDL_GLContext SDL_GL_CreateContext(SDL_Window* w)
{
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint xa[] = {EGL_CONTEXT_MAJOR_VERSION, android_sdl::gl_major, EGL_CONTEXT_MINOR_VERSION, android_sdl::gl_minor, EGL_NONE};
    EGLContext c = eglCreateContext(android_sdl::dpy, android_sdl::cfg, EGL_NO_CONTEXT, xa);
    if (c == EGL_NO_CONTEXT) { android_sdl::err = "eglCreateContext failed"; return nullptr; }
    if (!eglMakeCurrent(android_sdl::dpy, w->surf, w->surf, c)) { android_sdl::err = "eglMakeCurrent failed"; return nullptr; }
    return c;
}
inline int SDL_GL_MakeCurrent(SDL_Window* w, SDL_GLContext c)
{
    return eglMakeCurrent(android_sdl::dpy, w ? w->surf : EGL_NO_SURFACE, w ? w->surf : EGL_NO_SURFACE, c ? (EGLContext)c : EGL_NO_CONTEXT) ? 0 : -1;
}
inline int SDL_GL_SetSwapInterval(int i) { return eglSwapInterval(android_sdl::dpy, i) ? 0 : -1; }
inline void SDL_GL_GetDrawableSize(SDL_Window* w, int* x, int* y) { *x = w->w; *y = w->h; }
// ---- frames to the app process (FNV_ANDROID_SOCK=<abstract socket name>, set by the app; docs/android.md) ----------
// A ring of kRing AHardwareBuffers of the window size, sent once (AHardwareBuffer_sendHandleToUnixSocket); each swap
// blits the pbuffer into the next one (rows flipped: GL's origin is bottom-left, the compositor's top-left), makes a
// native fence and sends {index, fps cap} with the fence fd (SCM_RIGHTS). The app puts the buffer on screen with
// ASurfaceTransaction_setBuffer. Without the variable: offscreen only.
int fnv_fps_cap();   // the game's hooks: Settings > Display > FPS Cap (0 = none)
namespace android_sdl
{
constexpr int kRing = 3;
struct Link
{
    int fd = -1, next = 0, w = 0, h = 0;
    AHardwareBuffer* ahb[kRing] = {};
    GLuint tex[kRing] = {}, fbo[kRing] = {};
    PFNEGLCREATESYNCKHRPROC create_sync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC destroy_sync = nullptr;
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence = nullptr;
};
inline Link link;
// controller state from the app ({'PAD1', buttons by SDL_GameControllerButton bit, int16 axes in SDL's order and
// scale}); the front end reads it through the SDL pad calls below
struct PadPacket { uint32_t magic, buttons; int16_t axes[6]; };
inline std::atomic<uint32_t> pad_buttons{0};
inline std::atomic<int16_t> pad_axes[6];
inline std::atomic<int> pad_state{0};               // 0 none, 1 connected (added event pending), 2 announced
// buffer releases from the app ({'REL1', index} + the compositor's release fence fd, none when already free): link_send
// waits for a buffer's release before drawing into it again
inline std::mutex rel_mx;
inline std::condition_variable rel_cv;
inline bool rel_busy[kRing];               // sent, not released yet
inline int rel_fence[kRing] = {-1, -1, -1};
inline void pad_reader(int fd)
{
    for (;;)
    {
        uint32_t magic = 0;
        int got_fd = -1;
        {
            char cbuf[CMSG_SPACE(sizeof(int))];
            iovec io = {&magic, sizeof magic};
            msghdr m{};
            m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
            ssize_t r = recvmsg(fd, &m, MSG_WAITALL | MSG_CMSG_CLOEXEC);
            if (r != (ssize_t)sizeof magic) return;
            for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&got_fd, CMSG_DATA(c), sizeof(int));
        }
        auto read_rest = [&](void* p, size_t n) {
            size_t got = 0;
            while (got < n) { ssize_t r = read(fd, (char*)p + got, n - got); if (r <= 0) return false; got += (size_t)r; }
            return true;
        };
        if (magic == 0x314c4552u)          // 'REL1'
        {
            uint32_t idx;
            if (!read_rest(&idx, sizeof idx)) return;
            std::lock_guard<std::mutex> g(rel_mx);
            if (idx < (uint32_t)kRing)
            {
                if (rel_fence[idx] >= 0) close(rel_fence[idx]);
                rel_fence[idx] = got_fd;
                rel_busy[idx] = false;
            }
            else if (got_fd >= 0) close(got_fd);
            rel_cv.notify_all();
            continue;
        }
        if (got_fd >= 0) close(got_fd);
        if (magic != 0x31444150u /* 'PAD1' */) return;   // out of step: stop reading (pads freeze, frames go on)
        PadPacket p;
        p.magic = magic;
        if (!read_rest((char*)&p + 4, sizeof p - 4)) return;
        pad_buttons = p.buttons;
        for (int i = 0; i < 6; ++i) pad_axes[i] = p.axes[i];
        int expect = 0;
        pad_state.compare_exchange_strong(expect, 1);
    }
}
// before drawing into buffer i: wait (at most 100 ms: a lost release must not stop the game) until the app released
// it, then make the GPU wait for the compositor's release fence (no CPU stall)
inline int link_take_release(int i);
inline void wait_release(int i)
{
    const int fence = link_take_release(i);
    if (fence < 0) return;
    static auto create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    static auto wait_sync = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
    static auto destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    const EGLint a[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence, EGL_NONE};
    EGLSyncKHR s = create_sync && wait_sync ? create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, a) : EGL_NO_SYNC_KHR;
    if (s == EGL_NO_SYNC_KHR) { close(fence); return; }   // EGL owns the fd once the sync exists
    wait_sync(dpy, s, 0);
    destroy_sync(dpy, s);
}
// the socket, the header and the ring of AHardwareBuffers (both renderers); then the controller reader
inline bool link_connect(int w, int h)
{
    if (link.fd >= 0) return true;
    const char* name = getenv("FNV_ANDROID_SOCK");
    if (!name || !*name) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    size_t n = strlen(name);
    if (n > sizeof a.sun_path - 2) n = sizeof a.sun_path - 2;
    memcpy(a.sun_path + 1, name, n);                       // abstract namespace: leading NUL
    if (connect(fd, (sockaddr*)&a, (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + n)) != 0)
    { fprintf(stderr, "[android] cannot connect to the app's socket %s\n", name); close(fd); return false; }
    uint32_t hdr[3] = {0x46524d31u /* 'FRM1' */, (uint32_t)w, (uint32_t)h};
    if (write(fd, hdr, sizeof hdr) != (ssize_t)sizeof hdr) { close(fd); return false; }
    for (int i = 0; i < kRing; ++i)
    {
        AHardwareBuffer_Desc d = {(uint32_t)w, (uint32_t)h, 1, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                                  AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY, 0, 0, 0};
        if (AHardwareBuffer_allocate(&d, &link.ahb[i]) != 0 || AHardwareBuffer_sendHandleToUnixSocket(link.ahb[i], fd) != 0)
        { close(fd); return false; }
    }
    link.fd = fd; link.w = w; link.h = h;
    std::thread(pad_reader, fd).detach();
    fprintf(stderr, "[android] frames go to the app (%dx%d, %d buffers)\n", w, h, kRing);
    return true;
}
// a frame is ready in buffer i: {index, the FPS cap (0 none)} and the GPU's fence fd (the app asks the display for a
// matching refresh rate); closes the fence
inline void link_post(int i, int fence)
{
    uint32_t msg[2] = {(uint32_t)i, (uint32_t)fnv_fps_cap()};
    iovec io = {msg, sizeof msg};
    char cbuf[CMSG_SPACE(sizeof(int))] = {};
    msghdr m{};
    m.msg_iov = &io; m.msg_iovlen = 1;
    if (fence >= 0)
    {
        m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
        cmsghdr* c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fence, sizeof(int));
    }
    if (sendmsg(link.fd, &m, MSG_NOSIGNAL) < 0) { fprintf(stderr, "[android] the app went away: quitting\n"); _exit(0); }
    if (fence >= 0) close(fence);
}
// the release fence of buffer i once the app released it (waits at most 100 ms: a lost release must not stop the
// game); -1 when already free. Marks the buffer busy again.
inline int link_take_release(int i)
{
    std::unique_lock<std::mutex> g(rel_mx);
    rel_cv.wait_for(g, std::chrono::milliseconds(100), [i] { return !rel_busy[i]; });
    const int fence = rel_fence[i];
    rel_fence[i] = -1;
    rel_busy[i] = true;
    return fence;
}
// GLES: each AHardwareBuffer as an EGLImage-backed texture and framebuffer
inline bool link_open(int w, int h)
{
    auto get_cb = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    auto create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    auto target_tex = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    link.create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    link.destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    link.dup_fence = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!get_cb || !create_image || !target_tex || !link_connect(w, h)) return false;
    GLint prev_fbo = 0, prev_tex = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    for (int i = 0; i < kRing; ++i)
    {
        const EGLint ia[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        EGLImageKHR img = create_image(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, get_cb(link.ahb[i]), ia);
        glGenTextures(1, &link.tex[i]);
        glBindTexture(GL_TEXTURE_2D, link.tex[i]);
        target_tex(GL_TEXTURE_2D, (GLeglImageOES)img);
        glGenFramebuffers(1, &link.fbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, link.fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, link.tex[i], 0);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);
    return true;
}
inline void link_send(int w, int h)
{
    static int tried;
    if (link.fd < 0) { if (!tried++) link_open(w, h); if (link.fd < 0) return; }
    GLint rf = 0, df = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &rf);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &df);
    GLboolean sc = glIsEnabled(GL_SCISSOR_TEST);
    if (sc) glDisable(GL_SCISSOR_TEST);
    const int i = link.next;
    link.next = (link.next + 1) % kRing;
    wait_release(i);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, link.fbo[i]);
    glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    int fence = -1;
    if (link.create_sync && link.dup_fence)
    {
        EGLSyncKHR s = link.create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        glFlush();
        if (s != EGL_NO_SYNC_KHR) { fence = link.dup_fence(dpy, s); link.destroy_sync(dpy, s); }
    }
    else glFinish();
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)rf);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)df);
    if (sc) glEnable(GL_SCISSOR_TEST);
    link_post(i, fence);
}
}
inline void SDL_GL_SwapWindow(SDL_Window* w) { android_sdl::link_send(w->w, w->h); eglSwapBuffers(android_sdl::dpy, w->surf); }
// the app's controller (pad_reader above): one pad, joystick 0
inline int SDL_PollEvent(SDL_Event* e)
{
    int expect = 1;
    if (android_sdl::pad_state.compare_exchange_strong(expect, 2)) { memset(e, 0, sizeof *e); e->type = SDL_CONTROLLERDEVICEADDED; return 1; }
    return 0;
}
inline int SDL_NumJoysticks() { return android_sdl::pad_state.load() ? 1 : 0; }
inline bool SDL_IsGameController(int i) { return i == 0 && android_sdl::pad_state.load(); }
inline SDL_GameController* SDL_GameControllerOpen(int i) { return SDL_IsGameController(i) ? (SDL_GameController*)1 : nullptr; }
inline void SDL_GameControllerClose(SDL_GameController*) {}
inline const char* SDL_GameControllerName(SDL_GameController*) { return "Android controller"; }
inline SDL_Joystick* SDL_GameControllerGetJoystick(SDL_GameController*) { return (SDL_Joystick*)1; }
inline SDL_JoystickID SDL_JoystickInstanceID(SDL_Joystick*) { return 0; }
inline Sint16 SDL_GameControllerGetAxis(SDL_GameController*, SDL_GameControllerAxis a) { return (unsigned)a < 6 ? android_sdl::pad_axes[a].load() : 0; }
inline Uint8 SDL_GameControllerGetButton(SDL_GameController*, SDL_GameControllerButton b) { return (android_sdl::pad_buttons.load() >> b) & 1; }
inline int SDL_GameControllerRumble(SDL_GameController*, Uint16, Uint16, Uint32) { return -1; }
inline int SDL_GameControllerAddMapping(const char*) { return -1; }
inline int SDL_GameControllerAddMappingsFromFile(const char*) { return -1; }
// no audio device yet (AAudio next)
inline SDL_AudioDeviceID SDL_OpenAudioDevice(const char*, int, const SDL_AudioSpec*, SDL_AudioSpec*, int) { android_sdl::err = "no audio yet"; return 0; }
inline void SDL_PauseAudioDevice(SDL_AudioDeviceID, int) {}
// timers
inline Uint64 SDL_GetPerformanceFrequency() { return 1000000000ull; }
inline Uint64 SDL_GetPerformanceCounter() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (Uint64)t.tv_sec * 1000000000ull + t.tv_nsec; }
inline Uint32 SDL_GetTicks() { return (Uint32)(SDL_GetPerformanceCounter() / 1000000ull); }
